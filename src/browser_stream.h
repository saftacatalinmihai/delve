/* Browser adapter for the client side of Marshal Stream.
   web/shell.html copies each binary WebSocket message into browser_inbox and
   calls delve_web_rx() inside ws.onmessage, so the shared mine (wire.h) keeps
   step even while rendering is throttled or in the background. The game sees
   it once per frame, as the same NetFrame a native host would send. */
#include "wire.h"

struct MsStream { MsStats stats; NetFrame latest; };
static MsStream browser_stream;
static uint8 browser_inbox[WIRE_MESSAGE_MAX];
static WireState browser_mine;
static WireSelf browser_self;
static Talk browser_talk;
static Guest browser_own;
static uint32 browser_ready;            /* a key has arrived */
static uint32 browser_left;             /* the game must notice that the last mine is gone */
static uint32 browser_dug;              /* the rock in latest */
static uint64 browser_bytes;
static Command browser_sent;
static uint32 browser_quiet;            /* ticks since the last command */

EMSCRIPTEN_KEEPALIVE uint8 *delve_web_rx_buf(void) { return browser_inbox; }

EMSCRIPTEN_KEEPALIVE void delve_web_reset(void)
{
    browser_ready = 0;
    browser_left = 1;
    memset(&browser_own, 0, sizeof browser_own);
    memset(&browser_talk, 0, sizeof browser_talk);
    memset(&browser_sent, 0, sizeof browser_sent);
    browser_quiet = 0;
}

EMSCRIPTEN_KEEPALIVE int delve_web_rx(uint32 length)
{
    uint32 kind;
    if (!length || length > sizeof browser_inbox || (!browser_ready && browser_inbox[0] != WIRE_KEY)) return 0;
    if (browser_inbox[0] == WIRE_TALK)
    {
        browser_bytes += length;
        return wire_talk_read(&browser_talk, browser_inbox, length);
    }
    kind = wire_receive(&browser_mine, &browser_self, &browser_own, browser_inbox, length);
    if (!kind) { browser_ready = 0; return 0; }
    if (kind == WIRE_KEY)
    {
        browser_ready = 1;
        browser_dug = browser_mine.dug - 1u;
    }
    browser_bytes += length;
    return 1;
}

EMSCRIPTEN_KEEPALIVE uint32 delve_web_tick(void) { return browser_ready ? browser_mine.tick : 0u; }
EMSCRIPTEN_KEEPALIVE uint32 delve_web_slot(void) { return browser_ready && browser_own.id ? browser_self.slot : 0u; }

void ms_poll(MsStream *s, double now)
{
    (void)now;
    /* A hidden tab can lose one mine and join another without drawing a frame
       between them. Unless the game hears of it, its last order counts again. */
    if (browser_left || !delve_web_slot())
    {
        browser_left = 0;
        s->stats.tick = 0u;
        s->stats.slot = 0u;
        s->stats.count = 0u;
        return;
    }
    if (browser_mine.tick != s->stats.tick)
    {
        s->stats.count = wire_frame(&s->latest, &browser_mine, browser_self.slot);
        s->latest.guests[browser_self.slot] = browser_own;
        if (browser_dug != browser_mine.dug)
        {
            browser_dug = browser_mine.dug;
            memcpy(s->latest.surface_y, browser_mine.surface_y, sizeof s->latest.surface_y);
            memcpy(s->latest.tiles, browser_mine.tiles, sizeof s->latest.tiles);
        }
        s->latest.talk = browser_talk;
        s->stats.tick = browser_mine.tick;
        s->stats.slot = browser_self.slot;
        s->stats.snapshots++;
    }
    s->stats.received_bytes = browser_bytes;
}

MsStats ms_stats(const MsStream *s) { return s->stats; }
const void *ms_latest(const MsStream *s) { return s->stats.tick ? &s->latest : NULL; }

/* Called for every tick. Most have nothing new to say. */
void ms_send(MsStream *s, const void *input)
{
    const Command *command = (const Command *)input;
    uint8 bytes[WIRE_COMMAND_MAX];
    uint32 length;
    if (!s->stats.tick) return;
    if (command->sequence < browser_sent.sequence)
    {
        /* Somebody else's mine behind the same socket: its command numbers start over. */
        EM_ASM({ var ws = Module.mine.ws; if (ws) ws.close(); });
        return;
    }
    if (!wire_command_due(&browser_sent, command, browser_quiet)) { browser_quiet++; return; }
    /* A command describes the difference from the previous one, so it must not be
       written unless it is certain to go out. */
    if (!EM_ASM_INT({ var ws = Module.mine.ws; return ws && ws.readyState === 1 && ws.bufferedAmount < 2048 ? 1 : 0; })) return;
    length = wire_command_write(bytes, &browser_sent, command);
    browser_quiet = 0;
    EM_ASM({ Module.mine.ws.send(HEAPU8.slice($0, $0 + $1)); }, bytes, length);
}
