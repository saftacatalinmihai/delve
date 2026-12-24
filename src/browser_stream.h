/* Browser adapter for the client side of Marshal Stream. The JS side folds
   ordered deltas between animation frames, even if rendering is throttled. */
struct MsStream { MsStats stats; NetFrame latest; };
static MsStream browser_stream;

void ms_poll(MsStream *s, double now)
{
    s->stats.tick = EM_ASM_INT({
        var m = Module.mine;
        if (m.tick && m.tick !== $0) HEAPU8.set(m.frame,$1);
        return m.tick;
    }, s->stats.tick, &s->latest);
    s->stats.slot = EM_ASM_INT({return Module.mine.slot;});
    s->stats.received_bytes = (uint64)EM_ASM_DOUBLE({return Module.mine.bytes;});
}
MsStats ms_stats(const MsStream *s) { return s->stats; }
const void *ms_latest(const MsStream *s) { return s->stats.tick ? &s->latest : NULL; }
void ms_send(MsStream *s, const void *input)
{
    if (!s->stats.tick) return;
    EM_ASM({
        var ws = Module.mine.ws;
        if (ws.readyState === 1 && ws.bufferedAmount < 2048) ws.send(HEAPU8.subarray($0,$0+$1));
    }, input, sizeof(Command));
}
