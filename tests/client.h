#include <stdint.h>

/* One drawn frame of a touch screen. jump, use, actions and recipe as the game reads them.
   use aims to the right; without a finger the aim is the corner of the screen, up and left. */
typedef struct { int jump, use, actions, recipe; } ClientInput;

void client_start(void);
void client_reconnect(void);            /* what the page does when its socket closes */
uint32_t *client_tool(void);            /* the slot the player has picked */
uint8_t *client_map(void);              /* the tiles seen so far, row by row */
int client_receive(const uint8_t *bytes, uint32_t length);
int client_frame(ClientInput in, float dt);     /* zero while there is no mine */

/* Where the last frame drew the own miner and the first enemy. */
typedef struct { float x, y, enemy_x, enemy_y; } ClientDrawn;
extern ClientDrawn client_drawn;

void client_output(const uint8_t *bytes, uint32_t length);      /* given by the test */
extern int client_closed;               /* the client hung up by itself */
