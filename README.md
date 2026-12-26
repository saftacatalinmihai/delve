# Delve · Echoes Below

A roguelike 2D mining platformer in the spirit of Terraria, written in plain C on
raylib, with every tunable stored in a live [Marshal](vendor/marshal) schema and
edited in-game through the Seduce-style radial UI (`marshal_raylib_ui.h`).

Each run is a new procedural world. Break three sun chests to wake the floor's
guardian. Its eye flashes before it fires; watch for the faster second phase.
Kill it to pull the violet gate up to you and to raise three altars, or find the
original exit deep below. The gate leads to a harder floor. Death ends solo runs; co-op players respawn.

**First descent:** hold the left mouse button on the glowing chest to your right.
Open the field forge with C, make a copper drill, then hold S. Follow the mint
arrow to each remaining chest. Auto-dig stops on the floor of unopened shrines;
walk closer or mine manually if the next chest is out of reach. Gather ore for
the forge, hunt slimes, bats and fire wisps, and earn XP from ore, chests and
enemies. A level adds one heart, and even levels also raise weapon damage.
Level 20 is the cap. Gear, consumables, gold and levels travel between floors.

**No two runs alike** (`src/depths.h`):

- **Relics:** a guardian leaves three on altars. Hold the pick on one to take it; the
  others crumble. There are twelve, they last for the run, and they combine: the Arena
  stone makes the fallen take their neighbours along, Hot reload turns each of those
  into another dash.
- **Guardians** take turns: the Hollow Warden, the Allocator, the Complexity Demon.
- **Twists:** from the second floor on, every floor bends one rule, such as its gravity,
  its ore or your light. The floor's title says which.
- **Chains:** kill again within 4.5 seconds and foes pay more. Every fifth drops a heart.
  Alone, a blow ends the chain.
- **Secrets:** every floor hides a closed room, and something on that floor knows the way.
  Carved stones are worth reading. There are things nobody tells you about.
- **The miner's log** (`L`, or tap **?** twice) keeps what you have found between runs:
  48 discoveries, and every twelve add a tonic to the start of a solo run. It is a line
  of text in `<save>.log`, or in the browser's `localStorage`; the server has none of it.

The field forge has seven recipes: speed up mining, temper the Dawnblade,
add a second arrow, unlock the homing Prism rod, double-jump with Sky boots,
brew a healing tonic or craft a torch kit. The forge and field notes pause play.
The original stereo score changes with depth and danger. All music and 17 sound
effects are synthesized, so the game needs no external audio assets.

## Build and run

The native Linux build needs gcc, make, raylib and libzstd, including their C headers.

```sh
make        # build/delve (host) + build/libgame.so (game module)
make run    # build and start
make hot    # rebuild only the game module; the running game reloads it live
```

`F6` inside the window runs `make hot` for you. A change to `GameState`'s layout
is detected on reload and starts a fresh run instead of reading stale memory.

## LAN co-op on Linux

Run the same build on all machines. Start a host, then launch one guest per
additional player. The optional last number on the host is the total player
limit, including the host. It defaults to 32 and accepts 2 through 384.

```sh
./build/delve --host 7777 32
./build/delve --join 127.0.0.1:7777
```

For another computer, replace `127.0.0.1` with the host's LAN IPv4 address.
The host listens on all IPv4 interfaces. Use a trusted network where the chosen
UDP port is reachable. The protocol has no authentication or encryption.
Browser and phone guests use the [WebSocket gateway](server/README.md), not raw UDP.
Use the **same revision** for the gateway and native hosts: the Echoes co-op
schema also replicates XP, gear, projectiles, dash, and shared shrine progress.

- The host continues its normal Marshal run. All players share inventory, gold,
  kills and floor progress. Each miner has independent movement, health, hotbar
  selection and mining progress. Death respawns that player at the entrance.
  Any miner entering the portal takes the party down one floor.
- Only the host writes the run, regenerates terrain with F5 and sets game
  physics. Keep one host or solo process per save directory. Guest bodies are
  transient. Guests use a private in-memory Marshal world, local exploration and
  camera, and a separate, manually saved `delve_guest_config.marshal`.
- Ctrl + Right-Click another miner or the cyan network readout to open
  **NETWORK**. Guests can switch prediction and remote smoothing on and off.
  Everyone can toggle player numbers and debug drawing. Teammates are marked
  in cyan on the minimap.
- Change gameplay code with the usual hot reload. Restart after changing the
  stream library, host API or network layout. Bump `DELVE_SCHEMA` on incompatible
  protocol changes.

### Chat and signs

A line has at most 60 characters and shows for a few seconds. A sign stays on its
tile until somebody takes it away, digs out its ground, builds in its place or the
party goes deeper. There are at most 64 per floor and 8 per miner; one more replaces
the oldest. Everybody may change every sign. Text is plain ASCII, the letters the
pixel font has: browsers take the accents off first. A player may speak about once a
second. The public mine judges texts before it shows them
([server/README.md](server/README.md#the-filter-for-chat-and-signs)); solo and LAN
games have no filter. Whoever wrote a text that never appears is told after four
seconds. `show_chat` (**NETWORK**) hides the lines.
Signs also work alone. They are kept in a small file next to the run
(`<save>.signs`), so the format of the run itself has not changed.

### Replication

[Marshal Stream](lib/marshal_stream/README.md) is a standalone single-header C library (`lib/marshal_stream/marshal_stream.h`).
The host runs the game at 60 ticks per second. It copies selected Marshal
allocations and transient players into one fixed-layout frame, leaving out the
save header, exploration, textures, lighting and particles. A complete Zstd
snapshot starts the connection. Most subsequent packets contain changed
16-byte blocks relative to a snapshot the guest acknowledged. Guests sharing
a baseline share one encode on the host.

Guests immediately simulate movement locally. When confirmed state arrives,
they replay unacknowledged movement against the new terrain. The host resolves
tools, damage, loot and collisions. A slow or disconnected guest never blocks
the simulation. Each stream has 32 frames of history, about 12 MB for Delve.

### Tests and capacity

```sh
make test                          # codec and UDP gameplay tests
make bench                         # 2, 8, 16, 32, 64 and 128 players
./build/multiplayer_test 256        # one capacity run, 2 through 384
```

The tests use temporary in-memory runs and real local UDP sockets. The
integration test discards packets during join and terrain edits, then drops
more than a full history of snapshots to exercise resynchronization.
The benchmark simulates one host and N−1 independent UDP clients in a single
process. Each client decodes updates and acknowledges snapshots. It varies
movement and input send intervals and starts with 14 enemies. After 60 warmup
ticks it measures 240 ticks without sleeping. The largest test needs roughly
5 GB of memory.

Example results on a Ryzen 7 8845HS, with all measured updates received on
loopback. Upload is calculated for 60 Hz and includes the stream header.
IP, UDP and link overhead are extra.

| Total players | Host tick p95 | Aggregate host upload |
| ---: | ---: | ---: |
| 2 | 0.20 ms | 0.26 Mbps |
| 8 | 0.45 ms | 2.49 Mbps |
| 16 | 0.45 ms | 6.90 Mbps |
| 32 | 0.72 ms | 21.16 Mbps |
| 64 | 1.26 ms | 68.34 Mbps |
| 128 | 2.84 ms | 244.62 Mbps |
| 192 | 5.62 ms | 522.05 Mbps |
| 256 | 9.32 ms | 908.82 Mbps |
| 320 | 13.33 ms | 1,420.46 Mbps |
| 352 | 15.80 ms | 1,710.42 Mbps |
| 368 | 16.69 ms | 1,863.69 Mbps |
| 384 | 18.49 ms | 2,025.80 Mbps |

At 60 Hz the entire frame has 16.67 ms. The times above cover host simulation,
packing, compression and socket I/O. Rendering, lighting, save I/O, guest CPU
and physical network delay are excluded. The 352-player result leaves less
than 1 ms for everything else. Start with a small party on Wi-Fi. Test the
actual network and graphics workload before increasing the cap. Every player
receives the whole party's changes, so total traffic grows roughly quadratically.

## Web and phones (iPhone, Android)

The same game runs in browsers through Emscripten (`src/web_main.c` links `game.c`
in directly, since browsers can't hot-reload). It needs two tools in `vendor/`, which
are not in the repository because together they take about 1.7 GB. `make web-deps`
fetches them once, at pinned versions:

- `vendor/emsdk`: Emscripten 7.0.5.
- `vendor/raylib`: raylib 6.2's source, which the Makefile builds for the web.

The Makefile puts that `emcc` on its own PATH.

```sh
make web-deps  # once: clone and install the pinned Emscripten and raylib
make web     # build/web/index.html + .js + .wasm
make online  # standalone build/Delve.html + Linux build/delve-server (see server/README.md)
make serve   # static files only on port 8080; use /?solo for local saves
```

Opening the game over HTTP(S) automatically joins `/play/delve/room` on the
same host. Running a static file server alone does not provide a multiplayer room.
For solo play on the same Wi-Fi, use `http://<this computer's IP>:8080/?solo`. On an
iPhone, Share > Add to Home Screen runs it full screen like an app. Landscape plays
best. Drag **MOVE** a little to walk, farther to run. Push up or diagonally up to jump,
or use the separate jump button. Lower the stick before jumping again. Use
**AIM** with your right thumb while moving.
On a new run, point left at the slime, then right at the sun chest. No need to
lift your thumb between them.

- **Red brackets** show the enemy you're attacking. Hold to strike repeatedly.
  The Dawnblade uses your bow beyond melee range, then switches back up close.
  Select the bow or Prism rod to keep using it at any distance in range.
- **Mint outline** marks the nearest block or chest. Hold to keep digging. A
  wall blocks attacks, and there's a short pause before digging after a fight.
- **Release or center** the stick to stop. Turn it to change targets immediately.
  Direct taps still work.
- **BUILD**, next to AIM, makes the same stick lay blocks. Tapping a hotbar slot takes that
  block and turns it on; tapping the slot again turns it off. No finger has to cover the spot:
  the tile follows from where the miner stands, and a gold outline shows it.

  | Push AIM | It builds |
  | --- | --- |
  | down, with jump held | a pillar under your feet: you climb for as long as both are held |
  | down and to a side, or to a side while walking there | a floor ahead of you |
  | to a side, standing | one block; hold for a wall three high |
  | up and to a side | a stair |
  | up | a roof |

  Torches go up beside you, no closer than five tiles to the next. Tapping the world
  while BUILD is on still places a block right there.
- **Dash** is the arrow button beside AIM, or push MOVE all the way to one side twice, quickly.
  Its ring fills while it cools down. **Heal** is the heart above MOVE, with the tonics you have left.
- **Map**, **Mute** and **?** (field notes: every control, and a pause) are the small buttons on the left. In a frame as small as the blog's on a phone only **?** and **Chat** fit.
- **Chat** opens a text field. **Say** puts the line in a bubble over your miner,
  **Place sign** leaves it at your feet.

The live tuning UI (mouse and keyboard only) is hidden on touch screens,
and settings aren't kept between visits in the browser.

## Controls

| Input | Action |
| --- | --- |
| A / D, arrows | move (walks up one-tile steps) |
| Space / W | jump (hold for higher) |
| LMB | mine, open a chest, or attack a targeted foe (auto-bow at range with blade selected) |
| S | dig down under your feet |
| F / Q | hold to attack toward the cursor / switch weapon |
| X / E | dash with brief invulnerability / drink a rose tonic |
| C | field forge: click, or select with Up/Down and press Enter; C closes |
| M / V | toggle map / mute sound |
| Shift + LMB | place the selected hotbar block |
| 1 to 4 | hotbar: torch, dirt, stone, plank |
| Mouse wheel | zoom (written to `camera_zoom`) |
| F5 | regenerate the current floor (after changing world settings) |
| R / Enter / click | new run after death |
| T | talk to other players: the line hangs over your miner, or is listed at the left for those too far away to see you |
| G | write on a sign at your feet; without text the sign there is taken away |
| H / Esc | field notes: every control, and pauses a solo run (H again shows the log; Esc also closes the forge) |
| L | the miner's log |

### Live tuning (Marshal UI)

| Input | Action |
| --- | --- |
| Ctrl + Right-Click | radial pod for **PLAYER**, **ENEMY**, **WORLD** (ground), **VIEW** (sky), or **AUDIO** (hearts) |
| Right-Click | command pie: save, load, reset, schema, toggle UI |
| Tab | every tunable at once |
| Alt + drag the lantern ring | set `light_radius` directly |
| Alt + drag up from the player | set the jump apex; `jump_speed = sqrt(2 * gravity * apex)` |

The config autosaves every 5 seconds (atomically: `.tmp` then rename) to
`build/delve_config.marshal`, and older saves gain new members on load.

## Saved run: close and reopen

The run lives in Marshal, and on desktop the Marshal data is the save file
itself. Echoes Below uses a separate version 4 save, leaving the original
`delve_save.marshal` and its snapshot untouched. `build/delve_echoes.marshal` is mapped into memory (`mmap`, read-write,
shared), and `GameState` holds pointers into it (`run`, `player`, `enemies`,
`pickups`, `tiles`, `explored`, `surface_y`). Every write the game makes lands in
the file's pages in the kernel, which writes them to disk on its own. Nothing is
copied, there is no save step, and closing or even `kill -9`-ing the game loses
nothing. On start the file is mapped again and the run continues.

- **Snapshot fallback:** a mapped file has no atomic swap. If the machine goes
  down while the kernel is writing pages back, the file can mix old and new pages.
  So every `save_interval` (a tunable, default 1 s) the game hands a copy of the
  save to a thread in the host, and the thread writes `delve_echoes.snapshot.marshal`
  safely:
  - It writes to `.tmp`, runs `fsync`, renames, then runs `fsync` on the folder.
  - It stores a checksum of the data in the copy.
  - The thread lives in the host (`AppState.snapshot_write`) because hot reload
    unloads the game module.
- **Half frames:** the game changes the mapped file in place, so a crash in the
  middle of the update would leave half a frame in it. The run's `frame_open`
  flag is set before the frame changes the run and cleared after (an empty `asm`
  stops the compiler moving stores across it). Snapshots are always taken with
  the flag clear. Drawing and waiting for vsync, most of each frame, happen after
  it closes, so a `kill -9` there keeps the whole last frame.
- **Choosing at load:** the run records the boot id it was opened on, and a
  `clean_exit` flag that is set after `msync(MS_SYNC)` on exit.

  | How the last session ended | File used |
  | --- | --- |
  | Clean exit | the live file |
  | Crash or `kill -9` between frames, same boot | the live file: newest, since the kernel kept every page |
  | Crash in the middle of a frame (`frame_open` set) | the snapshot, if its checksum matches (at most 1 s old); it replaces the live file |
  | Not closed cleanly, and the machine restarted since | the snapshot, if its checksum matches (at most 1 s old); it replaces the live file |
  | Same, but no valid snapshot | the live file, the best available |

- **Cost:**
  - Nothing per frame.
  - Once a second: `msync(MS_ASYNC)`, plus the copy handed to the snapshot thread,
    about 0.08 ms on the main thread. The thread pays for the disk.
  - Measured on btrfs (which makes writes wait while a page is written back): a
    steady 120 fps, worst frame 8.5 ms.
  - Laying out a new run takes about 15 ms plus world generation, and happens only
    for a new run.
- **Remaining trade-off:** a crash in the middle of a frame costs up to
  `save_interval` of play (back to the last snapshot), rather than leaving a half
  frame. With no valid snapshot the half frame is loaded; the load-time checks
  catch invalid counts and kinds, but not every combination of them. A snapshot
  is also taken on the first frame of each session, so it is never older than
  the run that was opened.
- **Self-describing:** the file names its structs (`Run`, `Player`, `Enemy`,
  `Pickup`), their members and their types, so any Marshal reader can open it.
  `marshal_handle_read_file` plus `marshal_member_access_number(... "gold" ...)`
  returns the game's gold, live, while the game runs.
- **Same layout as the C structs:** the `SAVE_*_FIELDS` tables in `game.c` mirror
  the C structs. Their fields are ordered and padded so C adds no hidden padding,
  which makes Marshal's packed layout identical to C's.
  - `save_bind` checks every member's type and offset, and every array's size,
    against the file. It does this on load and after every hot reload.
  - If new code changes a struct, the run starts over rather than reading garbage.
  - If a table and its struct disagree, the game aborts at start with a message.
- **Alignment:** Marshal puts allocation data at any byte. Small `padding_*`
  allocations, sized when a new run is laid out, put every array on an 8-byte
  boundary.
- **Not in the save:** particles, light, textures, camera and input; they are
  rebuilt within a frame.
- **Starting over:** a save with a different `SAVE_VERSION`, world size or layout,
  or a corrupt file, starts a new run. Its file is replaced (written to `.tmp`,
  renamed, then mapped). Delete the file to start over yourself.
- **Browser co-op:** guests never mount the solo save. The built-in room runs in memory by default, or persists its Marshal v4 world across restarts when started with `--save` (two-generation atomic snapshots with fail-closed recovery; see [server/README.md](server/README.md)). Connecting to a native host uses that host's run.
- **Solo browsers:** they cannot map files and have no snapshot thread. The same
  Marshal data lives in `save_buffer`, and every `save_interval` seconds it is
  written whole to an IndexedDB-backed file. It is also pushed when the page is hidden.
  Reloading the page, or reopening it on a phone, continues the run. Where
  IndexedDB is blocked (private mode, sandboxed frames), the run lasts only while
  the page is open.

## Layout

```
src/host.c          window, frame loop, dlopen hot reload, owns all memory
src/game_hot_api.h  AppState: the only thing host and module share
src/game.c          core game logic, helpers, config, data,
                    world generation, simulation, lighting, rendering, UI glue
src/multiplayer.*   co-op session, simulation and prediction
src/talk.*          chat lines and signs: rules, text field, drawing
lib/marshal_stream/ standalone single-header replication & delta codec (marshal_stream.h)
tests/multiplayer.c headless tests and capacity measurements
src/depths.h        relics, floor twists, guardians, hidden rooms, carved stones
src/logbook.h       what this player has found, kept between runs
src/interface.h     title, HUD, loot messages, objective pointer, forge, field notes and run summary
src/sky.h           procedural parallax scenery and per-floor palettes
src/sound.h         score, voice mixer and effects (desktop polling, Web Audio pull)
vendor/marshal/     Marshal + marshal_raylib_ui.h, copied from ~/Workspace/unravel (088431c)
```

All game state is one `GameState` struct placed in a zeroed 64 MiB block the host
allocates once (`GAME_MEMORY_SIZE`, checked at compile time), so it survives reloads
and holds no pointers into the module. Every tunable is one row of `CONFIG_FIELDS`
in `game.c`: its default, range and comment live there and nowhere else.
Fixed-size arrays with swap-remove hold enemies, pickups and particles.
Lighting is recomputed every frame for the visible tiles (sunlight per column,
emitting tiles, the lantern, then four falloff sweeps), so editing tiles needs
no cache invalidation. It is colored (warm torches, violet crystals and portal)
and is uploaded as a small texture that is multiplied over the world with
bilinear filtering, so light fades smoothly instead of tile by tile. Glows,
embers and fireflies are drawn additively afterwards, so they shine in the dark.

All art is procedural. `art_bake` paints a tile atlas (each solid tile has 2 variants
x 16 edge masks: outlines, highlights, rounded corners and grass that spills over
edges), plus glow, cloud and vignette textures. It runs again after every hot
reload, so edits to the art code show up live. Decorations (grass, flowers,
glowing mushrooms, pebbles, stalactites) come from a hash of each tile, so they
take no storage. The minimap shows only what the lantern or daylight has revealed.

## Vendored Marshal: local changes

- `marshal_internal.h`: `MARSHAL_STRUCT_MEMBER_SIZE` read bits 8-9 of a member's
  size from the size byte instead of the header byte where `marshal_member_pack`
  writes them. Any member record of 64+ bytes (a long comment is enough) was
  mis-sized: later members silently vanished and a lookup then looped forever.
- `marshal_generated_access_api.c` (and its generator, `marshal_code_gen_access.c`):
  the enum `*_set_create*` functions emitted `create.has_range;`, a no-op, so
  `has_range` (and in the short variants `has_default`) was uninitialized. At
  `-O1` that garbage sent `marshal_member_pack_new` into the range converter and
  it segfaulted. They now set both to `FALSE`, and Marshal builds at `-O1`.
- `marshal_pack_struct.c`: `marshal_member_pack` looked up `marshal_type_shift[type]`
  for every member, but enum types are custom ids past the end of that 64-entry
  table. The out-of-bounds value then sized the `memcpy` of the enum's default.
  Custom types now use a shift of 0 (one byte per element, as `array_size` assumed).
- `marshal_pack_allocation.c`, `marshal_internal.h` (and the generator in
  `marshal_micro.c`): allocation sizes were packed and unpacked with `size_t << 32`
  and `>> 32`, which is undefined when `size_t` is 32 bits, as in WebAssembly. They
  now shift a 64-bit value. Together with the fix above, this made the web build
  crash on startup; both were found with clang's UBSan on a `-m32` build.

Not changed, but worked around: `marshal_pointer_root_set_create` creates the
member with the allocation's element type (`uint8`, `real32`...) rather than a
pointer type when the allocation holds numbers, so later pointer access fails with
`MARSHAL_ARC_ERROR_TYPE_CAN_NOT_BE_CONVERTED`. `save_pointer_set` in `game.c`
calls `marshal_member_access_pointer` with `MARSHAL_TYPE_POINTER_NUMBER` instead.
Also, the `struct_size` that `marshal_struct_member_lookup_by_name` returns is
not the struct's size, so `save_bind` checks allocation sizes instead.

## Testing hook

After `make`, compile the gameplay test **in its own directory**: it creates
and replaces a test run alongside the executable. With raylib 6.2 installed:

```sh
mkdir -p build/qa
gcc -std=c99 -O1 -g -fsanitize=address,undefined -Isrc -Ilib/marshal_stream -isystem vendor/marshal tests/gameplay.c build/obj/[fm]*.o -lzstd -lraylib -lm -o build/qa/test
build/qa/test
gcc -std=c99 -O2 tests/audio.c -lraylib -lm -o build/qa/audio
build/qa/audio   # offline checks; add --device to exercise streaming
```

`DELVE_AUTOSHOT=shot.png ./build/delve` makes the host save one screenshot after
180 frames and print the frame time, which makes it easy to check rendering from a script.
