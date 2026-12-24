/* Browser adapter for the client side of Marshal Stream.
   web/shell.html copies incoming binary WebSocket packets into browser_rx_buf
   and invokes delve_web_rx() synchronously inside ws.onmessage, so ordered
   spatial terrain chunks and snapshots fold immediately even if rendering is
   throttled or backgrounded. */
#include "web_wire.h"

struct MsStream { MsStats stats; NetFrame latest; };
static MsStream browser_stream;
static uint8 browser_rx_buf[WW_PACKET_MAX];
static NetFrame browser_incoming;
static uint32 browser_rx_tick;
static uint32 browser_rx_slot;
static uint32 browser_rx_count;
static uint64 browser_rx_bytes;

EMSCRIPTEN_KEEPALIVE uint8 *delve_web_rx_buf(void)
{
    return browser_rx_buf;
}

EMSCRIPTEN_KEEPALIVE void delve_web_reset(void)
{
    browser_rx_tick = 0u;
    browser_rx_slot = 0u;
    browser_rx_count = 0u;
    memset(&browser_incoming, 0, sizeof browser_incoming);
}

EMSCRIPTEN_KEEPALIVE int delve_web_rx(uint32 length)
{
    uint32 slot = 0u, tick = 0u, count = 0u;
    uint16 flags = 0u;
    int has_baseline = (browser_rx_tick != 0u);
    if (length == 0u || length > WW_PACKET_MAX) return 0;
    if (!ww_decode_packet(&browser_incoming, &slot, &tick, &count, &flags,
                          has_baseline, browser_rx_buf, length))
        return 0;
    if (has_baseline && !(flags & WW_FLAG_RESET) && slot != browser_rx_slot)
        return 0;
    if (has_baseline && tick <= browser_rx_tick)
        return 0;
    browser_rx_tick = tick;
    browser_rx_slot = slot;
    browser_rx_count = count;
    browser_rx_bytes += length;
    return 1;
}

EMSCRIPTEN_KEEPALIVE uint32 delve_web_tick(void) { return browser_rx_tick; }
EMSCRIPTEN_KEEPALIVE uint32 delve_web_slot(void) { return browser_rx_slot; }

void ms_poll(MsStream *s, double now)
{
    (void)now;
    if (!browser_rx_tick)
    {
        s->stats.tick = 0u;
        s->stats.slot = 0u;
        s->stats.count = 0u;
        return;
    }
    if (browser_rx_tick != s->stats.tick)
    {
        memcpy(&s->latest, &browser_incoming, sizeof s->latest);
        s->stats.tick = browser_rx_tick;
        s->stats.snapshots++;
    }
    s->stats.slot = browser_rx_slot;
    s->stats.count = browser_rx_count;
    s->stats.received_bytes = browser_rx_bytes;
}

MsStats ms_stats(const MsStream *s) { return s->stats; }
const void *ms_latest(const MsStream *s) { return s->stats.tick ? &s->latest : NULL; }

void ms_send(MsStream *s, const void *input)
{
    if (!s->stats.tick) return;
    EM_ASM({
        var ws = Module.mine.ws;
        if (ws && ws.readyState === 1 && ws.bufferedAmount < 2048) ws.send(HEAPU8.subarray($0,$0+$1));
    }, input, sizeof(Command));
}
