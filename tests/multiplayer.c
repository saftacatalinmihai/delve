/* A real host simulation, independent nonblocking UDP clients, no window or
   save I/O. Time only the work the hosting machine would actually do. */
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#define MARSHAL_STREAM_IMPLEMENTATION
#define MARSHAL_STREAM_USE_ZSTD
#define MARSHAL_STREAM_USE_UDP
#include "game.c"
#include <sys/socket.h>

static GameState host, client;
static MsStream *peers[DELVE_PLAYERS];
static uint8 raw[MS_FRAME_MAX], base[MS_FRAME_MAX], encoded[MS_FRAME_MAX+1], restored[MS_FRAME_MAX];

/* Linker wrapper discards selected real datagrams only in this test binary. */
static int discard, discarded;
ssize_t __real_recvfrom(int, void *, size_t, int, struct sockaddr *, socklen_t *);
ssize_t __wrap_recvfrom(int fd, void *data, size_t capacity, int flags, struct sockaddr *address, socklen_t *size)
{
    ssize_t n;
    do
    {
        n = __real_recvfrom(fd,data,capacity,flags,address,size);
        if (n <= 0 || !discard) return n;
        discarded++;
        discard--;
    } while (1);
}

static void codec_test(void)
{
    uint32 size, bytes, i;
    for (size = 1; size <= MS_FRAME_MAX; size = size*2+1)
    {
        raw[size-1] = 77;
        bytes = ms_encode(encoded,size+1,raw,base,size);
        assert(bytes && ms_decode(restored,size,base,encoded,bytes));
        assert(!memcmp(raw,restored,size));
        bytes = ms_encode(encoded,size+1,raw,NULL,size);
        assert(bytes && ms_decode(restored,size,NULL,encoded,bytes));
        assert(!memcmp(raw,restored,size));
        assert(!ms_decode(restored,size,NULL,encoded,bytes-1));
    }
    for (i = 0; i < MS_FRAME_MAX; i++) raw[i] = (uint8)hash_uint32(i);
    bytes = ms_encode(encoded,sizeof encoded,raw,base,sizeof raw);
    assert(bytes && ms_decode(restored,sizeof restored,base,encoded,bytes));
    assert(!memcmp(raw,restored,sizeof raw));
    memcpy(base,raw,sizeof raw);
    raw[4]++;
    raw[MS_FRAME_MAX-1]++;
    bytes = ms_encode(encoded,sizeof encoded,raw,base,sizeof raw);
    assert(bytes == 37);
    assert(!ms_decode(restored,sizeof restored,NULL,encoded,bytes));
    assert(!ms_decode(restored,sizeof restored,base,encoded,bytes-1));
    encoded[1] = encoded[2] = 255;
    assert(!ms_decode(restored,sizeof restored,base,encoded,bytes));
    for (i = 0; i < 2048; i += 16) raw[i]++;
    bytes = ms_encode(encoded,sizeof encoded,raw,base,sizeof raw);
    assert(bytes && ms_decode(restored,sizeof restored,base,encoded,bytes));
    assert(!memcmp(raw,restored,sizeof raw));
    assert(!ms_decode(restored,sizeof restored,base,encoded,bytes-1));
    assert(!ms_encode(encoded,0,raw,base,sizeof raw));
    assert(!ms_decode(restored,sizeof restored,base,encoded,0));
}

static MsStream *open_stream(const char *address, uint16_t port, uint32 slots)
{
    MsStream *s = ms_open(address,port,DELVE_SCHEMA,sizeof(NetFrame),sizeof(Command),slots);
    if (!s) { perror("ms_open"); exit(1); }
    return s;
}

static double milliseconds(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC,&t);
    return 1000.0*t.tv_sec + 1e-6*t.tv_nsec;
}

static int compare_time(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x>y)-(x<y);
}

static void connect_test(GameConfig *config)
{
    MsStream *server = host.net.stream;
    MsStream *extra;
    uint32 t;
    Command cmd = {0};
    GameConfig local = *config;
    uint16_t port = ms_port(server);
    float start = 0;
    client.net.stream = open_stream("127.0.0.1",port,2);
    for (t = 1; t <= 120; t++)
    {
        double now = t/60.0;
        ms_poll(client.net.stream,now);
        cmd.sequence = t;
        cmd.right = 1;
        if (t == 12) cmd.jump = 12;
        ms_send(client.net.stream,&cmd);
        ms_poll(server,now);
        network_host_tick(&host,config,(Command){.sequence=t});
        /* Lose the first keyframe fragment and the terrain update, then
           interrupt downstream traffic longer than the baseline ring. */
        if (t == 2 || t == 31 || (t >= 65 && t < 102)) discard = 1000;
        ms_poll(client.net.stream,now);
        discard = 0;
        if (t > 6 && t != 31 && (t < 65 || t > 108))
        {
            assert(network_receive(&client,&local));
            assert(client.net.local == 1 && client.net.count == 2);
            assert(client.run->level == host.run->level && client.run->tonics == host.run->tonics);
            assert(client.run->seals == host.run->seals && client.run->gear == host.run->gear);
            assert(!memcmp(host.tiles,client.tiles,sizeof(NetFrame)-offsetof(NetFrame,tiles)));
            assert(!memcmp(&host.net.frame.guests[1].body,client.player,sizeof(Player)));
            if (t == 7) start = client.player->x;
            if (t == 12) assert(client.player->vy < 0);
            if (t == 20) assert(client.player->x > start);
        }
        if (t == 30) world_tile_set(&host,10,10,TK_TORCH);
        if (t == 45) { host.run->floor++; floor_enter(&host,config); }
        if (t == 60) assert(client.run->floor == host.run->floor);
    }
    assert(discarded > 32);
    /* Only the guest mines this tile. Placement must consume shared stock. */
    {
        Guest *g = &host.net.frame.guests[1];
        int32 x = (int32)g->body.x, y = (int32)(g->body.y+0.5f);
        uint32 torches = host.run->inventory[TK_TORCH];
        world_tile_set(&host,x,y,TK_AIR);
        world_tile_set(&host,x+1,y,TK_STONE);
        cmd = (Command){.sequence=121,.aim={x+0.5f,y+0.5f},.use=1,.place=1};
        for (t = 121; t < 133; t++)
        {
            cmd.sequence = t;
            ms_send(client.net.stream,&cmd);
            ms_poll(server,t/60.0);
            network_host_tick(&host,config,(Command){.sequence=t});
            ms_poll(client.net.stream,t/60.0);
            assert(network_receive(&client,&local));
            if (t == 121)
            {
                assert(client.tiles[y][x] == TK_TORCH);
                assert(client.run->inventory[TK_TORCH]+1 == torches);
                cmd.place = 0;
            }
        }
        assert(client.tiles[y][x] == TK_AIR && host.tiles[y][x] == TK_AIR);
        assert(host.run->mine_progress == 0);
    }
    /* Local prediction and replay stop at the most recently processed input. */
    {
        PlayerInput move = { .move_x = -1, .jump_pressed = 1, .jump_held = 1 };
        client.net.sequence = 132;
        network_step(&client,&local,move,(Vector2){0},0,0,NET_DT);
        assert(client.player->vx < 0);
        ms_poll(server,2.25);
        network_host_tick(&host,config,(Command){.sequence=133});
        network_step(&client,&local,move,(Vector2){0},0,0,NET_DT);
        ms_poll(client.net.stream,2.26);
        assert(network_receive(&client,&local));
        assert(client.net.frame.guests[1].processed == 133);
        assert(client.player->x < host.net.frame.guests[1].body.x);
    }
    /* A line and a sign of the guest reach both sides once, though every input repeats them. */
    {
        cmd = (Command){.sequence=133,.say_tick=134,.say_kind=TALK_SAY,.say="hi"};
        for (t = 134; t < 260; t++)
        {
            cmd.sequence = t;
            if (t == 200) { cmd.say_tick = t; cmd.say_kind = TALK_SIGN; strcpy(cmd.say,"camp"); }
            ms_send(client.net.stream,&cmd);
            ms_poll(server,2.26);
            network_host_tick(&host,config,(Command){.sequence=t});
            ms_poll(client.net.stream,2.26);
            assert(network_receive(&client,&local));
        }
        assert(host.talk.said == 1 && client.talk.lines[0].slot == 1 && !strcmp(client.talk.lines[0].text,"hi"));
        assert(!strcmp(client.talk.signs[0].text,"camp") && sign_near(&host,&host.net.frame.guests[1].body));
        assert(!memcmp(&client.talk,&host.talk,sizeof host.talk));
    }
    /* What the host does not take never comes back, and only then is its writer told. */
    {
        uint32 kept, unshown = 0;
        client.net.sequence = t;                /* the commands above were made by hand */
        for (kept = 0; kept < 2; kept++)
        {
            uint32 end = t+300, said = host.talk.said;
            host.net.talk_held = (uint8)!kept;
            client.net.pending_say = TALK_SAY;
            strcpy(client.net.pending_text,kept ? "a kind word" : "an unkind word");
            for (; t < end; t++)
            {
                network_step(&client,&local,(PlayerInput){0},(Vector2){0},0,0,NET_DT);
                ms_poll(server,2.26);
                network_host_tick(&host,config,(Command){.sequence=t});
                ms_poll(client.net.stream,2.26);
                assert(network_receive(&client,&local));
                talk_update(&client,config,NET_DT);
                if (t == end-120) assert(client.unshown == unshown);
            }
            assert(host.talk.said == said+kept && client.net.say_tick);
            unshown += !kept;
            assert(client.unshown == unshown && !strncmp(client.notice,"Message not shown",17));
        }
        assert(host.net.order_count == 1 && !strcmp(host.net.orders[0].text,"an unkind word"));
        host.net.talk_held = 0;
    }
    extra = open_stream("127.0.0.1",port,2);
    ms_send(extra,&cmd);
    ms_poll(server,2.3);
    ms_poll(extra,2.3);
    assert(ms_stats(extra).full);
    ms_close(client.net.stream);
    ms_poll(server,2.4);
    assert(ms_stats(server).count == 1);
    ms_poll(extra,2.5);
    ms_send(extra,&cmd);
    ms_poll(server,2.5);
    ms_poll(extra,2.5);
    assert(ms_stats(extra).slot == 1);
    ms_close(extra);
    ms_close(server);
    puts("codec, join, loss recovery, prediction, guest tools, floor change, talk and what never came back, capacity and slot reuse passed");
}

#define SAMPLES 240
static void load_test(GameConfig *config, uint32 players)
{
    uint32 i,t,received = 0, worst = 0;
    uint64 before = 0;
    double times[SAMPLES], start;
    MsStream *server = host.net.stream;
    for (i = 1; i < players; i++) peers[i] = open_stream("127.0.0.1",ms_port(server),players);
    for (i = 0; i < 1000 && host.run->enemy_count < 14; i++)
        enemy_spawn_try(&host,config);
    for (t = 1; t <= 60+SAMPLES; t++)
    {
        Command cmd = {0};
        double now = t/60.0;
        cmd.sequence = t;
        for (i = 1; i < players; i++)
        {
            uint32 phase = t+hash_uint32(i)%8192;
            cmd.right = phase%(92+i%61) < 46+i%31;
            cmd.left = !cmd.right;
            cmd.held = phase%65 < 19;
            cmd.jump = t-phase%65;
            if (cmd.jump > t) cmd.jump = 0;
            /* Mix ages of acknowledged baselines by skipping some sends. */
            if (t <= 60 || i%4 == 0 || phase%7 > i%4-1) ms_send(peers[i],&cmd);
        }
        start = milliseconds();
        ms_poll(server,now);
        network_host_tick(&host,config,(Command){.sequence=t,.right=1});
        particle_array_update(&host,NET_DT);
        if (t > 60) times[t-61] = milliseconds()-start;
        if (t == 60) before = ms_stats(server).sent_bytes;
        for (i = 1; i < players; i++)
        {
            MsStats stats;
            ms_poll(peers[i],now);
            stats = ms_stats(peers[i]);
            if (t <= 60) continue;
            if (stats.tick == t) received++;
            if (t-stats.tick > worst) worst = t-stats.tick;
        }
    }
    assert(host.net.count == players);
    qsort(times,SAMPLES,sizeof *times,compare_time);
    printf("%u players   host ms p50 %.3f p95 %.3f max %.3f   upstream %.2f Mbps   %.2f%% updates   worst lag %u ticks   send errors %llu\n",
           players,times[SAMPLES/2],times[95*SAMPLES/100],times[SAMPLES-1],
           (ms_stats(server).sent_bytes-before)*8.0*60/1e6/SAMPLES,
           received*100.0/SAMPLES/(players-1),worst,(unsigned long long)ms_stats(server).send_errors);
    for (i = 1; i < players; i++)
    {
        const NetFrame *f = ms_latest(peers[i]);
        assert(f && !memcmp(f,&host.net.frame,sizeof *f));
        ms_close(peers[i]);
    }
    ms_close(server);
}

int main(int argc, char **argv)
{
    MarshalHandleHeader *h = config_create_default();
    GameConfig config = config_read(h);
    uint32 slots = argc > 1 ? (uint32)atoi(argv[1]) : 2;
    if (slots < 2 || slots > DELVE_PLAYERS) return 1;
    codec_test();
    config.world_seed = 1546;
    game_state_init(&host,&config);
    game_state_init(&client,&config);
    assert(save_layout_create(&host,1));
    assert(save_layout_create(&client,1));
    host.net.stream = open_stream(NULL,0,slots);
    host.run->rng_state = 29;
    run_start(&host,&config);
    if (argc > 1) load_test(&config,slots);
    else connect_test(&config);
    marshal_handle_free(h);
    return 0;
}
