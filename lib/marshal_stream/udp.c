#include "codec.h"
#include <arpa/inet.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <unistd.h>

/* UDP header uses native 32-bit words, like the payload. Clients echo the
   challenge from the host before it starts sending any world data. */
enum { HELLO = 1, WELCOME, FULL, INPUT, STATE, GOODBYE };
typedef struct {
    uint32_t magic, schema, kind, nonce, session, slot, tick, base, length, part;
} Header;
#define MAGIC 0x4d530002u
#define PART (MS_DATAGRAM - sizeof(Header))
#define MAX_PARTS (MS_FRAME_MAX / PART + 1)
typedef struct {
    struct sockaddr_in address;
    uint32_t nonce, session, sequence, ack, key, cursor;
    double seen;
    uint8_t input[MS_INPUT_MAX];
} Peer;
typedef struct {
    uint32_t tick, base, length, received;
    uint8_t seen[MAX_PARTS], bytes[MS_FRAME_MAX+1];
} Assembly;
struct MsStream {
    int fd, host;
    ZSTD_CCtx *encoder;
    ZSTD_DCtx *decoder;
    uint32_t schema, size, stride, input_size, slots, sequence;
    double now;
    MsStats stats;
    Peer peers[MS_SLOTS];
    uint32_t ticks[MS_HISTORY], key_tick, key_size;
    uint8_t *history;
    uint8_t key[MS_FRAME_MAX+1], delta[MS_FRAME_MAX+1];
    Assembly assembly;
};

static uint32_t random_id(void)
{
    uint32_t id;
    if (getrandom(&id, sizeof id, 0) != sizeof id) return 0;
    return id ? id : 1;
}

MsStream *ms_open(const char *address, uint16_t port, uint32_t schema,
                  uint32_t frame_size, uint32_t input_size, uint32_t slots)
{
    struct sockaddr_in local = {0};
    MsStream *s;
    int buffer = 2*1024*1024;
    if (!frame_size || frame_size > MS_FRAME_MAX || !input_size || input_size > MS_INPUT_MAX ||
        slots < 2 || slots > MS_SLOTS || (address && !port))
    {
        errno = EINVAL;
        return NULL;
    }
    s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (s->fd < 0) goto fail;
    setsockopt(s->fd, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof buffer);
    s->host = !address;
    s->size = frame_size;
    s->stride = (frame_size + 15u) & ~15u;
    s->input_size = input_size;
    s->slots = slots;
    s->schema = schema;
    s->history = malloc(MS_HISTORY * s->stride);
    if (!s->history) goto fail;
    local.sin_family = AF_INET;
    if (s->host)
    {
        s->encoder = ZSTD_createCCtx();
        if (!s->encoder) { errno = ENOMEM; goto fail; }
#ifdef MS_LOOPBACK_HOST
        /* Web gateway build: never expose the LAN protocol to the Internet. */
        local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
#endif
        local.sin_port = htons(port);
        s->stats.count = 1;
    }
    else
    {
        Peer *server = s->peers;
        s->decoder = ZSTD_createDCtx();
        if (!s->decoder) { errno = ENOMEM; goto fail; }
        server->address.sin_family = AF_INET;
        server->address.sin_port = htons(port);
        if (inet_pton(AF_INET, address, &server->address.sin_addr) != 1)
        {
            errno = EINVAL;
            goto fail;
        }
        server->nonce = random_id();
        if (!server->nonce) goto fail;
    }
    if (bind(s->fd, (struct sockaddr *)&local, sizeof local) < 0) goto fail;
    return s;
fail:
    {
        int error = errno;
        ms_close(s);
        errno = error;
        return NULL;
    }
}

int ms_compatible(const MsStream *s, uint32_t schema, uint32_t frame_size, uint32_t input_size)
{
    return s->schema == schema && s->size == frame_size && s->input_size == input_size;
}

uint16_t ms_port(const MsStream *s)
{
    struct sockaddr_in local;
    socklen_t len = sizeof local;
    if (getsockname(s->fd, (struct sockaddr *)&local, &len)) return 0;
    return ntohs(local.sin_port);
}

static void transmit(MsStream *s, const Peer *p, uint32_t kind, uint32_t slot, uint32_t tick,
                     uint32_t base, const void *bytes, uint32_t length, uint32_t part)
{
    uint8_t packet[MS_DATAGRAM];
    Header h = { MAGIC, s->schema, kind, p->nonce, p->session, slot, tick, base, length, part };
    uint32_t offset = part * PART, n = length-offset;
    if (n > PART) n = PART;
    memcpy(packet, &h, sizeof h);
    if (n) memcpy(packet + sizeof h, (const uint8_t *)bytes + offset, n);
    if (sendto(s->fd, packet, sizeof h+n, 0, (const struct sockaddr *)&p->address, sizeof p->address) < 0)
        s->stats.send_errors++;
    else s->stats.sent_bytes += sizeof h+n;
}

static int same_address(const Peer *p, const struct sockaddr_in *address)
{
    return p->address.sin_port == address->sin_port && p->address.sin_addr.s_addr == address->sin_addr.s_addr;
}

static void host_receive(MsStream *s, const struct sockaddr_in *address, Header h, const uint8_t *data, uint32_t n)
{
    Peer *p;
    uint32_t i, slot = 0;
    if (h.kind == HELLO && !n && h.nonce)
    {
        for (i = 1; i < s->slots; i++)
        {
            p = &s->peers[i];
            if (!p->session && !slot) slot = i;
            if (p->nonce == h.nonce && same_address(p,address)) { slot = i; break; }
        }
        if (!slot)
        {
            Peer rejected = {0};
            rejected.nonce = h.nonce;
            rejected.address = *address;
            transmit(s, &rejected, FULL, 0, 0, 0, NULL, 0, 0);
            return;
        }
        p = &s->peers[slot];
        if (!p->session)
        {
            p->address = *address;
            p->nonce = h.nonce;
            p->session = random_id();
            p->seen = s->now;
        }
        transmit(s,p,WELCOME,slot,0,0,NULL,0,0);
        return;
    }
    if (!h.slot || h.slot >= s->slots) return;
    p = &s->peers[h.slot];
    if (!p->session || h.session != p->session || p->nonce != h.nonce || !same_address(p,address)) return;
    if (h.kind == GOODBYE) { *p = (Peer){0}; return; }
    if (h.kind != INPUT || n != s->input_size || h.tick <= p->sequence || h.base > s->stats.tick) return;
    p->sequence = h.tick;
    p->ack = h.base;
    p->seen = s->now;
    memcpy(p->input, data, n);
}

static uint8_t *history(MsStream *s, uint32_t tick)
{
    return s->history + (tick % MS_HISTORY) * s->stride;
}

static void client_receive(MsStream *s, const struct sockaddr_in *address, Header h, const uint8_t *data, uint32_t n)
{
    Peer *p = s->peers;
    Assembly *a = &s->assembly;
    uint32_t offset, parts, index;
    uint8_t *base = NULL;
    if (!same_address(p,address) || h.nonce != p->nonce) return;
    if (h.kind == FULL && !p->session) { s->stats.full = 1; return; }
    if (!h.slot || h.slot >= s->slots || !h.session) return;
    if (h.kind == WELCOME && !p->session)
    {
        s->stats.full = 0;
        s->stats.slot = h.slot;
        p->session = h.session;
        p->seen = s->now;
        return;
    }
    if (h.session != p->session || h.slot != s->stats.slot || h.kind != STATE ||
        h.tick <= s->stats.tick || h.tick < a->tick || h.length > s->size+1 || !h.length) return;
    parts = (h.length+PART-1)/PART;
    if (h.part >= parts) return;
    offset = h.part*PART;
    if (n != (h.length-offset > PART ? PART : h.length-offset)) return;
    if (h.base)
    {
        if (h.base >= h.tick || h.tick-h.base >= MS_HISTORY || s->ticks[h.base%MS_HISTORY] != h.base) return;
        base = history(s,h.base);
    }
    if (a->tick != h.tick)
    {
        a->tick = h.tick;
        a->base = h.base;
        a->length = h.length;
        a->received = 0;
        memset(a->seen, 0, parts);
    }
    if (a->base != h.base || a->length != h.length || a->seen[h.part]) return;
    memcpy(a->bytes+offset,data,n);
    a->seen[h.part] = 1;
    if (++a->received != parts) return;
    index = h.tick%MS_HISTORY;
    /* Decode into scratch so a malformed frame cannot damage a live baseline. */
    if (!ms_unpack(s->decoder,s->delta,s->size,base,a->bytes,a->length)) return;
    memcpy(history(s,h.tick),s->delta,s->size);
    s->ticks[index] = h.tick;
    s->stats.tick = h.tick;
    s->stats.snapshots++;
    s->stats.last_receive = p->seen = s->now;
}

void ms_poll(MsStream *s, double now)
{
    uint8_t packet[MS_DATAGRAM+1];
    Header h;
    uint32_t i;
    s->now = now;
    for (i = 0; i < 2048; i++)
    {
        struct sockaddr_in address;
        socklen_t len = sizeof address;
        ssize_t n = recvfrom(s->fd,packet,sizeof packet,0,(struct sockaddr *)&address,&len);
        if (n < 0) break;
        if ((size_t)n < sizeof h || n > MS_DATAGRAM) continue;
        memcpy(&h,packet,sizeof h);
        if (h.magic != MAGIC || h.schema != s->schema) continue;
        s->stats.received_bytes += n;
        if (s->host) host_receive(s,&address,h,packet+sizeof h,n-sizeof h);
        else client_receive(s,&address,h,packet+sizeof h,n-sizeof h);
    }
    if (s->host)
    {
        s->stats.count = 1;
        for (i = 1; i < s->slots; i++)
        {
            Peer *p = &s->peers[i];
            if (p->session && now-p->seen > 4.0) *p = (Peer){0};
            if (p->sequence) s->stats.count++;
        }
    }
    else if (s->peers[0].session && now-s->peers[0].seen > 4.0)
    {
        s->peers[0].session = 0;
        s->peers[0].nonce = random_id();
        s->stats.slot = s->stats.tick = s->assembly.tick = 0;
        memset(s->ticks,0,sizeof s->ticks);
    }
}

void ms_send(MsStream *s, const void *input)
{
    Peer *server = s->peers;
    if (s->host) return;
    if (!server->session)
    {
        if (server->seen == 0 || s->now-server->seen >= 0.25)
        {
            transmit(s,server,HELLO,0,0,0,NULL,0,0);
            server->seen = s->now;
        }
        return;
    }
    transmit(s,server,INPUT,s->stats.slot,++s->sequence,s->stats.tick,input,s->input_size,0);
}

uint32_t ms_input(const MsStream *s, uint32_t slot, void *out)
{
    const Peer *p;
    if (!s->host || !slot || slot >= s->slots) return 0;
    p = &s->peers[slot];
    if (!p->sequence) return 0;
    if (s->now-p->seen > 0.25) memset(out,0,s->input_size);
    else memcpy(out,p->input,s->input_size);
    return p->session;
}

void ms_publish(MsStream *s, const void *frame)
{
    uint32_t tick, slot, j, age, bytes, parts, base;
    uint32_t heads[MS_HISTORY] = {0}, next[MS_SLOTS];
    if (!s->host) return;
    tick = ++s->stats.tick;
    if (s->stats.count <= 1) return;
    memcpy(history(s,tick),frame,s->size);
    s->ticks[tick%MS_HISTORY] = tick;
    /* Group by acknowledged tick. Peers sharing a baseline pay one scan. */
    for (slot = 1; slot < s->slots; slot++)
    {
        Peer *p = &s->peers[slot];
        if (!p->sequence) continue;
        age = tick - p->ack;
        if (!p->ack || age >= MS_HISTORY || s->ticks[p->ack%MS_HISTORY] != p->ack) age = 0;
        next[slot] = heads[age];
        heads[age] = slot;
    }
    for (age = 1; age < MS_HISTORY; age++)
    {
        if (!heads[age]) continue;
        base = tick-age;
        bytes = ms_pack(s->encoder,s->delta,s->size+1,frame,history(s,base),s->size);
        parts = (bytes+PART-1)/PART;
        for (slot = heads[age]; slot; slot = next[slot])
            for (j = 0; j < parts; j++)
                transmit(s,&s->peers[slot],STATE,slot,tick,base,s->delta,bytes,j);
    }
    if (!heads[0]) return;
    /* Freeze a compressed keyframe and cycle its fragments until acknowledged.
       Pace large keys so even a 1 MiB raw key fits within 16 ticks. */
    if (!s->key_tick || tick-s->key_tick >= 22)
    {
        s->key_tick = tick;
        s->key_size = ms_pack(s->encoder,s->key,s->size+1,frame,NULL,s->size);
    }
    parts = (s->key_size+PART-1)/PART;
    for (slot = heads[0]; slot; slot = next[slot])
    {
        Peer *p = &s->peers[slot];
        if (p->key != s->key_tick) { p->key = s->key_tick; p->cursor = 0; }
        for (j = 0; j < 24+parts/16 && p->cursor < parts; j++, p->cursor++)
            transmit(s,p,STATE,slot,p->key,0,s->key,s->key_size,p->cursor);
        if (p->cursor == parts) p->cursor = 0;
    }
}

MsStats ms_stats(const MsStream *s) { return s->stats; }
const void *ms_latest(const MsStream *s)
{
    if (!s->stats.tick || s->host) return NULL;
    return s->history+(s->stats.tick%MS_HISTORY)*s->stride;
}
void ms_close(MsStream *s)
{
    if (!s) return;
    if (!s->host && s->stats.slot) transmit(s,s->peers,GOODBYE,s->stats.slot,0,0,NULL,0,0);
    if (s->fd >= 0) close(s->fd);
    ZSTD_freeCCtx(s->encoder);
    ZSTD_freeDCtx(s->decoder);
    free(s->history);
    free(s);
}
