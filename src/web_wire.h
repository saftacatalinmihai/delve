/* Shared wire codec for Delve's browser WebSocket gateway and WASM client.
   Spatial 32x32 chunk terrain (4-bit tile RLE + 4-byte incremental tile edits)
   and byte-transposed SoA entity/guest replication with selective bounded LZ4.
   Every read and write is strictly bounds-checked with zero heap allocations. */
#ifndef DELVE_WEB_WIRE_H
#define DELVE_WEB_WIRE_H

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define WW_CHUNK_SHIFT      5u
#define WW_CHUNK_SIZE       (1u << WW_CHUNK_SHIFT) /* 32 tiles */
#define WW_CHUNK_COLS       ((WORLD_WIDTH + WW_CHUNK_SIZE - 1u) / WW_CHUNK_SIZE)   /* 25 */
#define WW_CHUNK_ROWS       ((WORLD_HEIGHT + WW_CHUNK_SIZE - 1u) / WW_CHUNK_SIZE)  /* 13 */
#define WW_CHUNK_COUNT      (WW_CHUNK_COLS * WW_CHUNK_ROWS)                        /* 325 */

/* 5x5 chunk AOI: >= 64 tiles horizontally and vertically beyond any player
   position in the center chunk (covers 1920x1080 even at minimum 1.0x zoom). */
#define WW_AOI_RX           2
#define WW_AOI_RY           2

#define WW_HEADER_BYTES     16u
#define WW_PACKET_MAX       98304u
#define WW_ENTITY_BLOB_MAX  24576u
#define WW_CHUNK_RLE_MAX    1056u
#define WW_COMPRESS_MIN     384u

/* Header flags */
#define WW_FLAG_RESET       (1u << 0) /* join or floor epoch change: clears tiles, carries surface_y */
#define WW_FLAG_GLOBALS     (1u << 1) /* global progression/config block included */
#define WW_FLAG_ENT_LZ4     (1u << 2) /* entity+guest SoA blob is LZ4-compressed */
#define WW_FLAG_FULL_WORLD  (1u << 3) /* full-world snapshot (export / no-spatial mode) */

/* Remote guest flag bits */
#define WW_GF_ON_GROUND     (1u << 0)
#define WW_GF_FACING_LEFT   (1u << 1)
#define WW_GF_INVULN        (1u << 2)
#define WW_GF_SWINGING      (1u << 3)

/* Runtime wire mode flags (server-side toggles for independent measurement) */
#define ROOM_WIRE_SPATIAL   (1u << 0)
#define ROOM_WIRE_COMPRESS  (1u << 1)
#define ROOM_WIRE_DEFAULT   (ROOM_WIRE_SPATIAL | ROOM_WIRE_COMPRESS)

#define WW_TWO_PI           6.28318530718f
#define WW_PI               3.14159265359f

typedef struct {
    uint8 *data;
    uint32 cap;
    uint32 pos;
    int overflow;
} WwWriter;

typedef struct {
    const uint8 *data;
    uint32 len;
    uint32 pos;
    int error;
} WwReader;

static void ww_writer_init(WwWriter *w, uint8 *data, uint32 cap)
{
    w->data = data;
    w->cap = cap;
    w->pos = 0u;
    w->overflow = 0;
}

static void ww_reader_init(WwReader *r, const uint8 *data, uint32 len)
{
    r->data = data;
    r->len = len;
    r->pos = 0u;
    r->error = 0;
}

static void ww_put_u8(WwWriter *w, uint8 v)
{
    if (w->overflow || w->pos + 1u > w->cap) { w->overflow = 1; return; }
    w->data[w->pos++] = v;
}

static void ww_put_u16(WwWriter *w, uint16 v)
{
    if (w->overflow || w->pos + 2u > w->cap) { w->overflow = 1; return; }
    w->data[w->pos++] = (uint8)(v & 0xFFu);
    w->data[w->pos++] = (uint8)((v >> 8) & 0xFFu);
}

static void ww_put_i16(WwWriter *w, int16 v)
{
    ww_put_u16(w, (uint16)v);
}

static void ww_put_u32(WwWriter *w, uint32 v)
{
    if (w->overflow || w->pos + 4u > w->cap) { w->overflow = 1; return; }
    w->data[w->pos++] = (uint8)(v & 0xFFu);
    w->data[w->pos++] = (uint8)((v >> 8) & 0xFFu);
    w->data[w->pos++] = (uint8)((v >> 16) & 0xFFu);
    w->data[w->pos++] = (uint8)((v >> 24) & 0xFFu);
}

static void ww_put_i32(WwWriter *w, int32 v)
{
    ww_put_u32(w, (uint32)v);
}

static void ww_put_f32(WwWriter *w, float v)
{
    uint32 bits = 0u;
    memcpy(&bits, &v, sizeof bits);
    ww_put_u32(w, bits);
}

static void ww_put_bytes(WwWriter *w, const uint8 *src, uint32 n)
{
    if (w->overflow || n > w->cap - w->pos) { w->overflow = 1; return; }
    if (n) memcpy(w->data + w->pos, src, n);
    w->pos += n;
}

static uint8 ww_get_u8(WwReader *r)
{
    if (r->error || r->pos + 1u > r->len) { r->error = 1; return 0u; }
    return r->data[r->pos++];
}

static uint16 ww_get_u16(WwReader *r)
{
    uint16 v;
    if (r->error || r->pos + 2u > r->len) { r->error = 1; return 0u; }
    v = (uint16)r->data[r->pos] | (uint16)((uint16)r->data[r->pos + 1u] << 8);
    r->pos += 2u;
    return v;
}

static int16 ww_get_i16(WwReader *r)
{
    return (int16)ww_get_u16(r);
}

static uint32 ww_get_u32(WwReader *r)
{
    uint32 v;
    if (r->error || r->pos + 4u > r->len) { r->error = 1; return 0u; }
    v = (uint32)r->data[r->pos]
      | ((uint32)r->data[r->pos + 1u] << 8)
      | ((uint32)r->data[r->pos + 2u] << 16)
      | ((uint32)r->data[r->pos + 3u] << 24);
    r->pos += 4u;
    return v;
}

static int32 ww_get_i32(WwReader *r)
{
    return (int32)ww_get_u32(r);
}

static float ww_get_f32(WwReader *r)
{
    uint32 bits = ww_get_u32(r);
    float v = 0.0f;
    memcpy(&v, &bits, sizeof v);
    return v;
}

static uint32 ww_chunk_index(int32 tx, int32 ty)
{
    int32 cx = tx >> (int32)WW_CHUNK_SHIFT;
    int32 cy = ty >> (int32)WW_CHUNK_SHIFT;
    if (cx < 0) cx = 0;
    if (cx >= (int32)WW_CHUNK_COLS) cx = (int32)WW_CHUNK_COLS - 1;
    if (cy < 0) cy = 0;
    if (cy >= (int32)WW_CHUNK_ROWS) cy = (int32)WW_CHUNK_ROWS - 1;
    return (uint32)cy * WW_CHUNK_COLS + (uint32)cx;
}

/* Quantization helpers: 1/32 tile = 0.5 px precision, 1/16 tile/s velocity. */
static uint16 ww_quant_x(float x)
{
    float scaled = floorf((x + 2.0f) * 32.0f + 0.5f);
    if (!isfinite(scaled) || scaled < 0.0f) return 0u;
    if (scaled > 65535.0f) return 65535u;
    return (uint16)scaled;
}

static float ww_dequant_x(uint16 q)
{
    return (float)q * (1.0f / 32.0f) - 2.0f;
}

static int16 ww_quant_y(float y)
{
    float scaled = floorf(y * 32.0f + 0.5f);
    if (!isfinite(scaled)) return 0;
    if (scaled < -32768.0f) return -32768;
    if (scaled > 32767.0f) return 32767;
    return (int16)scaled;
}

static float ww_dequant_y(int16 q)
{
    return (float)q * (1.0f / 32.0f);
}

static int16 ww_quant_vel(float v)
{
    float scaled = floorf(v * 16.0f + 0.5f);
    if (!isfinite(scaled)) return 0;
    if (scaled < -32768.0f) return -32768;
    if (scaled > 32767.0f) return 32767;
    return (int16)scaled;
}

static float ww_dequant_vel(int16 q)
{
    return (float)q * (1.0f / 16.0f);
}

static uint8 ww_quant_angle_2pi(float angle)
{
    float wrapped;
    if (!isfinite(angle)) return 0u;
    wrapped = fmodf(angle, WW_TWO_PI);
    if (wrapped < 0.0f) wrapped += WW_TWO_PI;
    return (uint8)((uint32)(wrapped * (256.0f / WW_TWO_PI)) & 0xFFu);
}

static float ww_dequant_angle_2pi(uint8 q)
{
    return (float)q * (WW_TWO_PI / 256.0f);
}

static uint8 ww_quant_swing_angle(float angle)
{
    float t;
    if (!isfinite(angle)) return 128u;
    t = (angle + WW_PI) * (255.0f / WW_TWO_PI);
    if (t < 0.0f) t = 0.0f;
    if (t > 255.0f) t = 255.0f;
    return (uint8)(t + 0.5f);
}

static float ww_dequant_swing_angle(uint8 q)
{
    return (float)q * (WW_TWO_PI / 255.0f) - WW_PI;
}

static int8 ww_quant_i8(float v, float scale)
{
    float s = floorf(v * scale + 0.5f);
    if (!isfinite(s)) return 0;
    if (s < -127.0f) return -127;
    if (s > 127.0f) return 127;
    return (int8)s;
}

static uint8 ww_quant_u8(float v, float scale)
{
    float s = floorf(v * scale + 0.5f);
    if (!isfinite(s) || s <= 0.0f) return 0u;
    if (s >= 255.0f) return 255u;
    return (uint8)s;
}

/* ---- 4-bit tile RLE (zero-dependency, beats Zstd-1 on Delve terrain) ----
   Byte layout:
     tag = b >> 4, kind = b & 0x0F (0..TK_COUNT-1)
     tag 0..13 : run length = tag + 1 (1..14)
     tag 14    : run length = next_u8 + 15 (15..270)
     tag 15    : run length = next_u16_le (271..65535) */
static uint32 ww_rle_encode_chunk(uint8 *dst, uint32 cap, const uint8 tiles[WORLD_HEIGHT][WORLD_WIDTH], uint32 chunk_id)
{
    uint32 cx = chunk_id % WW_CHUNK_COLS;
    uint32 cy = chunk_id / WW_CHUNK_COLS;
    uint32 x0 = cx * WW_CHUNK_SIZE;
    uint32 y0 = cy * WW_CHUNK_SIZE;
    uint32 x1 = x0 + WW_CHUNK_SIZE;
    uint32 y1 = y0 + WW_CHUNK_SIZE;
    uint8 linear[WW_CHUNK_SIZE * WW_CHUNK_SIZE];
    uint32 n = 0u, i = 0u, out = 0u, tx, ty;

    if (chunk_id >= WW_CHUNK_COUNT) return 0u;
    if (x1 > (uint32)WORLD_WIDTH) x1 = (uint32)WORLD_WIDTH;
    if (y1 > (uint32)WORLD_HEIGHT) y1 = (uint32)WORLD_HEIGHT;
    for (ty = y0; ty < y1; ty++)
    {
        for (tx = x0; tx < x1; tx++)
            linear[n++] = tiles[ty][tx] & 0x0Fu;
    }
    while (i < n)
    {
        uint8 v = linear[i];
        uint32 run = 1u;
        while (i + run < n && linear[i + run] == v && run < 65535u) run++;
        if (run <= 14u)
        {
            if (out + 1u > cap) return 0u;
            dst[out++] = (uint8)(((run - 1u) << 4) | v);
        }
        else if (run <= 270u)
        {
            if (out + 2u > cap) return 0u;
            dst[out++] = (uint8)((14u << 4) | v);
            dst[out++] = (uint8)(run - 15u);
        }
        else
        {
            if (out + 3u > cap) return 0u;
            dst[out++] = (uint8)((15u << 4) | v);
            dst[out++] = (uint8)(run & 0xFFu);
            dst[out++] = (uint8)((run >> 8) & 0xFFu);
        }
        i += run;
    }
    return out;
}

static int ww_rle_decode_chunk(uint8 tiles[WORLD_HEIGHT][WORLD_WIDTH], uint32 chunk_id,
                               const uint8 *src, uint32 src_len)
{
    uint32 cx = chunk_id % WW_CHUNK_COLS;
    uint32 cy = chunk_id / WW_CHUNK_COLS;
    uint32 x0 = cx * WW_CHUNK_SIZE;
    uint32 y0 = cy * WW_CHUNK_SIZE;
    uint32 x1 = x0 + WW_CHUNK_SIZE;
    uint32 y1 = y0 + WW_CHUNK_SIZE;
    uint32 cw, ch, expected, i = 0u, out = 0u, ty;
    uint8 linear[WW_CHUNK_SIZE * WW_CHUNK_SIZE];

    if (chunk_id >= WW_CHUNK_COUNT || !src_len) return 0;
    if (x1 > (uint32)WORLD_WIDTH) x1 = (uint32)WORLD_WIDTH;
    if (y1 > (uint32)WORLD_HEIGHT) y1 = (uint32)WORLD_HEIGHT;
    cw = x1 - x0;
    ch = y1 - y0;
    expected = cw * ch;

    while (i < src_len)
    {
        uint8 b = src[i++];
        uint8 tag = (uint8)(b >> 4);
        uint8 v = (uint8)(b & 0x0Fu);
        uint32 run;
        if (v >= TK_COUNT) return 0;
        if (tag < 14u) run = (uint32)tag + 1u;
        else if (tag == 14u)
        {
            if (i >= src_len) return 0;
            run = (uint32)src[i++] + 15u;
        }
        else
        {
            if (i + 2u > src_len) return 0;
            run = (uint32)src[i] | ((uint32)src[i + 1u] << 8);
            i += 2u;
            if (run == 0u) return 0;
        }
        if (run > expected - out) return 0;
        memset(linear + out, v, run);
        out += run;
    }
    if (out != expected) return 0;

    out = 0u;
    for (ty = y0; ty < y1; ty++)
    {
        memcpy(&tiles[ty][x0], linear + out, cw);
        out += cw;
    }
    return 1;
}

/* ---- Bounded LZ4 block codec (synchronous, zero-dep, ~1-4 us decode) ---- */
static uint32 ww_lz4_compress(uint8 *dst, uint32 dst_cap, const uint8 *src, uint32 src_len)
{
    uint16 ht[4096];
    uint32 ip = 0u, anchor = 0u, op = 0u, limit, lit_len;

    if (!src || !dst || src_len < 13u || src_len > 65535u || dst_cap < 4u) return 0u;
    memset(ht, 0, sizeof ht);
    limit = src_len - 12u;

    while (ip < limit)
    {
        uint32 v = (uint32)src[ip]
                 | ((uint32)src[ip + 1u] << 8)
                 | ((uint32)src[ip + 2u] << 16)
                 | ((uint32)src[ip + 3u] << 24);
        uint32 h = (v * 2654435761u) >> 20;
        uint32 ref = ht[h];
        ht[h] = (uint16)(ip & 0xFFFFu);

        if (ref < ip && ip - ref <= 65535u &&
            src[ref] == src[ip] && src[ref + 1u] == src[ip + 1u] &&
            src[ref + 2u] == src[ip + 2u] && src[ref + 3u] == src[ip + 3u])
        {
            uint32 match_len = 4u;
            uint32 ml, tok_pos, rem;
            uint16 off;
            lit_len = ip - anchor;
            while (ip + match_len < src_len - 5u && src[ref + match_len] == src[ip + match_len])
                match_len++;
            ml = match_len - 4u;
            if (op + 1u + lit_len / 255u + 1u + lit_len + 2u + ml / 255u + 1u >= dst_cap)
                return 0u;
            tok_pos = op++;
            dst[tok_pos] = (uint8)(((lit_len < 15u ? lit_len : 15u) << 4) | (ml < 15u ? ml : 15u));
            if (lit_len >= 15u)
            {
                rem = lit_len - 15u;
                while (rem >= 255u) { dst[op++] = 255u; rem -= 255u; }
                dst[op++] = (uint8)rem;
            }
            if (lit_len)
            {
                memcpy(dst + op, src + anchor, lit_len);
                op += lit_len;
            }
            off = (uint16)(ip - ref);
            dst[op++] = (uint8)(off & 0xFFu);
            dst[op++] = (uint8)((off >> 8) & 0xFFu);
            if (ml >= 15u)
            {
                rem = ml - 15u;
                while (rem >= 255u) { dst[op++] = 255u; rem -= 255u; }
                dst[op++] = (uint8)rem;
            }
            ip += match_len;
            anchor = ip;
            continue;
        }
        ip++;
    }

    lit_len = src_len - anchor;
    if (op + 1u + lit_len / 255u + 1u + lit_len > dst_cap) return 0u;
    dst[op++] = (uint8)((lit_len < 15u ? lit_len : 15u) << 4);
    if (lit_len >= 15u)
    {
        uint32 rem = lit_len - 15u;
        while (rem >= 255u) { dst[op++] = 255u; rem -= 255u; }
        dst[op++] = (uint8)rem;
    }
    if (lit_len)
    {
        memcpy(dst + op, src + anchor, lit_len);
        op += lit_len;
    }
    return op;
}

static uint32 ww_lz4_decompress(uint8 *dst, uint32 dst_len, const uint8 *src, uint32 src_len)
{
    uint32 ip = 0u, op = 0u;
    if (!dst || !src || !dst_len || !src_len) return 0u;

    while (ip < src_len)
    {
        uint8 tok = src[ip++];
        uint32 lit_len = (uint32)(tok >> 4);
        uint32 off, match_len, k;
        if (lit_len == 15u)
        {
            uint8 b;
            do
            {
                if (ip >= src_len) return 0u;
                b = src[ip++];
                if (lit_len > dst_len) return 0u;
                lit_len += b;
            } while (b == 255u);
        }
        if (lit_len > src_len - ip || lit_len > dst_len - op) return 0u;
        if (lit_len)
        {
            memcpy(dst + op, src + ip, lit_len);
            ip += lit_len;
            op += lit_len;
        }
        if (ip >= src_len) break;
        if (src_len - ip < 2u) return 0u;
        off = (uint32)src[ip] | ((uint32)src[ip + 1u] << 8);
        ip += 2u;
        if (off == 0u || off > op) return 0u;
        match_len = (uint32)(tok & 0x0Fu) + 4u;
        if ((tok & 0x0Fu) == 15u)
        {
            uint8 b;
            do
            {
                if (ip >= src_len) return 0u;
                b = src[ip++];
                if (match_len > dst_len) return 0u;
                match_len += b;
            } while (b == 255u);
        }
        if (match_len > dst_len - op) return 0u;
        for (k = 0u; k < match_len; k++) dst[op + k] = dst[op - off + k];
        op += match_len;
    }
    return op;
}

/* ---- Pre-packed per-entity compact records (built ONCE per snapshot) ---- */
typedef struct {
    uint16 slot;
    uint16 x_q;
    int16  y_q;
    uint8  flags;        /* bit0=ground, bit1=left, bit2=invuln, bit3=swing, bits4..5=speed(0..3), bits6..7=id_gen(0..3) */
    uint8  anim;         /* bits0..3=squash_q(-7..7 biased +7), bits4..7=walk_phase(0..15) */
    uint8  swing_timer_q;
    uint8  swing_angle_q;
} WwPackedGuest;

typedef struct {
    uint8  kind_flags;
    uint16 x_q;
    int16  y_q;
    int8   vy_q;
    int16  health;
    uint8  hop_q;
    uint8  phase_q;
} WwPackedEnemy;

typedef struct {
    uint8  item_flags;
    uint16 x_q;
    int16  y_q;
} WwPackedPickup;

typedef struct {
    uint8  kind;
    uint16 x_q;
    int16  y_q;
    int16  vx_q;
    int16  vy_q;
} WwPackedBolt;

static void ww_pack_guest(WwPackedGuest *out, uint16 slot, const Guest *g)
{
    const Player *p = &g->body;
    uint32 speed_q = ww_quant_u8(fabsf(p->vx), 3.0f / 5.0f);
    uint32 walk_4 = (uint32)(ww_quant_angle_2pi(p->walk_phase) >> 4);
    int32 sq_4 = (int32)ww_quant_i8(p->squash, 7.0f / 0.5f);
    uint8 flags = 0u;
    if (speed_q > 3u) speed_q = 3u;
    if (sq_4 < -7) sq_4 = -7;
    if (sq_4 > 7) sq_4 = 7;
    if (p->on_ground) flags |= WW_GF_ON_GROUND;
    if (p->facing_left) flags |= WW_GF_FACING_LEFT;
    if (p->invulnerable_timer > 0.0f) flags |= WW_GF_INVULN;
    if (p->swing_timer > 0.0f) flags |= WW_GF_SWINGING;
    flags |= (uint8)(speed_q << 4);
    flags |= (uint8)((g->id & 3u) << 6);

    out->slot = slot;
    out->x_q = ww_quant_x(p->x);
    out->y_q = ww_quant_y(p->y);
    out->flags = flags;
    out->anim = (uint8)((walk_4 << 4) | (uint32)(sq_4 + 7));
    out->swing_timer_q = (p->swing_timer > 0.0f) ? ww_quant_u8(p->swing_timer, 255.0f / 0.25f) : 0u;
    out->swing_angle_q = (p->swing_timer > 0.0f) ? ww_quant_swing_angle(p->swing_angle) : 0u;
}

static void ww_pack_enemy(WwPackedEnemy *out, const Enemy *e)
{
    uint8 kf = (uint8)(e->kind & 0x0Fu);
    int32 hp = e->health;
    if (e->on_ground) kf |= 0x10u;
    if (e->hurt_timer > 0.0f) kf |= 0x20u;
    if (hp < -32768) hp = -32768;
    if (hp > 32767) hp = 32767;
    out->kind_flags = kf;
    out->x_q = ww_quant_x(e->x);
    out->y_q = ww_quant_y(e->y);
    out->vy_q = ww_quant_i8(e->vy, 2.0f);
    out->health = (int16)hp;
    out->hop_q = ww_quant_u8(e->hop_timer, 100.0f);
    out->phase_q = ww_quant_angle_2pi(e->phase);
}

static void ww_pack_pickup(WwPackedPickup *out, const Pickup *p)
{
    uint8 fl = (uint8)(p->item & 0x7Fu);
    if (p->vy == 0.0f) fl |= 0x80u;
    out->item_flags = fl;
    out->x_q = ww_quant_x(p->x);
    out->y_q = ww_quant_y(p->y);
}

static void ww_pack_bolt(WwPackedBolt *out, const Bolt *b)
{
    out->kind = b->kind;
    out->x_q = ww_quant_x(b->at.x);
    out->y_q = ww_quant_y(b->at.y);
    out->vx_q = ww_quant_vel(b->velocity.x);
    out->vy_q = ww_quant_vel(b->velocity.y);
}

/* Write byte-transposed SoA entity+guest blob. Returns uncompressed byte count (0 on overflow). */
static uint32 ww_write_entities_soa(uint8 *dst, uint32 cap,
                                    const WwPackedGuest *guests, uint32 guest_count,
                                    const WwPackedEnemy *enemies, uint32 enemy_count,
                                    const WwPackedPickup *pickups, uint32 pickup_count,
                                    const WwPackedBolt *bolts, uint32 bolt_count)
{
    WwWriter w;
    uint32 i, swing_count = 0u;

    for (i = 0u; i < guest_count; i++)
        if (guests[i].flags & WW_GF_SWINGING) swing_count++;

    ww_writer_init(&w, dst, cap);
    ww_put_u16(&w, (uint16)guest_count);
    ww_put_u16(&w, (uint16)swing_count);
    ww_put_u16(&w, (uint16)enemy_count);
    ww_put_u16(&w, (uint16)pickup_count);
    ww_put_u16(&w, (uint16)bolt_count);

    /* Remote guests: 8-byte byte-transposed SoA with delta-encoded slots.
       Adjacent slots in spatial cells step by -1 (delta 0xFFFF), so slot_d_lo,
       slot_d_hi, x_hi, and y_hi compress near zero with LZ4 in crowds. */
    {
        uint16 prev_slot = 0u;
        for (i = 0u; i < guest_count; i++)
        {
            uint16 d = (uint16)(guests[i].slot - prev_slot);
            ww_put_u8(&w, (uint8)(d & 0xFFu));
            prev_slot = guests[i].slot;
        }
        prev_slot = 0u;
        for (i = 0u; i < guest_count; i++)
        {
            uint16 d = (uint16)(guests[i].slot - prev_slot);
            ww_put_u8(&w, (uint8)(d >> 8));
            prev_slot = guests[i].slot;
        }
    }
    for (i = 0u; i < guest_count; i++) ww_put_u8(&w, (uint8)(guests[i].x_q & 0xFFu));
    for (i = 0u; i < guest_count; i++) ww_put_u8(&w, (uint8)(guests[i].x_q >> 8));
    for (i = 0u; i < guest_count; i++) ww_put_u8(&w, (uint8)((uint16)guests[i].y_q & 0xFFu));
    for (i = 0u; i < guest_count; i++) ww_put_u8(&w, (uint8)((uint16)guests[i].y_q >> 8));
    for (i = 0u; i < guest_count; i++) ww_put_u8(&w, guests[i].flags);
    for (i = 0u; i < guest_count; i++) ww_put_u8(&w, guests[i].anim);
    if (swing_count)
    {
        for (i = 0u; i < guest_count; i++)
            if (guests[i].flags & WW_GF_SWINGING) ww_put_u8(&w, guests[i].swing_timer_q);
        for (i = 0u; i < guest_count; i++)
            if (guests[i].flags & WW_GF_SWINGING) ww_put_u8(&w, guests[i].swing_angle_q);
    }

    /* Enemies SoA */
    for (i = 0u; i < enemy_count; i++) ww_put_u8(&w, enemies[i].kind_flags);
    for (i = 0u; i < enemy_count; i++) ww_put_u8(&w, (uint8)(enemies[i].x_q & 0xFFu));
    for (i = 0u; i < enemy_count; i++) ww_put_u8(&w, (uint8)(enemies[i].x_q >> 8));
    for (i = 0u; i < enemy_count; i++) ww_put_u8(&w, (uint8)((uint16)enemies[i].y_q & 0xFFu));
    for (i = 0u; i < enemy_count; i++) ww_put_u8(&w, (uint8)((uint16)enemies[i].y_q >> 8));
    for (i = 0u; i < enemy_count; i++) ww_put_u8(&w, (uint8)enemies[i].vy_q);
    for (i = 0u; i < enemy_count; i++) ww_put_u8(&w, (uint8)((uint16)enemies[i].health & 0xFFu));
    for (i = 0u; i < enemy_count; i++) ww_put_u8(&w, (uint8)((uint16)enemies[i].health >> 8));
    for (i = 0u; i < enemy_count; i++) ww_put_u8(&w, enemies[i].hop_q);
    for (i = 0u; i < enemy_count; i++) ww_put_u8(&w, enemies[i].phase_q);

    /* Pickups SoA */
    for (i = 0u; i < pickup_count; i++) ww_put_u8(&w, pickups[i].item_flags);
    for (i = 0u; i < pickup_count; i++) ww_put_u8(&w, (uint8)(pickups[i].x_q & 0xFFu));
    for (i = 0u; i < pickup_count; i++) ww_put_u8(&w, (uint8)(pickups[i].x_q >> 8));
    for (i = 0u; i < pickup_count; i++) ww_put_u8(&w, (uint8)((uint16)pickups[i].y_q & 0xFFu));
    for (i = 0u; i < pickup_count; i++) ww_put_u8(&w, (uint8)((uint16)pickups[i].y_q >> 8));

    /* Bolts SoA */
    for (i = 0u; i < bolt_count; i++) ww_put_u8(&w, bolts[i].kind);
    for (i = 0u; i < bolt_count; i++) ww_put_u8(&w, (uint8)(bolts[i].x_q & 0xFFu));
    for (i = 0u; i < bolt_count; i++) ww_put_u8(&w, (uint8)(bolts[i].x_q >> 8));
    for (i = 0u; i < bolt_count; i++) ww_put_u8(&w, (uint8)((uint16)bolts[i].y_q & 0xFFu));
    for (i = 0u; i < bolt_count; i++) ww_put_u8(&w, (uint8)((uint16)bolts[i].y_q >> 8));
    for (i = 0u; i < bolt_count; i++) ww_put_u8(&w, (uint8)((uint16)bolts[i].vx_q & 0xFFu));
    for (i = 0u; i < bolt_count; i++) ww_put_u8(&w, (uint8)((uint16)bolts[i].vx_q >> 8));
    for (i = 0u; i < bolt_count; i++) ww_put_u8(&w, (uint8)((uint16)bolts[i].vy_q & 0xFFu));
    for (i = 0u; i < bolt_count; i++) ww_put_u8(&w, (uint8)((uint16)bolts[i].vy_q >> 8));

    return w.overflow ? 0u : w.pos;
}

/* ---- Globals, surface_y, and self writers ---- */
static void ww_write_globals(WwWriter *w, const NetFrame *f)
{
    uint32 i;
    ww_put_u32(w, f->seed);
    ww_put_u32(w, f->floor);
    ww_put_u32(w, f->gold);
    ww_put_u32(w, f->kills);
    ww_put_u32(w, f->level);
    ww_put_u32(w, f->xp);
    ww_put_u32(w, f->seals);
    ww_put_u32(w, f->gear);
    ww_put_u32(w, f->tonics);
    ww_put_u32(w, f->wardens);
    ww_put_i32(w, f->portal_x);
    ww_put_i32(w, f->portal_y);
    ww_put_i32(w, f->max_health);
    ww_put_f32(w, f->move_speed);
    ww_put_f32(w, f->jump_speed);
    ww_put_f32(w, f->gravity);
    ww_put_f32(w, f->reach);
    ww_put_f32(w, f->mine_speed);
    for (i = 0u; i < ITEM_COUNT; i++) ww_put_u32(w, f->inventory[i]);
}

static void ww_write_surface(WwWriter *w, const int32 surface_y[WORLD_WIDTH])
{
    uint32 x;
    int32 prev = surface_y[0];
    ww_put_u16(w, (uint16)prev);
    for (x = 1u; x < (uint32)WORLD_WIDTH; x++)
    {
        int32 diff = surface_y[x] - prev;
        if (diff >= -127 && diff <= 127)
        {
            ww_put_u8(w, (uint8)(int8)diff);
        }
        else
        {
            ww_put_u8(w, (uint8)(int8)-128);
            ww_put_u16(w, (uint16)surface_y[x]);
        }
        prev = surface_y[x];
    }
}

static void ww_write_self(WwWriter *w, const Guest *g)
{
    const Player *p = &g->body;
    uint8 bits = (uint8)((p->on_ground ? 1u : 0u) | (p->facing_left ? 2u : 0u) | (g->jumped ? 4u : 0u));
    ww_put_f32(w, p->x);
    ww_put_f32(w, p->y);
    ww_put_f32(w, p->vx);
    ww_put_f32(w, p->vy);
    ww_put_i32(w, p->health);
    ww_put_f32(w, p->invulnerable_timer);
    ww_put_f32(w, p->attack_cooldown);
    ww_put_f32(w, p->swing_timer);
    ww_put_f32(w, p->swing_angle);
    ww_put_f32(w, p->coyote_timer);
    ww_put_f32(w, p->jump_buffer_timer);
    ww_put_f32(w, p->squash);
    ww_put_f32(w, p->walk_phase);
    ww_put_u8(w, bits);
    ww_put_u8(w, (uint8)g->tool.slot);
    ww_put_i16(w, (int16)g->tool.x);
    ww_put_i16(w, (int16)g->tool.y);
    ww_put_f32(w, g->tool.progress);
    ww_put_u32(w, g->id);
    ww_put_u32(w, g->processed);
    ww_put_f32(w, g->dash_time);
    ww_put_f32(w, g->dash_cooldown);
    ww_put_f32(w, g->slash_time);
}

/* ---- Full bounded packet decoder (used by WASM client, C tests, export_world) ---- */
static int ww_decode_entities_soa(NetFrame *replica, uint32 my_slot, const uint8 *blob, uint32 blob_len)
{
    WwReader r;
    uint32 guest_count, swing_count, enemy_count, pickup_count, bolt_count;
    uint32 need, i, swing_idx;
    const uint8 *p;

    ww_reader_init(&r, blob, blob_len);
    guest_count = ww_get_u16(&r);
    swing_count = ww_get_u16(&r);
    enemy_count = ww_get_u16(&r);
    pickup_count = ww_get_u16(&r);
    bolt_count = ww_get_u16(&r);
    if (r.error) return 0;
    if (guest_count > DELVE_PLAYERS || swing_count > guest_count ||
        enemy_count > ENEMY_MAX || pickup_count > PICKUP_MAX || bolt_count > ARRAY_COUNT(replica->bolts))
        return 0;

    need = guest_count * 8u + swing_count * 2u + enemy_count * 10u + pickup_count * 5u + bolt_count * 9u;
    if (blob_len - r.pos != need) return 0;

    /* Clear all remote guest slots (my_slot is populated separately by self block). */
    for (i = 0u; i < DELVE_PLAYERS; i++)
    {
        if (i != my_slot) replica->guests[i].id = 0u;
    }

    p = blob + r.pos;
    {
        const uint8 *d_lo = p;                     p += guest_count;
        const uint8 *d_hi = p;                     p += guest_count;
        const uint8 *x_lo = p;                     p += guest_count;
        const uint8 *x_hi = p;                     p += guest_count;
        const uint8 *y_lo = p;                     p += guest_count;
        const uint8 *y_hi = p;                     p += guest_count;
        const uint8 *fl   = p;                     p += guest_count;
        const uint8 *an   = p;                     p += guest_count;
        const uint8 *st_q = p;                     p += swing_count;
        const uint8 *sa_q = p;                     p += swing_count;
        uint16 cur_slot = 0u;

        swing_idx = 0u;
        for (i = 0u; i < guest_count; i++)
        {
            uint16 delta = (uint16)d_lo[i] | (uint16)((uint16)d_hi[i] << 8);
            uint32 slot;
            uint8 flags = fl[i];
            int swinging = (flags & WW_GF_SWINGING) != 0u;
            uint8 st = 0u, sa = 0u;
            cur_slot = (uint16)(cur_slot + delta);
            slot = cur_slot;
            if (swinging)
            {
                if (swing_idx >= swing_count) return 0;
                st = st_q[swing_idx];
                sa = sa_q[swing_idx];
                swing_idx++;
            }
            if (slot >= DELVE_PLAYERS) return 0;
            if (slot == my_slot) continue;
            {
                Guest *g = &replica->guests[slot];
                uint16 xq = (uint16)x_lo[i] | (uint16)((uint16)x_hi[i] << 8);
                int16 yq = (int16)((uint16)y_lo[i] | (uint16)((uint16)y_hi[i] << 8));
                uint32 speed_q = (uint32)((flags >> 4) & 3u);
                uint32 id_gen = (uint32)((flags >> 6) & 3u);
                int facing_left = (flags & WW_GF_FACING_LEFT) != 0u;
                uint8 anim = an[i];
                int32 sq_4 = (int32)(anim & 0x0Fu) - 7;

                memset(g, 0, sizeof *g);
                g->id = id_gen + 1u;
                g->body.x = ww_dequant_x(xq);
                g->body.y = ww_dequant_y(yq);
                g->body.vx = (facing_left ? -1.0f : 1.0f) * ((float)speed_q * (5.0f / 3.0f));
                g->body.vy = 0.0f;
                g->body.width = 0.8f;
                g->body.height = 1.8f;
                g->body.health = 10;
                g->body.on_ground = (uint8)((flags & WW_GF_ON_GROUND) != 0u);
                g->body.facing_left = (uint8)facing_left;
                g->body.invulnerable_timer = (flags & WW_GF_INVULN) ? 0.5f : 0.0f;
                g->body.walk_phase = ww_dequant_angle_2pi((uint8)((anim >> 4) << 4));
                g->body.squash = (float)sq_4 * (0.5f / 7.0f);
                g->body.swing_timer = swinging ? ((float)st * (0.25f / 255.0f)) : 0.0f;
                g->body.swing_angle = swinging ? ww_dequant_swing_angle(sa) : 0.0f;
                g->tool.x = -1;
                g->tool.y = -1;
                g->tool.slot = 0u;
            }
        }
        if (swing_idx != swing_count) return 0;
    }

    /* Enemies */
    replica->enemy_count = enemy_count;
    {
        const uint8 *kf    = p; p += enemy_count;
        const uint8 *x_lo  = p; p += enemy_count;
        const uint8 *x_hi  = p; p += enemy_count;
        const uint8 *y_lo  = p; p += enemy_count;
        const uint8 *y_hi  = p; p += enemy_count;
        const uint8 *vy_q  = p; p += enemy_count;
        const uint8 *hp_lo = p; p += enemy_count;
        const uint8 *hp_hi = p; p += enemy_count;
        const uint8 *hop   = p; p += enemy_count;
        const uint8 *ph    = p; p += enemy_count;

        for (i = 0u; i < enemy_count; i++)
        {
            uint8 kind = (uint8)(kf[i] & 0x0Fu);
            Enemy *e = &replica->enemies[i];
            if (kind >= EK_COUNT) return 0;
            memset(e, 0, sizeof *e);
            e->kind = kind;
            e->on_ground = (uint8)((kf[i] & 0x10u) != 0u);
            e->hurt_timer = (kf[i] & 0x20u) ? 0.1f : 0.0f;
            e->width = ENEMY_INFO[kind].width;
            e->height = ENEMY_INFO[kind].height;
            e->x = ww_dequant_x((uint16)x_lo[i] | (uint16)((uint16)x_hi[i] << 8));
            e->y = ww_dequant_y((int16)((uint16)y_lo[i] | (uint16)((uint16)y_hi[i] << 8)));
            e->vy = (float)(int8)vy_q[i] * 0.5f;
            e->health = (int32)(int16)((uint16)hp_lo[i] | (uint16)((uint16)hp_hi[i] << 8));
            e->hop_timer = (float)hop[i] * 0.01f;
            e->phase = ww_dequant_angle_2pi(ph[i]);
        }
    }

    /* Pickups */
    replica->pickup_count = pickup_count;
    {
        const uint8 *ifl  = p; p += pickup_count;
        const uint8 *x_lo = p; p += pickup_count;
        const uint8 *x_hi = p; p += pickup_count;
        const uint8 *y_lo = p; p += pickup_count;
        const uint8 *y_hi = p; p += pickup_count;

        for (i = 0u; i < pickup_count; i++)
        {
            uint8 item = (uint8)(ifl[i] & 0x7Fu);
            Pickup *pk = &replica->pickups[i];
            if (item >= ITEM_COUNT) return 0;
            memset(pk, 0, sizeof *pk);
            pk->item = item;
            pk->vy = (ifl[i] & 0x80u) ? 0.0f : 1.0f;
            pk->x = ww_dequant_x((uint16)x_lo[i] | (uint16)((uint16)x_hi[i] << 8));
            pk->y = ww_dequant_y((int16)((uint16)y_lo[i] | (uint16)((uint16)y_hi[i] << 8)));
        }
    }

    /* Bolts */
    replica->bolt_count = bolt_count;
    {
        const uint8 *bk    = p; p += bolt_count;
        const uint8 *x_lo  = p; p += bolt_count;
        const uint8 *x_hi  = p; p += bolt_count;
        const uint8 *y_lo  = p; p += bolt_count;
        const uint8 *y_hi  = p; p += bolt_count;
        const uint8 *vx_lo = p; p += bolt_count;
        const uint8 *vx_hi = p; p += bolt_count;
        const uint8 *vy_lo = p; p += bolt_count;
        const uint8 *vy_hi = p; p += bolt_count;

        for (i = 0u; i < bolt_count; i++)
        {
            Bolt *b = &replica->bolts[i];
            memset(b, 0, sizeof *b);
            b->kind = bk[i];
            b->at.x = ww_dequant_x((uint16)x_lo[i] | (uint16)((uint16)x_hi[i] << 8));
            b->at.y = ww_dequant_y((int16)((uint16)y_lo[i] | (uint16)((uint16)y_hi[i] << 8)));
            b->velocity.x = ww_dequant_vel((int16)((uint16)vx_lo[i] | (uint16)((uint16)vx_hi[i] << 8)));
            b->velocity.y = ww_dequant_vel((int16)((uint16)vy_lo[i] | (uint16)((uint16)vy_hi[i] << 8)));
            b->life = 1.0f;
        }
    }

    return 1;
}

static int ww_decode_packet(NetFrame *replica, uint32 *slot_out, uint32 *tick_out,
                            uint32 *count_out, uint16 *flags_out, int has_baseline,
                            const uint8 *pkt, uint32 len)
{
    WwReader r;
    uint32 schema, tick, epoch, total_players, chunk_count, edit_count;
    uint32 blob_raw_len, blob_wire_len, i;
    uint16 slot, flags;
    float run_time;
    static uint8 decomp_buf[WW_ENTITY_BLOB_MAX];

    if (!replica || !pkt || len < WW_HEADER_BYTES + 6u || len > WW_PACKET_MAX) return 0;
    ww_reader_init(&r, pkt, len);
    schema = ww_get_u32(&r);
    slot = ww_get_u16(&r);
    flags = ww_get_u16(&r);
    tick = ww_get_u32(&r);
    epoch = ww_get_u32(&r);
    if (r.error || schema != DELVE_SCHEMA || !slot || slot >= DELVE_PLAYERS || !tick) return 0;
    if (!has_baseline && !(flags & WW_FLAG_RESET)) return 0;

    total_players = ww_get_u16(&r);
    run_time = ww_get_f32(&r);
    if (r.error || !isfinite(run_time)) return 0;

    if (flags & WW_FLAG_RESET)
    {
        memset(replica, 0, sizeof *replica);
    }
    else if (replica->epoch != epoch)
    {
        return 0; /* Floor epoch changed without WW_FLAG_RESET: reject to force clean reconnect */
    }
    replica->epoch = epoch;
    replica->run_time = run_time;

    if (flags & WW_FLAG_GLOBALS)
    {
        replica->seed = ww_get_u32(&r);
        replica->floor = ww_get_u32(&r);
        replica->gold = ww_get_u32(&r);
        replica->kills = ww_get_u32(&r);
        replica->level = ww_get_u32(&r);
        replica->xp = ww_get_u32(&r);
        replica->seals = ww_get_u32(&r);
        replica->gear = ww_get_u32(&r);
        replica->tonics = ww_get_u32(&r);
        replica->wardens = ww_get_u32(&r);
        replica->portal_x = ww_get_i32(&r);
        replica->portal_y = ww_get_i32(&r);
        replica->max_health = ww_get_i32(&r);
        replica->move_speed = ww_get_f32(&r);
        replica->jump_speed = ww_get_f32(&r);
        replica->gravity = ww_get_f32(&r);
        replica->reach = ww_get_f32(&r);
        replica->mine_speed = ww_get_f32(&r);
        for (i = 0u; i < ITEM_COUNT; i++) replica->inventory[i] = ww_get_u32(&r);
        if (r.error) return 0;
    }

    if (flags & WW_FLAG_RESET)
    {
        int32 prev = (int32)ww_get_u16(&r);
        if (r.error || prev < 0 || prev >= WORLD_HEIGHT) return 0;
        replica->surface_y[0] = prev;
        for (i = 1u; i < (uint32)WORLD_WIDTH; i++)
        {
            int8 d = (int8)ww_get_u8(&r);
            int32 val = (d == -128) ? (int32)ww_get_u16(&r) : (prev + (int32)d);
            if (r.error || val < 0 || val >= WORLD_HEIGHT) return 0;
            replica->surface_y[i] = val;
            prev = val;
        }
    }

    /* Self guest (exact, lossless) */
    {
        Guest *self = &replica->guests[slot];
        uint8 bits, tool_slot;
        memset(self, 0, sizeof *self);
        self->body.x = ww_get_f32(&r);
        self->body.y = ww_get_f32(&r);
        self->body.vx = ww_get_f32(&r);
        self->body.vy = ww_get_f32(&r);
        self->body.width = 0.8f;
        self->body.height = 1.8f;
        self->body.health = ww_get_i32(&r);
        self->body.invulnerable_timer = ww_get_f32(&r);
        self->body.attack_cooldown = ww_get_f32(&r);
        self->body.swing_timer = ww_get_f32(&r);
        self->body.swing_angle = ww_get_f32(&r);
        self->body.coyote_timer = ww_get_f32(&r);
        self->body.jump_buffer_timer = ww_get_f32(&r);
        self->body.squash = ww_get_f32(&r);
        self->body.walk_phase = ww_get_f32(&r);
        bits = ww_get_u8(&r);
        tool_slot = ww_get_u8(&r);
        self->body.on_ground = (uint8)((bits & 1u) != 0u);
        self->body.facing_left = (uint8)((bits & 2u) != 0u);
        self->jumped = (uint8)((bits & 4u) != 0u);
        self->tool.slot = tool_slot;
        self->tool.x = (int32)ww_get_i16(&r);
        self->tool.y = (int32)ww_get_i16(&r);
        self->tool.progress = ww_get_f32(&r);
        self->id = ww_get_u32(&r);
        self->processed = ww_get_u32(&r);
        self->dash_time = ww_get_f32(&r);
        self->dash_cooldown = ww_get_f32(&r);
        self->slash_time = ww_get_f32(&r);
        if (r.error || !self->id || self->tool.slot >= HOTBAR_COUNT) return 0;
    }

    /* Terrain chunks */
    chunk_count = ww_get_u16(&r);
    if (r.error || chunk_count > WW_CHUNK_COUNT) return 0;
    for (i = 0u; i < chunk_count; i++)
    {
        uint16 cid = ww_get_u16(&r);
        uint16 rle_len = ww_get_u16(&r);
        if (r.error || cid >= WW_CHUNK_COUNT || rle_len == 0u || rle_len > WW_CHUNK_RLE_MAX || rle_len > r.len - r.pos)
            return 0;
        if (!ww_rle_decode_chunk(replica->tiles, cid, r.data + r.pos, rle_len))
            return 0;
        r.pos += rle_len;
    }

    /* Incremental tile edits */
    edit_count = ww_get_u16(&r);
    if (r.error || edit_count > 4096u) return 0;
    for (i = 0u; i < edit_count; i++)
    {
        uint32 packed = ww_get_u32(&r);
        uint32 idx = packed >> 4;
        uint8 kind = (uint8)(packed & 0x0Fu);
        if (r.error || idx >= (uint32)(WORLD_WIDTH * WORLD_HEIGHT) || kind >= TK_COUNT)
            return 0;
        replica->tiles[idx / WORLD_WIDTH][idx % WORLD_WIDTH] = kind;
    }

    /* Entity + remote guest SoA blob */
    blob_raw_len = ww_get_u16(&r);
    blob_wire_len = ww_get_u16(&r);
    if (r.error || blob_raw_len == 0u || blob_raw_len > WW_ENTITY_BLOB_MAX ||
        blob_wire_len == 0u || blob_wire_len > r.len - r.pos)
        return 0;

    {
        const uint8 *blob_ptr;
        if (flags & WW_FLAG_ENT_LZ4)
        {
            if (ww_lz4_decompress(decomp_buf, blob_raw_len, r.data + r.pos, blob_wire_len) != blob_raw_len)
                return 0;
            blob_ptr = decomp_buf;
        }
        else
        {
            if (blob_wire_len != blob_raw_len) return 0;
            blob_ptr = r.data + r.pos;
        }
        r.pos += blob_wire_len;
        if (r.pos != r.len) return 0; /* Reject trailing garbage */
        if (!ww_decode_entities_soa(replica, slot, blob_ptr, blob_raw_len))
            return 0;
    }

    if (slot_out) *slot_out = slot;
    if (tick_out) *tick_out = tick;
    if (count_out) *count_out = total_players;
    if (flags_out) *flags_out = flags;
    return 1;
}

#endif /* DELVE_WEB_WIRE_H */
