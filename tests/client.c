/* The browser's side of the game (browser_stream.h and the client half of
   multiplayer.c) as a native object, so client_test.c can run it against the
   real room. Both sides are the whole game, hence the renamed symbols; what
   they still share is the same code, and the linker keeps one copy. */
#define ms_open  client_ms_open
#define ms_close client_ms_close
#define ms_poll  client_ms_poll
#define ms_send  client_ms_send
#define ms_input client_ms_input
#define ms_publish client_ms_publish
#define ms_stats client_ms_stats
#define ms_latest client_ms_latest
#define ms_port  client_ms_port
#define ms_compatible client_ms_compatible
#define app_init client_app_init
#define app_frame client_app_frame
#define app_shutdown client_app_shutdown
#define GLIDE_SECONDS 0.06f     /* as in the browser: updates come 20 times a second */
#include "../src/game.c"
#include "client.h"

int client_closed;
ClientDrawn client_drawn;
#define EMSCRIPTEN_KEEPALIVE
#define EM_ASM_INT(...) 1
#define EM_ASM_SEND(...) client_output(bytes, length)
#define EM_ASM_CLOSE(...) (client_closed = 1)
#define EM_ASM_PICK(a, b, c, name, ...) name
#define EM_ASM(...) EM_ASM_PICK(__VA_ARGS__, EM_ASM_SEND, EM_ASM_SEND, EM_ASM_CLOSE, 0)(__VA_ARGS__)
#include "../src/browser_stream.h"

MsStream *ms_open(const char *host, uint16_t port, uint32_t schema, uint32_t frame, uint32_t input, uint32_t slots)
{
    (void)host; (void)port; (void)schema; (void)frame; (void)input; (void)slots;
    return NULL;
}
void ms_close(MsStream *s) { (void)s; }
void ms_publish(MsStream *s, const void *frame) { (void)s; (void)frame; }
uint32_t ms_input(const MsStream *s, uint32_t slot, void *out) { (void)s; (void)slot; (void)out; return 0; }
uint16_t ms_port(const MsStream *s) { (void)s; return 0; }
int ms_compatible(const MsStream *s, uint32_t schema, uint32_t frame, uint32_t input) { (void)s; (void)schema; (void)frame; (void)input; return 1; }

static GameState client;
static GameConfig client_config;

void client_start(void)
{
    MarshalHandleHeader *h = config_create_default();
    client_config = config_read(h);
    marshal_handle_free(h);
    memset(&client, 0, sizeof client);
    game_state_init(&client, &client_config);
    save_layout_create(&client, 1);
    client.net.stream = &browser_stream;
    delve_web_reset();
}

void client_reconnect(void) { delve_web_reset(); }

uint32_t *client_tool(void) { return &client.run->hotbar_index; }

uint8_t *client_map(void) { return client.explored[0]; }

int client_receive(const uint8_t *bytes, uint32_t length)
{
    memcpy(delve_web_rx_buf(), bytes, length);
    return delve_web_rx(length);
}

int client_frame(ClientInput in, float dt)
{
    PlayerInput move = { 0, in.jump, in.jump };
    Vector2 aim;
    client_ms_poll(&browser_stream, 0);
    if (!network_receive(&client, &client_config)) return 0;
    client.net.pending_actions |= (uint8)in.actions;
    if (in.recipe) client.net.pending_recipe = (uint8)in.recipe;
    aim = in.use ? vector2_make(client.player->x + 3, client.player->y) : vector2_make(client.player->x - 18, client.player->y - 25);
    network_step(&client, &client_config, move, aim, in.use, 0, dt);
    {
        Player player = *client.player;
        Enemy enemy = client.enemies[0];
        network_show(&client, &client_config);
        client_drawn = (ClientDrawn){ client.player->x, client.player->y, client.enemies[0].x, client.enemies[0].y };
        network_hide(&client);
        /* Drawing must leave nothing behind for aiming and prediction. */
        if (memcmp(&player, client.player, sizeof player) || memcmp(&enemy, client.enemies, sizeof enemy)) abort();
    }
    return 1;
}
