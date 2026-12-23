#ifndef MARSHAL_STREAM_H
#define MARSHAL_STREAM_H

/* Same-build, trusted LAN replication of fixed-size, pointer-free data.
   All storage belongs to the stream. Poll and publish from one thread.
   Slot zero is the host. A NULL address hosts on all IPv4 interfaces. */
#include <stdint.h>

#define MS_SLOTS 384u
#define MS_INPUT_MAX 128u
#define MS_FRAME_MAX (1024u * 1024u)
#define MS_DATAGRAM 1200u
#define MS_HISTORY 32u

typedef struct MsStream MsStream;
typedef struct {
    uint32_t slot, count, tick, full;
    uint64_t sent_bytes, received_bytes, send_errors, snapshots;
    double last_receive;
} MsStats;

/* Schema must change when the application layout or interpretation changes.
   On failure returns NULL and sets errno. Port 0 on host selects a free port. */
MsStream *ms_open(const char *address, uint16_t port, uint32_t schema,
                  uint32_t frame_size, uint32_t input_size, uint32_t slots);
int ms_compatible(const MsStream *stream, uint32_t schema, uint32_t frame_size, uint32_t input_size);
uint16_t ms_port(const MsStream *stream);
void ms_close(MsStream *stream);
void ms_poll(MsStream *stream, double now); /* monotonic seconds */
MsStats ms_stats(const MsStream *stream);

/* Host: input returns the connection ID (zero for a vacant slot).
   out receives the latest complete input or all zeros after a short stall. */
uint32_t ms_input(const MsStream *stream, uint32_t slot, void *out);
void ms_publish(MsStream *stream, const void *frame);

/* Client: call send even before joining. The latest decoded replica stays
   valid until the next poll. Never mutate it during local prediction. */
void ms_send(MsStream *stream, const void *input);
const void *ms_latest(const MsStream *stream);

/* Standalone codec. The first byte identifies the format. Capacity of
   size + 1 suffices. Decode into a separate scratch buffer, discard on error.
   A NULL baseline forces a self-contained frame. */
uint32_t ms_encode(uint8_t *dst, uint32_t capacity, const void *frame,
                   const void *baseline, uint32_t size);
int ms_decode(void *dst, uint32_t size, const void *baseline,
              const uint8_t *src, uint32_t length);
#endif
