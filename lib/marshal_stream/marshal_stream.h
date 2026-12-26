/*
 * marshal_stream.h - Single-header Dependable C multiplayer replication library
 *
 * Extracted from Delve's Marshal Stream and multiplayer stack.
 * Compiles cleanly as C89 (-std=c89 -pedantic), C99, C11, C17, C23, and C++.
 *
 * Usage:
 *   In ONE C/C++ translation unit:
 *       #define MARSHAL_STREAM_IMPLEMENTATION
 *       #include "marshal_stream.h"
 *
 *   Optional feature flags (define before including with IMPLEMENTATION):
 *       #define MARSHAL_STREAM_USE_ZSTD       - Zstd level-1 keyframes & dense deltas (-lzstd)
 *       #define MARSHAL_STREAM_USE_UDP        - Nonblocking IPv4 UDP wrapper (POSIX / Winsock)
 *       #define MARSHAL_STREAM_USE_MARSHAL    - Marshal schema hash, layout verify & config sync
 *       #define MARSHAL_STREAM_USE_RAYLIB_UI  - NETWORK MarshalUiContextGroup + ensure helper
 *       #define MS_LOOPBACK_HOST              - Bind UDP host to 127.0.0.1 only (gateway builds)
 *       #define MS_API static                 - Make all functions static (unity builds)
 *
 *   With no optional flags defined, this header depends ONLY on the C standard library.
 *
 * Architecture (layered granularity, no holes):
 *   Layer 0: Portable fixed-width types, little-endian wire packing, and the
 *            symmetric binary adaptive range coder (MsRangeCoder / MsRangeModel).
 *   Layer 1: Pure delta frame codec (MsCodec, ms_frame_encode / ms_frame_decode).
 *            16-byte block deltas + optional Zstd; caller-owned scratch, zero hidden allocs.
 *   Layer 2: Transport-agnostic replication state machine (MsSession).
 *            Caller owns memory (ms_session_memory_size + ms_session_init), entropy,
 *            and packet I/O (ms_session_packet_receive / ms_session_packet_pop).
 *            Zero stored function pointers -> safe across dlopen hot reloads.
 *   Layer 3: Pure-data session helpers (MsInputRing, MsEdgeStamp, MsSlotTable,
 *            MsInterpClock, MsRateMeter) for prediction, edge-event latching, and smoothing.
 *   Layer 4: Optional adapters for IPv4 UDP (MsStream), Marshal schema/config sync,
 *            and marshal_raylib_ui.h radial NETWORK controls.
 */

#ifndef MARSHAL_STREAM_H
#define MARSHAL_STREAM_H

#include <stddef.h>
#include <string.h>

/* ---- Portability & base types (Dependable C) ---- */

#ifndef MS_API
#define MS_API
#endif

#if (defined(__STDC_VERSION__) && __STDC_VERSION__ >= 199901L) || \
    (defined(__cplusplus) && __cplusplus >= 201103L)
#include <stdint.h>
typedef uint8_t  MsU8;
typedef uint16_t MsU16;
typedef uint32_t MsU32;
typedef uint64_t MsU64;
typedef int32_t  MsS32;
#else
typedef unsigned char  MsU8;
typedef unsigned short MsU16;
typedef unsigned int   MsU32;
typedef int            MsS32;
#if defined(_MSC_VER)
typedef unsigned __int64 MsU64;
#elif defined(__GNUC__) || defined(__clang__)
__extension__ typedef unsigned long long MsU64;
#else
#error "marshal_stream.h: add this compiler's 64-bit unsigned integer type"
#endif
#endif

typedef float MsF32;

typedef char ms_check_u8[sizeof(MsU8) == 1 ? 1 : -1];
typedef char ms_check_u16[sizeof(MsU16) == 2 ? 1 : -1];
typedef char ms_check_u32[sizeof(MsU32) == 4 ? 1 : -1];
typedef char ms_check_u64[sizeof(MsU64) == 8 ? 1 : -1];
typedef char ms_check_s32[sizeof(MsS32) == 4 ? 1 : -1];

/* Optional Marshal & Raylib UI headers (respecting Marshal's include-order traps). */
#if defined(MARSHAL_STREAM_USE_RAYLIB_UI) && !defined(MARSHAL_STREAM_USE_MARSHAL)
#define MARSHAL_STREAM_USE_MARSHAL
#endif

#if defined(MARSHAL_STREAM_USE_MARSHAL)
#include <stdio.h>
#if defined(MARSHAL_STREAM_USE_RAYLIB_UI)
#include "marshal_raylib_ui.h"
#else
#ifndef MARSHAL_TYPE_ROOT_STRUCT
#include "marshal.h"
#endif
#endif
/* Catch LP64 C89 ABI mismatch in Marshal's dependable_c.h (where uint32 falls
   back to unsigned long under -std=c89 while libmarshal uses 32-bit uint32_t). */
typedef char ms_check_marshal_uint32[sizeof(uint32) == 4 ? 1 : -1];
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Named constants ---- */

#define MS_SLOTS                384u
#define MS_INPUT_MAX            128u
#define MS_FRAME_MAX            (1024u * 1024u)
#define MS_DATAGRAM             1200u
#define MS_HISTORY              32u
#define MS_BLOCK_SIZE           16u
#define MS_BLOCK_LIMIT          32768u
#define MS_HEADER_BYTES         40u
#define MS_WIRE_MAGIC           0x4d530002u
#define MS_CTRL_QUEUE_CAPACITY  64u

typedef enum MsWireEncoding {
    MS_WIRE_RAW = 0,
    MS_WIRE_ZSTD_FRAME = 1,
    MS_WIRE_BLOCKS = 2,
    MS_WIRE_ZSTD_BLOCKS = 3,
    MS_WIRE_COUNT = 4
} MsWireEncoding;

typedef enum MsRole {
    MS_ROLE_HOST = 0,
    MS_ROLE_CLIENT = 1,
    MS_ROLE_COUNT = 2
} MsRole;

typedef enum MsPacketKind {
    MS_PKT_NONE = 0,
    MS_PKT_HELLO = 1,
    MS_PKT_WELCOME = 2,
    MS_PKT_FULL = 3,
    MS_PKT_INPUT = 4,
    MS_PKT_STATE = 5,
    MS_PKT_GOODBYE = 6,
    MS_PKT_COUNT = 7
} MsPacketKind;

typedef enum MsSlotEvent {
    MS_SLOT_VACANT = 0,
    MS_SLOT_JOINED = 1,
    MS_SLOT_ACTIVE = 2,
    MS_SLOT_LEFT = 3,
    MS_SLOT_REPLACED = 4,
    MS_SLOT_COUNT = 5
} MsSlotEvent;

typedef enum MsAddressFamily {
    MS_ADDR_NONE = 0,
    MS_ADDR_IPV4 = 1,
    MS_ADDR_IPV6 = 2,
    MS_ADDR_OPAQUE = 3,
    MS_ADDR_COUNT = 4
} MsAddressFamily;

/* ============================================================================
 * LAYER 0: Symmetric Binary Adaptive Range Coder (pure math, zero allocations)
 * ============================================================================ */

typedef struct MsRangeModel {
    MsU16 fast;
    MsU16 slow;
} MsRangeModel;

typedef struct MsRangeNumber {
    MsRangeModel length[33];
    MsRangeModel high[33];
} MsRangeNumber;

typedef struct MsRangeCoder {
    int          decoding;
    int          error;
    MsU32        range;
    MsU32        code;
    MsU64        low;
    MsU32        pending;
    MsU8         cache;
    MsU8         started;
    MsU8        *out;
    MsU32        capacity;
    MsU32        position;
    const MsU8  *in;
    MsU32        length;
} MsRangeCoder;

MS_API void  ms_range_models_reset(MsRangeModel *models, MsU32 count);
MS_API void  ms_range_encode_begin(MsRangeCoder *coder, MsU8 *dst, MsU32 dst_capacity);
MS_API MsU32 ms_range_encode_end(MsRangeCoder *coder);
MS_API void  ms_range_decode_begin(MsRangeCoder *coder, const MsU8 *src, MsU32 src_length);
MS_API MsU32 ms_range_bit(MsRangeCoder *coder, MsRangeModel *model, MsU32 bit);
MS_API MsU32 ms_range_raw(MsRangeCoder *coder, MsU32 value, MsU32 bit_count);
MS_API MsU32 ms_range_symbol(MsRangeCoder *coder, MsRangeModel *models, MsU32 value, MsU32 bit_count);
MS_API MsU32 ms_range_u32(MsRangeCoder *coder, MsRangeNumber *number_model, MsU32 value);
MS_API MsS32 ms_range_s32(MsRangeCoder *coder, MsRangeNumber *number_model, MsRangeModel *sign_model, MsS32 value);
MS_API MsU8 *ms_varint_write(MsU8 *dst, MsU8 *dst_end, MsU32 value);
MS_API int   ms_varint_read(const MsU8 **src_ptr, const MsU8 *src_end, MsU32 *value_out);

/* ============================================================================
 * LAYER 1: Pure Delta Frame Codec (zero OS dependencies, caller-owned scratch)
 * ============================================================================ */

typedef struct MsCodec {
    void  *encoder;              /* ZSTD_CCtx* when MARSHAL_STREAM_USE_ZSTD, else NULL */
    void  *decoder;              /* ZSTD_DCtx* when MARSHAL_STREAM_USE_ZSTD, else NULL */
    MsU8  *scratch;              /* caller-owned >= MS_BLOCK_LIMIT bytes, or NULL for raw/blocks only */
    MsU32  scratch_capacity;
    int    zstd_level;           /* default 1 */
} MsCodec;

MS_API int   ms_codec_init(MsCodec *codec, MsU8 *scratch, MsU32 scratch_capacity, int enable_encoder, int enable_decoder);
MS_API void  ms_codec_destroy(MsCodec *codec);
MS_API MsU32 ms_frame_encode(MsCodec *codec, MsU8 *dst, MsU32 dst_capacity,
                             const void *frame, const void *baseline, MsU32 frame_size);
MS_API int   ms_frame_decode(MsCodec *codec, void *dst, MsU32 frame_size,
                             const void *baseline, const MsU8 *src, MsU32 src_length);

/* Convenience one-shot codec calls (compatible with legacy marshal_stream). */
MS_API MsU32 ms_encode(MsU8 *dst, MsU32 capacity, const void *frame,
                       const void *baseline, MsU32 size);
MS_API int   ms_decode(void *dst, MsU32 size, const void *baseline,
                       const MsU8 *src, MsU32 length);

/* ============================================================================
 * LAYER 2: Transport-Agnostic Replication State Machine (caller owns mem + I/O)
 * ============================================================================ */

typedef struct MsAddress {
    MsU8  bytes[16];
    MsU16 port;
    MsU8  length;
    MsU8  family;
} MsAddress;

typedef struct MsStats {
    MsU32  slot;
    MsU32  count;
    MsU32  tick;
    MsU32  full;
    MsU64  sent_bytes;
    MsU64  received_bytes;
    MsU64  send_errors;
    MsU64  snapshots;
    double last_receive;
} MsStats;

typedef struct MsSessionConfig {
    MsRole role;
    MsU32  schema_id;
    MsU32  frame_size;
    MsU32  input_size;            /* must fit in datagram_max - MS_HEADER_BYTES */
    MsU32  slot_count;            /* 2..MS_SLOTS (includes host slot 0) */
    MsU32  history_count;         /* >= 2 (default MS_HISTORY = 32) */
    MsU32  datagram_max;          /* >= MS_HEADER_BYTES + 64, <= MS_DATAGRAM */
    MsU64  random_seed;           /* caller entropy; non-zero */
    MsF32  input_timeout_seconds; /* default 0.25f */
    MsF32  peer_timeout_seconds;  /* default 4.0f */
    int    use_zstd;              /* 1 when MARSHAL_STREAM_USE_ZSTD enabled, else 0 */
} MsSessionConfig;

typedef struct MsSession MsSession;

MS_API void      ms_address_init(MsAddress *address);
MS_API MsAddress ms_address_ipv4_make(MsU8 a, MsU8 b, MsU8 c, MsU8 d, MsU16 port);
MS_API MsAddress ms_address_opaque_make(MsU64 id);
MS_API int       ms_address_equal(const MsAddress *a, const MsAddress *b);

MS_API void       ms_session_config_init(MsSessionConfig *config);
MS_API MsU64      ms_session_memory_size(const MsSessionConfig *config);
MS_API MsSession *ms_session_init(void *memory, MsU64 memory_size, const MsSessionConfig *config);
MS_API void       ms_session_destroy(MsSession *session);
MS_API int        ms_session_is_compatible(const MsSession *session, MsU32 schema_id,
                                           MsU32 frame_size, MsU32 input_size);

/* Client sets the server address before queuing inputs. */
MS_API void ms_session_client_server_set(MsSession *session, const MsAddress *server_address);

/* Time, packet ingress, publish/input, and packet egress (pull model, no callbacks). */
MS_API void ms_session_time_advance(MsSession *session, double now_seconds);
MS_API int  ms_session_packet_receive(MsSession *session, const MsAddress *from,
                                      const MsU8 *bytes, MsU32 length, double now_seconds);
MS_API void ms_session_host_publish(MsSession *session, const void *frame);
MS_API void ms_session_client_input_queue(MsSession *session, const void *input);
MS_API void ms_session_client_disconnect_queue(MsSession *session);
MS_API int  ms_session_packet_pop(MsSession *session, MsAddress *to_out,
                                  MsU8 *dst, MsU32 dst_capacity, MsU32 *length_out);
MS_API void ms_session_send_account(MsSession *session, MsU32 sent_bytes, int succeeded);

/* State queries. */
MS_API MsU32       ms_session_host_input_get(const MsSession *session, MsU32 slot, void *input_out);
MS_API const void *ms_session_client_frame_latest(const MsSession *session);
MS_API MsStats     ms_session_stats_get(const MsSession *session);

/* ============================================================================
 * LAYER 3: Pure-Data Session Helpers (prediction, edge stamps, slots, interp)
 * ============================================================================ */

/* Edge-event reliability across unreliable inputs (jump, dash, chat). */
typedef struct MsEdgeStamp {
    MsU32 pending_flag;
    MsU32 latest_sequence;
} MsEdgeStamp;

MS_API void  ms_edge_stamp_init(MsEdgeStamp *stamp);
MS_API void  ms_edge_stamp_trigger(MsEdgeStamp *stamp);
MS_API MsU32 ms_edge_stamp_commit(MsEdgeStamp *stamp, MsU32 current_sequence);
MS_API int   ms_edge_stamp_is_fresh(MsU32 event_sequence, MsU32 processed_sequence, MsU32 command_sequence);

/* Caller-backed input history ring for client-side prediction & reconciliation. */
typedef struct MsInputRing {
    MsU8  *entries;
    MsU32  capacity;
    MsU32  entry_size;
    MsU32  latest_sequence;
} MsInputRing;

MS_API void        ms_input_ring_init(MsInputRing *ring, void *entries, MsU32 capacity, MsU32 entry_size);
MS_API void        ms_input_ring_reset(MsInputRing *ring);
MS_API MsU32       ms_input_ring_push(MsInputRing *ring, const void *entry);
MS_API const void *ms_input_ring_get(const MsInputRing *ring, MsU32 sequence);
MS_API int         ms_input_ring_replay_range(const MsInputRing *ring, MsU32 acknowledged_sequence,
                                              MsU32 *first_sequence_out, MsU32 *end_sequence_out);

/* Slot-to-entity lifecycle table (detects joins, leaves, and slot reuse). */
typedef struct MsSlotTable {
    MsU32 *transport_sessions;   /* caller array of slot_count elements */
    MsU32 *entity_ids;           /* caller array of slot_count elements */
    MsU32  slot_count;
    MsU32  next_entity_id;
} MsSlotTable;

MS_API void        ms_slot_table_init(MsSlotTable *table, MsU32 *transport_sessions,
                                      MsU32 *entity_ids, MsU32 slot_count, MsU32 first_entity_id);
MS_API MsSlotEvent ms_slot_table_sync(MsSlotTable *table, MsU32 slot, MsU32 transport_session_id,
                                      MsU32 *entity_id_out);

/* Fixed-tick remote interpolation & bandwidth rate meter. */
typedef struct MsInterpClock {
    MsF32 blend;
    MsF32 rate_hz;
} MsInterpClock;

MS_API void  ms_interp_clock_init(MsInterpClock *clock, MsF32 snapshot_hz);
MS_API void  ms_interp_clock_reset(MsInterpClock *clock);
MS_API MsF32 ms_interp_clock_advance(MsInterpClock *clock, MsF32 delta_seconds);
MS_API MsF32 ms_interp_f32(MsF32 previous, MsF32 current, MsF32 blend, MsF32 snap_distance);

typedef struct MsRateMeter {
    double last_time;
    MsU64  last_bytes;
    MsF32  kilobytes_per_second;
} MsRateMeter;

MS_API void  ms_rate_meter_init(MsRateMeter *meter);
MS_API MsF32 ms_rate_meter_update(MsRateMeter *meter, MsU64 total_bytes, double now_seconds);

/* ============================================================================
 * LAYER 4A: Optional Nonblocking IPv4 UDP Wrapper (compatible with Delve)
 * ============================================================================ */

typedef struct MsStream MsStream;

MS_API MsStream   *ms_open(const char *address, MsU16 port, MsU32 schema,
                           MsU32 frame_size, MsU32 input_size, MsU32 slots);
MS_API int         ms_compatible(const MsStream *stream, MsU32 schema, MsU32 frame_size, MsU32 input_size);
MS_API MsU16       ms_port(const MsStream *stream);
MS_API void        ms_close(MsStream *stream);
MS_API void        ms_poll(MsStream *stream, double now);
MS_API MsStats     ms_stats(const MsStream *stream);
MS_API MsU32       ms_input(const MsStream *stream, MsU32 slot, void *out);
MS_API void        ms_publish(MsStream *stream, const void *frame);
MS_API void        ms_send(MsStream *stream, const void *input);
MS_API const void *ms_latest(const MsStream *stream);
MS_API MsSession  *ms_stream_session_get(MsStream *stream);

/* ============================================================================
 * LAYER 4B: Optional Marshal Schema Hash, Binding & Config Sync Helpers
 * ============================================================================ */

#if defined(MARSHAL_STREAM_USE_MARSHAL)

typedef struct MsMarshalField {
    const char    *name;
    MarshalTypeID  type;
    MsU32          vector_count;
    size_t         byte_offset;
} MsMarshalField;

/* Deterministic 32-bit FNV-1a schema ID derived from C layout + Marshal field metadata. */
MS_API MsU32 ms_marshal_schema_hash(const char *tag, const MsMarshalField *fields,
                                    MsU32 field_count, MsU32 struct_size);

/* Verifies a Marshal struct definition matches the C struct fields (uses safe
   marshal_struct_get + marshal_struct_members to avoid lookup_by_name NULL aliasing). */
MS_API int ms_marshal_struct_verify(MarshalHandleHeader *handle, MarshalTypeID type_id,
                                    const MsMarshalField *fields, MsU32 field_count);

/* Safe root pointer binding that works around Marshal's number-array pointer quirk. */
MS_API int ms_marshal_pointer_set(MarshalHandleHeader *handle, const char *name,
                                  MarshalTypeID pointer_type, MarshalAllocationID allocation_id);

/* Pack/unpack whitelisted root Marshal config tunables (REAL32/INT32/UINT32/BOOLEAN)
   into a fixed flat byte slice for host->guest physics/rules replication. */
MS_API MsU32 ms_marshal_config_pack(MarshalHandleHeader *handle, const MsMarshalField *fields,
                                    MsU32 field_count, void *dst, MsU32 dst_size);
MS_API int   ms_marshal_config_unpack(MarshalHandleHeader *handle, const MsMarshalField *fields,
                                      MsU32 field_count, const void *src, MsU32 src_size);

#if defined(MARSHAL_STREAM_USE_RAYLIB_UI)
MS_API void                  ms_marshal_ui_ensure_network_members(MarshalHandleHeader *handle);
MS_API MarshalUiContextGroup ms_marshal_ui_network_group(void);
#endif

#endif /* MARSHAL_STREAM_USE_MARSHAL */

#ifdef __cplusplus
}
#endif

#endif /* MARSHAL_STREAM_H */

/* ============================================================================
 * IMPLEMENTATION
 * ============================================================================ */

#ifdef MARSHAL_STREAM_IMPLEMENTATION
#ifndef MARSHAL_STREAM_IMPLEMENTATION_GUARD
#define MARSHAL_STREAM_IMPLEMENTATION_GUARD

#if defined(MARSHAL_STREAM_USE_ZSTD)
#include <zstd.h>
#endif

#if defined(MARSHAL_STREAM_USE_UDP)
#include <errno.h>
#include <stdlib.h>
#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <time.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#endif
#endif

/* ---- Internal wire & math helpers ---- */

static MsU16 ms_internal_u16_read_le(const MsU8 *p)
{
    return (MsU16)((MsU16)p[0] | ((MsU16)p[1] << 8));
}

static void ms_internal_u16_write_le(MsU8 *p, MsU16 v)
{
    p[0] = (MsU8)(v & 0xffu);
    p[1] = (MsU8)((v >> 8) & 0xffu);
}

static MsU32 ms_internal_u32_read_le(const MsU8 *p)
{
    return (MsU32)p[0] | ((MsU32)p[1] << 8) | ((MsU32)p[2] << 16) | ((MsU32)p[3] << 24);
}

static void ms_internal_u32_write_le(MsU8 *p, MsU32 v)
{
    p[0] = (MsU8)(v & 0xffu);
    p[1] = (MsU8)((v >> 8) & 0xffu);
    p[2] = (MsU8)((v >> 16) & 0xffu);
    p[3] = (MsU8)((v >> 24) & 0xffu);
}

static MsU32 ms_internal_bit_length_u32(MsU32 value)
{
    if (value == 0u) return 0u;
#if defined(__GNUC__) || defined(__clang__)
    return 32u - (MsU32)__builtin_clz(value);
#else
    {
        MsU32 bits = 0u;
        while (value != 0u)
        {
            value >>= 1;
            bits++;
        }
        return bits;
    }
#endif
}

static MsU64 ms_internal_align_up_u64(MsU64 value, MsU64 alignment)
{
    MsU64 mask = alignment - 1u;
    return (value + mask) & ~mask;
}

static MsU32 ms_internal_prng_next_nonzero(MsU64 *state)
{
    MsU64 z;
    MsU32 out;
    do
    {
        *state += (MsU64)0x9e3779b9UL << 32 | (MsU64)0x7f4a7c15UL;
        z = *state;
        z = (z ^ (z >> 30)) * ((MsU64)0xbf58476dUL << 32 | (MsU64)0x1ce4e5b9UL);
        z = (z ^ (z >> 27)) * ((MsU64)0x94d049bbUL << 32 | (MsU64)0x133111ebUL);
        z = z ^ (z >> 31);
        out = (MsU32)(z ^ (z >> 32));
    } while (out == 0u);
    return out;
}

/* ============================================================================
 * LAYER 0 IMPLEMENTATION: Binary Adaptive Range Coder
 * ============================================================================ */

#define MS_RANGE_FAST_SHIFT 5u
#define MS_RANGE_SLOW_SHIFT 8u

MS_API void ms_range_models_reset(MsRangeModel *models, MsU32 count)
{
    MsU32 i;
    for (i = 0u; i < count; i++)
    {
        models[i].fast = 32768u;
        models[i].slow = 32768u;
    }
}

MS_API void ms_range_encode_begin(MsRangeCoder *coder, MsU8 *dst, MsU32 dst_capacity)
{
    coder->decoding = 0;
    coder->error = 0;
    coder->range = 0xffffffffu;
    coder->code = 0u;
    coder->low = 0u;
    coder->pending = 0u;
    coder->cache = 0u;
    coder->started = 0u;
    coder->out = dst;
    coder->capacity = dst_capacity;
    coder->position = 0u;
    coder->in = NULL;
    coder->length = 0u;
}

static MsU8 ms_internal_range_in(MsRangeCoder *coder)
{
    if (coder->position < coder->length) return coder->in[coder->position++];
    return 0u;
}

static void ms_internal_range_out(MsRangeCoder *coder, MsU8 value)
{
    if (coder->position >= coder->capacity)
    {
        coder->error = 1;
        return;
    }
    coder->out[coder->position++] = value;
}

static void ms_internal_range_shift(MsRangeCoder *coder)
{
    if (coder->low < (MsU64)0xff000000UL || coder->low > (MsU64)0xffffffffUL)
    {
        MsU8 carry = (MsU8)(coder->low >> 32);
        if (coder->started) ms_internal_range_out(coder, (MsU8)(coder->cache + carry));
        coder->started = 1u;
        while (coder->pending > 0u)
        {
            ms_internal_range_out(coder, (MsU8)(0xffu + carry));
            coder->pending--;
        }
        coder->cache = (MsU8)(coder->low >> 24);
    }
    else
    {
        coder->pending++;
    }
    coder->low = (coder->low & (MsU64)0x00ffffffUL) << 8;
}

MS_API void ms_range_decode_begin(MsRangeCoder *coder, const MsU8 *src, MsU32 src_length)
{
    MsU32 i;
    coder->decoding = 1;
    coder->error = 0;
    coder->range = 0xffffffffu;
    coder->code = 0u;
    coder->low = 0u;
    coder->pending = 0u;
    coder->cache = 0u;
    coder->started = 0u;
    coder->out = NULL;
    coder->capacity = 0u;
    coder->position = 0u;
    coder->in = src;
    coder->length = src_length;
    for (i = 0u; i < 4u; i++)
        coder->code = (coder->code << 8) | (MsU32)ms_internal_range_in(coder);
}

MS_API MsU32 ms_range_encode_end(MsRangeCoder *coder)
{
    MsU64 top = coder->low + (MsU64)coder->range - 1u;
    MsU64 keep = ~(MsU64)0;
    MsU32 i;
    while ((keep << 8) != 0u && (top & (keep << 8)) >= coder->low)
        keep <<= 8;
    coder->low = top & keep;
    for (i = 0u; i < 5u; i++) ms_internal_range_shift(coder);
    while (coder->position > 0u && coder->out[coder->position - 1u] == 0u)
        coder->position--;
    return coder->position;
}

MS_API MsU32 ms_range_bit(MsRangeCoder *coder, MsRangeModel *model, MsU32 bit)
{
    MsU32 zero = ((MsU32)model->fast + (MsU32)model->slow) >> 1;
    MsU32 bound = (coder->range >> 16) * zero;
    if (coder->decoding) bit = (coder->code >= bound) ? 1u : 0u;
    else bit = bit ? 1u : 0u;
    if (bit == 0u)
    {
        coder->range = bound;
        model->fast = (MsU16)(model->fast + ((65535u - (MsU32)model->fast) >> MS_RANGE_FAST_SHIFT));
        model->slow = (MsU16)(model->slow + ((65535u - (MsU32)model->slow) >> MS_RANGE_SLOW_SHIFT));
    }
    else
    {
        coder->range -= bound;
        if (coder->decoding) coder->code -= bound;
        else coder->low += (MsU64)bound;
        model->fast = (MsU16)(model->fast - ((MsU32)model->fast >> MS_RANGE_FAST_SHIFT));
        model->slow = (MsU16)(model->slow - ((MsU32)model->slow >> MS_RANGE_SLOW_SHIFT));
    }
    while (coder->range < 0x01000000u)
    {
        coder->range <<= 8;
        if (coder->decoding) coder->code = (coder->code << 8) | (MsU32)ms_internal_range_in(coder);
        else ms_internal_range_shift(coder);
    }
    return bit;
}

MS_API MsU32 ms_range_raw(MsRangeCoder *coder, MsU32 value, MsU32 bit_count)
{
    MsU32 result = 0u;
    while (bit_count > 0u)
    {
        MsU32 bit;
        bit_count--;
        bit = (value >> bit_count) & 1u;
        coder->range >>= 1;
        if (coder->decoding)
        {
            bit = (coder->code >= coder->range) ? 1u : 0u;
            if (bit != 0u) coder->code -= coder->range;
        }
        else if (bit != 0u)
        {
            coder->low += (MsU64)coder->range;
        }
        while (coder->range < 0x01000000u)
        {
            coder->range <<= 8;
            if (coder->decoding) coder->code = (coder->code << 8) | (MsU32)ms_internal_range_in(coder);
            else ms_internal_range_shift(coder);
        }
        result = (result << 1) | bit;
    }
    return result;
}

MS_API MsU32 ms_range_symbol(MsRangeCoder *coder, MsRangeModel *models, MsU32 value, MsU32 bit_count)
{
    MsU32 node = 1u;
    MsU32 i = bit_count;
    while (i > 0u)
    {
        i--;
        node = (node << 1) | ms_range_bit(coder, &models[node], (value >> i) & 1u);
    }
    return node - (1u << bit_count);
}

MS_API MsU32 ms_range_u32(MsRangeCoder *coder, MsRangeNumber *number_model, MsU32 value)
{
    MsU32 length = 0u;
    MsU32 want = ms_internal_bit_length_u32(value);
    MsU32 result, low;
    while (length < 32u && ms_range_bit(coder, &number_model->length[length], length < want ? 1u : 0u) != 0u)
        length++;
    if (length < 2u) return length;
    low = length - 2u;
    result = 2u | ms_range_bit(coder, &number_model->high[length], (value >> low) & 1u);
    while (low > 0u)
    {
        MsU32 take = low > 16u ? 16u : low;
        MsU32 mask = (1u << take) - 1u;
        low -= take;
        result = (result << take) | ms_range_raw(coder, (value >> low) & mask, take);
    }
    return result;
}

MS_API MsS32 ms_range_s32(MsRangeCoder *coder, MsRangeNumber *number_model, MsRangeModel *sign_model, MsS32 value)
{
    MsU32 magnitude;
    MsU32 decoded;
    MsU32 negative;
    if (value < 0) magnitude = 0u - (MsU32)value;
    else magnitude = (MsU32)value;
    decoded = ms_range_u32(coder, number_model, magnitude);
    if (decoded == 0u) return 0;
    negative = ms_range_bit(coder, sign_model, value < 0 ? 1u : 0u);
    return negative != 0u ? (MsS32)(0u - decoded) : (MsS32)decoded;
}

MS_API MsU8 *ms_varint_write(MsU8 *dst, MsU8 *dst_end, MsU32 value)
{
    if (dst == NULL || dst_end == NULL) return NULL;
    while (value > 127u)
    {
        if (dst >= dst_end) return NULL;
        *dst++ = (MsU8)((value & 127u) | 128u);
        value >>= 7;
    }
    if (dst >= dst_end) return NULL;
    *dst++ = (MsU8)value;
    return dst;
}

MS_API int ms_varint_read(const MsU8 **src_ptr, const MsU8 *src_end, MsU32 *value_out)
{
    MsU32 shift = 0u;
    MsU32 result = 0u;
    MsU8 byte;
    if (src_ptr == NULL || *src_ptr == NULL || src_end == NULL || value_out == NULL) return 0;
    do
    {
        if (shift > 28u || *src_ptr >= src_end) return 0;
        byte = *(*src_ptr)++;
        if (shift == 28u && (byte & 0xf0u) != 0u) return 0;
        result |= (MsU32)(byte & 127u) << shift;
        shift += 7u;
    } while ((byte & 128u) != 0u);
    *value_out = result;
    return 1;
}

/* ============================================================================
 * LAYER 1 IMPLEMENTATION: Delta Frame Codec
 * ============================================================================ */

MS_API int ms_codec_init(MsCodec *codec, MsU8 *scratch, MsU32 scratch_capacity, int enable_encoder, int enable_decoder)
{
    if (codec == NULL) return 0;
    codec->encoder = NULL;
    codec->decoder = NULL;
    codec->scratch = scratch;
    codec->scratch_capacity = scratch_capacity;
    codec->zstd_level = 1;
#if defined(MARSHAL_STREAM_USE_ZSTD)
    if (enable_encoder)
    {
        codec->encoder = (void *)ZSTD_createCCtx();
        if (codec->encoder == NULL) return 0;
    }
    if (enable_decoder)
    {
        codec->decoder = (void *)ZSTD_createDCtx();
        if (codec->decoder == NULL)
        {
            ms_codec_destroy(codec);
            return 0;
        }
    }
#else
    (void)enable_encoder;
    (void)enable_decoder;
#endif
    return 1;
}

MS_API void ms_codec_destroy(MsCodec *codec)
{
    if (codec == NULL) return;
#if defined(MARSHAL_STREAM_USE_ZSTD)
    if (codec->encoder != NULL) ZSTD_freeCCtx((ZSTD_CCtx *)codec->encoder);
    if (codec->decoder != NULL) ZSTD_freeDCtx((ZSTD_DCtx *)codec->decoder);
#endif
    codec->encoder = NULL;
    codec->decoder = NULL;
    codec->scratch = NULL;
    codec->scratch_capacity = 0u;
    codec->zstd_level = 1;
}

MS_API MsU32 ms_frame_encode(MsCodec *codec, MsU8 *dst, MsU32 dst_capacity,
                             const void *frame, const void *baseline, MsU32 frame_size)
{
    const MsU8 *curr = (const MsU8 *)frame;
    const MsU8 *base = (const MsU8 *)baseline;
    MsU32 at = 1u;
    MsU32 i, count;
    if (dst == NULL || curr == NULL || frame_size == 0u || frame_size > MS_FRAME_MAX || dst_capacity == 0u)
        return 0u;

    if (base != NULL)
    {
        dst[0] = (MsU8)MS_WIRE_BLOCKS;
        for (i = 0u; i < frame_size; i += MS_BLOCK_SIZE)
        {
            count = (frame_size - i < MS_BLOCK_SIZE) ? (frame_size - i) : MS_BLOCK_SIZE;
            if (memcmp(curr + i, base + i, (size_t)count) == 0) continue;
            if (at > dst_capacity || dst_capacity - at < count + 2u ||
                at + count + 2u > MS_BLOCK_LIMIT || at + count + 2u > frame_size)
                break;
            ms_internal_u16_write_le(dst + at, (MsU16)(i >> 4));
            at += 2u;
            memcpy(dst + at, curr + i, (size_t)count);
            at += count;
        }
        if (i >= frame_size)
        {
#if defined(MARSHAL_STREAM_USE_ZSTD)
            if (codec != NULL && codec->encoder != NULL && codec->scratch != NULL &&
                codec->scratch_capacity >= at - 1u && at >= 448u)
            {
                size_t compressed = ZSTD_compressCCtx((ZSTD_CCtx *)codec->encoder,
                                                      codec->scratch, (size_t)(at - 1u),
                                                      dst + 1, (size_t)(at - 1u),
                                                      codec->zstd_level);
                if (!ZSTD_isError(compressed) && compressed < (size_t)(at - 1u))
                {
                    dst[0] = (MsU8)MS_WIRE_ZSTD_BLOCKS;
                    memcpy(dst + 1, codec->scratch, compressed);
                    return (MsU32)compressed + 1u;
                }
            }
#else
            (void)codec;
#endif
            return at;
        }
    }

#if defined(MARSHAL_STREAM_USE_ZSTD)
    if (codec != NULL && codec->encoder != NULL && dst_capacity > 1u)
    {
        size_t compressed = ZSTD_compressCCtx((ZSTD_CCtx *)codec->encoder,
                                              dst + 1, (size_t)(dst_capacity - 1u),
                                              curr, (size_t)frame_size,
                                              codec->zstd_level);
        if (!ZSTD_isError(compressed) && compressed < (size_t)frame_size)
        {
            dst[0] = (MsU8)MS_WIRE_ZSTD_FRAME;
            return (MsU32)compressed + 1u;
        }
    }
#endif

    if (dst_capacity <= frame_size) return 0u;
    dst[0] = (MsU8)MS_WIRE_RAW;
    memcpy(dst + 1, curr, (size_t)frame_size);
    return frame_size + 1u;
}

MS_API int ms_frame_decode(MsCodec *codec, void *dst, MsU32 frame_size,
                           const void *baseline, const MsU8 *src, MsU32 src_length)
{
    MsU8 *out = (MsU8 *)dst;
    MsU32 at = 1u;
    MsU32 next = 0u;
    MsU8 tag;
    if (out == NULL || src == NULL || frame_size == 0u || frame_size > MS_FRAME_MAX ||
        src_length == 0u || src_length > frame_size + 1u)
        return 0;

    tag = src[0];
    if (tag == (MsU8)MS_WIRE_RAW)
    {
        if (src_length != frame_size + 1u) return 0;
        memcpy(out, src + 1, (size_t)frame_size);
        return 1;
    }
    if (tag == (MsU8)MS_WIRE_ZSTD_FRAME)
    {
#if defined(MARSHAL_STREAM_USE_ZSTD)
        if (codec == NULL || codec->decoder == NULL) return 0;
        return ZSTD_decompressDCtx((ZSTD_DCtx *)codec->decoder, out, (size_t)frame_size,
                                   src + 1, (size_t)(src_length - 1u)) == (size_t)frame_size;
#else
        (void)codec;
        return 0;
#endif
    }
    if (baseline == NULL) return 0;

    if (tag == (MsU8)MS_WIRE_ZSTD_BLOCKS)
    {
#if defined(MARSHAL_STREAM_USE_ZSTD)
        size_t bytes;
        if (codec == NULL || codec->decoder == NULL || codec->scratch == NULL ||
            codec->scratch_capacity < MS_BLOCK_LIMIT)
            return 0;
        bytes = ZSTD_decompressDCtx((ZSTD_DCtx *)codec->decoder,
                                    codec->scratch + 1, (size_t)(MS_BLOCK_LIMIT - 1u),
                                    src + 1, (size_t)(src_length - 1u));
        if (ZSTD_isError(bytes) || bytes == 0u || bytes > (size_t)frame_size) return 0;
        src = codec->scratch;
        src_length = (MsU32)bytes + 1u;
#else
        return 0;
#endif
    }
    else if (tag != (MsU8)MS_WIRE_BLOCKS)
    {
        return 0;
    }

    memcpy(out, baseline, (size_t)frame_size);
    while (at < src_length)
    {
        MsU32 block_index, offset, count;
        if (src_length - at < 2u) return 0;
        block_index = (MsU32)ms_internal_u16_read_le(src + at);
        at += 2u;
        offset = block_index * MS_BLOCK_SIZE;
        if (offset >= frame_size || offset < next) return 0;
        count = (frame_size - offset < MS_BLOCK_SIZE) ? (frame_size - offset) : MS_BLOCK_SIZE;
        if (src_length - at < count) return 0;
        memcpy(out + offset, src + at, (size_t)count);
        at += count;
        next = offset + count;
    }
    return 1;
}

MS_API MsU32 ms_encode(MsU8 *dst, MsU32 capacity, const void *frame,
                       const void *baseline, MsU32 size)
{
    MsU8 scratch[MS_BLOCK_LIMIT];
    MsCodec codec;
    MsU32 written;
    if (!ms_codec_init(&codec, scratch, (MsU32)sizeof scratch, 1, 0)) return 0u;
    written = ms_frame_encode(&codec, dst, capacity, frame, baseline, size);
    ms_codec_destroy(&codec);
    return written;
}

MS_API int ms_decode(void *dst, MsU32 size, const void *baseline,
                     const MsU8 *src, MsU32 length)
{
    MsU8 scratch[MS_BLOCK_LIMIT];
    MsCodec codec;
    int ok;
    if (!ms_codec_init(&codec, scratch, (MsU32)sizeof scratch, 0, 1)) return 0;
    ok = ms_frame_decode(&codec, dst, size, baseline, src, length);
    ms_codec_destroy(&codec);
    return ok;
}

/* ============================================================================
 * LAYER 2 IMPLEMENTATION: Transport-Agnostic Replication State Machine
 * ============================================================================ */

typedef struct MsWireHeader {
    MsU32 magic;
    MsU32 schema;
    MsU32 kind;
    MsU32 nonce;
    MsU32 session;
    MsU32 slot;
    MsU32 tick;
    MsU32 base;
    MsU32 length;
    MsU32 part;
} MsWireHeader;

typedef struct MsPeer {
    MsAddress address;
    MsU32     nonce;
    MsU32     session;
    MsU32     sequence;
    MsU32     ack;
    MsU32     key;
    MsU32     cursor;
    double    seen;
    MsU8      hello_sent;
    MsU8      reserved[3];
} MsPeer;

typedef struct MsCtrlReply {
    MsAddress address;
    MsU32     kind;
    MsU32     nonce;
    MsU32     session;
    MsU32     slot;
} MsCtrlReply;

struct MsSession {
    MsRole   role;
    MsU32    schema_id;
    MsU32    frame_size;
    MsU32    frame_stride;
    MsU32    input_size;
    MsU32    input_stride;
    MsU32    slot_count;
    MsU32    peer_count;
    MsU32    history_count;
    MsU32    datagram_max;
    MsU32    part_payload;
    MsU32    max_parts;
    MsU32    sequence;
    MsU64    prng_state;
    MsF32    input_timeout_seconds;
    MsF32    peer_timeout_seconds;
    double   now;
    MsStats  stats;
    MsCodec  codec;

    /* Sub-allocated slices inside the caller's memory block. */
    MsPeer  *peers;
    MsU8    *peer_inputs;      /* host: slot_count * input_stride; client: input_stride */
    MsU32   *ticks;            /* history_count */
    MsU8    *history;          /* history_count * frame_stride */
    MsU8    *scratch_delta;    /* frame_size + 1 */
    MsU8    *scratch_codec;    /* MS_BLOCK_LIMIT */

    /* Host-only slices & lazy broadcast publish cursor. */
    MsU8    *key_buffer;       /* frame_size + 1 */
    MsU32   *group_heads;      /* history_count */
    MsU32   *group_next;       /* slot_count */
    MsU32    key_tick;
    MsU32    key_size;
    MsU32    key_parts;
    MsU32    pub_tick;
    MsU32    pub_age;          /* 1..history_count-1 for deltas, 0 for keyframes */
    MsU32    pub_slot;
    MsU32    pub_part;
    MsU32    pub_delta_bytes;
    MsU32    pub_delta_parts;
    MsU32    pub_key_sent;
    MsU32    key_budget;
    MsU8     pub_active;
    MsU8     pub_delta_ready;
    MsU8     pub_phase_keys;
    MsU8     client_input_pending;

    /* Client-only reassembly state. */
    MsU32    asm_tick;
    MsU32    asm_base;
    MsU32    asm_length;
    MsU32    asm_received;
    MsU8    *asm_seen;         /* max_parts */
    MsU8    *asm_bytes;        /* frame_size + 1 */

    /* Small control-packet ring (HELLO / WELCOME / FULL / GOODBYE). */
    MsCtrlReply ctrl_queue[MS_CTRL_QUEUE_CAPACITY];
    MsU32       ctrl_head;
    MsU32       ctrl_count;
};

static void ms_internal_peer_reset(MsPeer *peer)
{
    ms_address_init(&peer->address);
    peer->nonce = 0u;
    peer->session = 0u;
    peer->sequence = 0u;
    peer->ack = 0u;
    peer->key = 0u;
    peer->cursor = 0u;
    peer->seen = 0.0;
    peer->hello_sent = 0u;
    peer->reserved[0] = 0u;
    peer->reserved[1] = 0u;
    peer->reserved[2] = 0u;
}

static void ms_internal_stats_reset(MsStats *stats)
{
    stats->slot = 0u;
    stats->count = 0u;
    stats->tick = 0u;
    stats->full = 0u;
    stats->sent_bytes = 0u;
    stats->received_bytes = 0u;
    stats->send_errors = 0u;
    stats->snapshots = 0u;
    stats->last_receive = 0.0;
}

static void ms_internal_header_pack(MsU8 *dst, const MsWireHeader *h)
{
    ms_internal_u32_write_le(dst + 0,  h->magic);
    ms_internal_u32_write_le(dst + 4,  h->schema);
    ms_internal_u32_write_le(dst + 8,  h->kind);
    ms_internal_u32_write_le(dst + 12, h->nonce);
    ms_internal_u32_write_le(dst + 16, h->session);
    ms_internal_u32_write_le(dst + 20, h->slot);
    ms_internal_u32_write_le(dst + 24, h->tick);
    ms_internal_u32_write_le(dst + 28, h->base);
    ms_internal_u32_write_le(dst + 32, h->length);
    ms_internal_u32_write_le(dst + 36, h->part);
}

static void ms_internal_header_unpack(MsWireHeader *h, const MsU8 *src)
{
    h->magic   = ms_internal_u32_read_le(src + 0);
    h->schema  = ms_internal_u32_read_le(src + 4);
    h->kind    = ms_internal_u32_read_le(src + 8);
    h->nonce   = ms_internal_u32_read_le(src + 12);
    h->session = ms_internal_u32_read_le(src + 16);
    h->slot    = ms_internal_u32_read_le(src + 20);
    h->tick    = ms_internal_u32_read_le(src + 24);
    h->base    = ms_internal_u32_read_le(src + 28);
    h->length  = ms_internal_u32_read_le(src + 32);
    h->part    = ms_internal_u32_read_le(src + 36);
}

static void ms_internal_ctrl_push(MsSession *s, const MsAddress *to, MsU32 kind,
                                  MsU32 nonce, MsU32 session_id, MsU32 slot)
{
    MsU32 idx;
    MsCtrlReply *entry;
    if (s->ctrl_count == MS_CTRL_QUEUE_CAPACITY)
    {
        s->ctrl_head = (s->ctrl_head + 1u) % MS_CTRL_QUEUE_CAPACITY;
        s->ctrl_count--;
    }
    idx = (s->ctrl_head + s->ctrl_count) % MS_CTRL_QUEUE_CAPACITY;
    entry = &s->ctrl_queue[idx];
    entry->address = *to;
    entry->kind = kind;
    entry->nonce = nonce;
    entry->session = session_id;
    entry->slot = slot;
    s->ctrl_count++;
}

static MsU8 *ms_internal_history_at(MsSession *s, MsU32 tick)
{
    return s->history + (MsU64)(tick % s->history_count) * (MsU64)s->frame_stride;
}

static const MsU8 *ms_internal_history_at_const(const MsSession *s, MsU32 tick)
{
    return s->history + (MsU64)(tick % s->history_count) * (MsU64)s->frame_stride;
}

static MsU8 *ms_internal_peer_input_at(MsSession *s, MsU32 slot)
{
    return s->peer_inputs + (MsU64)slot * (MsU64)s->input_stride;
}

static const MsU8 *ms_internal_peer_input_at_const(const MsSession *s, MsU32 slot)
{
    return s->peer_inputs + (MsU64)slot * (MsU64)s->input_stride;
}

static int ms_internal_config_valid(const MsSessionConfig *config)
{
    if (config == NULL) return 0;
    if (config->role != MS_ROLE_HOST && config->role != MS_ROLE_CLIENT) return 0;
    if (config->frame_size == 0u || config->frame_size > MS_FRAME_MAX) return 0;
    if (config->input_size == 0u || config->input_size > MS_INPUT_MAX) return 0;
    if (config->slot_count < 2u || config->slot_count > MS_SLOTS) return 0;
    if (config->history_count < 2u) return 0;
    if (config->datagram_max < MS_HEADER_BYTES + 64u || config->datagram_max > MS_DATAGRAM) return 0;
    if (config->input_size > config->datagram_max - MS_HEADER_BYTES) return 0;
    if (config->input_timeout_seconds < 0.0f || config->peer_timeout_seconds <= 0.0f) return 0;
    return 1;
}

typedef struct MsSessionLayout {
    MsU64 total_bytes;
    MsU64 off_peers;
    MsU64 off_peer_inputs;
    MsU64 off_ticks;
    MsU64 off_history;
    MsU64 off_scratch_delta;
    MsU64 off_scratch_codec;
    MsU64 off_key_buffer;
    MsU64 off_group_heads;
    MsU64 off_group_next;
    MsU64 off_asm_seen;
    MsU64 off_asm_bytes;
    MsU32 frame_stride;
    MsU32 input_stride;
    MsU32 peer_count;
    MsU32 part_payload;
    MsU32 max_parts;
} MsSessionLayout;

static int ms_internal_session_layout_compute(const MsSessionConfig *config, MsSessionLayout *layout)
{
    MsU64 pos;
    if (!ms_internal_config_valid(config)) return 0;
    layout->frame_stride = (config->frame_size + 15u) & ~15u;
    layout->input_stride = (config->input_size + 7u) & ~7u;
    layout->peer_count = (config->role == MS_ROLE_HOST) ? config->slot_count : 1u;
    layout->part_payload = config->datagram_max - MS_HEADER_BYTES;
    layout->max_parts = (config->frame_size + 1u + layout->part_payload - 1u) / layout->part_payload;

    pos = ms_internal_align_up_u64((MsU64)sizeof(MsSession), 16u);
    layout->off_peers = pos;
    pos = ms_internal_align_up_u64(pos + (MsU64)layout->peer_count * (MsU64)sizeof(MsPeer), 16u);

    layout->off_peer_inputs = pos;
    pos = ms_internal_align_up_u64(pos + (MsU64)layout->peer_count * (MsU64)layout->input_stride, 16u);

    layout->off_ticks = pos;
    pos = ms_internal_align_up_u64(pos + (MsU64)config->history_count * (MsU64)sizeof(MsU32), 16u);

    layout->off_history = pos;
    pos = ms_internal_align_up_u64(pos + (MsU64)config->history_count * (MsU64)layout->frame_stride, 16u);

    layout->off_scratch_delta = pos;
    pos = ms_internal_align_up_u64(pos + (MsU64)(config->frame_size + 1u), 16u);

    layout->off_scratch_codec = pos;
    pos = ms_internal_align_up_u64(pos + (MsU64)MS_BLOCK_LIMIT, 16u);

    layout->off_key_buffer = 0u;
    layout->off_group_heads = 0u;
    layout->off_group_next = 0u;
    layout->off_asm_seen = 0u;
    layout->off_asm_bytes = 0u;

    if (config->role == MS_ROLE_HOST)
    {
        layout->off_key_buffer = pos;
        pos = ms_internal_align_up_u64(pos + (MsU64)(config->frame_size + 1u), 16u);

        layout->off_group_heads = pos;
        pos = ms_internal_align_up_u64(pos + (MsU64)config->history_count * (MsU64)sizeof(MsU32), 16u);

        layout->off_group_next = pos;
        pos = ms_internal_align_up_u64(pos + (MsU64)config->slot_count * (MsU64)sizeof(MsU32), 16u);
    }
    else
    {
        layout->off_asm_seen = pos;
        pos = ms_internal_align_up_u64(pos + (MsU64)layout->max_parts, 16u);

        layout->off_asm_bytes = pos;
        pos = ms_internal_align_up_u64(pos + (MsU64)(config->frame_size + 1u), 16u);
    }

    layout->total_bytes = pos;
    return 1;
}

MS_API void ms_address_init(MsAddress *address)
{
    MsU32 i;
    for (i = 0u; i < 16u; i++) address->bytes[i] = 0u;
    address->port = 0u;
    address->length = 0u;
    address->family = (MsU8)MS_ADDR_NONE;
}

MS_API MsAddress ms_address_ipv4_make(MsU8 a, MsU8 b, MsU8 c, MsU8 d, MsU16 port)
{
    MsAddress address;
    ms_address_init(&address);
    address.bytes[0] = a;
    address.bytes[1] = b;
    address.bytes[2] = c;
    address.bytes[3] = d;
    address.port = port;
    address.length = 4u;
    address.family = (MsU8)MS_ADDR_IPV4;
    return address;
}

MS_API MsAddress ms_address_opaque_make(MsU64 id)
{
    MsAddress address;
    MsU32 i;
    ms_address_init(&address);
    for (i = 0u; i < 8u; i++) address.bytes[i] = (MsU8)((id >> (i * 8u)) & 0xffu);
    address.port = 0u;
    address.length = 8u;
    address.family = (MsU8)MS_ADDR_OPAQUE;
    return address;
}

MS_API int ms_address_equal(const MsAddress *a, const MsAddress *b)
{
    if (a == NULL || b == NULL) return 0;
    if (a->family != b->family || a->length != b->length || a->port != b->port) return 0;
    if (a->length > 16u) return 0;
    return a->length == 0u || memcmp(a->bytes, b->bytes, (size_t)a->length) == 0;
}

MS_API void ms_session_config_init(MsSessionConfig *config)
{
    config->role = MS_ROLE_HOST;
    config->schema_id = 0u;
    config->frame_size = 0u;
    config->input_size = 0u;
    config->slot_count = 32u;
    config->history_count = MS_HISTORY;
    config->datagram_max = MS_DATAGRAM;
    config->random_seed = (MsU64)0x243f6a88UL << 32 | (MsU64)0x85a308d3UL;
    config->input_timeout_seconds = 0.25f;
    config->peer_timeout_seconds = 4.0f;
#if defined(MARSHAL_STREAM_USE_ZSTD)
    config->use_zstd = 1;
#else
    config->use_zstd = 0;
#endif
}

MS_API MsU64 ms_session_memory_size(const MsSessionConfig *config)
{
    MsSessionLayout layout;
    if (!ms_internal_session_layout_compute(config, &layout)) return 0u;
    return layout.total_bytes;
}

MS_API MsSession *ms_session_init(void *memory, MsU64 memory_size, const MsSessionConfig *config)
{
    MsSessionLayout layout;
    MsSession *s;
    MsU8 *base;
    MsU32 i;
    int use_enc, use_dec;
    if (memory == NULL || !ms_internal_session_layout_compute(config, &layout)) return NULL;
    if (memory_size < layout.total_bytes) return NULL;

    base = (MsU8 *)memory;
    s = (MsSession *)memory;
    s->role = config->role;
    s->schema_id = config->schema_id;
    s->frame_size = config->frame_size;
    s->frame_stride = layout.frame_stride;
    s->input_size = config->input_size;
    s->input_stride = layout.input_stride;
    s->slot_count = config->slot_count;
    s->peer_count = layout.peer_count;
    s->history_count = config->history_count;
    s->datagram_max = config->datagram_max;
    s->part_payload = layout.part_payload;
    s->max_parts = layout.max_parts;
    s->sequence = 0u;
    s->prng_state = config->random_seed != 0u ? config->random_seed : 1u;
    s->input_timeout_seconds = config->input_timeout_seconds;
    s->peer_timeout_seconds = config->peer_timeout_seconds;
    s->now = 0.0;
    ms_internal_stats_reset(&s->stats);

    s->peers = (MsPeer *)(void *)(base + layout.off_peers);
    s->peer_inputs = base + layout.off_peer_inputs;
    s->ticks = (MsU32 *)(void *)(base + layout.off_ticks);
    s->history = base + layout.off_history;
    s->scratch_delta = base + layout.off_scratch_delta;
    s->scratch_codec = base + layout.off_scratch_codec;

    if (s->role == MS_ROLE_HOST)
    {
        s->key_buffer = base + layout.off_key_buffer;
        s->group_heads = (MsU32 *)(void *)(base + layout.off_group_heads);
        s->group_next = (MsU32 *)(void *)(base + layout.off_group_next);
        s->asm_seen = NULL;
        s->asm_bytes = NULL;
        s->stats.count = 1u;
    }
    else
    {
        s->key_buffer = NULL;
        s->group_heads = NULL;
        s->group_next = NULL;
        s->asm_seen = base + layout.off_asm_seen;
        s->asm_bytes = base + layout.off_asm_bytes;
    }

    s->key_tick = 0u;
    s->key_size = 0u;
    s->key_parts = 0u;
    s->pub_tick = 0u;
    s->pub_age = 0u;
    s->pub_slot = 0u;
    s->pub_part = 0u;
    s->pub_delta_bytes = 0u;
    s->pub_delta_parts = 0u;
    s->pub_key_sent = 0u;
    s->key_budget = 0u;
    s->pub_active = 0u;
    s->pub_delta_ready = 0u;
    s->pub_phase_keys = 0u;
    s->client_input_pending = 0u;
    s->asm_tick = 0u;
    s->asm_base = 0u;
    s->asm_length = 0u;
    s->asm_received = 0u;
    s->ctrl_head = 0u;
    s->ctrl_count = 0u;

    for (i = 0u; i < s->peer_count; i++) ms_internal_peer_reset(&s->peers[i]);
    for (i = 0u; i < s->history_count; i++) s->ticks[i] = 0u;
    memset(s->peer_inputs, 0, (size_t)((MsU64)s->peer_count * (MsU64)s->input_stride));

    if (s->role == MS_ROLE_CLIENT)
        s->peers[0].nonce = ms_internal_prng_next_nonzero(&s->prng_state);

    use_enc = (config->use_zstd && s->role == MS_ROLE_HOST) ? 1 : 0;
    use_dec = (config->use_zstd && s->role == MS_ROLE_CLIENT) ? 1 : 0;
    if (!ms_codec_init(&s->codec, s->scratch_codec, MS_BLOCK_LIMIT, use_enc, use_dec))
        return NULL;

    return s;
}

MS_API void ms_session_destroy(MsSession *session)
{
    if (session == NULL) return;
    ms_codec_destroy(&session->codec);
}

MS_API int ms_session_is_compatible(const MsSession *session, MsU32 schema_id,
                                    MsU32 frame_size, MsU32 input_size)
{
    if (session == NULL) return 0;
    return session->schema_id == schema_id &&
           session->frame_size == frame_size &&
           session->input_size == input_size;
}

MS_API void ms_session_client_server_set(MsSession *session, const MsAddress *server_address)
{
    if (session == NULL || server_address == NULL || session->role != MS_ROLE_CLIENT) return;
    session->peers[0].address = *server_address;
}

static int ms_internal_host_receive(MsSession *s, const MsAddress *from, const MsWireHeader *h,
                                    const MsU8 *payload, MsU32 payload_length)
{
    MsPeer *p;
    MsU32 i, slot = 0u;
    if (h->kind == (MsU32)MS_PKT_HELLO && payload_length == 0u && h->nonce != 0u)
    {
        for (i = 1u; i < s->slot_count; i++)
        {
            p = &s->peers[i];
            if (p->session == 0u && slot == 0u) slot = i;
            if (p->session != 0u && p->nonce == h->nonce && ms_address_equal(&p->address, from))
            {
                slot = i;
                break;
            }
        }
        if (slot == 0u)
        {
            ms_internal_ctrl_push(s, from, (MsU32)MS_PKT_FULL, h->nonce, 0u, 0u);
            return 1;
        }
        p = &s->peers[slot];
        if (p->session == 0u)
        {
            ms_internal_peer_reset(p);
            p->address = *from;
            p->nonce = h->nonce;
            p->session = ms_internal_prng_next_nonzero(&s->prng_state);
            p->seen = s->now;
            memset(ms_internal_peer_input_at(s, slot), 0, (size_t)s->input_size);
        }
        ms_internal_ctrl_push(s, &p->address, (MsU32)MS_PKT_WELCOME, p->nonce, p->session, slot);
        return 1;
    }

    if (h->slot == 0u || h->slot >= s->slot_count) return 0;
    p = &s->peers[h->slot];
    if (p->session == 0u || h->session != p->session || p->nonce != h->nonce ||
        !ms_address_equal(&p->address, from))
        return 0;

    if (h->kind == (MsU32)MS_PKT_GOODBYE)
    {
        ms_internal_peer_reset(p);
        memset(ms_internal_peer_input_at(s, h->slot), 0, (size_t)s->input_size);
        return 1;
    }

    if (h->kind != (MsU32)MS_PKT_INPUT || payload_length != s->input_size ||
        h->tick <= p->sequence || h->base > s->stats.tick)
        return 0;

    p->sequence = h->tick;
    p->ack = h->base;
    p->seen = s->now;
    memcpy(ms_internal_peer_input_at(s, h->slot), payload, (size_t)payload_length);
    return 1;
}

static int ms_internal_client_receive(MsSession *s, const MsAddress *from, const MsWireHeader *h,
                                      const MsU8 *payload, MsU32 payload_length)
{
    MsPeer *server = &s->peers[0];
    MsU32 offset, parts, expected_payload, index;
    const MsU8 *base = NULL;

    if (!ms_address_equal(&server->address, from) || h->nonce != server->nonce) return 0;
    if (h->kind == (MsU32)MS_PKT_FULL && server->session == 0u)
    {
        s->stats.full = 1u;
        return 1;
    }
    if (h->slot == 0u || h->slot >= s->slot_count || h->session == 0u) return 0;
    if (h->kind == (MsU32)MS_PKT_WELCOME && server->session == 0u)
    {
        s->stats.full = 0u;
        s->stats.slot = h->slot;
        server->session = h->session;
        server->seen = s->now;
        return 1;
    }

    if (h->session != server->session || h->slot != s->stats.slot ||
        h->kind != (MsU32)MS_PKT_STATE || h->tick <= s->stats.tick ||
        h->tick < s->asm_tick || h->length == 0u || h->length > s->frame_size + 1u)
        return 0;

    parts = (h->length + s->part_payload - 1u) / s->part_payload;
    if (parts == 0u || parts > s->max_parts || h->part >= parts) return 0;
    offset = h->part * s->part_payload;
    expected_payload = (h->length - offset > s->part_payload) ? s->part_payload : (h->length - offset);
    if (payload_length != expected_payload) return 0;

    if (h->base != 0u)
    {
        if (h->base >= h->tick || h->tick - h->base >= s->history_count ||
            s->ticks[h->base % s->history_count] != h->base)
            return 0;
        base = ms_internal_history_at_const(s, h->base);
    }

    if (s->asm_tick != h->tick)
    {
        s->asm_tick = h->tick;
        s->asm_base = h->base;
        s->asm_length = h->length;
        s->asm_received = 0u;
        memset(s->asm_seen, 0, (size_t)parts);
    }

    if (s->asm_base != h->base || s->asm_length != h->length || s->asm_seen[h->part] != 0u)
        return 0;

    memcpy(s->asm_bytes + offset, payload, (size_t)payload_length);
    s->asm_seen[h->part] = 1u;
    s->asm_received++;
    if (s->asm_received != parts) return 1;

    /* Decode into scratch so malformed data never damages a live baseline. */
    if (!ms_frame_decode(&s->codec, s->scratch_delta, s->frame_size, base, s->asm_bytes, s->asm_length))
        return 0;

    index = h->tick % s->history_count;
    memcpy(ms_internal_history_at(s, h->tick), s->scratch_delta, (size_t)s->frame_size);
    s->ticks[index] = h->tick;
    s->stats.tick = h->tick;
    s->stats.snapshots++;
    s->stats.last_receive = s->now;
    server->seen = s->now;
    return 1;
}

MS_API int ms_session_packet_receive(MsSession *session, const MsAddress *from,
                                     const MsU8 *bytes, MsU32 length, double now_seconds)
{
    MsWireHeader h;
    if (session == NULL || from == NULL || bytes == NULL) return 0;
    session->now = now_seconds;
    if (length < MS_HEADER_BYTES || length > session->datagram_max) return 0;
    ms_internal_header_unpack(&h, bytes);
    if (h.magic != MS_WIRE_MAGIC || h.schema != session->schema_id) return 0;
    session->stats.received_bytes += (MsU64)length;
    if (session->role == MS_ROLE_HOST)
        return ms_internal_host_receive(session, from, &h, bytes + MS_HEADER_BYTES, length - MS_HEADER_BYTES);
    return ms_internal_client_receive(session, from, &h, bytes + MS_HEADER_BYTES, length - MS_HEADER_BYTES);
}

MS_API void ms_session_time_advance(MsSession *session, double now_seconds)
{
    MsU32 i;
    if (session == NULL) return;
    session->now = now_seconds;
    if (session->role == MS_ROLE_HOST)
    {
        session->stats.count = 1u;
        for (i = 1u; i < session->slot_count; i++)
        {
            MsPeer *p = &session->peers[i];
            if (p->session != 0u && now_seconds - p->seen > (double)session->peer_timeout_seconds)
            {
                ms_internal_peer_reset(p);
                memset(ms_internal_peer_input_at(session, i), 0, (size_t)session->input_size);
            }
            if (p->sequence != 0u) session->stats.count++;
        }
    }
    else
    {
        MsPeer *server = &session->peers[0];
        if (server->session != 0u && now_seconds - server->seen > (double)session->peer_timeout_seconds)
        {
            server->session = 0u;
            server->hello_sent = 0u;
            server->nonce = ms_internal_prng_next_nonzero(&session->prng_state);
            session->stats.slot = 0u;
            session->stats.tick = 0u;
            session->asm_tick = 0u;
            for (i = 0u; i < session->history_count; i++) session->ticks[i] = 0u;
        }
    }
}

MS_API void ms_session_host_publish(MsSession *session, const void *frame)
{
    MsU32 tick, slot, age, key_refresh;
    if (session == NULL || frame == NULL || session->role != MS_ROLE_HOST) return;
    session->pub_active = 0u;
    tick = ++session->stats.tick;
    if (session->stats.count <= 1u) return;

    memcpy(ms_internal_history_at(session, tick), frame, (size_t)session->frame_size);
    session->ticks[tick % session->history_count] = tick;

    for (age = 0u; age < session->history_count; age++) session->group_heads[age] = 0u;
    for (slot = 0u; slot < session->slot_count; slot++) session->group_next[slot] = 0u;

    /* Group active peers by acknowledged baseline so shared baselines pay one scan. */
    for (slot = 1u; slot < session->slot_count; slot++)
    {
        MsPeer *p = &session->peers[slot];
        if (p->sequence == 0u || p->session == 0u) continue;
        if (p->ack == 0u || p->ack >= tick)
        {
            age = 0u;
        }
        else
        {
            age = tick - p->ack;
            if (age >= session->history_count || session->ticks[p->ack % session->history_count] != p->ack)
                age = 0u;
        }
        session->group_next[slot] = session->group_heads[age];
        session->group_heads[age] = slot;
    }

    if (session->group_heads[0] != 0u)
    {
        key_refresh = (session->history_count > 10u) ? (session->history_count - 10u) : (session->history_count / 2u);
        /* history_count >= 2, so every key has at least one publish window. */
        if (session->key_tick == 0u || tick - session->key_tick >= key_refresh)
        {
            MsU32 min_budget;
            session->key_tick = tick;
            session->key_size = ms_frame_encode(&session->codec, session->key_buffer,
                                                session->frame_size + 1u, frame, NULL, session->frame_size);
            session->key_parts = session->key_size > 0u
                                 ? (session->key_size + session->part_payload - 1u) / session->part_payload
                                 : 0u;
            /* Give each peer enough packets per publish to finish before refresh. */
            min_budget = session->key_parts / key_refresh;
            if (session->key_parts % key_refresh != 0u) min_budget++;
            session->key_budget = 24u + session->key_parts / 16u;
            if (session->key_budget < min_budget) session->key_budget = min_budget;
        }
    }

    session->pub_tick = tick;
    session->pub_age = 1u;
    session->pub_slot = 0u;
    session->pub_part = 0u;
    session->pub_delta_bytes = 0u;
    session->pub_delta_parts = 0u;
    session->pub_delta_ready = 0u;
    session->pub_phase_keys = 0u;
    session->pub_key_sent = 0u;
    session->pub_active = 1u;
}

MS_API void ms_session_client_input_queue(MsSession *session, const void *input)
{
    MsPeer *server;
    if (session == NULL || input == NULL || session->role != MS_ROLE_CLIENT) return;
    server = &session->peers[0];
    if (server->session == 0u)
    {
        if (server->hello_sent == 0u || session->now - server->seen >= 0.25)
        {
            ms_internal_ctrl_push(session, &server->address, (MsU32)MS_PKT_HELLO, server->nonce, 0u, 0u);
            server->seen = session->now;
            server->hello_sent = 1u;
        }
        return;
    }
    memcpy(ms_internal_peer_input_at(session, 0u), input, (size_t)session->input_size);
    session->sequence++;
    session->client_input_pending = 1u;
}

MS_API void ms_session_client_disconnect_queue(MsSession *session)
{
    MsPeer *server;
    if (session == NULL || session->role != MS_ROLE_CLIENT || session->stats.slot == 0u) return;
    server = &session->peers[0];
    ms_internal_ctrl_push(session, &server->address, (MsU32)MS_PKT_GOODBYE,
                          server->nonce, server->session, session->stats.slot);
}

static MsU32 ms_internal_build_packet(MsU8 *dst, MsU32 dst_capacity, MsU32 schema_id,
                                      MsU32 kind, MsU32 nonce, MsU32 session_id,
                                      MsU32 slot, MsU32 tick, MsU32 base,
                                      const MsU8 *payload, MsU32 total_length,
                                      MsU32 part, MsU32 part_payload)
{
    MsWireHeader h;
    MsU32 offset = part * part_payload;
    MsU32 chunk = 0u;
    if (total_length > offset)
    {
        chunk = total_length - offset;
        if (chunk > part_payload) chunk = part_payload;
    }
    if (MS_HEADER_BYTES + chunk > dst_capacity) return 0u;

    h.magic = MS_WIRE_MAGIC;
    h.schema = schema_id;
    h.kind = kind;
    h.nonce = nonce;
    h.session = session_id;
    h.slot = slot;
    h.tick = tick;
    h.base = base;
    h.length = total_length;
    h.part = part;
    ms_internal_header_pack(dst, &h);
    if (chunk > 0u && payload != NULL) memcpy(dst + MS_HEADER_BYTES, payload + offset, (size_t)chunk);
    return MS_HEADER_BYTES + chunk;
}

MS_API int ms_session_packet_pop(MsSession *session, MsAddress *to_out,
                                 MsU8 *dst, MsU32 dst_capacity, MsU32 *length_out)
{
    if (session == NULL || to_out == NULL || dst == NULL || length_out == NULL) return 0;
    *length_out = 0u;

    /* 1. Drain control packets (HELLO / WELCOME / FULL / GOODBYE). */
    if (session->ctrl_count > 0u)
    {
        MsCtrlReply entry = session->ctrl_queue[session->ctrl_head];
        MsU32 written = ms_internal_build_packet(dst, dst_capacity, session->schema_id,
                                                 entry.kind, entry.nonce, entry.session,
                                                 entry.slot, 0u, 0u, NULL, 0u, 0u, session->part_payload);
        if (written == 0u) return 0;
        session->ctrl_head = (session->ctrl_head + 1u) % MS_CTRL_QUEUE_CAPACITY;
        session->ctrl_count--;
        *to_out = entry.address;
        *length_out = written;
        return 1;
    }

    /* 2. Client: emit pending INPUT datagram. */
    if (session->role == MS_ROLE_CLIENT)
    {
        MsPeer *server;
        MsU32 written;
        if (session->client_input_pending == 0u) return 0;
        server = &session->peers[0];
        if (server->session == 0u)
        {
            session->client_input_pending = 0u;
            return 0;
        }
        written = ms_internal_build_packet(dst, dst_capacity, session->schema_id,
                                           (MsU32)MS_PKT_INPUT, server->nonce, server->session,
                                           session->stats.slot, session->sequence, session->stats.tick,
                                           ms_internal_peer_input_at_const(session, 0u),
                                           session->input_size, 0u, session->part_payload);
        if (written == 0u) return 0;
        session->client_input_pending = 0u;
        *to_out = server->address;
        *length_out = written;
        return 1;
    }

    /* 3. Host: lazily stream delta and keyframe STATE fragments with zero extra copies. */
    while (session->pub_active != 0u)
    {
        if (session->pub_phase_keys == 0u)
        {
            while (session->pub_age < session->history_count && session->pub_slot == 0u)
            {
                if (session->group_heads[session->pub_age] != 0u)
                {
                    MsU32 base_tick = session->pub_tick - session->pub_age;
                    session->pub_delta_bytes = ms_frame_encode(&session->codec,
                                                               session->scratch_delta,
                                                               session->frame_size + 1u,
                                                               ms_internal_history_at_const(session, session->pub_tick),
                                                               ms_internal_history_at_const(session, base_tick),
                                                               session->frame_size);
                    if (session->pub_delta_bytes > 0u)
                    {
                        session->pub_delta_parts = (session->pub_delta_bytes + session->part_payload - 1u) / session->part_payload;
                        session->pub_slot = session->group_heads[session->pub_age];
                        session->pub_part = 0u;
                        session->pub_delta_ready = 1u;
                        break;
                    }
                }
                session->pub_age++;
            }

            if (session->pub_slot != 0u)
            {
                MsU32 slot = session->pub_slot;
                MsPeer *p = &session->peers[slot];
                if (p->session == 0u)
                {
                    session->pub_slot = session->group_next[slot];
                    session->pub_part = 0u;
                    if (session->pub_slot == 0u) session->pub_age++;
                    continue;
                }
                {
                    MsU32 part = session->pub_part;
                    MsU32 base_tick = session->pub_tick - session->pub_age;
                    MsU32 written = ms_internal_build_packet(dst, dst_capacity, session->schema_id,
                                                             (MsU32)MS_PKT_STATE, p->nonce, p->session,
                                                             slot, session->pub_tick, base_tick,
                                                             session->scratch_delta, session->pub_delta_bytes,
                                                             part, session->part_payload);
                    if (written == 0u) return 0;
                    session->pub_part++;
                    if (session->pub_part >= session->pub_delta_parts)
                    {
                        session->pub_slot = session->group_next[slot];
                        session->pub_part = 0u;
                        if (session->pub_slot == 0u) session->pub_age++;
                    }
                    *to_out = p->address;
                    *length_out = written;
                    return 1;
                }
            }

            /* Transition to keyframe peers (group_heads[0]). */
            session->pub_phase_keys = 1u;
            session->pub_slot = session->group_heads[0];
            session->pub_key_sent = 0u;
        }

        if (session->pub_slot == 0u || session->key_parts == 0u)
        {
            session->pub_active = 0u;
            return 0;
        }

        {
            MsU32 slot = session->pub_slot;
            MsPeer *p = &session->peers[slot];
            MsU32 part, written;
            if (p->session == 0u)
            {
                session->pub_slot = session->group_next[slot];
                session->pub_key_sent = 0u;
                continue;
            }
            if (p->key != session->key_tick)
            {
                p->key = session->key_tick;
                p->cursor = 0u;
            }
            part = p->cursor;
            written = ms_internal_build_packet(dst, dst_capacity, session->schema_id,
                                               (MsU32)MS_PKT_STATE, p->nonce, p->session,
                                               slot, p->key, 0u,
                                               session->key_buffer, session->key_size,
                                               part, session->part_payload);
            if (written == 0u) return 0;
            p->cursor++;
            session->pub_key_sent++;
            if (p->cursor >= session->key_parts)
            {
                p->cursor = 0u;
                session->pub_slot = session->group_next[slot];
                session->pub_key_sent = 0u;
            }
            else if (session->pub_key_sent >= session->key_budget)
            {
                session->pub_slot = session->group_next[slot];
                session->pub_key_sent = 0u;
            }
            *to_out = p->address;
            *length_out = written;
            return 1;
        }
    }

    return 0;
}

MS_API void ms_session_send_account(MsSession *session, MsU32 sent_bytes, int succeeded)
{
    if (session == NULL) return;
    if (succeeded) session->stats.sent_bytes += (MsU64)sent_bytes;
    else session->stats.send_errors++;
}

MS_API MsU32 ms_session_host_input_get(const MsSession *session, MsU32 slot, void *input_out)
{
    const MsPeer *p;
    if (session == NULL || input_out == NULL || session->role != MS_ROLE_HOST ||
        slot == 0u || slot >= session->slot_count)
        return 0u;
    p = &session->peers[slot];
    if (p->sequence == 0u || p->session == 0u) return 0u;
    if (session->now - p->seen > (double)session->input_timeout_seconds)
        memset(input_out, 0, (size_t)session->input_size);
    else
        memcpy(input_out, ms_internal_peer_input_at_const(session, slot), (size_t)session->input_size);
    return p->session;
}

MS_API const void *ms_session_client_frame_latest(const MsSession *session)
{
    if (session == NULL || session->role != MS_ROLE_CLIENT || session->stats.tick == 0u) return NULL;
    return (const void *)ms_internal_history_at_const(session, session->stats.tick);
}

MS_API MsStats ms_session_stats_get(const MsSession *session)
{
    MsStats empty;
    if (session == NULL)
    {
        ms_internal_stats_reset(&empty);
        return empty;
    }
    return session->stats;
}

/* ============================================================================
 * LAYER 3 IMPLEMENTATION: Session Helpers
 * ============================================================================ */

MS_API void ms_edge_stamp_init(MsEdgeStamp *stamp)
{
    stamp->pending_flag = 0u;
    stamp->latest_sequence = 0u;
}

MS_API void ms_edge_stamp_trigger(MsEdgeStamp *stamp)
{
    stamp->pending_flag = 1u;
}

MS_API MsU32 ms_edge_stamp_commit(MsEdgeStamp *stamp, MsU32 current_sequence)
{
    if (stamp->pending_flag != 0u)
    {
        stamp->latest_sequence = current_sequence;
        stamp->pending_flag = 0u;
    }
    return stamp->latest_sequence;
}

MS_API int ms_edge_stamp_is_fresh(MsU32 event_sequence, MsU32 processed_sequence, MsU32 command_sequence)
{
    return event_sequence > processed_sequence && event_sequence <= command_sequence;
}

MS_API void ms_input_ring_init(MsInputRing *ring, void *entries, MsU32 capacity, MsU32 entry_size)
{
    ring->entries = (MsU8 *)entries;
    ring->capacity = capacity;
    ring->entry_size = entry_size;
    ring->latest_sequence = 0u;
}

MS_API void ms_input_ring_reset(MsInputRing *ring)
{
    ring->latest_sequence = 0u;
}

MS_API MsU32 ms_input_ring_push(MsInputRing *ring, const void *entry)
{
    MsU32 slot;
    if (ring == NULL || ring->entries == NULL || entry == NULL || ring->capacity == 0u || ring->entry_size == 0u)
        return 0u;
    ring->latest_sequence++;
    slot = ring->latest_sequence % ring->capacity;
    memcpy(ring->entries + (MsU64)slot * (MsU64)ring->entry_size, entry, (size_t)ring->entry_size);
    return ring->latest_sequence;
}

MS_API const void *ms_input_ring_get(const MsInputRing *ring, MsU32 sequence)
{
    MsU32 slot;
    if (ring == NULL || ring->entries == NULL || ring->capacity == 0u || sequence == 0u) return NULL;
    if (sequence > ring->latest_sequence) return NULL;
    if (ring->latest_sequence - sequence >= ring->capacity) return NULL;
    slot = sequence % ring->capacity;
    return (const void *)(ring->entries + (MsU64)slot * (MsU64)ring->entry_size);
}

MS_API int ms_input_ring_replay_range(const MsInputRing *ring, MsU32 acknowledged_sequence,
                                      MsU32 *first_sequence_out, MsU32 *end_sequence_out)
{
    if (ring == NULL || first_sequence_out == NULL || end_sequence_out == NULL) return 0;
    *first_sequence_out = 0u;
    *end_sequence_out = 0u;
    if (acknowledged_sequence > ring->latest_sequence) return 0;
    if (ring->latest_sequence - acknowledged_sequence >= ring->capacity) return 0;
    *first_sequence_out = acknowledged_sequence + 1u;
    *end_sequence_out = ring->latest_sequence + 1u;
    return 1;
}

MS_API void ms_slot_table_init(MsSlotTable *table, MsU32 *transport_sessions,
                               MsU32 *entity_ids, MsU32 slot_count, MsU32 first_entity_id)
{
    MsU32 i;
    table->transport_sessions = transport_sessions;
    table->entity_ids = entity_ids;
    table->slot_count = slot_count;
    table->next_entity_id = first_entity_id != 0u ? first_entity_id : 1u;
    for (i = 0u; i < slot_count; i++)
    {
        transport_sessions[i] = 0u;
        entity_ids[i] = 0u;
    }
}

MS_API MsSlotEvent ms_slot_table_sync(MsSlotTable *table, MsU32 slot, MsU32 transport_session_id,
                                      MsU32 *entity_id_out)
{
    MsU32 prev;
    if (table == NULL || slot >= table->slot_count)
    {
        if (entity_id_out != NULL) *entity_id_out = 0u;
        return MS_SLOT_VACANT;
    }
    prev = table->transport_sessions[slot];
    if (prev == transport_session_id)
    {
        if (entity_id_out != NULL) *entity_id_out = table->entity_ids[slot];
        return transport_session_id != 0u ? MS_SLOT_ACTIVE : MS_SLOT_VACANT;
    }
    table->transport_sessions[slot] = transport_session_id;
    if (transport_session_id == 0u)
    {
        table->entity_ids[slot] = 0u;
        if (entity_id_out != NULL) *entity_id_out = 0u;
        return MS_SLOT_LEFT;
    }
    if (table->next_entity_id == 0u) table->next_entity_id = 1u;
    table->entity_ids[slot] = table->next_entity_id++;
    if (entity_id_out != NULL) *entity_id_out = table->entity_ids[slot];
    return prev != 0u ? MS_SLOT_REPLACED : MS_SLOT_JOINED;
}

MS_API void ms_interp_clock_init(MsInterpClock *clock, MsF32 snapshot_hz)
{
    clock->blend = 1.0f;
    clock->rate_hz = snapshot_hz > 0.0f ? snapshot_hz : 60.0f;
}

MS_API void ms_interp_clock_reset(MsInterpClock *clock)
{
    clock->blend = 0.0f;
}

MS_API MsF32 ms_interp_clock_advance(MsInterpClock *clock, MsF32 delta_seconds)
{
    if (delta_seconds > 0.0f) clock->blend += delta_seconds * clock->rate_hz;
    if (clock->blend > 1.0f) clock->blend = 1.0f;
    if (clock->blend < 0.0f) clock->blend = 0.0f;
    return clock->blend;
}

MS_API MsF32 ms_interp_f32(MsF32 previous, MsF32 current, MsF32 blend, MsF32 snap_distance)
{
    MsF32 delta = current - previous;
    MsF32 abs_delta = delta < 0.0f ? -delta : delta;
    if (snap_distance > 0.0f && abs_delta >= snap_distance) return current;
    return previous + delta * blend;
}

MS_API void ms_rate_meter_init(MsRateMeter *meter)
{
    meter->last_time = 0.0;
    meter->last_bytes = 0u;
    meter->kilobytes_per_second = 0.0f;
}

MS_API MsF32 ms_rate_meter_update(MsRateMeter *meter, MsU64 total_bytes, double now_seconds)
{
    double elapsed = now_seconds - meter->last_time;
    if (elapsed >= 1.0)
    {
        MsU64 delta = total_bytes >= meter->last_bytes ? total_bytes - meter->last_bytes : 0u;
        meter->kilobytes_per_second = (MsF32)((double)delta / elapsed / 1000.0);
        meter->last_bytes = total_bytes;
        meter->last_time = now_seconds;
    }
    return meter->kilobytes_per_second;
}

/* ============================================================================
 * LAYER 4A IMPLEMENTATION: Nonblocking IPv4 UDP Wrapper
 * ============================================================================ */

#if defined(MARSHAL_STREAM_USE_UDP)

struct MsStream {
#if defined(_WIN32)
    SOCKET     fd;
#else
    int        fd;
#endif
    MsSession *session;
};

static MsU64 ms_internal_platform_entropy(void)
{
    MsU64 seed = 0u;
#if !defined(_WIN32)
    FILE *f = fopen("/dev/urandom", "rb");
    if (f != NULL)
    {
        if (fread(&seed, sizeof seed, 1u, f) != 1u) seed = 0u;
        fclose(f);
    }
#endif
    if (seed == 0u)
    {
        MsU64 t = (MsU64)time(NULL);
        MsU64 c = (MsU64)clock();
        seed = (t << 32) ^ (c * 2654435761u) ^ (MsU64)0x9e3779b9UL;
        if (seed == 0u) seed = 1u;
    }
    return seed;
}

static void ms_internal_sockaddr_to_ms(MsAddress *dst, const struct sockaddr_in *src)
{
    const MsU8 *raw = (const MsU8 *)&src->sin_addr.s_addr;
    ms_address_init(dst);
    dst->family = (MsU8)MS_ADDR_IPV4;
    dst->length = 4u;
    dst->bytes[0] = raw[0];
    dst->bytes[1] = raw[1];
    dst->bytes[2] = raw[2];
    dst->bytes[3] = raw[3];
    dst->port = (MsU16)ntohs(src->sin_port);
}

static void ms_internal_ms_to_sockaddr(struct sockaddr_in *dst, const MsAddress *src)
{
    memset(dst, 0, sizeof *dst);
    dst->sin_family = AF_INET;
    dst->sin_port = htons(src->port);
    memcpy(&dst->sin_addr.s_addr, src->bytes, 4u);
}

static void ms_internal_udp_flush(MsStream *stream)
{
    MsAddress to;
    MsU8 packet[MS_DATAGRAM];
    MsU32 length = 0u;
    while (ms_session_packet_pop(stream->session, &to, packet, (MsU32)sizeof packet, &length))
    {
        struct sockaddr_in target;
        int sent;
        ms_internal_ms_to_sockaddr(&target, &to);
#if defined(_WIN32)
        sent = sendto(stream->fd, (const char *)packet, (int)length, 0,
                      (const struct sockaddr *)&target, (int)sizeof target);
#else
        sent = (int)sendto(stream->fd, (const void *)packet, (size_t)length, 0,
                           (const struct sockaddr *)&target, (socklen_t)sizeof target);
#endif
        ms_session_send_account(stream->session, length, sent >= 0);
    }
}

MS_API MsStream *ms_open(const char *address, MsU16 port, MsU32 schema,
                         MsU32 frame_size, MsU32 input_size, MsU32 slots)
{
    MsSessionConfig cfg;
    MsU64 session_bytes, total_bytes;
    MsU8 *block;
    MsStream *s;
    struct sockaddr_in local;
    int rcvbuf = 2 * 1024 * 1024;
    MsAddress server_addr;

    if (address != NULL && port == 0u)
    {
        errno = EINVAL;
        return NULL;
    }

    ms_session_config_init(&cfg);
    cfg.role = (address == NULL) ? MS_ROLE_HOST : MS_ROLE_CLIENT;
    cfg.schema_id = schema;
    cfg.frame_size = frame_size;
    cfg.input_size = input_size;
    cfg.slot_count = slots;
    cfg.random_seed = ms_internal_platform_entropy();

    session_bytes = ms_session_memory_size(&cfg);
    if (session_bytes == 0u)
    {
        errno = EINVAL;
        return NULL;
    }

    total_bytes = ms_internal_align_up_u64((MsU64)sizeof *s, 16u) + session_bytes;
    block = (MsU8 *)malloc((size_t)total_bytes);
    if (block == NULL) return NULL;

    s = (MsStream *)(void *)block;
    s->session = NULL;
#if defined(_WIN32)
    s->fd = INVALID_SOCKET;
#else
    s->fd = -1;
#endif

    if (cfg.role == MS_ROLE_CLIENT)
    {
        struct in_addr parsed;
        const MsU8 *raw;
        if (inet_pton(AF_INET, address, &parsed) != 1)
        {
            free(block);
            errno = EINVAL;
            return NULL;
        }
        raw = (const MsU8 *)&parsed.s_addr;
        server_addr = ms_address_ipv4_make(raw[0], raw[1], raw[2], raw[3], port);
    }

    s->fd = socket(AF_INET, SOCK_DGRAM, 0);
#if defined(_WIN32)
    if (s->fd == INVALID_SOCKET)
    {
        free(block);
        return NULL;
    }
    {
        u_long nonblock = 1;
        ioctlsocket(s->fd, FIONBIO, &nonblock);
    }
#else
    if (s->fd < 0)
    {
        int err = errno;
        free(block);
        errno = err;
        return NULL;
    }
    {
        int flags = fcntl(s->fd, F_GETFL, 0);
        if (flags >= 0) (void)fcntl(s->fd, F_SETFL, flags | O_NONBLOCK);
        (void)fcntl(s->fd, F_SETFD, FD_CLOEXEC);
    }
#endif

#if defined(_WIN32)
    (void)setsockopt(s->fd, SOL_SOCKET, SO_RCVBUF, (const char *)&rcvbuf, (int)sizeof rcvbuf);
#else
    (void)setsockopt(s->fd, SOL_SOCKET, SO_RCVBUF, (const void *)&rcvbuf, (socklen_t)sizeof rcvbuf);
#endif

    memset(&local, 0, sizeof local);
    local.sin_family = AF_INET;
    if (cfg.role == MS_ROLE_HOST)
    {
#ifdef MS_LOOPBACK_HOST
        /* Web gateway build: never expose the LAN protocol to the Internet. */
        local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
#endif
        local.sin_port = htons(port);
    }

    if (bind(s->fd, (struct sockaddr *)&local, (socklen_t)sizeof local) < 0)
    {
        int err = errno;
#if defined(_WIN32)
        closesocket(s->fd);
#else
        close(s->fd);
#endif
        free(block);
        errno = err;
        return NULL;
    }

    s->session = ms_session_init(block + ms_internal_align_up_u64((MsU64)sizeof *s, 16u), session_bytes, &cfg);
    if (s->session == NULL)
    {
#if defined(_WIN32)
        closesocket(s->fd);
#else
        close(s->fd);
#endif
        free(block);
        errno = ENOMEM;
        return NULL;
    }

    if (cfg.role == MS_ROLE_CLIENT) ms_session_client_server_set(s->session, &server_addr);
    return s;
}

MS_API int ms_compatible(const MsStream *stream, MsU32 schema, MsU32 frame_size, MsU32 input_size)
{
    if (stream == NULL) return 0;
    return ms_session_is_compatible(stream->session, schema, frame_size, input_size);
}

MS_API MsU16 ms_port(const MsStream *stream)
{
    struct sockaddr_in local;
    socklen_t len = (socklen_t)sizeof local;
    if (stream == NULL) return 0u;
    if (getsockname(stream->fd, (struct sockaddr *)&local, &len) != 0) return 0u;
    return (MsU16)ntohs(local.sin_port);
}

MS_API void ms_poll(MsStream *stream, double now)
{
    MsU8 packet[MS_DATAGRAM + 1u];
    MsU32 i;
    if (stream == NULL) return;
    for (i = 0u; i < 2048u; i++)
    {
        struct sockaddr_in address;
        socklen_t len = (socklen_t)sizeof address;
        MsAddress from;
#if defined(_WIN32)
        int n = recvfrom(stream->fd, (char *)packet, (int)sizeof packet, 0,
                         (struct sockaddr *)&address, &len);
#else
        int n = (int)recvfrom(stream->fd, (void *)packet, sizeof packet, 0,
                              (struct sockaddr *)&address, &len);
#endif
        if (n < 0) break;
        ms_internal_sockaddr_to_ms(&from, &address);
        (void)ms_session_packet_receive(stream->session, &from, packet, (MsU32)n, now);
    }
    ms_session_time_advance(stream->session, now);
    ms_internal_udp_flush(stream);
}

MS_API MsStats ms_stats(const MsStream *stream)
{
    return ms_session_stats_get(stream != NULL ? stream->session : NULL);
}

MS_API MsU32 ms_input(const MsStream *stream, MsU32 slot, void *out)
{
    if (stream == NULL) return 0u;
    return ms_session_host_input_get(stream->session, slot, out);
}

MS_API void ms_publish(MsStream *stream, const void *frame)
{
    if (stream == NULL) return;
    ms_session_host_publish(stream->session, frame);
    ms_internal_udp_flush(stream);
}

MS_API void ms_send(MsStream *stream, const void *input)
{
    if (stream == NULL) return;
    ms_session_client_input_queue(stream->session, input);
    ms_internal_udp_flush(stream);
}

MS_API const void *ms_latest(const MsStream *stream)
{
    if (stream == NULL) return NULL;
    return ms_session_client_frame_latest(stream->session);
}

MS_API MsSession *ms_stream_session_get(MsStream *stream)
{
    if (stream == NULL) return NULL;
    return stream->session;
}

MS_API void ms_close(MsStream *stream)
{
    if (stream == NULL) return;
    ms_session_client_disconnect_queue(stream->session);
    ms_internal_udp_flush(stream);
    ms_session_destroy(stream->session);
#if defined(_WIN32)
    if (stream->fd != INVALID_SOCKET) closesocket(stream->fd);
#else
    if (stream->fd >= 0) close(stream->fd);
#endif
    free(stream);
}

#endif /* MARSHAL_STREAM_USE_UDP */

/* ============================================================================
 * LAYER 4B IMPLEMENTATION: Marshal Schema Hash, Layout Verify & Config Sync
 * ============================================================================ */

#if defined(MARSHAL_STREAM_USE_MARSHAL)

static MsU32 ms_internal_fnv1a_u32(MsU32 hash, const MsU8 *bytes, MsU32 length)
{
    MsU32 i;
    for (i = 0u; i < length; i++)
        hash = (hash ^ (MsU32)bytes[i]) * 16777619u;
    return hash;
}

MS_API MsU32 ms_marshal_schema_hash(const char *tag, const MsMarshalField *fields,
                                    MsU32 field_count, MsU32 struct_size)
{
    MsU32 hash = 2166136261u;
    MsU8 word[4];
    MsU32 i;
    if (tag != NULL)
        hash = ms_internal_fnv1a_u32(hash, (const MsU8 *)tag, (MsU32)strlen(tag));
    ms_internal_u32_write_le(word, struct_size);
    hash = ms_internal_fnv1a_u32(hash, word, 4u);
    ms_internal_u32_write_le(word, field_count);
    hash = ms_internal_fnv1a_u32(hash, word, 4u);
    for (i = 0u; i < field_count; i++)
    {
        const MsMarshalField *f = &fields[i];
        if (f->name != NULL)
            hash = ms_internal_fnv1a_u32(hash, (const MsU8 *)f->name, (MsU32)strlen(f->name));
        ms_internal_u32_write_le(word, (MsU32)f->type);
        hash = ms_internal_fnv1a_u32(hash, word, 4u);
        ms_internal_u32_write_le(word, f->vector_count);
        hash = ms_internal_fnv1a_u32(hash, word, 4u);
        ms_internal_u32_write_le(word, (MsU32)f->byte_offset);
        hash = ms_internal_fnv1a_u32(hash, word, 4u);
    }
    return hash != 0u ? hash : 1u;
}

static MsU32 ms_internal_marshal_type_byte_size(MarshalTypeID type)
{
    switch (type)
    {
        case MARSHAL_TYPE_BOOLEAN:
        case MARSHAL_TYPE_INT8:
        case MARSHAL_TYPE_UINT8:  return 1u;
        case MARSHAL_TYPE_INT16:
        case MARSHAL_TYPE_UINT16: return 2u;
        case MARSHAL_TYPE_INT32:
        case MARSHAL_TYPE_UINT32:
        case MARSHAL_TYPE_REAL32: return 4u;
        case MARSHAL_TYPE_INT64:
        case MARSHAL_TYPE_UINT64:
        case MARSHAL_TYPE_REAL64: return 8u;
        default:                  return 0u;
    }
}

/* Uses marshal_struct_get + marshal_struct_members to avoid lookup_by_name's NULL aliasing bug. */
MS_API int ms_marshal_struct_verify(MarshalHandleHeader *handle, MarshalTypeID type_id,
                                    const MsMarshalField *fields, MsU32 field_count)
{
    uint member_count = 0u;
    MarshalStructMembersHandle member_handle = NULL;
    MsU32 i;
    size_t running_offset = 0u;
    if (handle == NULL || fields == NULL || !MARSHAL_TYPE_IS_STRUCT(type_id)) return 0;
    if (!marshal_struct_get(handle, type_id, NULL, NULL, NULL, NULL, &member_count, &member_handle))
        return 0;
    if (member_handle == NULL || (MsU32)member_count != field_count) return 0;

    for (i = 0u; i < field_count; i++)
    {
        MarshalStructMember actual;
        MsU32 elem_size;
        const MsMarshalField *expected = &fields[i];
        marshal_struct_members(member_handle, &actual, 1u, (uint)i);
        if (actual.name == NULL || expected->name == NULL) return 0;
        if (strcmp(actual.name, expected->name) != 0) return 0;
        if (actual.type != expected->type) return 0;
        if ((MsU32)actual.vector != expected->vector_count) return 0;
        if (running_offset != expected->byte_offset) return 0;
        elem_size = ms_internal_marshal_type_byte_size(actual.type);
        if (elem_size == 0u) return 0;
        running_offset += (size_t)elem_size * (size_t)actual.vector;
    }
    return 1;
}

MS_API int ms_marshal_pointer_set(MarshalHandleHeader *handle, const char *name,
                                  MarshalTypeID pointer_type, MarshalAllocationID allocation_id)
{
    MarshalStructMember member;
    MarshalAccessReturnCode code;
    if (handle == NULL || name == NULL) return 0;
    member.type = pointer_type;
    member.has_range = FALSE;
    member.has_default = FALSE;
    member.unit = MARSHAL_MEMBER_UNIT_NONE;
    member.vector = 1u;
    member.name = (char *)name;
    member.comment = NULL;
    code = marshal_member_access_pointer(handle, (char *)name, MARSHAL_ALLOCATION_ROOT_ID, 0u,
                                         pointer_type, &allocation_id, TRUE, &member);
    return code == MARSHAL_ARC_SUCCESS || code == MARSHAL_ARC_SUCCESS_CREATED;
}

MS_API MsU32 ms_marshal_config_pack(MarshalHandleHeader *handle, const MsMarshalField *fields,
                                    MsU32 field_count, void *dst, MsU32 dst_size)
{
    MsU8 *out = (MsU8 *)dst;
    MsU32 written = 0u;
    MsU32 i;
    MarshalAccessReturnCode err;
    if (handle == NULL || fields == NULL || out == NULL) return 0u;
    for (i = 0u; i < field_count; i++)
    {
        const MsMarshalField *f = &fields[i];
        MsU32 bits = 0u;
        if (f->name == NULL || f->vector_count != 1u) return 0u;
        if (dst_size < written || dst_size - written < 4u) return 0u;
        switch (f->type)
        {
            case MARSHAL_TYPE_REAL32:
            {
                MsF32 v = (MsF32)marshal_real32_root_get(handle, (char *)f->name, 0.0f, &err);
                if (err != MARSHAL_ARC_SUCCESS) return 0u;
                memcpy(&bits, &v, 4u);
            } break;
            case MARSHAL_TYPE_INT32:
            {
                MsS32 v = (MsS32)marshal_int32_root_get(handle, (char *)f->name, 0, &err);
                if (err != MARSHAL_ARC_SUCCESS) return 0u;
                bits = (MsU32)v;
            } break;
            case MARSHAL_TYPE_UINT32:
            {
                bits = (MsU32)marshal_uint32_root_get(handle, (char *)f->name, 0u, &err);
                if (err != MARSHAL_ARC_SUCCESS) return 0u;
            } break;
            case MARSHAL_TYPE_BOOLEAN:
            {
                bits = marshal_boolean_root_get(handle, (char *)f->name, FALSE, &err) ? 1u : 0u;
                if (err != MARSHAL_ARC_SUCCESS) return 0u;
            } break;
            default:
                return 0u;
        }
        ms_internal_u32_write_le(out + written, bits);
        written += 4u;
    }
    return written;
}

MS_API int ms_marshal_config_unpack(MarshalHandleHeader *handle, const MsMarshalField *fields,
                                    MsU32 field_count, const void *src, MsU32 src_size)
{
    const MsU8 *in = (const MsU8 *)src;
    MsU32 offset = 0u;
    MsU32 i;
    if (handle == NULL || fields == NULL || in == NULL) return 0;
    if ((MsU64)field_count * 4u != (MsU64)src_size) return 0;
    for (i = 0u; i < field_count; i++)
    {
        const MsMarshalField *f = &fields[i];
        MsU32 bits;
        if (f->name == NULL || f->vector_count != 1u) return 0;
        bits = ms_internal_u32_read_le(in + offset);
        offset += 4u;
        switch (f->type)
        {
            case MARSHAL_TYPE_REAL32:
            {
                MsF32 v;
                memcpy(&v, &bits, 4u);
                marshal_real32_root_set(handle, (char *)f->name, v);
            } break;
            case MARSHAL_TYPE_INT32:
                marshal_int32_root_set(handle, (char *)f->name, (int32)(MsS32)bits);
                break;
            case MARSHAL_TYPE_UINT32:
                marshal_uint32_root_set(handle, (char *)f->name, (uint32)bits);
                break;
            case MARSHAL_TYPE_BOOLEAN:
                marshal_boolean_root_set(handle, (char *)f->name, bits != 0u ? TRUE : FALSE);
                break;
            default:
                return 0;
        }
    }
    return 1;
}

#if defined(MARSHAL_STREAM_USE_RAYLIB_UI)

static const char *const ms_internal_network_members[4] = {
    "predict_moves",
    "smooth_guests",
    "player_tags",
    "show_chat"
};

MS_API void ms_marshal_ui_ensure_network_members(MarshalHandleHeader *handle)
{
    static const char *const comments[4] = {
        "Predict local movement while connected to a host",
        "Interpolate other players on a guest",
        "Show player numbers above remote players",
        "Show multiplayer chat lines"
    };
    MarshalAccessReturnCode err;
    MsU32 i;
    boolean def = TRUE;
    if (handle == NULL) return;
    for (i = 0u; i < 4u; i++)
    {
        marshal_boolean_root_get(handle, (char *)ms_internal_network_members[i], TRUE, &err);
        if (err == MARSHAL_ARC_ERROR_NO_SUCH_STRUCT_MEMBER)
        {
            marshal_boolean_root_set_create_detailed(handle, (char *)ms_internal_network_members[i],
                                                     TRUE, MARSHAL_MEMBER_UNIT_NONE,
                                                     (char *)comments[i], &def);
        }
    }
}

MS_API MarshalUiContextGroup ms_marshal_ui_network_group(void)
{
    MarshalUiContextGroup group;
    group.label = "NETWORK";
    group.members = ms_internal_network_members;
    group.member_count = 4;
    return group;
}

#endif /* MARSHAL_STREAM_USE_RAYLIB_UI */
#endif /* MARSHAL_STREAM_USE_MARSHAL */

#endif /* MARSHAL_STREAM_IMPLEMENTATION_GUARD */
#endif /* MARSHAL_STREAM_IMPLEMENTATION */
