/*
 * stream_test.c - Standalone Dependable C89 tests & fuzzer for marshal_stream.h
 *
 * Tests all 5 layers without raylib or Delve game code:
 *   - Layer 0: symmetric binary adaptive range coder + varints
 *   - Layer 1: delta frame codec (with Zstd and Zstd-free/NULL-ctx modes)
 *   - Layer 2: transport-agnostic MsSession (memory sizing, loss/reorder/outage,
 *              shared-baseline multi-client, timeouts/rejoin, slot-full/reuse)
 *   - Layer 3: MsEdgeStamp, MsInputRing, MsSlotTable, MsInterpClock, MsRateMeter
 *   - Layer 4A: IPv4 UDP wrapper + ms_stream_session_get
 *   - Layer 4B: Marshal schema hash, struct verify, pointer set, config sync
 *   - Fuzzing: 30,000+ mutated packets & codec payloads under ASan + UBSan
 */

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MARSHAL_STREAM_IMPLEMENTATION
#define MARSHAL_STREAM_USE_ZSTD
#define MARSHAL_STREAM_USE_UDP
#include "marshal_stream.h"

static MsU32 test_rng_next(MsU32 *state)
{
    MsU32 x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

/* ---- Layer 0: Range coder & varints ---- */

static void test_range_coder(void)
{
    MsRangeModel sign_model, flag_models[4], sym_models[32];
    MsRangeNumber num_model;
    MsRangeCoder enc, dec;
    MsU8 buf[4096];
    MsU32 u_vals[10];
    MsS32 s_vals[9];
    MsU32 i, len, got_u, sym;
    MsS32 got_s;
    MsU8 var_buf[64], *wp;
    const MsU8 *rp;
    MsU32 v_out;

    u_vals[0] = 0u;
    u_vals[1] = 1u;
    u_vals[2] = 2u;
    u_vals[3] = 3u;
    u_vals[4] = 127u;
    u_vals[5] = 255u;
    u_vals[6] = 65535u;
    u_vals[7] = 1000000u;
    u_vals[8] = 0x7fffffffu;
    u_vals[9] = 0xffffffffu;

    s_vals[0] = 0;
    s_vals[1] = 1;
    s_vals[2] = -1;
    s_vals[3] = 42;
    s_vals[4] = -42;
    s_vals[5] = 123456;
    s_vals[6] = -123456;
    s_vals[7] = 2147483647;
    s_vals[8] = -2147483647;

    ms_range_models_reset(&sign_model, 1u);
    ms_range_models_reset(flag_models, 4u);
    ms_range_models_reset(sym_models, 32u);
    ms_range_models_reset(num_model.length, 33u);
    ms_range_models_reset(num_model.high, 33u);

    ms_range_encode_begin(&enc, buf, (MsU32)sizeof buf);
    for (i = 0u; i < 10u; i++) (void)ms_range_u32(&enc, &num_model, u_vals[i]);
    for (i = 0u; i < 9u; i++) (void)ms_range_s32(&enc, &num_model, &sign_model, s_vals[i]);
    for (i = 0u; i < 64u; i++) (void)ms_range_bit(&enc, &flag_models[i & 3u], (i % 7u == 0u) ? 1u : 0u);
    for (i = 0u; i < 32u; i++) (void)ms_range_symbol(&enc, sym_models, i & 15u, 4u);
    (void)ms_range_raw(&enc, 0xabcdU, 16u);
    len = ms_range_encode_end(&enc);
    assert(!enc.error && len > 0u && len < (MsU32)sizeof buf);

    ms_range_models_reset(&sign_model, 1u);
    ms_range_models_reset(flag_models, 4u);
    ms_range_models_reset(sym_models, 32u);
    ms_range_models_reset(num_model.length, 33u);
    ms_range_models_reset(num_model.high, 33u);

    ms_range_decode_begin(&dec, buf, len);
    for (i = 0u; i < 10u; i++)
    {
        got_u = ms_range_u32(&dec, &num_model, 0u);
        assert(got_u == u_vals[i]);
    }
    for (i = 0u; i < 9u; i++)
    {
        got_s = ms_range_s32(&dec, &num_model, &sign_model, 0);
        assert(got_s == s_vals[i]);
    }
    for (i = 0u; i < 64u; i++)
    {
        got_u = ms_range_bit(&dec, &flag_models[i & 3u], 0u);
        assert(got_u == ((i % 7u == 0u) ? 1u : 0u));
    }
    for (i = 0u; i < 32u; i++)
    {
        sym = ms_range_symbol(&dec, sym_models, 0u, 4u);
        assert(sym == (i & 15u));
    }
    assert(ms_range_raw(&dec, 0u, 16u) == 0xabcdU);
    assert(!dec.error);

    /* Varint round-trip & overflow/truncation rejection. */
    wp = var_buf;
    for (i = 0u; i < 10u; i++)
    {
        wp = ms_varint_write(wp, var_buf + sizeof var_buf, u_vals[i]);
        assert(wp != NULL);
    }
    rp = var_buf;
    for (i = 0u; i < 10u; i++)
    {
        assert(ms_varint_read(&rp, wp, &v_out));
        assert(v_out == u_vals[i]);
    }
    assert(rp == wp);

    /* Truncated varint and 32-bit overflowing 5th byte must be rejected. */
    var_buf[0] = 0x80u;
    rp = var_buf;
    assert(!ms_varint_read(&rp, var_buf + 1, &v_out));
    var_buf[0] = 0xffu;
    var_buf[1] = 0xffu;
    var_buf[2] = 0xffu;
    var_buf[3] = 0xffu;
    var_buf[4] = 0x1fu; /* 5th byte > 0x0f overflows 32 bits */
    rp = var_buf;
    assert(!ms_varint_read(&rp, var_buf + 5, &v_out));
}

/* ---- Layer 1: Delta frame codec ---- */

static void test_codec(void)
{
    static MsU8 scratch[MS_BLOCK_LIMIT];
    static MsU8 frame[4096], base[4096], wire[4097], out[4096];
    MsCodec z_enc, z_dec, plain;
    MsU32 i, n, z_len;

    assert(ms_codec_init(&z_enc, scratch, (MsU32)sizeof scratch, 1, 0));
    assert(ms_codec_init(&z_dec, scratch, (MsU32)sizeof scratch, 0, 1));
    assert(ms_codec_init(&plain, scratch, (MsU32)sizeof scratch, 0, 0));

    for (i = 0u; i < (MsU32)sizeof base; i++)
    {
        base[i] = (MsU8)((i * 37u) & 0xffu);
        frame[i] = base[i];
    }

    /* Two changed blocks -> exact 1 + 2*(2+16) = 37 bytes in both modes. */
    frame[4] ^= 0x55u;
    frame[sizeof frame - 1u] ^= 0xaau;
    n = ms_frame_encode(&plain, wire, (MsU32)sizeof wire, frame, base, (MsU32)sizeof frame);
    assert(n == 37u && wire[0] == (MsU8)MS_WIRE_BLOCKS);
    assert(ms_frame_decode(&plain, out, (MsU32)sizeof out, base, wire, n));
    assert(memcmp(frame, out, sizeof frame) == 0);

    /* Non-Zstd decoder must safely reject ZSTD_FRAME without crashing. */
    z_len = ms_frame_encode(&z_enc, wire, (MsU32)sizeof wire, frame, NULL, (MsU32)sizeof frame);
    assert(z_len > 0u && wire[0] == (MsU8)MS_WIRE_ZSTD_FRAME);
    assert(!ms_frame_decode(&plain, out, (MsU32)sizeof out, NULL, wire, z_len));
    assert(ms_frame_decode(&z_dec, out, (MsU32)sizeof out, NULL, wire, z_len));
    assert(memcmp(frame, out, sizeof frame) == 0);

    /* Zstd-free keyframe uses RAW and decodes everywhere. */
    n = ms_frame_encode(&plain, wire, (MsU32)sizeof wire, frame, NULL, (MsU32)sizeof frame);
    assert(n == (MsU32)sizeof frame + 1u && wire[0] == (MsU8)MS_WIRE_RAW);
    assert(ms_frame_decode(&plain, out, (MsU32)sizeof out, NULL, wire, n));
    assert(memcmp(frame, out, sizeof frame) == 0);

    /* Non-monotonic / out-of-bounds block index must fail decode. */
    wire[0] = (MsU8)MS_WIRE_BLOCKS;
    wire[1] = 2u; wire[2] = 0u;
    wire[19] = 1u; wire[20] = 0u;
    assert(!ms_frame_decode(&plain, out, (MsU32)sizeof out, base, wire, 37u));

    ms_codec_destroy(&z_enc);
    ms_codec_destroy(&z_dec);
    ms_codec_destroy(&plain);
}

/* ---- Layer 2: Pure transport-agnostic MsSession (zero sockets) ---- */

typedef struct TestFrame {
    MsU32 tick;
    MsU32 scores[4];
    MsU8  grid[2048];
} TestFrame;

typedef struct TestInput {
    MsU32 seq;
    MsS32 dx;
    MsU32 jump_seq;
} TestInput;

static void pump_packets(MsSession *src, const MsAddress *src_addr,
                         MsSession *dst, const MsAddress *dst_addr,
                         double now, int drop_all, int reverse_order,
                         MsU32 *dropped_counter)
{
    MsAddress to;
    MsU8 pkts[16][MS_DATAGRAM];
    MsU32 lens[16];
    MsU32 count = 0u, i;

    while (ms_session_packet_pop(src, &to, pkts[count], MS_DATAGRAM, &lens[count]))
    {
        ms_session_send_account(src, lens[count], 1);
        if (drop_all)
        {
            if (dropped_counter != NULL) (*dropped_counter)++;
            continue;
        }
        if (ms_address_equal(&to, dst_addr))
        {
            count++;
            if (count == 16u)
            {
                for (i = 0u; i < count; i++)
                {
                    MsU32 idx = reverse_order ? (count - 1u - i) : i;
                    (void)ms_session_packet_receive(dst, src_addr, pkts[idx], lens[idx], now);
                }
                count = 0u;
            }
        }
    }
    for (i = 0u; i < count; i++)
    {
        MsU32 idx = reverse_order ? (count - 1u - i) : i;
        (void)ms_session_packet_receive(dst, src_addr, pkts[idx], lens[idx], now);
    }
}

static void test_transport_agnostic_session(void)
{
    MsSessionConfig host_cfg, client_cfg;
    MsU64 host_need, client_need;
    void *host_mem, *c1_mem, *c2_mem, *c3_mem;
    MsSession *host, *c1, *c2, *c3;
    MsAddress host_addr = ms_address_opaque_make(100u);
    MsAddress c1_addr   = ms_address_opaque_make(201u);
    MsAddress c2_addr   = ms_address_opaque_make(202u);
    MsAddress c3_addr   = ms_address_opaque_make(203u);
    TestFrame world;
    TestInput in1, in2, got;
    MsU32 t, dropped = 0u;

    ms_session_config_init(&host_cfg);
    host_cfg.role = MS_ROLE_HOST;
    host_cfg.schema_id = 0x12345678u;
    host_cfg.frame_size = (MsU32)sizeof(TestFrame);
    host_cfg.input_size = (MsU32)sizeof(TestInput);
    host_cfg.slot_count = 3u; /* host + 2 clients */
    host_cfg.random_seed = 42u;
    host_cfg.use_zstd = 0; /* pure libc mode! */

    client_cfg = host_cfg;
    client_cfg.role = MS_ROLE_CLIENT;
    client_cfg.random_seed = 99u;

    host_need = ms_session_memory_size(&host_cfg);
    client_need = ms_session_memory_size(&client_cfg);
    /* Verify right-sized memory (not 3.2 MiB!) and client < host. */
    assert(host_need > 0u && host_need < 200000u);
    assert(client_need > 0u && client_need < host_need);

    host_mem = malloc((size_t)host_need);
    c1_mem   = malloc((size_t)client_need);
    c2_mem   = malloc((size_t)client_need);
    c3_mem   = malloc((size_t)client_need);
    assert(host_mem != NULL && c1_mem != NULL && c2_mem != NULL && c3_mem != NULL);

    host = ms_session_init(host_mem, host_need, &host_cfg);
    c1   = ms_session_init(c1_mem, client_need, &client_cfg);
    client_cfg.random_seed = 101u;
    c2   = ms_session_init(c2_mem, client_need, &client_cfg);
    client_cfg.random_seed = 102u;
    c3   = ms_session_init(c3_mem, client_need, &client_cfg);
    assert(host != NULL && c1 != NULL && c2 != NULL && c3 != NULL);

    assert(ms_session_is_compatible(host, 0x12345678u, (MsU32)sizeof(TestFrame), (MsU32)sizeof(TestInput)));
    assert(!ms_session_is_compatible(host, 0x12345679u, (MsU32)sizeof(TestFrame), (MsU32)sizeof(TestInput)));

    ms_session_client_server_set(c1, &host_addr);
    ms_session_client_server_set(c2, &host_addr);
    ms_session_client_server_set(c3, &host_addr);

    memset(&world, 0, sizeof world);
    memset(&in1, 0, sizeof in1);
    memset(&in2, 0, sizeof in2);

    /* Connect c1 and c2, run 100 ticks with loss, out-of-order delivery, and >32-tick outage. */
    for (t = 1u; t <= 120u; t++)
    {
        double now = (double)t / 60.0;
        int drop_c1 = (t == 2u || t == 18u || (t >= 40u && t < 80u));
        int reverse = (t % 3u == 0u);

        ms_session_time_advance(c1, now);
        ms_session_time_advance(c2, now);
        in1.seq = t;
        in1.dx = 1;
        in2.seq = t;
        in2.dx = -1;
        ms_session_client_input_queue(c1, &in1);
        ms_session_client_input_queue(c2, &in2);

        pump_packets(c1, &c1_addr, host, &host_addr, now, 0, 0, NULL);
        pump_packets(c2, &c2_addr, host, &host_addr, now, 0, 0, NULL);
        ms_session_time_advance(host, now);

        /* Drain WELCOME replies to clients. */
        {
            MsAddress to;
            MsU8 pkt[MS_DATAGRAM];
            MsU32 len = 0u;
            while (ms_session_packet_pop(host, &to, pkt, MS_DATAGRAM, &len))
            {
                if (ms_address_equal(&to, &c1_addr))
                    (void)ms_session_packet_receive(c1, &host_addr, pkt, len, now);
                else if (ms_address_equal(&to, &c2_addr))
                    (void)ms_session_packet_receive(c2, &host_addr, pkt, len, now);
            }
        }

        if (ms_session_host_input_get(host, 1u, &got) != 0u) world.scores[1] += (MsU32)(got.dx > 0 ? 1 : 0);
        if (ms_session_host_input_get(host, 2u, &got) != 0u) world.scores[2] += (MsU32)(got.dx < 0 ? 1 : 0);
        world.tick = t;
        world.grid[(t * 31u) % sizeof world.grid] = (MsU8)(t & 0xffu);

        ms_session_host_publish(host, &world);

        /* Route host packets to c1 (with drop/reorder) and c2 (clean). */
        {
            MsAddress to;
            MsU8 c1_pkts[16][MS_DATAGRAM];
            MsU32 c1_lens[16];
            MsU32 c1_n = 0u;
            MsU8 pkt[MS_DATAGRAM];
            MsU32 len = 0u;
            MsU32 k;
            while (ms_session_packet_pop(host, &to, pkt, MS_DATAGRAM, &len))
            {
                ms_session_send_account(host, len, 1);
                if (ms_address_equal(&to, &c1_addr))
                {
                    if (drop_c1) { dropped++; continue; }
                    if (c1_n < 16u)
                    {
                        memcpy(c1_pkts[c1_n], pkt, (size_t)len);
                        c1_lens[c1_n] = len;
                        c1_n++;
                    }
                    else (void)ms_session_packet_receive(c1, &host_addr, pkt, len, now);
                }
                else if (ms_address_equal(&to, &c2_addr))
                {
                    (void)ms_session_packet_receive(c2, &host_addr, pkt, len, now);
                }
            }
            for (k = 0u; k < c1_n; k++)
            {
                MsU32 idx = reverse ? (c1_n - 1u - k) : k;
                (void)ms_session_packet_receive(c1, &host_addr, c1_pkts[idx], c1_lens[idx], now);
            }
        }
    }

    assert(dropped > 32u);
    assert(ms_session_stats_get(host).count == 3u);
    assert(ms_session_client_frame_latest(c1) != NULL);
    assert(ms_session_client_frame_latest(c2) != NULL);
    assert(memcmp(ms_session_client_frame_latest(c1), &world, sizeof world) == 0);
    assert(memcmp(ms_session_client_frame_latest(c2), &world, sizeof world) == 0);

    /* Third client gets FULL while 2 slots are occupied. */
    ms_session_time_advance(c3, 3.0);
    ms_session_client_input_queue(c3, &in1);
    pump_packets(c3, &c3_addr, host, &host_addr, 3.0, 0, 0, NULL);
    pump_packets(host, &host_addr, c3, &c3_addr, 3.0, 0, 0, NULL);
    assert(ms_session_stats_get(c3).full == 1u);

    /* Input stall after > 0.25s returns zeroed input. */
    ms_session_time_advance(host, 3.5);
    assert(ms_session_host_input_get(host, 1u, &got) != 0u);
    assert(got.seq == 0u && got.dx == 0);

    /* c1 sends GOODBYE -> slot 1 opens -> c3 joins slot 1! */
    ms_session_client_disconnect_queue(c1);
    pump_packets(c1, &c1_addr, host, &host_addr, 3.6, 0, 0, NULL);
    ms_session_time_advance(host, 3.6);
    assert(ms_session_stats_get(host).count == 2u);

    ms_session_time_advance(c3, 3.7);
    ms_session_client_input_queue(c3, &in1);
    pump_packets(c3, &c3_addr, host, &host_addr, 3.7, 0, 0, NULL);
    pump_packets(host, &host_addr, c3, &c3_addr, 3.7, 0, 0, NULL);
    assert(ms_session_stats_get(c3).full == 0u);
    assert(ms_session_stats_get(c3).slot == 1u);

    /* Timeout (> 4s silence) clears c2 on host and triggers client reset. */
    ms_session_time_advance(host, 10.0);
    assert(ms_session_stats_get(host).count == 1u);
    ms_session_time_advance(c2, 10.0);
    assert(ms_session_stats_get(c2).slot == 0u);
    assert(ms_session_client_frame_latest(c2) == NULL);

    ms_session_destroy(host);
    ms_session_destroy(c1);
    ms_session_destroy(c2);
    ms_session_destroy(c3);
    free(host_mem);
    free(c1_mem);
    free(c2_mem);
    free(c3_mem);
}

/* A key must reach the client before it is refreshed, even with a short history.
   Then disconnect after the host has grouped the peer for the next delta. */
static void test_publish_progress(MsU32 history, MsU32 datagram)
{
    static MsU8 frame[32768];
    MsU8 input[64], got[64], packet[MS_DATAGRAM];
    MsSessionConfig cfg;
    MsSession *host, *client;
    MsAddress ha = ms_address_opaque_make(1u);
    MsAddress ca = ms_address_opaque_make(2u);
    MsAddress to;
    MsU32 t, length;
    MsU64 size;

    ms_session_config_init(&cfg);
    cfg.frame_size = (MsU32)sizeof frame;
    cfg.history_count = history;
    cfg.use_zstd = 0;
    cfg.slot_count = 2u;

    cfg.datagram_max = MS_HEADER_BYTES + 64u;
    cfg.input_size = 65u;
    assert(ms_session_memory_size(&cfg) == 0u);
    cfg.role = MS_ROLE_CLIENT;
    cfg.input_size = MS_INPUT_MAX;
    assert(ms_session_memory_size(&cfg) == 0u);

    cfg.datagram_max = datagram;
    cfg.input_size = (MsU32)sizeof input;
    size = ms_session_memory_size(&cfg);
    client = ms_session_init(malloc((size_t)size), size, &cfg);
    cfg.role = MS_ROLE_HOST;
    size = ms_session_memory_size(&cfg);
    host = ms_session_init(malloc((size_t)size), size, &cfg);
    assert(host != NULL && client != NULL);
    ms_session_client_server_set(client, &ha);
    memset(input, 0x5a, sizeof input);
    memset(frame, 0x33, sizeof frame);
    ms_session_client_input_queue(client, input);
    pump_packets(client, &ca, host, &ha, 0.0, 0, 0, NULL);
    pump_packets(host, &ha, client, &ca, 0.0, 0, 0, NULL);

    for (t = 1u; t <= history / 2u; t++)
    {
        double now = (double)t / 60.0;
        ms_session_client_input_queue(client, input);
        pump_packets(client, &ca, host, &ha, now, 0, 0, NULL);
        ms_session_time_advance(host, now);
        assert(ms_session_host_input_get(host, 1u, got) != 0u);
        assert(memcmp(input, got, sizeof got) == 0);
        ms_session_host_publish(host, frame);
        pump_packets(host, &ha, client, &ca, now, 0, 1, NULL);
    }
    assert(ms_session_stats_get(client).tick == 1u);
    assert(memcmp(ms_session_client_frame_latest(client), frame, sizeof frame) == 0);

    ms_session_client_input_queue(client, input);
    pump_packets(client, &ca, host, &ha, 0.1, 0, 0, NULL);
    frame[0]++;
    ms_session_host_publish(host, frame);
    assert(host->group_heads[history / 2u] == 1u);
    ms_session_client_disconnect_queue(client);
    pump_packets(client, &ca, host, &ha, 0.2, 0, 0, NULL);
    assert(!ms_session_packet_pop(host, &to, packet, MS_DATAGRAM, &length));

    ms_session_destroy(host);
    ms_session_destroy(client);
    free(host);
    free(client);
}

/* ---- Layer 3: Session helpers ---- */

static void test_session_helpers(void)
{
    MsEdgeStamp jump;
    MsInputRing ring;
    TestInput storage[8];
    TestInput cmd;
    MsU32 seq, first, end, i;
    MsSlotTable slots;
    MsU32 trans_ids[4], ent_ids[4], eid;
    MsInterpClock clk;
    MsRateMeter meter;

    ms_edge_stamp_init(&jump);
    assert(ms_edge_stamp_commit(&jump, 1u) == 0u);
    ms_edge_stamp_trigger(&jump);
    assert(ms_edge_stamp_commit(&jump, 5u) == 5u);
    assert(ms_edge_stamp_commit(&jump, 6u) == 5u); /* repeats 5 until next trigger */
    assert(ms_edge_stamp_is_fresh(5u, 4u, 5u));
    assert(!ms_edge_stamp_is_fresh(5u, 5u, 6u));

    ms_input_ring_init(&ring, storage, 8u, (MsU32)sizeof(TestInput));
    for (i = 1u; i <= 12u; i++)
    {
        cmd.seq = i;
        cmd.dx = (MsS32)i;
        cmd.jump_seq = 0u;
        seq = ms_input_ring_push(&ring, &cmd);
        assert(seq == i);
    }
    assert(!ms_input_ring_replay_range(&ring, 2u, &first, &end)); /* too old */
    assert(ms_input_ring_replay_range(&ring, 9u, &first, &end));
    assert(first == 10u && end == 13u);
    for (i = first; i < end; i++)
    {
        const TestInput *p = (const TestInput *)ms_input_ring_get(&ring, i);
        assert(p != NULL && p->seq == i && p->dx == (MsS32)i);
    }

    ms_slot_table_init(&slots, trans_ids, ent_ids, 4u, 2u);
    assert(ms_slot_table_sync(&slots, 1u, 0u, &eid) == MS_SLOT_VACANT && eid == 0u);
    assert(ms_slot_table_sync(&slots, 1u, 500u, &eid) == MS_SLOT_JOINED && eid == 2u);
    assert(ms_slot_table_sync(&slots, 1u, 500u, &eid) == MS_SLOT_ACTIVE && eid == 2u);
    assert(ms_slot_table_sync(&slots, 1u, 600u, &eid) == MS_SLOT_REPLACED && eid == 3u);
    assert(ms_slot_table_sync(&slots, 1u, 0u, &eid) == MS_SLOT_LEFT && eid == 0u);

    ms_interp_clock_init(&clk, 20.0f);
    ms_interp_clock_reset(&clk);
    assert(fabsf(ms_interp_clock_advance(&clk, 0.025f) - 0.5f) < 0.001f);
    assert(fabsf(ms_interp_f32(10.0f, 12.0f, 0.5f, 5.0f) - 11.0f) < 0.001f);
    assert(fabsf(ms_interp_f32(10.0f, 20.0f, 0.5f, 5.0f) - 20.0f) < 0.001f);

    ms_rate_meter_init(&meter);
    assert(fabsf(ms_rate_meter_update(&meter, 5000u, 1.0) - 5.0f) < 0.01f);
}

/* ---- Layer 4A: Loopback UDP smoke test ---- */

static void test_udp_wrapper(void)
{
    MsStream *host, *client;
    MsU16 port;
    TestFrame frame;
    TestInput in;
    MsU32 t;

    host = ms_open(NULL, 0u, 0xCAFE0001u, (MsU32)sizeof(TestFrame), (MsU32)sizeof(TestInput), 4u);
    assert(host != NULL);
    assert(ms_stream_session_get(host) != NULL);
    port = ms_port(host);
    assert(port != 0u);

    client = ms_open("127.0.0.1", port, 0xCAFE0001u, (MsU32)sizeof(TestFrame), (MsU32)sizeof(TestInput), 4u);
    assert(client != NULL);

    memset(&frame, 0, sizeof frame);
    memset(&in, 0, sizeof in);

    for (t = 1u; t <= 12u; t++)
    {
        double now = (double)t / 60.0;
        ms_poll(client, now);
        in.seq = t;
        in.dx = 1;
        ms_send(client, &in);
        ms_poll(host, now);
        frame.tick = t;
        frame.grid[t] = (MsU8)t;
        ms_publish(host, &frame);
        ms_poll(client, now);
    }

    assert(ms_latest(client) != NULL);
    assert(memcmp(ms_latest(client), &frame, sizeof frame) == 0);

    ms_close(client);
    ms_close(host);
}

/* ---- Layer 4B: Marshal schema hash, struct verify, pointer set & config sync ---- */

#if defined(MARSHAL_STREAM_USE_MARSHAL)

typedef struct DemoEntity {
    float  x;
    float  y;
    int32  health;
    uint32 flags;
} DemoEntity;

static void test_marshal_integration(void)
{
    MsMarshalField entity_fields[4];
    MsMarshalField bad_fields[4];
    MsMarshalField cfg_fields[4];
    MarshalStructMember m_members[4];
    MarshalHandleHeader *host_h, *guest_h;
    MarshalTypeID entity_type;
    MarshalAllocationID arr_id = MARSHAL_ALLOCATION_NULL, got_id;
    MarshalAccessReturnCode err;
    MsU32 h1, h2, packed_len;
    MsU8 wire_cfg[32];
    MsU32 i;
    float fval;
    int32 ival;
    uint32 uval;
    boolean bval;

    entity_fields[0].name = "x";      entity_fields[0].type = MARSHAL_TYPE_REAL32; entity_fields[0].vector_count = 1u; entity_fields[0].byte_offset = offsetof(DemoEntity, x);
    entity_fields[1].name = "y";      entity_fields[1].type = MARSHAL_TYPE_REAL32; entity_fields[1].vector_count = 1u; entity_fields[1].byte_offset = offsetof(DemoEntity, y);
    entity_fields[2].name = "health"; entity_fields[2].type = MARSHAL_TYPE_INT32;  entity_fields[2].vector_count = 1u; entity_fields[2].byte_offset = offsetof(DemoEntity, health);
    entity_fields[3].name = "flags";  entity_fields[3].type = MARSHAL_TYPE_UINT32; entity_fields[3].vector_count = 1u; entity_fields[3].byte_offset = offsetof(DemoEntity, flags);

    h1 = ms_marshal_schema_hash("DemoEntity", entity_fields, 4u, (MsU32)sizeof(DemoEntity));
    memcpy(bad_fields, entity_fields, sizeof bad_fields);
    bad_fields[2].type = MARSHAL_TYPE_UINT32;
    h2 = ms_marshal_schema_hash("DemoEntity", bad_fields, 4u, (MsU32)sizeof(DemoEntity));
    assert(h1 != 0u && h1 != h2);

    host_h = marshal_handle_create_root(16384u, "HostTest", MARSHAL_STRUCT_UNIT_NONE, "test");
    guest_h = marshal_handle_create_root(16384u, "GuestTest", MARSHAL_STRUCT_UNIT_NONE, "test");
    assert(host_h != NULL && guest_h != NULL);

    for (i = 0u; i < 4u; i++)
    {
        m_members[i].type = entity_fields[i].type;
        m_members[i].has_range = FALSE;
        m_members[i].has_default = FALSE;
        m_members[i].unit = MARSHAL_MEMBER_UNIT_NONE;
        m_members[i].vector = entity_fields[i].vector_count;
        m_members[i].name = (char *)entity_fields[i].name;
        m_members[i].comment = NULL;
    }
    entity_type = marshal_struct_allocate(host_h, "DemoEntity", NULL, MARSHAL_STRUCT_UNIT_NONE, 4u, m_members);
    assert(ms_marshal_struct_verify(host_h, entity_type, entity_fields, 4u));
    assert(!ms_marshal_struct_verify(host_h, entity_type, bad_fields, 4u));

    /* Safe pointer binding for a numeric array (avoids Marshal's number-pointer bug). */
    assert(marshal_allocation_allocate(host_h, 64u, MARSHAL_TYPE_UINT8, &arr_id, NULL, 0u, TRUE) != NULL);
    assert(ms_marshal_pointer_set(host_h, "tiles", MARSHAL_TYPE_POINTER_NUMBER, arr_id));
    got_id = marshal_pointer_root_get(host_h, "tiles", &err);
    assert(err == MARSHAL_ARC_SUCCESS && got_id == arr_id);

    /* Whitelisted Marshal root config sync (host -> guest). */
    marshal_real32_root_set_create(host_h, "gravity", 55.5f);
    marshal_int32_root_set_create(host_h, "max_health", 12);
    marshal_uint32_root_set_create(host_h, "floor", 7u);
    marshal_boolean_root_set_create(host_h, "friendly_fire", TRUE);

    marshal_real32_root_set_create(guest_h, "gravity", 1.0f);
    marshal_int32_root_set_create(guest_h, "max_health", 1);
    marshal_uint32_root_set_create(guest_h, "floor", 1u);
    marshal_boolean_root_set_create(guest_h, "friendly_fire", FALSE);

    cfg_fields[0].name = "gravity";       cfg_fields[0].type = MARSHAL_TYPE_REAL32;  cfg_fields[0].vector_count = 1u; cfg_fields[0].byte_offset = 0u;
    cfg_fields[1].name = "max_health";    cfg_fields[1].type = MARSHAL_TYPE_INT32;   cfg_fields[1].vector_count = 1u; cfg_fields[1].byte_offset = 4u;
    cfg_fields[2].name = "floor";         cfg_fields[2].type = MARSHAL_TYPE_UINT32;  cfg_fields[2].vector_count = 1u; cfg_fields[2].byte_offset = 8u;
    cfg_fields[3].name = "friendly_fire"; cfg_fields[3].type = MARSHAL_TYPE_BOOLEAN; cfg_fields[3].vector_count = 1u; cfg_fields[3].byte_offset = 12u;

    packed_len = ms_marshal_config_pack(host_h, cfg_fields, 4u, wire_cfg, (MsU32)sizeof wire_cfg);
    assert(packed_len == 16u);
    assert(!ms_marshal_config_unpack(guest_h, cfg_fields, 4u, wire_cfg, 12u)); /* wrong size */
    assert(ms_marshal_config_unpack(guest_h, cfg_fields, 4u, wire_cfg, packed_len));

    fval = marshal_real32_root_get(guest_h, "gravity", 0.0f, &err);
    assert(err == MARSHAL_ARC_SUCCESS && fabsf(fval - 55.5f) < 0.0001f);
    ival = marshal_int32_root_get(guest_h, "max_health", 0, &err);
    assert(err == MARSHAL_ARC_SUCCESS && ival == 12);
    uval = marshal_uint32_root_get(guest_h, "floor", 0u, &err);
    assert(err == MARSHAL_ARC_SUCCESS && uval == 7u);
    bval = marshal_boolean_root_get(guest_h, "friendly_fire", FALSE, &err);
    assert(err == MARSHAL_ARC_SUCCESS && bval);

    marshal_handle_free(host_h);
    marshal_handle_free(guest_h);
}

#endif /* MARSHAL_STREAM_USE_MARSHAL */

/* ---- Fuzz untrusted network packets and codec buffers under ASan + UBSan ---- */

static void test_fuzz_untrusted_input(void)
{
    static MsU8 scratch[MS_BLOCK_LIMIT];
    static MsU8 base[512], out[512], fuzz_pkt[MS_DATAGRAM + 16u];
    MsCodec codec;
    MsSessionConfig host_cfg, client_cfg;
    void *hmem, *cmem;
    MsSession *host, *client;
    MsAddress host_addr = ms_address_opaque_make(1u);
    MsAddress peer_addr = ms_address_opaque_make(2u);
    MsU32 rng = 0x13579bdfu;
    MsU32 iter, i, len;

    assert(ms_codec_init(&codec, scratch, (MsU32)sizeof scratch, 1, 1));
    memset(base, 0x42, sizeof base);

    /* Fuzz delta codec decoder with 10,000 arbitrary/mutated payloads. */
    for (iter = 0u; iter < 10000u; iter++)
    {
        len = test_rng_next(&rng) % (sizeof base + 16u);
        for (i = 0u; i < len; i++) fuzz_pkt[i] = (MsU8)(test_rng_next(&rng) & 0xffu);
        if (len > 0u && (iter & 3u) != 0u) fuzz_pkt[0] = (MsU8)(iter % 4u);
        (void)ms_frame_decode(&codec, out, (MsU32)sizeof out, (iter & 1u) ? base : NULL, fuzz_pkt, len);
    }

    /* Fuzz host & client MsSession packet parsers with 20,000 packets (half with valid magic/schema). */
    ms_session_config_init(&host_cfg);
    host_cfg.role = MS_ROLE_HOST;
    host_cfg.schema_id = 0x55aa55aau;
    host_cfg.frame_size = 512u;
    host_cfg.input_size = 16u;
    host_cfg.slot_count = 8u;
    host_cfg.random_seed = 777u;
    host_cfg.datagram_max = MS_HEADER_BYTES + 216u;
    host_cfg.use_zstd = 0;

    client_cfg = host_cfg;
    client_cfg.role = MS_ROLE_CLIENT;
    client_cfg.random_seed = 888u;

    hmem = malloc((size_t)ms_session_memory_size(&host_cfg));
    cmem = malloc((size_t)ms_session_memory_size(&client_cfg));
    assert(hmem != NULL && cmem != NULL);
    host = ms_session_init(hmem, ms_session_memory_size(&host_cfg), &host_cfg);
    client = ms_session_init(cmem, ms_session_memory_size(&client_cfg), &client_cfg);
    assert(host != NULL && client != NULL);
    ms_session_client_server_set(client, &host_addr);

    /* Establish a real baseline on client first so we verify fuzzing never corrupts live state. */
    {
        MsU8 dummy_in[16];
        memset(dummy_in, 7, sizeof dummy_in);
        for (iter = 1u; iter <= 5u; iter++)
        {
            double now = (double)iter / 60.0;
            ms_session_time_advance(client, now);
            ms_session_client_input_queue(client, dummy_in);
            pump_packets(client, &peer_addr, host, &host_addr, now, 0, 0, NULL);
            ms_session_time_advance(host, now);
            pump_packets(host, &host_addr, client, &peer_addr, now, 0, 0, NULL);
            ms_session_host_publish(host, base);
            pump_packets(host, &host_addr, client, &peer_addr, now, 0, 0, NULL);
        }
        assert(ms_session_client_frame_latest(client) != NULL);
        assert(memcmp(ms_session_client_frame_latest(client), base, sizeof base) == 0);
    }

    for (iter = 0u; iter < 20000u; iter++)
    {
        MsAddress fake = ms_address_opaque_make((iter & 7u) == 0u ? 1u : (MsU64)(iter % 13u));
        len = test_rng_next(&rng) % (host_cfg.datagram_max + 8u);
        for (i = 0u; i < len; i++) fuzz_pkt[i] = (MsU8)(test_rng_next(&rng) & 0xffu);
        if (len >= MS_HEADER_BYTES && (iter & 1u) == 0u)
        {
            ms_internal_u32_write_le(fuzz_pkt + 0, MS_WIRE_MAGIC);
            ms_internal_u32_write_le(fuzz_pkt + 4, 0x55aa55aau);
            if ((iter & 3u) == 0u)
            {
                /* Inject valid client nonce/session/slot to exercise header validation. */
                ms_internal_u32_write_le(fuzz_pkt + 8, (MsU32)MS_PKT_STATE);
                ms_internal_u32_write_le(fuzz_pkt + 12, client->peers[0].nonce);
                ms_internal_u32_write_le(fuzz_pkt + 16, client->peers[0].session);
                ms_internal_u32_write_le(fuzz_pkt + 20, client->stats.slot);
            }
        }
        (void)ms_session_packet_receive(host, &fake, fuzz_pkt, len, 1.0);
        (void)ms_session_packet_receive(client, &host_addr, fuzz_pkt, len, 1.0);
    }

    assert(memcmp(ms_session_client_frame_latest(client), base, sizeof base) == 0);

    /* Exercise real multipart deltas. Alternate valid changes with a damaged
       final block, and verify a failed decode leaves the confirmed bytes intact. */
    for (iter = 0u; iter < 512u; iter++)
    {
        MsU8 input[16], packet[MS_DATAGRAM];
        MsAddress to;
        MsU32 before = ms_session_stats_get(client).tick;
        MsU32 changed = 16u + test_rng_next(&rng) % 8u;
        MsU32 parts = 0u;
        int reject = (iter & 1u) == 0u;
        double now = 2.0 + (double)iter / 60.0;

        memcpy(out, base, sizeof out);
        for (i = 0u; i < changed; i++)
            out[i * MS_BLOCK_SIZE] ^= (MsU8)(1u + test_rng_next(&rng) % 255u);
        memset(input, 0, sizeof input);
        ms_session_time_advance(client, now);
        ms_session_client_input_queue(client, input);
        pump_packets(client, &peer_addr, host, &host_addr, now, 0, 0, NULL);
        ms_session_time_advance(host, now);
        ms_session_host_publish(host, out);
        while (ms_session_packet_pop(host, &to, packet, MS_DATAGRAM, &len))
        {
            MsWireHeader header;
            int accepted;
            ms_internal_header_unpack(&header, packet);
            assert(header.base == before && header.part == parts);
            if (parts == 0u) assert(packet[MS_HEADER_BYTES] == MS_WIRE_BLOCKS);
            if (parts == 1u && reject)
            {
                /* The last 18 bytes hold the index and data of the final block. */
                assert(len >= MS_HEADER_BYTES + 2u + MS_BLOCK_SIZE);
                ms_internal_u16_write_le(packet + len - MS_BLOCK_SIZE - 2u, 0u);
            }
            accepted = ms_session_packet_receive(client, &host_addr, packet, len, now);
            assert(accepted == (parts == 0u || !reject));
            parts++;
        }
        assert(parts == 2u && client->asm_received == parts);
        if (!reject) memcpy(base, out, sizeof base);
        assert(ms_session_stats_get(client).tick == (reject ? before : ms_session_stats_get(host).tick));
        assert(memcmp(ms_session_client_frame_latest(client), base, sizeof base) == 0);
    }

    ms_session_destroy(host);
    ms_session_destroy(client);
    ms_codec_destroy(&codec);
    free(hmem);
    free(cmem);
}

int main(void)
{
    test_range_coder();
    test_codec();
    test_transport_agnostic_session();
    test_publish_progress(2u, MS_DATAGRAM);
    test_publish_progress(4u, MS_HEADER_BYTES + 64u);
    test_session_helpers();
    test_udp_wrapper();
#if defined(MARSHAL_STREAM_USE_MARSHAL)
    test_marshal_integration();
#endif
    test_fuzz_untrusted_input();
#if defined(MARSHAL_STREAM_USE_MARSHAL)
    puts("stream_test (C99 + Marshal): range coder, delta codec, transport-agnostic session, helpers, UDP, Marshal, and 30,000 fuzz iterations + 512 multipart cases passed");
#else
    puts("stream_test: range coder, delta codec, transport-agnostic session, helpers, UDP, and 30,000 fuzz iterations + 512 multipart cases passed");
#endif
    return 0;
}
