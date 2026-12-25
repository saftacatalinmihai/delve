/* Delve's gateway: the web page, the WebSockets and the mine, in one thread.

   The mine advances sixty times a second and nothing a player sends can matter
   before the next step, so the server sleeps until then instead of waking for
   every packet. One turn of the loop is: collect what arrived, step the mine,
   and every third time hand everyone the same snapshot.

   - The snapshot exists once in memory. Each send gathers a few private bytes
     and those shared ones straight into the socket; nothing is copied per player.
   - A connection is one descriptor and one Conn. There are no locks and no
     allocations while playing, except for a client whose socket is full.
   - A client that falls behind skips snapshots and gets the whole state (a key)
     once its socket has drained. Nobody waits for it.

   It speaks plain HTTP/1.1 and belongs behind TLS (here, a Cloudflare Tunnel on
   the same machine). Disk writes happen on the room's own thread. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "room.c"
#include "talk_gate.c"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdarg.h>
#include <strings.h>
#include <sys/epoll.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <zlib.h>

#define SERVER_VISITORS    128u            /* connections beyond the players: page loads, probes */
#define SERVER_CONNS       (ROOM_MAX_GUESTS + SERVER_VISITORS)
#define SERVER_HEAD_MAX    8192u           /* a request with all its headers */
#define SERVER_READ_MAX    65536u
#define SERVER_FRAME_MAX   125u            /* nothing a player sends is longer */
#define SERVER_PACKETS_MAX 150u            /* per second and player */
#define SERVER_NETWORKS    8192u           /* addresses remembered, in sets of 8 */
#define SERVER_WAYS        8u
#define SERVER_SAMPLES     65536u
#define SERVER_VISITS      16u             /* unfinished answers per address */
#define SERVER_REPLY_TIME  120.0           /* seconds to take a whole answer, however slowly */

enum { CONN_FREE, CONN_REQUEST, CONN_REPLY, CONN_PLAYER, CONN_CLOSING };

/* One client address: how many players it has and what it may still ask for. */
typedef struct {
    uint8 address[16];
    double seen;
    float joins, requests, orders;         /* tokens; orders: chat and signs */
    uint32 players, visits, speakers;      /* playing; still taking an answer; connections whose chat and signs count here */
    uint8 used;
} Network;

typedef struct {
    int fd;
    uint32 serial;                         /* the world this client can follow; zero: it needs a key */
    uint32 told;                           /* how much of the talk it has heard, see room_talk */
    int32 guest;                           /* in the room, or -1 */
    uint8 state, pinged, behind;
    uint16 held;                           /* bytes of an incomplete request or frame in head */
    uint32 second, packets;
    double heard, shared, due, next_key;   /* last bytes in, last state out, deadline, earliest next key */
    double last;                           /* deadline of a whole answer; due moves with every byte taken */
    Network *network, *speaker;            /* speaker: whose allowance its chat and signs use, see speaker_find */
    uint8 *rest;                           /* what the socket did not take, on the heap */
    uint32 rest_size, rest_sent;
    const uint8 *page;                     /* or part of the page, which lives forever */
    uint32 page_size;
    uint8 *head;                           /* SERVER_HEAD_MAX while reading a request, SERVER_FRAME_MAX + 6 while playing */
} Conn;

typedef struct { uint32 at, count; uint32 v[SERVER_SAMPLES]; } Samples;

static struct {
    /* settings */
    const char *bind, *html, *save, *upstream, *stats_path, *talk_filter, *talk_words, *origins[16], *ancestors[16];
    uint32 origin_count, ancestor_count, port, max_per_network, join_burst, all_join_burst, request_burst, talk_burst;
    double join_rate, all_join_rate, request_rate, talk_rate, save_interval;
    int trust_cf, peaceful, listen_fd;
    char protocol[32], export_protocol[48], own_origin[80], etag[24], security[1400];
    /* state */
    int epoll, listener;
    uint32 players, conns_open, conns_waiting, turn;
    uint8 *page, *page_gz;
    uint32 page_size, page_gz_size;
    float all_joins;
    double all_joins_seen, started;
    uint64 hash_key;
    /* what happened, for --stats */
    Samples step_us, share_us, send_us, late_us;
    uint64 bytes_out, messages_out, keys_out, messages_in, bytes_in, joined;
    uint64 invalid_inputs, timeouts, origin_rejects, rate_limited, network_rejects, full_rejects, host_timeouts, talk_rejects;
} server;

static Conn conns[SERVER_CONNS];
static uint16 conn_free[SERVER_CONNS];
static uint32 conn_free_count;
static Conn *player_conns[ROOM_MAX_GUESTS];
static Network networks[SERVER_NETWORKS];
static uint8 inbox[SERVER_HEAD_MAX + SERVER_READ_MAX];
static volatile sig_atomic_t quitting, wiping;

static void on_signal(int signal_number) { if (signal_number == SIGUSR1) wiping = 1; else quitting = 1; }

static double server_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

static void sample(Samples *s, double seconds)
{
    s->v[s->at++ % SERVER_SAMPLES] = (uint32)(seconds * 1e6);
    if (s->count < SERVER_SAMPLES) s->count++;
}

/* ---- addresses and their allowances ---- */
static float tokens_after(float tokens, double elapsed, double rate, uint32 burst)
{
    return fminf((float)burst, tokens + (float)(fmax(0, elapsed) * rate));
}

static void network_refill(Network *n, double now)
{
    n->joins = tokens_after(n->joins, now - n->seen, server.join_rate, server.join_burst);
    n->requests = tokens_after(n->requests, now - n->seen, server.request_rate, server.request_burst);
    n->orders = tokens_after(n->orders, now - n->seen, server.talk_rate, server.talk_burst);
    n->seen = now;
}

/* NULL if every place in the set belongs to somebody who is connected. */
static Network *network_find(const uint8 *address, double now)
{
    uint64 hash = 14695981039346656037ull ^ server.hash_key;
    Network *set, *oldest = NULL;
    uint32 i;
    for (i = 0; i < 16u; i++) hash = (hash ^ address[i]) * 1099511628211ull;
    set = &networks[(hash >> 40) % (SERVER_NETWORKS / SERVER_WAYS) * SERVER_WAYS];
    for (i = 0; i < SERVER_WAYS; i++)
    {
        if (set[i].used && !memcmp(set[i].address, address, 16))
        {
            network_refill(&set[i], now);
            return &set[i];
        }
        if (set[i].players || set[i].visits || set[i].speakers) continue;
        if (!oldest || !set[i].used || (oldest->used && set[i].seen < oldest->seen)) oldest = &set[i];
    }
    if (!oldest) return NULL;
    memcpy(oldest->address, address, 16);
    oldest->seen = now;
    oldest->joins = (float)server.join_burst;
    oldest->requests = (float)server.request_burst;
    oldest->orders = (float)server.talk_burst;
    oldest->players = oldest->visits = oldest->speakers = 0;
    oldest->used = 1;
    return oldest;
}

/* Whose allowance somebody at this address speaks from. An IPv6 home has up to
   256 networks of the kind address_find makes, a rented server or a free tunnel
   65,536: they all speak as one, their /48. The caller must hold own, or this
   could throw it out. If there is no place for the /48, own has to do. */
static Network *speaker_find(const uint8 *address, Network *own, double now)
{
    static const uint8 four[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF };    /* IPv4 inside IPv6 */
    uint8 shared[16];
    Network *speaker;
    if (!memcmp(address, four, sizeof four)) return own;
    memcpy(shared, address, 6);
    memset(shared + 6, 0, 10);
    shared[15] = 1;                        /* not the first network of the /48: that one ends in zero */
    speaker = network_find(shared, now);
    return speaker ? speaker : own;
}

static int token_take(float *tokens, double rate, uint32 burst)
{
    if (rate <= 0 || !burst) return 1;
    if (*tokens < 1.0f) return 0;
    *tokens -= 1.0f;
    return 1;
}

/* ---- connections ---- */
static void conn_drop(Conn *c)
{
    if (c->state == CONN_FREE) return;
    if (c->guest >= 0)
    {
        room_leave((unsigned)c->guest);
        player_conns[c->guest] = NULL;
        server.players--;
    }
    if (c->network && c->network->players && (c->state == CONN_PLAYER || c->state == CONN_CLOSING)) c->network->players--;
    if (c->network && c->state == CONN_REPLY) c->network->visits--;
    if (c->speaker) c->speaker->speakers--;
    if (c->rest || c->page) server.conns_waiting--;
    close(c->fd);                          /* leaves the epoll set by itself */
    free(c->rest);
    free(c->head);
    memset(c, 0, sizeof *c);
    c->guest = -1;
    conn_free[conn_free_count++] = (uint16)(c - conns);
    server.conns_open--;
}

/* Drop somebody who may have left bytes unread. Without the reset the kernel
   would keep those for minutes. */
static void conn_abandon(Conn *c)
{
    static const struct linger reset = { 1, 0 };
    setsockopt(c->fd, SOL_SOCKET, SO_LINGER, &reset, sizeof reset);
    conn_drop(c);
}

/* Continue what an earlier send left over. Returns zero if the connection is gone. */
static int conn_flush(Conn *c, double now)
{
    while (c->rest || c->page)
    {
        const uint8 *data = c->rest ? c->rest + c->rest_sent : c->page;
        uint32 size = c->rest ? c->rest_size - c->rest_sent : c->page_size;
        ssize_t n = send(c->fd, data, size, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 1;
        if (n <= 0) { conn_drop(c); return 0; }
        server.bytes_out += (uint64)n;
        c->due = now + 20;
        if (c->rest)
        {
            c->rest_sent += (uint32)n;
            if (c->rest_sent < c->rest_size) continue;
            free(c->rest);
            c->rest = NULL;
        }
        else
        {
            c->page += n;
            c->page_size -= (uint32)n;
            if (!c->page_size) c->page = NULL;
        }
        if (!c->rest && !c->page) server.conns_waiting--;
    }
    if (c->state == CONN_REPLY) { conn_drop(c); return 0; }
    return 1;
}

/* Gather up to two pieces into the socket. The rest waits on the heap, so the
   caller must not send again before it is gone. Returns zero if the connection is. */
static int conn_send(Conn *c, const void *a, uint32 a_size, const void *b, uint32 b_size)
{
    struct iovec parts[2];
    struct msghdr message;
    uint32 total = a_size + b_size, sent, from_a;
    ssize_t n;
    parts[0].iov_base = (void *)(uintptr_t)a;
    parts[0].iov_len = a_size;
    parts[1].iov_base = (void *)(uintptr_t)b;
    parts[1].iov_len = b_size;
    memset(&message, 0, sizeof message);
    message.msg_iov = parts;
    message.msg_iovlen = b_size ? 2 : 1;
    do n = sendmsg(c->fd, &message, MSG_DONTWAIT | MSG_NOSIGNAL); while (n < 0 && errno == EINTR);
    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) { conn_drop(c); return 0; }
    sent = n > 0 ? (uint32)n : 0u;
    server.bytes_out += sent;
    if (sent == total) return 1;
    c->rest_size = total - sent;
    c->rest_sent = 0;
    c->rest = (uint8 *)malloc(c->rest_size);
    if (!c->rest) { conn_drop(c); return 0; }
    from_a = sent < a_size ? a_size - sent : 0u;
    memcpy(c->rest, (const uint8 *)a + (a_size - from_a), from_a);
    if (c->rest_size > from_a) memcpy(c->rest + from_a, (const uint8 *)b + (sent > a_size ? sent - a_size : 0u), c->rest_size - from_a);
    server.conns_waiting++;
    return 1;
}

/* ---- WebSocket ---- */
static uint32 frame_head(uint8 *out, uint8 opcode, uint64 size)
{
    uint32 i;
    out[0] = 0x80u | opcode;
    if (size < 126u) { out[1] = (uint8)size; return 2; }
    if (size < 65536u) { out[1] = 126; out[2] = (uint8)(size >> 8); out[3] = (uint8)size; return 4; }
    out[1] = 127;
    for (i = 0; i < 8u; i++) out[2 + i] = (uint8)(size >> (56u - 8u * i));
    return 10;
}

/* Say goodbye, then keep reading for a moment: closing with unread input would
   reset the connection and the browser would never learn the reason. */
static void player_close(Conn *c, uint32 code, const char *reason, double now)
{
    uint8 frame[2 + 125];
    uint32 size = 2u + (uint32)strlen(reason);
    if (c->state != CONN_PLAYER) return;
    if (c->guest >= 0)
    {
        room_leave((unsigned)c->guest);
        player_conns[c->guest] = NULL;
        c->guest = -1;
        server.players--;
    }
    c->state = CONN_CLOSING;
    c->due = now + 2;
    frame_head(frame, 8, size);
    frame[2] = (uint8)(code >> 8);
    frame[3] = (uint8)code;
    memcpy(frame + 4, reason, size - 2u);
    if (c->rest) conn_abandon(c);          /* it is not listening anyway */
    else conn_send(c, frame, 2u + size, NULL, 0);
}

/* The private part, then the bytes everybody shares. */
static void player_send(Conn *c, uint32 kind, const uint8 *shared_bytes, uint32 size)
{
    uint8 buffer[10 + 2 + WIRE_SELF_MAX], head[10];
    uint32 head_size, private;
    int self;
    if (kind == WIRE_KEY) room_self_reset((unsigned)c->guest);
    self = room_self((unsigned)c->guest, buffer + 12);
    private = self > 0 ? (uint32)self : 0u;
    buffer[10] = (uint8)kind;
    buffer[11] = (uint8)private;
    head_size = frame_head(head, 2, 2u + private + size);
    memcpy(buffer + 10 - head_size, head, head_size);
    server.messages_out++;
    if (kind == WIRE_KEY) server.keys_out++;
    conn_send(c, buffer + 10 - head_size, head_size + 2u + private, shared_bytes, size);
}

static void talk_send_to(Conn *c)
{
    uint8 head[10];
    uint32 size;
    const uint8 *bytes = room_talk(c->told, &size);
    c->told = room_talk_serial();
    server.messages_out++;
    conn_send(c, head, frame_head(head, 2, size), bytes, size);
}

/* Everyone gets the new state. Start at a different player each time, so that
   nobody is always last through the uplink. */
static void server_share(double now)
{
    const uint8 *bytes, *key = NULL;
    uint32 size, key_size = 0, i, serial;
    double start = server_now();
    if (!room_share(&bytes, &size))
    {
        for (i = 0; server.upstream && i < guest_limit; i++)
            if (player_conns[i] && now - player_conns[i]->shared > 6)
            {
                server.host_timeouts++;
                player_close(player_conns[i], 1011, "Host unavailable", now);
            }
        return;
    }
    sample(&server.share_us, server_now() - start);
    serial = room_world_serial();
    server.turn++;
    for (i = 0; i < guest_limit; i++)
    {
        Conn *c = player_conns[(i + server.turn % guest_limit * 37u) % guest_limit];
        if (!c) continue;
        if (c->rest) { c->serial = 0; continue; }
        if (bytes && c->serial == serial) player_send(c, WIRE_SNAPSHOT, bytes, size);
        else
        {
            if (now < c->next_key) { c->serial = 0; continue; }
            if (!key) key = room_key(&key_size);
            if (!key) return;
            c->serial = serial;
            c->next_key = now + 1;
            player_send(c, WIRE_KEY, key, key_size);
        }
        if (c->state != CONN_PLAYER) continue;             /* sending found it gone */
        if (c->told != room_talk_serial() && !c->rest) talk_send_to(c);
        c->shared = now;
    }
    sample(&server.send_us, server_now() - start);
}

/* What everybody hears counts for the address it comes from (speaker_find): all
   its players together may say or write talk_burst things at once, and talk_rate
   a second for good. Anything more never becomes an order, so it takes nothing
   from the room's allowance, nor from what the filter may ask in a day. */
static int player_command(Conn *c, const uint8 *data, uint32 size, double now)
{
    RoomSession *s = &sessions[c->guest];
    const uint32 before = room_command_latest(s)->say_tick;
    if (!room_command_bytes((unsigned)c->guest, data, size, now)) return 0;
    if (room_command_latest(s)->say_tick == before) return 1;
    network_refill(c->speaker, now);
    if (token_take(&c->speaker->orders, server.talk_rate, server.talk_burst)) return 1;
    s->queue[s->queued - 1u].say_tick = before;
    server.talk_rejects++;
    return 1;
}

/* One complete frame from a player. Returns zero if the connection is done with. */
static int player_frame(Conn *c, uint32 opcode, const uint8 *data, uint32 size, double now)
{
    if (c->state == CONN_CLOSING)
    {
        if (opcode != 8u) return 1;
        conn_drop(c);
        return 0;
    }
    if (c->second != (uint32)now) { c->second = (uint32)now; c->packets = 0; }
    if (opcode == 2u && ++c->packets <= SERVER_PACKETS_MAX && player_command(c, data, size, now))
    {
        server.messages_in++;
        return 1;
    }
    if (opcode == 10u) return ++c->packets <= SERVER_PACKETS_MAX;
    if (opcode == 9u && ++c->packets <= SERVER_PACKETS_MAX)
    {
        uint8 pong[2 + SERVER_FRAME_MAX];
        frame_head(pong, 10, size);
        memcpy(pong + 2, data, size);
        return c->rest ? 1 : conn_send(c, pong, 2u + size, NULL, 0);
    }
    if (opcode == 8u)
    {
        player_close(c, 1000, "", now);
        conn_drop(c);
        return 0;
    }
    server.invalid_inputs++;
    player_close(c, 1008, "Invalid input", now);
    return c->state != CONN_FREE;
}

/* ---- HTTP ---- */
typedef struct { const char *at; uint32 size; } Text;

static int text_is(Text t, const char *s) { return t.size == strlen(s) && !memcmp(t.at, s, t.size); }

/* Value of the first header with this name; size zero if there is none. */
static Text header_find(const char *head, uint32 size, const char *name)
{
    const char *p = (const char *)memchr(head, '\n', size), *end = head + size;
    uint32 length = (uint32)strlen(name);
    Text value = { NULL, 0 };
    while (p && ++p < end)
    {
        const char *line_end = (const char *)memchr(p, '\n', (size_t)(end - p));
        if (!line_end) line_end = end;
        if ((size_t)(line_end - p) > length && p[length] == ':' && !strncasecmp(p, name, length))
        {
            const char *from = p + length + 1, *to = line_end;
            while (from < to && (*from == ' ' || *from == '\t')) from++;
            while (to > from && (to[-1] == ' ' || to[-1] == '\t' || to[-1] == '\r')) to--;
            value.at = from;
            value.size = (uint32)(to - from);
            return value;
        }
        p = line_end;
    }
    return value;
}

/* The token in the one cookie of this name: 32 small hex digits, as we wrote it.
   Anything else, two of them included, is nobody we know. */
static int cookie_token(const char *head, uint32 size, const char *name, uint64 token[2])
{
    const char *end = head + size, *digits = NULL;
    uint32 length = (uint32)strlen(name), found = 0, i;
    Text line;
    for (line = header_find(head, size, "Cookie"); line.at; line = header_find(line.at + line.size, (uint32)(end - line.at) - line.size, "Cookie"))
    {
        const char *p = line.at, *last = line.at + line.size;
        while (p < last)
        {
            const char *to = (const char *)memchr(p, ';', (size_t)(last - p));
            if (!to) to = last;
            while (p < to && (*p == ' ' || *p == '\t')) p++;
            if ((size_t)(to - p) > length && !memcmp(p, name, length) && p[length] == '=')
            {
                found++;
                if (to - p == (ptrdiff_t)length + 33) digits = p + length + 1;
            }
            p = to < last ? to + 1 : last;
        }
    }
    if (found != 1 || !digits) return 0;
    token[0] = token[1] = 0;
    for (i = 0; i < 32u; i++)
    {
        char c = digits[i];
        uint32 v = c >= '0' && c <= '9' ? (uint32)(c - '0') : c >= 'a' && c <= 'f' ? (uint32)(c - 'a') + 10u : 16u;
        if (v > 15u) return 0;
        token[i / 16u] = token[i / 16u] << 4 | v;
    }
    return 1;
}

/* Does a comma-separated list contain this item? Parameters (;q=1) are ignored. */
static int list_has(Text list, const char *item)
{
    uint32 i = 0, length = (uint32)strlen(item);
    while (i < list.size)
    {
        uint32 from, to;
        while (i < list.size && (list.at[i] == ' ' || list.at[i] == '\t' || list.at[i] == ',')) i++;
        from = i;
        while (i < list.size && list.at[i] != ',' && list.at[i] != ';' && list.at[i] != ' ') i++;
        to = i;
        if (to - from == length && !strncasecmp(list.at + from, item, length)) return 1;
        while (i < list.size && list.at[i] != ',') i++;
    }
    return 0;
}

/* Answers and hangs up. page: bytes that outlive the connection, or NULL to use text. */
static void reply(Conn *c, const char *status, const char *headers, const char *text, const uint8 *page, uint32 size, int body)
{
    char head[2600];
    int n;
    if (!page) size = (uint32)strlen(text);
    n = snprintf(head, sizeof head, "HTTP/1.1 %s\r\nContent-Length: %u\r\nConnection: close\r\n%s\r\n", status, size, headers);
    if (n < 0 || n >= (int)sizeof head) { conn_drop(c); return; }
    c->state = CONN_REPLY;
    c->last = server_now() + SERVER_REPLY_TIME;
    if (!conn_send(c, head, (uint32)n, body && !page ? text : NULL, body && !page ? size : 0u)) return;
    if (body && page && size)
    {
        if (!c->rest) server.conns_waiting++;
        c->page = page;
        c->page_size = size;
    }
    conn_flush(c, server_now());
}

#define REPLY_TEXT "Content-Type: text/plain; charset=utf-8\r\nCache-Control: no-store\r\n"
static void reply_busy(Conn *c, const char *text)
{
    server.rate_limited++;
    reply(c, "429 Too Many Requests", REPLY_TEXT "Retry-After: 5\r\n", text, NULL, 0, 1);
}

/* SHA-1, only for the WebSocket handshake, where it is a magic word and not a secret. */
static void sha1(const uint8 *data, uint32 size, uint8 out[20])
{
    uint32 h[5] = { 0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u }, block, i;
    uint8 padded[192];
    uint32 blocks = (size + 9u + 63u) / 64u;
    if (blocks * 64u > sizeof padded) { memset(out, 0, 20); return; }
    memset(padded, 0, sizeof padded);
    memcpy(padded, data, size);
    padded[size] = 0x80;
    for (i = 0; i < 4u; i++) padded[blocks * 64u - 1u - i] = (uint8)((size * 8u) >> (8u * i));
    for (block = 0; block < blocks; block++)
    {
        uint32 w[80], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (i = 0; i < 16u; i++)
        {
            const uint8 *p = padded + block * 64u + i * 4u;
            w[i] = (uint32)p[0] << 24 | (uint32)p[1] << 16 | (uint32)p[2] << 8 | p[3];
        }
        for (; i < 80u; i++) { uint32 x = w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16]; w[i] = x << 1 | x >> 31; }
        for (i = 0; i < 80u; i++)
        {
            uint32 f = i < 20u ? ((b & c) | (~b & d)) + 0x5A827999u : i < 40u ? (b ^ c ^ d) + 0x6ED9EBA1u :
                       i < 60u ? ((b & c) | (b & d) | (c & d)) + 0x8F1BBCDCu : (b ^ c ^ d) + 0xCA62C1D6u;
            uint32 t = (a << 5 | a >> 27) + f + e + w[i];
            e = d; d = c; c = b << 30 | b >> 2; b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    for (i = 0; i < 20u; i++) out[i] = (uint8)(h[i / 4u] >> (24u - 8u * (i % 4u)));
}

static void base64(const uint8 *in, uint32 size, char *out)
{
    static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    uint32 i;
    for (i = 0; i < size; i += 3u)
    {
        uint32 left = size - i, v = (uint32)in[i] << 16 | (left > 1u ? (uint32)in[i+1] << 8 : 0u) | (left > 2u ? in[i+2] : 0u);
        *out++ = digits[v >> 18];
        *out++ = digits[v >> 12 & 63u];
        *out++ = left > 1u ? digits[v >> 6 & 63u] : '=';
        *out++ = left > 2u ? digits[v & 63u] : '=';
    }
    *out = 0;
}

static int peer_is_loopback(int fd)
{
    struct sockaddr_in peer;
    socklen_t size = sizeof peer;
    return !getpeername(fd, (struct sockaddr *)&peer, &size) && peer.sin_family == AF_INET &&
           (ntohl(peer.sin_addr.s_addr) >> 24) == 127u;
}

/* The visitor's address: the socket's, or the one Cloudflare's tunnel vouches for.
   One home has at least 2^64 IPv6 addresses, so only its network half counts. */
static void address_find(int fd, const char *head, uint32 size, uint8 out[16])
{
    struct sockaddr_in peer;
    socklen_t length = sizeof peer;
    char text[64];
    Text cf = { NULL, 0 };
    memset(out, 0, 16);
    out[10] = out[11] = 0xFF;                          /* IPv4 inside IPv6 */
    if (!getpeername(fd, (struct sockaddr *)&peer, &length) && peer.sin_family == AF_INET) memcpy(out + 12, &peer.sin_addr, 4);
    if (server.trust_cf && peer_is_loopback(fd)) cf = header_find(head, size, "CF-Connecting-IP");
    if (!cf.size || cf.size >= sizeof text) return;
    memcpy(text, cf.at, cf.size);
    text[cf.size] = 0;
    {
        struct in6_addr six;
        struct in_addr four;
        if (inet_pton(AF_INET, text, &four) == 1) memcpy(out + 12, &four, 4);
        else if (inet_pton(AF_INET6, text, &six) == 1)
        {
            memcpy(out, &six, 16);
            if (!IN6_IS_ADDR_V4MAPPED(&six)) memset(out + 8, 0, 8);
        }
    }
}

static void join(Conn *c, const char *head, uint32 size, uint32 used, double now)
{
    Text origin = header_find(head, size, "Origin"), protocol = header_find(head, size, "Sec-WebSocket-Protocol");
    Text key = header_find(head, size, "Sec-WebSocket-Key"), version = header_find(head, size, "Sec-WebSocket-Version");
    char accept[32], text[512], cookie[160];
    uint8 digest[20], address[16], joined[96];
    uint64 token[2] = { 0, 0 };
    Network *network;
    uint32 i;
    int allowed = 0, exporting, n, one = 1, buffer = 131072;

    for (i = 0; i < server.origin_count; i++) allowed |= text_is(origin, server.origins[i]);
    if (!allowed)
    {
        server.origin_rejects++;
        reply(c, "403 Forbidden", REPLY_TEXT, "403: Forbidden", NULL, 0, 1);
        return;
    }
    exporting = text_is(protocol, server.export_protocol);
    if (exporting)
    {
        /* The operator's tool on this machine, never something that came through a proxy. */
        static const char *const proxied[] = { "Forwarded", "X-Forwarded-For", "X-Real-IP", "CF-Connecting-IP" };
        Text host = header_find(head, size, "Host");
        int local = peer_is_loopback(c->fd) && text_is(header_find(head, size, "X-Delve-Export"), "1") &&
                    host.size > 4u && !memcmp(host.at, "127.", 4);
        for (i = 0; i < ARRAY_COUNT(proxied); i++) if (header_find(head, size, proxied[i]).at) local = 0;
        if (!local) { reply(c, "403 Forbidden", REPLY_TEXT, "403: Forbidden", NULL, 0, 1); return; }
    }
    else if (!text_is(protocol, server.protocol))
    {
        reply(c, "400 Bad Request", REPLY_TEXT, "Refresh Delve to match the server.", NULL, 0, 1);
        return;
    }
    if (!list_has(header_find(head, size, "Upgrade"), "websocket") || !list_has(header_find(head, size, "Connection"), "upgrade") ||
        !text_is(version, "13") || key.size != 24u)
    {
        reply(c, "400 Bad Request", REPLY_TEXT "Sec-WebSocket-Version: 13\r\n", "Expected a WebSocket.", NULL, 0, 1);
        return;
    }

    address_find(c->fd, head, size, address);
    network = network_find(address, now);
    server.all_joins = tokens_after(server.all_joins, now - server.all_joins_seen, server.all_join_rate, server.all_join_burst);
    server.all_joins_seen = now;
    if (!network || !token_take(&network->joins, server.join_rate, server.join_burst) ||
        !token_take(&server.all_joins, server.all_join_rate, server.all_join_burst))
    {
        reply_busy(c, "Too many connection attempts. Try again shortly.");
        return;
    }
    if (server.max_per_network && network->players >= server.max_per_network)
    {
        server.network_rejects++;
        reply_busy(c, "Too many active connections from this network.");
        return;
    }
    if (server.conns_open > SERVER_CONNS - SERVER_VISITORS / 4u)
    {
        server.full_rejects++;
        reply(c, "503 Service Unavailable", REPLY_TEXT "Retry-After: 3\r\n", "Mine busy. Try again shortly.", NULL, 0, 1);
        return;
    }

    memcpy(joined, key.at, 24);
    memcpy(joined + 24, "258EAFA5-E914-47DA-95CA-C5AB0DC85B11", 36);
    sha1(joined, 60, digest);
    base64(digest, 20, accept);
    /* Who this is, for the next visit. Only here, never on the page: that may be
       cached, and then many people would be the same miner. A browser takes a
       __Host- cookie from nobody but this very host, and only over HTTPS. */
    cookie[0] = 0;
    if (!exporting && !server.upstream)
    {
        int secure = origin.size > 6u && !memcmp(origin.at, "https:", 6);
        const char *name = secure ? "__Host-delve" : "delve";
        if ((cookie_token(head, size, name, token) && room_token_known(token)) ||
            getrandom(token, sizeof token, GRND_NONBLOCK) == (ssize_t)sizeof token)
            snprintf(cookie, sizeof cookie, "Set-Cookie: %s=%016llx%016llx; Path=/; %sHttpOnly; SameSite=Lax; Max-Age=34560000\r\n",
                     name, (unsigned long long)token[0], (unsigned long long)token[1], secure ? "Secure; " : "");
        else token[0] = token[1] = 0;
    }
    n = snprintf(text, sizeof text, "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                 "Sec-WebSocket-Accept: %s\r\nSec-WebSocket-Protocol: %s\r\n%s\r\n", accept, exporting ? server.export_protocol : server.protocol, cookie);
    setsockopt(c->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    if (!exporting) setsockopt(c->fd, SOL_SOCKET, SO_SNDBUF, &buffer, sizeof buffer);
    c->state = CONN_PLAYER;
    c->network = network;
    network->players++;
    c->speaker = speaker_find(address, network, now);
    c->speaker->speakers++;
    c->heard = c->shared = now;
    c->guest = -1;
    /* What came after the request stays for the frame reader. */
    c->held = (uint16)(c->held - used);
    if (c->held > SERVER_FRAME_MAX + 6u) { conn_drop(c); return; }
    {
        uint8 *small = (uint8 *)malloc(SERVER_FRAME_MAX + 6u);
        if (!small) { conn_drop(c); return; }
        memcpy(small, c->head + used, c->held);
        free(c->head);
        c->head = small;
    }
    if (!conn_send(c, text, (uint32)n, NULL, 0)) return;
    if (exporting)
    {
        const NetFrame *frame = room_export_frame();
        uint8 frame_start[10];
        if (!frame) { player_close(c, 1008, "Built-in rooms only", now); return; }
        /* Too big for the socket at once: conn_send keeps a copy of the rest. */
        if (!conn_send(c, frame_start, frame_head(frame_start, 2, sizeof *frame), frame, sizeof *frame)) return;
        c->state = CONN_CLOSING;
        c->due = now + 20;
        return;
    }
    c->guest = room_join();
    if (c->guest < 0)
    {
        server.full_rejects++;
        player_close(c, 1013, "Mine full", now);
        return;
    }
    room_resume((unsigned)c->guest, token);
    player_conns[c->guest] = c;
    server.players++;
    server.joined++;
}

static void serve_page(Conn *c, const char *head, uint32 size, int body)
{
    char headers[2000], weak[32];
    Text known = header_find(head, size, "If-None-Match");
    int gzip = server.page_gz && list_has(header_find(head, size, "Accept-Encoding"), "gzip");
    snprintf(weak, sizeof weak, "W/%s", server.etag);
    snprintf(headers, sizeof headers, "%sCache-Control: no-cache\r\nETag: %s\r\nVary: Accept-Encoding\r\nContent-Type: text/html; charset=utf-8\r\n%s",
             server.security, server.etag, gzip ? "Content-Encoding: gzip\r\n" : "");
    if (list_has(known, server.etag) || list_has(known, weak))
    {
        reply(c, "304 Not Modified", headers, "", NULL, 0, 0);
        return;
    }
    reply(c, "200 OK", headers, NULL, gzip ? server.page_gz : server.page, gzip ? server.page_gz_size : server.page_size, body);
}

static void serve_health(Conn *c, const Network *network, int body)
{
    char headers[1600], json[512];
    RoomStats s;
    room_stats(&s);
    snprintf(headers, sizeof headers, "%sCache-Control: no-store\r\nContent-Type: application/json; charset=utf-8\r\n", server.security);
    snprintf(json, sizeof json, "{\"ok\": true, \"players\": %u, \"limit\": %u, \"max_per_ip\": %u, \"ip_full\": %s, \"schema\": \"%s\", "
             "\"persistent\": %s, \"saves_written\": %llu, \"save_failures\": %llu, \"recovered\": %s}",
             server.players, guest_limit, server.max_per_network,
             server.max_per_network && network->players >= server.max_per_network ? "true" : "false", server.protocol,
             server.save ? "true" : "false", (unsigned long long)s.saves_written, (unsigned long long)s.save_failures,
             s.recovered_from_prev ? "true" : "false");
    reply(c, "200 OK", headers, json, NULL, 0, body);
}

static void request(Conn *c, uint32 head_size, double now)
{
    const char *head = (const char *)c->head, *line_end = (const char *)memchr(head, '\r', head_size), *path, *path_end;
    uint8 address[16];
    Network *network;
    Text route;
    int body = 1;
    if (!memcmp(head, "GET ", 4)) path = head + 4;
    else if (!memcmp(head, "HEAD ", 5)) { path = head + 5; body = 0; }
    else { reply(c, "405 Method Not Allowed", REPLY_TEXT "Allow: GET, HEAD\r\n", "405: Method Not Allowed", NULL, 0, 1); return; }
    path_end = line_end ? (const char *)memchr(path, ' ', (size_t)(line_end - path)) : NULL;
    if (!path_end || line_end - path_end != 9 || memcmp(path_end, " HTTP/1.", 8))
    {
        reply(c, "400 Bad Request", REPLY_TEXT, "400: Bad Request", NULL, 0, 1);
        return;
    }
    route.at = path;
    route.size = (uint32)(path_end - path);
    if (memchr(path, '?', route.size)) route.size = (uint32)((const char *)memchr(path, '?', route.size) - path);
    if (text_is(route, "/play/delve/room") && body) { join(c, head, head_size, head_size, now); return; }

    address_find(c->fd, head, head_size, address);
    network = network_find(address, now);
    if (!network || !token_take(&network->requests, server.request_rate, server.request_burst))
    {
        reply_busy(c, "Too many requests. Try again shortly.");
        return;
    }
    if (network->visits >= SERVER_VISITS)
    {
        reply_busy(c, "Too many unfinished downloads. Try again shortly.");
        return;
    }
    c->network = network;
    c->state = CONN_REPLY;
    network->visits++;
    if (text_is(route, "/") || text_is(route, "/play/delve/")) serve_page(c, head, head_size, body);
    else if (text_is(route, "/healthz")) serve_health(c, network, body);
    else reply(c, "404 Not Found", REPLY_TEXT, "404: Not Found", NULL, 0, body);
}

/* ---- the loop ---- */
static void server_accept(double now)
{
    for (;;)
    {
        struct epoll_event event;
        Conn *c;
        int buffer = 65536, fd = accept4(server.listener, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0 && (errno == EINTR || errno == ECONNABORTED)) continue;
        if (fd < 0) return;
        if (!conn_free_count) { close(fd); server.full_rejects++; continue; }
        /* Otherwise the kernel takes a whole page for someone who never reads it, and keeps it for minutes. */
        setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buffer, sizeof buffer);
        c = &conns[conn_free[conn_free_count - 1u]];
        event.events = EPOLLIN;
        event.data.u32 = (uint32)(c - conns);
        c->head = (uint8 *)malloc(SERVER_HEAD_MAX);
        if (!c->head || epoll_ctl(server.epoll, EPOLL_CTL_ADD, fd, &event)) { free(c->head); c->head = NULL; close(fd); continue; }
        conn_free_count--;
        c->fd = fd;
        c->guest = -1;
        c->state = CONN_REQUEST;
        c->due = now + 10;
        server.conns_open++;
    }
}

static void conn_read(Conn *c, double now)
{
    uint32 size, at = 0;
    ssize_t n;
    if (c->state == CONN_REQUEST)
    {
        const char *end;
        uint32 from = c->held > 3u ? c->held - 3u : 0u;
        n = recv(c->fd, c->head + c->held, SERVER_HEAD_MAX - c->held, MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
        if (n <= 0) { conn_drop(c); return; }
        c->held = (uint16)(c->held + n);
        end = (const char *)memmem(c->head + from, c->held - from, "\r\n\r\n", 4);
        if (end) request(c, (uint32)(end + 4 - (const char *)c->head), now);
        else if (c->held == SERVER_HEAD_MAX) reply(c, "431 Request Header Fields Too Large", REPLY_TEXT, "", NULL, 0, 1);
        if (c->state != CONN_PLAYER || !c->held) return;
        n = 0;                             /* a frame came along with the request */
    }
    else
    {
        n = recv(c->fd, inbox + c->held, SERVER_READ_MAX, MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
        if (n <= 0) { conn_abandon(c); return; }
        if (c->state == CONN_REPLY) return;        /* nothing more it could say matters */
    }
    memcpy(inbox, c->head, c->held);
    size = c->held + (uint32)n;
    c->held = 0;
    c->heard = now;
    c->pinged = 0;
    server.bytes_in += (uint64)n;
    while (size - at >= 6u)
    {
        uint8 *frame = inbox + at, *data = frame + 6;
        uint32 length = frame[1] & 127u, i;
        if ((frame[0] & 0xF0u) != 0x80u || !(frame[1] & 0x80u) || length > SERVER_FRAME_MAX)
        {
            /* Fragments, extensions, unmasked or oversized: no browser of ours does that. */
            if (c->state == CONN_CLOSING) { conn_drop(c); return; }
            server.invalid_inputs++;
            player_close(c, 1009, "Invalid frame", now);
            return;
        }
        if (size - at < 6u + length) break;
        for (i = 0; i < length; i++) data[i] ^= frame[2u + (i & 3u)];
        if (!player_frame(c, frame[0] & 15u, data, length, now)) { conn_drop(c); return; }
        at += 6u + length;
    }
    if (c->state != CONN_PLAYER && c->state != CONN_CLOSING) return;
    c->held = (uint16)(size - at);
    memcpy(c->head, inbox + at, c->held);
}

/* Four times a second: who has gone quiet, who never finished asking. */
static void server_sweep(double now)
{
    static const uint8 ping[2] = { 0x89, 0 };
    uint32 i;
    for (i = 0; i < SERVER_CONNS; i++)
    {
        Conn *c = &conns[i];
        if (c->state == CONN_FREE) continue;
        if (c->state != CONN_PLAYER)
        {
            if (now <= c->due && (c->state != CONN_REPLY || now <= c->last)) continue;
            if (c->state == CONN_REQUEST) conn_drop(c);        /* was never sent anything */
            else conn_abandon(c);
            continue;
        }
        /* Browsers answer pings even in a background tab. */
        if (now - c->heard > 15 || (c->rest && now - c->shared > 10)) { server.timeouts++; conn_abandon(c); }
        else if (now - c->heard > 5 && !c->pinged && !c->rest) { c->pinged = 1; conn_send(c, ping, 2, NULL, 0); }
    }
}

static void server_collect(double now, int wait_ms)
{
    static struct epoll_event events[1024];
    int n, i;
    do
    {
        n = epoll_wait(server.epoll, events, (int)ARRAY_COUNT(events), wait_ms);
        if (wait_ms) now = server_now();
        wait_ms = 0;
        for (i = 0; i < n; i++)
        {
            if (events[i].data.u32 == SERVER_CONNS) server_accept(now);
            else if (conns[events[i].data.u32].state != CONN_FREE) conn_read(&conns[events[i].data.u32], now);
        }
    } while (n == (int)ARRAY_COUNT(events));
    if (server.conns_waiting)
        for (i = 0; i < (int)SERVER_CONNS; i++)
            if (conns[i].rest || conns[i].page) conn_flush(&conns[i], now);
}

static void server_run(void)
{
    const double tick = 1.0 / 60;
    double due = server_now(), swept = due;
    uint32 i;
    while (!quitting)
    {
        double now = server_now(), start;
        if (wiping) { wiping = 0; room_signs_clear(); gate_signs_drop(); }
        if (!server.players)
        {
            /* An empty mine stands still; wake for visitors. */
            server_collect(now, server.conns_waiting ? 5 : 250);
            now = server_now();
            room_tick(now);
            gate_update(now);
            due = now;
        }
        else
        {
            if (now < due)
            {
                struct timespec until;
                until.tv_sec = (time_t)due;
                until.tv_nsec = (long)((due - (double)until.tv_sec) * 1e9);
                clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &until, NULL);
                now = server_now();
                if (now < due) continue;                       /* a signal woke us, not the clock */
            }
            sample(&server.late_us, fmax(0, now - due));
            due = fmax(now - 0.05, due + tick);
            server_collect(now, 0);
            start = server_now();
            room_tick(now);
            gate_update(now);
            sample(&server.step_us, server_now() - start);
            server_share(now);
        }
        if (now - swept > 0.25) { swept = now; server_sweep(now); }
    }
    /* Tell everyone, and give the news a moment to arrive. */
    {
        double now = server_now(), last = now + 1.5;
        close(server.listener);
        for (i = 0; i < SERVER_CONNS; i++)
        {
            if (conns[i].state == CONN_PLAYER) player_close(&conns[i], 1001, "Server restarting", now);
            else if (conns[i].state == CONN_REQUEST) conn_drop(&conns[i]);
        }
        while (server.conns_open && now < last) { server_collect(now, 50); now = server_now(); }
        for (i = 0; i < SERVER_CONNS; i++) conn_drop(&conns[i]);
    }
}

/* ---- starting and stopping ---- */
static int by_size(const void *a, const void *b) { uint32 x = *(const uint32 *)a, y = *(const uint32 *)b; return (x > y) - (x < y); }

static void stats_samples(FILE *f, const char *name, Samples *s)
{
    qsort(s->v, s->count, sizeof *s->v, by_size);
    fprintf(f, "  \"%s_p50\": %u,\n  \"%s_p95\": %u,\n  \"%s_p99\": %u,\n  \"%s_max\": %u,\n", name, s->count ? s->v[s->count / 2u] : 0u,
            name, s->count ? s->v[(uint32)(s->count * 0.95)] : 0u, name, s->count ? s->v[(uint32)(s->count * 0.99)] : 0u,
            name, s->count ? s->v[s->count - 1u] : 0u);
}

static void stats_write(void)
{
    FILE *f = fopen(server.stats_path, "w");
    struct rusage used;
    RoomStats s;
    double wall = server_now() - server.started, cpu;
    if (!f) return;
    getrusage(RUSAGE_SELF, &used);
    cpu = (double)used.ru_utime.tv_sec + (double)used.ru_stime.tv_sec + ((double)used.ru_utime.tv_usec + (double)used.ru_stime.tv_usec) * 1e-6;
    room_stats(&s);
    fprintf(f, "{\n  \"wall_s\": %.3f,\n  \"cpu_s\": %.3f,\n  \"cpu_pct\": %.2f,\n  \"rss_max_kib\": %ld,\n", wall, cpu, cpu * 100 / wall, used.ru_maxrss);
    stats_samples(f, "sim_us", &server.step_us);
    stats_samples(f, "encode_us", &server.share_us);
    stats_samples(f, "send_us", &server.send_us);
    stats_samples(f, "late_us", &server.late_us);
    #define STAT(name, value) fprintf(f, "  \"" name "\": %llu,\n", (unsigned long long)(value))
    STAT("sim_ticks", s.sim_ticks);
    STAT("snapshots", s.snapshots);
    STAT("snapshot_bytes", s.snapshot_bytes);
    STAT("keys_encoded", s.keys);
    STAT("key_bytes", s.key_bytes);
    STAT("joined", server.joined);
    STAT("messages_out", server.messages_out);
    STAT("keyframes_sent", server.keys_out);
    STAT("bytes_sent", server.bytes_out);
    STAT("messages_in", server.messages_in);
    STAT("bytes_received", server.bytes_in);
    STAT("invalid_inputs", server.invalid_inputs);
    STAT("send_timeouts", server.timeouts);
    STAT("host_timeouts", server.host_timeouts);
    STAT("origin_rejects", server.origin_rejects);
    STAT("rate_limited", server.rate_limited);
    STAT("per_ip_rejects", server.network_rejects);
    STAT("full_rejects", server.full_rejects);
    STAT("saves_written", s.saves_written);
    STAT("save_failures", s.save_failures);
    STAT("talk_address_rejects", server.talk_rejects);
    STAT("talk_orders", gate.orders);
    STAT("talk_passed", gate.passed);
    STAT("talk_refused", gate.refused);
    STAT("talk_unjudged_lines_shown", gate.unjudged_lines);
    STAT("talk_unjudged_signs_refused", gate.unjudged_signs);
    STAT("talk_old_signs_removed", gate.old_signs_removed);
    STAT("talk_filter_late", gate.late);
    STAT("talk_gate_full", gate.full);
    #undef STAT
    fprintf(f, "  \"limit\": %u\n}\n", guest_limit);
    fclose(f);
}

static void fail(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    fputs("delve-server: ", stderr);
    vfprintf(stderr, format, args);
    fputc('\n', stderr);
    va_end(args);
    exit(2);
}

static void page_load(void)
{
    FILE *f = fopen(server.html, "rb");
    uint64 hash = 14695981039346656037ull;
    z_stream z;
    long size;
    uint32 i;
    if (!f || fseek(f, 0, SEEK_END) || (size = ftell(f)) <= 0 || size > 64l * 1024 * 1024 || fseek(f, 0, SEEK_SET)) fail("cannot read %s", server.html);
    server.page_size = (uint32)size;
    server.page = (uint8 *)malloc(server.page_size);
    if (!server.page || fread(server.page, 1, server.page_size, f) != server.page_size) fail("cannot read %s", server.html);
    fclose(f);
    for (i = 0; i < server.page_size; i++) hash = (hash ^ server.page[i]) * 1099511628211ull;
    snprintf(server.etag, sizeof server.etag, "\"%016llx\"", (unsigned long long)hash);
    memset(&z, 0, sizeof z);
    if (deflateInit2(&z, 9, Z_DEFLATED, 15 + 16, 9, Z_DEFAULT_STRATEGY) != Z_OK) return;
    server.page_gz_size = (uint32)deflateBound(&z, server.page_size);
    server.page_gz = (uint8 *)malloc(server.page_gz_size);
    z.next_in = server.page;
    z.avail_in = server.page_size;
    z.next_out = server.page_gz;
    z.avail_out = server.page_gz_size;
    if (!server.page_gz || deflate(&z, Z_FINISH) != Z_STREAM_END) { free(server.page_gz); server.page_gz = NULL; }
    else server.page_gz_size = (uint32)z.total_out;
    deflateEnd(&z);
}

static void usage(void)
{
    printf("Delve browser gateway: one process per mine, behind TLS.\n\n"
           "  --bind IPv4            listen address (127.0.0.1)\n"
           "  --port N               listen port (8787)\n"
           "  --listen-fd N          use this already bound socket instead\n"
           "  --limit N              players (1..%u, default %u)\n"
           "  --html PATH            the game page (Delve.html next to this program)\n"
           "  --origin URL           exact browser origin, repeatable (http://BIND:PORT)\n"
           "  --frame-ancestor URL   who may embed the page, repeatable; always includes self\n"
           "  --trust-cf-ip          believe CF-Connecting-IP from a loopback peer\n"
           "  --max-per-ip N         players per address (4, 0: no limit)\n"
           "  --ws-rate R --ws-burst N                joins per second and address (0.25, 8)\n"
           "  --global-ws-rate R --global-ws-burst N  joins per second in total (2, 24)\n"
           "  --http-rate R --http-burst N            page requests per second and address (1, 20)\n"
           "  --talk-rate R --talk-burst N            lines and signs per second and address, or IPv6 /48 (0.5, 12)\n"
           "  --save PATH            persistent Marshal v4 world, with PATH.prev as its backup\n"
           "  --save-interval S      seconds between checkpoints while someone plays (5)\n"
           "  --upstream IPv4:PORT   join a native Delve host instead of running the mine here\n"
           "  --talk-filter PATH     ask talk-filter on this socket about chat and signs, see server/README.md\n"
           "  --talk-words PATH      word list for when it does not answer (talk-words.txt next to this program)\n"
           "  --peaceful             no random enemies\n"
           "  --stats PATH           write timings and counters there on exit\n"
           "  --schema               print the protocol version and exit\n", ROOM_MAX_GUESTS, ROOM_DEFAULT_LIMIT);
}

static double option_number(const char *name, const char *text, double low, double high)
{
    char *end = NULL;
    double v = text ? strtod(text, &end) : 0;
    if (!text || end == text || *end || !(v >= low && v <= high)) fail("%s needs a number between %g and %g", name, low, high);
    return v;
}

/* The path of a file next to this program. */
static const char *file_beside(char path[PATH_MAX], const char *name)
{
    ssize_t n = readlink("/proc/self/exe", path, PATH_MAX - 16);
    if (n <= 0) fail("where am I?");
    path[n] = 0;
    strcpy(strrchr(path, '/') + 1, name);
    return path;
}

int main(int argc, char **argv)
{
    static char save_path[PATH_MAX], html_path[PATH_MAX], words_path[PATH_MAX], host[16];
    struct sigaction action;
    struct rlimit files;
    struct epoll_event event;
    uint32 upstream_port = 0, i;
    int a, peer;

    server.bind = "127.0.0.1";
    server.port = 8787;
    server.listen_fd = -1;
    server.max_per_network = 4;
    server.join_rate = 0.25;
    server.join_burst = 8;
    server.all_join_rate = 2;
    server.all_join_burst = 24;
    server.request_rate = 1;
    server.request_burst = 20;
    server.talk_rate = 0.5;
    server.talk_burst = 12;
    server.save_interval = ROOM_DEFAULT_SAVE_INTERVAL;
    snprintf(server.protocol, sizeof server.protocol, "delve-%u", room_schema());
    snprintf(server.export_protocol, sizeof server.export_protocol, "delve-export-%u-%u", room_schema(), room_frame_size());

    for (a = 1; a < argc; a++)
    {
        const char *name = argv[a], *value = a + 1 < argc ? argv[a + 1] : NULL;
        if (!strcmp(name, "--help") || !strcmp(name, "-h")) { usage(); return 0; }
        if (!strcmp(name, "--schema")) { printf("%u\n", room_schema()); return 0; }
        if (!strcmp(name, "--trust-cf-ip")) { server.trust_cf = 1; continue; }
        if (!strcmp(name, "--peaceful")) { server.peaceful = 1; continue; }
        a++;
        if (!strcmp(name, "--bind")) server.bind = value;
        else if (!strcmp(name, "--port")) server.port = (uint32)option_number(name, value, 1, 65535);
        else if (!strcmp(name, "--listen-fd")) server.listen_fd = (int)option_number(name, value, 3, 1048576);
        else if (!strcmp(name, "--limit")) { if (!room_set_limit((unsigned)option_number(name, value, 1, ROOM_MAX_GUESTS))) fail("invalid --limit"); }
        else if (!strcmp(name, "--html")) server.html = value;
        else if (!strcmp(name, "--origin") && value && server.origin_count < ARRAY_COUNT(server.origins)) server.origins[server.origin_count++] = value;
        else if (!strcmp(name, "--frame-ancestor") && value && server.ancestor_count < ARRAY_COUNT(server.ancestors)) server.ancestors[server.ancestor_count++] = value;
        else if (!strcmp(name, "--max-per-ip")) server.max_per_network = (uint32)option_number(name, value, 0, ROOM_MAX_GUESTS);
        else if (!strcmp(name, "--ws-rate")) server.join_rate = option_number(name, value, 0, 1e6);
        else if (!strcmp(name, "--ws-burst")) server.join_burst = (uint32)option_number(name, value, 0, 1e6);
        else if (!strcmp(name, "--global-ws-rate")) server.all_join_rate = option_number(name, value, 0, 1e6);
        else if (!strcmp(name, "--global-ws-burst")) server.all_join_burst = (uint32)option_number(name, value, 0, 1e6);
        else if (!strcmp(name, "--http-rate")) server.request_rate = option_number(name, value, 0, 1e6);
        else if (!strcmp(name, "--http-burst")) server.request_burst = (uint32)option_number(name, value, 0, 1e6);
        else if (!strcmp(name, "--talk-rate")) server.talk_rate = option_number(name, value, 0, 1e6);
        else if (!strcmp(name, "--talk-burst")) server.talk_burst = (uint32)option_number(name, value, 0, 1e6);
        else if (!strcmp(name, "--save")) server.save = value && *value ? value : NULL;
        else if (!strcmp(name, "--save-interval")) server.save_interval = option_number(name, value, 0.1, 3600);
        else if (!strcmp(name, "--upstream")) server.upstream = value;
        else if (!strcmp(name, "--stats")) server.stats_path = value;
        else if (!strcmp(name, "--talk-filter")) server.talk_filter = value;
        else if (!strcmp(name, "--talk-words")) server.talk_words = value;
        else fail("unknown or repeated option %s (try --help)", name);
        if (!value) fail("%s needs a value", name);
    }

    if (server.save && server.upstream) fail("--save cannot be combined with --upstream");
    if (server.talk_filter && server.upstream) fail("--talk-filter cannot be combined with --upstream");
    if (server.talk_filter && strlen(server.talk_filter) >= sizeof ((struct sockaddr_un *)0)->sun_path) fail("--talk-filter path is too long");
    if (server.save)
    {
        /* The file may not exist yet, but its directory must. */
        const char *slash = strrchr(server.save, '/');
        char directory[PATH_MAX], resolved[PATH_MAX];
        snprintf(directory, sizeof directory, "%.*s", slash ? (int)(slash - server.save) + 1 : 1, slash ? server.save : ".");
        if (!realpath(directory, resolved)) fail("no such directory: %s", directory);
        if (snprintf(save_path, sizeof save_path, "%s/%s", resolved, slash ? slash + 1 : server.save) >= (int)sizeof save_path ||
            !room_set_save_path(save_path)) fail("--save path is too long");
        if (!room_set_save_interval(server.save_interval)) fail("invalid --save-interval");
    }
    if (server.upstream)
    {
        const char *colon = strchr(server.upstream, ':');
        struct in_addr address_check;
        if (!colon || colon - server.upstream >= (long)sizeof host) fail("--upstream needs IPv4:PORT");
        memcpy(host, server.upstream, (size_t)(colon - server.upstream));
        if (inet_pton(AF_INET, host, &address_check) != 1) fail("--upstream needs IPv4:PORT");
        upstream_port = (uint32)option_number("--upstream port", colon + 1, 1, 65535);
    }
    if (!server.html) server.html = file_beside(html_path, "Delve.html");
    if (!server.talk_words) server.talk_words = file_beside(words_path, "talk-words.txt");
    if (!server.origin_count)
    {
        snprintf(server.own_origin, sizeof server.own_origin, "http://%s:%u", server.bind, server.port);
        server.origins[server.origin_count++] = server.own_origin;
    }
    {
        size_t n = (size_t)snprintf(server.security, sizeof server.security,
                                    "X-Content-Type-Options: nosniff\r\nReferrer-Policy: strict-origin-when-cross-origin\r\n");
        if (server.ancestor_count)
        {
            n += (size_t)snprintf(server.security + n, sizeof server.security - n, "Content-Security-Policy: frame-ancestors 'self'");
            for (i = 0; i < server.ancestor_count && n < sizeof server.security; i++)
                n += (size_t)snprintf(server.security + n, sizeof server.security - n, " %s", server.ancestors[i]);
            if (n + 3u < sizeof server.security) n += (size_t)snprintf(server.security + n, sizeof server.security - n, "\r\n");
            else fail("too many --frame-ancestor");
        }
    }
    page_load();
    if (getrandom(&server.hash_key, sizeof server.hash_key, 0) != (ssize_t)sizeof server.hash_key) fail("no randomness");

    /* One descriptor per player: take what the system allows. */
    if (!getrlimit(RLIMIT_NOFILE, &files))
    {
        files.rlim_cur = files.rlim_max;
        setrlimit(RLIMIT_NOFILE, &files);
        if (!getrlimit(RLIMIT_NOFILE, &files) && files.rlim_cur < SERVER_CONNS + 64u)
            fail("%u connections need %u descriptors, the limit is %llu", SERVER_CONNS, SERVER_CONNS + 64u, (unsigned long long)files.rlim_cur);
    }

    server.listener = server.listen_fd;
    if (server.listener < 0)
    {
        struct sockaddr_in at;
        int one = 1;
        memset(&at, 0, sizeof at);
        at.sin_family = AF_INET;
        at.sin_port = htons((uint16_t)server.port);
        if (inet_pton(AF_INET, server.bind, &at.sin_addr) != 1) fail("--bind needs an IPv4 address");
        server.listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (server.listener < 0) fail("socket: %s", strerror(errno));
        setsockopt(server.listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        if (bind(server.listener, (struct sockaddr *)&at, sizeof at)) fail("cannot listen on %s:%u: %s", server.bind, server.port, strerror(errno));
    }

    memset(&action, 0, sizeof action);
    action.sa_handler = on_signal;
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGUSR1, &action, NULL);
    signal(SIGPIPE, SIG_IGN);

    if (!room_start(server.upstream ? host : NULL, (uint16)upstream_port, server.peaceful)) fail("cannot start the mine");
    if (server.talk_filter) gate_start(server.talk_filter, server.talk_words);
    if (listen(server.listener, clamp_int32((int32)guest_limit * 2, 512, 4096)) ||
        fcntl(server.listener, F_SETFL, fcntl(server.listener, F_GETFL) | O_NONBLOCK)) fail("listen: %s", strerror(errno));
    server.epoll = epoll_create1(EPOLL_CLOEXEC);
    event.events = EPOLLIN;
    event.data.u32 = SERVER_CONNS;
    if (server.epoll < 0 || epoll_ctl(server.epoll, EPOLL_CTL_ADD, server.listener, &event)) fail("epoll: %s", strerror(errno));
    for (peer = (int)SERVER_CONNS; peer-- > 0;)
    {
        conns[peer].guest = -1;
        conn_free[conn_free_count++] = (uint16)peer;
    }
    server.started = server.all_joins_seen = server_now();
    server.all_joins = (float)server.all_join_burst;
    fprintf(stderr, "[server] Delve ready on http://%s:%u/ (%s, players=%u, per address=%u, origin=%s, save=%s, page %u B, gzip %u B, etag %s)\n",
            server.bind, server.port, server.protocol, guest_limit, server.max_per_network, server.origins[0],
            server.save ? save_path : "memory only", server.page_size, server.page_gz_size, server.etag);
    server_run();
    if (server.stats_path) stats_write();
    room_stop();
    return 0;
}
