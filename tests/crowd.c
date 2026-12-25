/* A crowd of scripted miners for a gateway on this machine. Never point it at
   the public mine.

   build/crowd PORT MINERS SECONDS [human|walk|mine|fight|idle] [JOINS_PER_S] [WORKERS]

   Every miner is a real WebSocket client sending the browser's delta-coded
   commands. One per worker process also decodes the whole shared state, whose
   checksum fails on the slightest disagreement with the server. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "../server/room.c"
#include <assert.h>
#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include "crowd_script.h"

#define MINERS_MAX 1200u
#define SAMPLES 2000000u
#define INBOX (1u << 20)

typedef struct {
    int fd, state;                                 /* 0 idle, 1 connecting, 2 upgrading, 3 open, 4 dead */
    uint32 slot, processed, updates, held, keys, quiet, sequence;
    double start, first, last, sent_at[256];
    uint64 bytes;
    uint8 *in;
    Script script;
    Command command, sent;
} Miner;

typedef struct {
    float gap[SAMPLES], ack[SAMPLES], join[MINERS_MAX];
    uint32 gaps, acks, joins, open, verified, ticks, failures, keys;
    uint64 updates, bytes, up_bytes, up_messages;
    double cpu;
} Report;

static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec * 1e-9; }
static int by_float(const void *a, const void *b) { float x = *(const float *)a, y = *(const float *)b; return (x > y) - (x < y); }
static float at(const float *v, uint32 n, double q) { return n ? v[(uint32)((n - 1u) * q)] : -1; }

static void lose(Report *r, Miner *m, const char *why)
{
    if (m->state == 4) return;
    if (r->failures++ < 3u) fprintf(stderr, "lost a miner: %s\n", why);
    close(m->fd);
    m->state = 4;
}

static void speak(Report *r, Miner *m, uint8 opcode, const uint8 *data, uint32 size)
{
    uint8 out[6 + 125];
    out[0] = 0x80u | opcode;
    out[1] = (uint8)(0x80u | size);
    memset(out + 2, 0, 4);                         /* a mask of zeros is still a mask */
    memcpy(out + 6, data, size);
    if (send(m->fd, out, size + 6u, MSG_NOSIGNAL | MSG_DONTWAIT) != (ssize_t)(size + 6u)) lose(r, m, "send");
    r->up_bytes += size + 6u;
    r->up_messages++;
}

static void work(uint32 worker, uint32 workers, int port, uint32 miners, const char *mood, double t0, double joins, double from, double until, Report *r)
{
    static WireState mine;
    static WireSelf self;
    static struct epoll_event events[1024];
    Miner *all = (Miner *)calloc(miners, sizeof *all);
    int epoll = epoll_create1(0);
    uint32 i, tick = 0, first_tick = 0, last_tick = 0;
    double due = now_s();
    char schema[32];
    struct rusage used;
    snprintf(schema, sizeof schema, "delve-%u", DELVE_SCHEMA);
    script_rng += worker * 7919u;
    for (i = worker; i < miners; i += workers) { all[i].in = (uint8 *)malloc(INBOX); all[i].fd = -1; }
    while (now_s() < until)
    {
        double now = now_s();
        int n, k;
        if (now >= due)
        {
            due = fmax(now - 0.1, due + 1.0 / 60);
            tick++;
            for (i = worker; i < miners; i += workers)
            {
                Miner *m = &all[i];
                if (m->state == 0 && now >= t0 + i / joins)
                {
                    struct sockaddr_in to = {0};
                    struct epoll_event e;
                    int one = 1;
                    to.sin_family = AF_INET;
                    to.sin_port = htons((uint16_t)port);
                    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                    m->fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
                    setsockopt(m->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
                    m->start = now;
                    m->state = 1;
                    e.events = EPOLLOUT;
                    e.data.u32 = i;
                    if (m->fd < 0 || (connect(m->fd, (struct sockaddr *)&to, sizeof to) && errno != EINPROGRESS) ||
                        epoll_ctl(epoll, EPOLL_CTL_ADD, m->fd, &e)) lose(r, m, "connect");
                }
                if (m->state == 3 && m->slot)
                {
                    Player p = {0};
                    p.x = mine.guests[m->slot].m.x;
                    p.y = mine.guests[m->slot].m.y;
                    script_step(&m->script, &m->command, &p, mood, ++m->sequence);
                    if (!wire_command_due(&m->sent, &m->command, m->quiet)) { m->quiet++; continue; }
                    {
                        uint8 bytes[WIRE_COMMAND_MAX];
                        uint32 size = wire_command_write(bytes, &m->sent, &m->command);
                        m->quiet = 0;
                        m->sent_at[m->sequence % 256u] = now;
                        speak(r, m, 2, bytes, size);
                    }
                }
            }
        }
        n = epoll_wait(epoll, events, (int)ARRAY_COUNT(events), 1);
        for (k = 0; k < n; k++)
        {
            Miner *m = &all[events[k].data.u32];
            int verifies = events[k].data.u32 == worker;
            if (m->state == 1)
            {
                char ask[600];
                int size, error = 0;
                socklen_t l = sizeof error;
                struct epoll_event e;
                getsockopt(m->fd, SOL_SOCKET, SO_ERROR, &error, &l);
                if (error) { lose(r, m, strerror(error)); continue; }
                size = snprintf(ask, sizeof ask, "GET /play/delve/room HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                                "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Protocol: %s\r\n"
                                "Origin: http://127.0.0.1:%d\r\n\r\n", port, schema, port);
                if (send(m->fd, ask, (size_t)size, MSG_NOSIGNAL) != size) { lose(r, m, "ask"); continue; }
                m->state = 2;
                e.events = EPOLLIN;
                e.data.u32 = events[k].data.u32;
                epoll_ctl(epoll, EPOLL_CTL_MOD, m->fd, &e);
                continue;
            }
            while (m->state == 2 || m->state == 3)
            {
                uint32 pos = 0;
                ssize_t got = recv(m->fd, m->in + m->held, INBOX - m->held, MSG_DONTWAIT);
                double t = now_s();
                if (got < 0 && errno == EAGAIN) break;
                if (got <= 0) { lose(r, m, "closed"); break; }
                m->held += (uint32)got;
                if (m->state == 2)
                {
                    uint8 *end = (uint8 *)memmem(m->in, m->held, "\r\n\r\n", 4);
                    if (!end) continue;
                    if (memcmp(m->in, "HTTP/1.1 101", 12)) { m->in[60] = 0; lose(r, m, (char *)m->in); break; }
                    pos = (uint32)(end + 4 - m->in);
                    m->state = 3;
                }
                while (m->state == 3 && m->held - pos >= 2u)
                {
                    const uint8 *f = m->in + pos, *p;
                    uint32 head = 2, size = f[1] & 127u, ack;
                    if (size == 126u) { if (m->held - pos < 4u) break; size = (uint32)f[2] << 8 | f[3]; head = 4; }
                    else if (size == 127u) { if (m->held - pos < 10u) break; size = (uint32)f[6] << 24 | (uint32)f[7] << 16 | (uint32)f[8] << 8 | f[9]; head = 10; }
                    if (m->held - pos < head + size) break;
                    p = f + head;
                    pos += head + size;
                    if ((f[0] & 15u) == 9u) { speak(r, m, 10, p, size); continue; }
                    if ((f[0] & 15u) == 8u) { lose(r, m, "goodbye"); break; }
                    if (size < 2u) { lose(r, m, "short message"); break; }
                    if (p[0] == WIRE_TALK) continue;
                    if (verifies)
                    {
                        Guest own;
                        if (!wire_receive(&mine, &self, &own, p, size)) { lose(r, m, "THE SHARED STATES DISAGREE"); break; }
                        r->verified++;
                        if (t >= from) { if (!first_tick) first_tick = mine.tick; last_tick = mine.tick; }
                    }
                    if (p[0] == WIRE_KEY) { m->processed = 0; m->keys++; }
                    if (!m->first) { m->first = t; r->join[r->joins++] = (float)((t - m->start) * 1e3); }
                    if (p[1])
                    {
                        const uint8 *q = p + 3 + (p[2] >> 7), *end = p + 2 + p[1];
                        if (!wire_varint_take(&q, end, &ack)) { lose(r, m, "acknowledgement"); break; }
                        m->processed += ack;
                        if (p[2] & SELF_WHO) { uint16 slot; memcpy(&slot, q + 4, 2); m->slot = slot; }
                        if (ack && t >= from && r->acks < SAMPLES && m->processed == m->sent.sequence && m->sent_at[m->processed % 256u] > 0)
                        {
                            r->ack[r->acks++] = (float)((t - m->sent_at[m->processed % 256u]) * 1e3);
                            m->sent_at[m->processed % 256u] = 0;
                        }
                    }
                    if (t >= from)
                    {
                        if (m->last >= from && r->gaps < SAMPLES) r->gap[r->gaps++] = (float)((t - m->last) * 1e3);
                        r->updates++;
                        r->bytes += head + size;
                    }
                    m->last = t;
                }
                memmove(m->in, m->in + pos, m->held - pos);
                m->held -= pos;
            }
        }
    }
    for (i = worker; i < miners; i += workers) { r->open += all[i].state == 3 && all[i].slot; r->keys += all[i].keys; }
    r->ticks = last_tick - first_tick;
    getrusage(RUSAGE_SELF, &used);
    r->cpu = (double)used.ru_utime.tv_sec + (double)used.ru_stime.tv_sec + (double)(used.ru_utime.tv_usec + used.ru_stime.tv_usec) * 1e-6;
}

int main(int argc, char **argv)
{
    int port = argc > 1 ? atoi(argv[1]) : 0;
    uint32 miners = argc > 2 ? (uint32)atoi(argv[2]) : 100u, workers = argc > 6 ? (uint32)atoi(argv[6]) : 2u, i;
    double seconds = argc > 3 ? atof(argv[3]) : 10, joins = argc > 5 ? atof(argv[5]) : 200;
    const char *mood = argc > 4 ? argv[4] : "human";
    double t0 = now_s() + 0.2, from = t0 + miners / joins + 3, until = from + seconds;
    struct rlimit files;
    Report *r;
    static Report sum;
    static float gap[SAMPLES], ack[SAMPLES];
    if (!port || port == 8787 || !miners || miners > MINERS_MAX || !workers) { fprintf(stderr, "see the top of tests/crowd.c\n"); return 1; }
    getrlimit(RLIMIT_NOFILE, &files);
    files.rlim_cur = files.rlim_max;
    setrlimit(RLIMIT_NOFILE, &files);
    r = (Report *)mmap(NULL, workers * sizeof *r, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    assert(r != MAP_FAILED);
    fflush(stdout);
    for (i = 0; i < workers; i++)
        if (!fork()) { work(i, workers, port, miners, mood, t0, joins, from, until, &r[i]); _exit(0); }
    while (wait(NULL) > 0) {}
    for (i = 0; i < workers; i++)
    {
        uint32 g = r[i].gaps / workers, a = r[i].acks / workers;      /* evenly thinned to fit */
        uint32 k;
        for (k = 0; k < g; k++) gap[sum.gaps++] = r[i].gap[k * workers];
        for (k = 0; k < a; k++) ack[sum.acks++] = r[i].ack[k * workers];
        memcpy(sum.join + sum.joins, r[i].join, r[i].joins * sizeof(float));
        sum.joins += r[i].joins;
        sum.open += r[i].open;
        sum.verified += r[i].verified;
        sum.failures += r[i].failures;
        sum.keys += r[i].keys;
        sum.updates += r[i].updates;
        sum.bytes += r[i].bytes;
        sum.up_bytes += r[i].up_bytes;
        sum.up_messages += r[i].up_messages;
        sum.cpu += r[i].cpu;
    }
    qsort(gap, sum.gaps, sizeof *gap, by_float);
    qsort(ack, sum.acks, sizeof *ack, by_float);
    qsort(sum.join, sum.joins, sizeof *sum.join, by_float);
    printf("open %u/%u  lost %u  keys %u  states verified %u\n", sum.open, miners, sum.failures, sum.keys, sum.verified);
    printf("world %.1f ticks/s  updates %.2f/s each  gap ms p50 %.1f p95 %.1f p99 %.1f max %.1f\n", r[0].ticks / seconds, (double)sum.updates / seconds / miners,
           at(gap, sum.gaps, .5), at(gap, sum.gaps, .95), at(gap, sum.gaps, .99), at(gap, sum.gaps, 1));
    printf("input to acknowledgement ms p50 %.1f p95 %.1f p99 %.1f   join ms p50 %.1f p99 %.1f\n", at(ack, sum.acks, .5), at(ack, sum.acks, .95), at(ack, sum.acks, .99),
           at(sum.join, sum.joins, .5), at(sum.join, sum.joins, .99));
    printf("down %.2f Mbit/s (%.1f kbit/s each, %.0f B/message)  up %.2f Mbit/s (%.1f messages/s each)  this tool %.0f%% of a core\n", (double)sum.bytes * 8e-6 / seconds,
           (double)sum.bytes * 8e-3 / seconds / miners, (double)sum.bytes / (double)(sum.updates ? sum.updates : 1u), (double)sum.up_bytes * 8e-6 / (until - t0),
           (double)sum.up_messages / (until - t0) / miners, sum.cpu * 100 / (until - t0));
    return sum.open != miners || sum.failures;
}
