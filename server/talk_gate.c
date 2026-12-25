/* What miners say and write waits here until talk-filter (talk_filter.c) has
   judged it. Included by server.c after room.c, and by tests/room_test.c.

   The program may be missing, dead or stuck. Then the word list alone decides,
   at once: a line without a listed word goes out, a new sign does not. Nothing
   here ever waits: a turn of the loop is at most one connect, a recv that finds
   nothing, and one send per order. The word file is read when the program
   answers for the first time, so restarting it is all an edit needs. */
#include <sys/socket.h>
#include <sys/un.h>
#include "talk_filter.h"

#define GATE_WAITING    128u    /* 20 at once, 20 a second for two seconds, and the old signs */
#define GATE_PATIENCE   2.0     /* the program itself gives up after 1.5 */
#define GATE_RETRY      1.0     /* seconds between attempts to reach the program */
#define GATE_OLD_SIGNS  4u      /* judged at once */
#define GATE_SIGN_AGAIN 60.0    /* until an old sign that nobody could judge gets another try */

typedef char gate_text_fits[SAY_MAX == FILTER_TEXT_MAX && TALK_SAY == (int)FILTER_LINE && TALK_SIGN == (int)FILTER_SIGN ? 1 : -1];

typedef struct {
    TalkOrder order;            /* guest zero: a sign that stands there already */
    uint32 question;
    uint8 verdict, asked;       /* FILTER_* */
    double due;                 /* no answer by then: the program is stuck */
} GateOrder;

typedef struct { uint32 serial; double again; } GateSign;   /* the sign that was judged; when to do so again */

static struct {
    const char *path, *words_path;
    WordList words;             /* for when the program is not there */
    int fd, ready;              /* ready: it has answered on this connection */
    double next_try;
    uint32 question, epoch, count;
    GateOrder waiting[GATE_WAITING];    /* in the order they came */
    GateSign signs[TALK_SIGNS];
    uint64 orders, passed, refused, unjudged_lines, unjudged_signs, old_signs_removed, late, full;      /* for --stats */
} gate = { .fd = -1 };

static void gate_words_read(void)
{
    static WordList fresh;
    FILE *file = fopen(gate.words_path, "r");
    if (file && words_read(&fresh, file, gate.words_path)) gate.words = fresh;
    else fprintf(stderr, "[talk] WARNING: no words in %s: %s\n", gate.words_path,
                 gate.words.count ? "keeping the old ones" : "without talk-filter nobody can say anything");
    if (file) fclose(file);
}

/* After room_start. */
static void gate_start(const char *path, const char *words_path)
{
    memset(&gate, 0, sizeof gate);
    gate.fd = -1;
    gate.path = path;
    gate.words_path = words_path;
    gate.epoch = room.net.frame.epoch;
    room.net.talk_held = 1;
    gate_words_read();
}

static void gate_lose(double now)
{
    uint32 i;
    if (gate.ready) fprintf(stderr, "[talk] talk-filter is gone: the word list alone for now\n");
    if (gate.fd >= 0) close(gate.fd);
    gate.fd = -1;
    gate.ready = 0;
    gate.next_try = now + GATE_RETRY;
    for (i = 0; i < gate.count; i++) gate.waiting[i].asked = 0;
}

static void gate_connect(double now)
{
    struct sockaddr_un to;
    if (gate.fd >= 0 || now < gate.next_try) return;
    gate.next_try = now + GATE_RETRY;
    memset(&to, 0, sizeof to);
    to.sun_family = AF_UNIX;
    snprintf(to.sun_path, sizeof to.sun_path, "%s", gate.path);
    gate.fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (gate.fd >= 0 && connect(gate.fd, (struct sockaddr *)&to, sizeof to))
    {
        close(gate.fd);
        gate.fd = -1;
    }
}

static void gate_hear(double now)
{
    uint32 turn, i;
    for (turn = 0; gate.fd >= 0 && turn < 2u * GATE_WAITING; turn++)
    {
        FilterAnswer a;
        ssize_t n = recv(gate.fd, &a, sizeof a, MSG_DONTWAIT | MSG_TRUNC);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        if (n != (ssize_t)sizeof a || a.magic != FILTER_MAGIC || a.verdict > FILTER_UNSURE || !a.id != !a.verdict) { gate_lose(now); return; }
        if (!a.id)
        {
            /* It may have new words or limits: look at the old signs again too. */
            if (gate.ready) continue;
            gate.ready = 1;
            gate_words_read();
            memset(gate.signs, 0, sizeof gate.signs);
            fprintf(stderr, "[talk] talk-filter is there, %u words\n", gate.words.count);
            continue;
        }
        for (i = 0; i < gate.count; i++)
            if (gate.waiting[i].question == a.id && gate.waiting[i].asked && !gate.waiting[i].verdict) gate.waiting[i].verdict = a.verdict;
    }
}

static void gate_add(const TalkOrder *order, double now)
{
    GateOrder *w = &gate.waiting[gate.count];
    if (gate.count == GATE_WAITING) { gate.full++; return; }
    gate.count++;
    if (!++gate.question) gate.question = 1u;
    w->order = *order;
    w->question = gate.question;
    w->asked = 0;
    w->verdict = order->text[0] ? FILTER_WAIT : FILTER_PASS;        /* taking a sign away needs no judge, only its turn */
    w->due = now + GATE_PATIENCE;
}

/* The orders of this tick. Those from another floor than the present one are void. */
static void gate_take(double now)
{
    uint32 i;
    if (room.net.frame.epoch != gate.epoch)
    {
        gate.epoch = room.net.frame.epoch;
        gate.count = room.net.order_count = 0;
    }
    for (i = 0; i < room.net.order_count; i++) gate_add(&room.net.orders[i], now);
    gate.orders += room.net.order_count;
    room.net.order_count = 0;
}

/* Signs that nobody has judged: from before a restart, or before there was a filter. */
static void gate_take_old_signs(double now)
{
    uint32 i, j, busy = 0;
    for (i = 0; i < TALK_SIGNS && busy < GATE_OLD_SIGNS; i++)
    {
        const TalkSign *s = &room.talk.signs[i];
        TalkOrder order;
        if (!s->text[0] || (s->serial == gate.signs[i].serial && now < gate.signs[i].again)) continue;
        busy++;
        for (j = 0; j < gate.count && (gate.waiting[j].order.guest || gate.waiting[j].order.x != s->x || gate.waiting[j].order.y != s->y); j++) {}
        if (j < gate.count) continue;
        memset(&order, 0, sizeof order);
        order.kind = TALK_SIGN;
        order.x = s->x;
        order.y = s->y;
        memcpy(order.text, s->text, sizeof order.text);
        gate_add(&order, now);
    }
}

/* The operator takes every sign down: those still waiting go too, or they would come up again. */
static void gate_signs_drop(void)
{
    uint32 i, n = 0;
    for (i = 0; i < gate.count; i++) if (gate.waiting[i].order.kind != TALK_SIGN) gate.waiting[n++] = gate.waiting[i];
    gate.count = n;
}

static void gate_ask(double now)
{
    uint32 i;
    for (i = 0; i < gate.count; i++)
    {
        GateOrder *w = &gate.waiting[i];
        if (w->verdict || w->asked) continue;
        if (gate.ready)
        {
            FilterQuestion q;
            memset(&q, 0, sizeof q);
            q.magic = FILTER_MAGIC;
            q.id = w->question;
            q.kind = w->order.kind;
            memcpy(q.text, w->order.text, sizeof w->order.text);
            if (send(gate.fd, &q, sizeof q, MSG_DONTWAIT | MSG_NOSIGNAL) == (ssize_t)sizeof q) { w->asked = 1; continue; }
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return;                          /* next tick */
            gate_lose(now);
            i = (uint32)-1;                                         /* those before are unasked again */
            continue;
        }
        if (words_hit(&gate.words, w->order.text) || personal_hit(w->order.text)) w->verdict = FILTER_REFUSE;
        else if (!gate.words.count && w->order.kind == TALK_SAY) w->verdict = FILTER_REFUSE;
        else w->verdict = FILTER_UNSURE;
    }
}

static void gate_carry_out(const GateOrder *w, double now)
{
    const TalkOrder *order = &w->order;
    TalkSign *sign = order->kind == TALK_SIGN ? sign_at(&room.talk, order->x, order->y) : NULL;
    if (!order->guest)
    {
        if (!sign || strcmp(sign->text, order->text)) return;       /* gone, or changed meanwhile */
        if (w->verdict == FILTER_REFUSE)
        {
            sign_remove(&room.talk, sign);
            gate.old_signs_removed++;
            world_dirty = 1;                                        /* the mine may be asleep: have it saved */
            return;
        }
        gate.signs[sign - room.talk.signs].serial = sign->serial;
        gate.signs[sign - room.talk.signs].again = w->verdict == FILTER_PASS ? HUGE_VAL : now + GATE_SIGN_AGAIN;
        return;
    }
    if (w->verdict == FILTER_REFUSE) { gate.refused++; return; }
    if (w->verdict == FILTER_UNSURE && order->kind == TALK_SIGN) { gate.unjudged_signs++; return; }
    if (w->verdict == FILTER_UNSURE) gate.unjudged_lines++;
    else gate.passed++;
    /* The miner may have left, and somebody else may have its slot. */
    if (order->kind == TALK_SAY && sessions[order->slot - 1u].session_id != room.net.sessions[order->slot]) return;
    talk_carry_out(&room, order);
    if (order->kind != TALK_SIGN) return;
    world_dirty = 1;
    sign = sign_at(&room.talk, order->x, order->y);
    if (!sign) return;
    gate.signs[sign - room.talk.signs].serial = sign->serial;
    gate.signs[sign - room.talk.signs].again = HUGE_VAL;
}

/* Whoever has a verdict goes, unless something the same miner said before is still waiting. */
static void gate_release(double now)
{
    uint32 i = 0, j;
    while (i < gate.count)
    {
        GateOrder *w = &gate.waiting[i];
        for (j = 0; j < i && gate.waiting[j].order.guest != w->order.guest; j++) {}
        if (!w->verdict || j < i) { i++; continue; }
        gate_carry_out(w, now);
        gate.count--;
        memmove(w, w + 1, (gate.count - i) * sizeof *w);
    }
}

/* Once per turn of the loop, after room_tick. */
static void gate_update(double now)
{
    uint32 i;
    if (!gate.path) return;
    gate_connect(now);
    gate_hear(now);
    for (i = 0; i < gate.count; i++)
        if (gate.waiting[i].asked && !gate.waiting[i].verdict && now >= gate.waiting[i].due) { gate.late++; gate_lose(now); break; }
    gate_take(now);
    gate_take_old_signs(now);
    gate_ask(now);
    gate_release(now);
}
