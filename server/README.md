# Hosting Delve online

**Play** opens the game on its dedicated origin (for example `https://delve.mihai-safta.dev/`) directly or inside an iframe on the blog. Opening the game immediately joins `/play/delve/room` on that same origin (`wss:` on HTTPS). Merely reading the blog post does not open an iframe or occupy a slot. Pressing **Stop** disconnects via `postMessage` (`delve-stop` -> `delve-stopped`) and removes the iframe cleanly across origins. `?solo` opens a separate browser-local run; a `file:` launch also plays solo.

## Run one room

From the Delve root on Linux with raylib, libzstd, and the web SDK installed (see the main README):

```sh
CPATH=build/sdk/src LIBRARY_PATH=build/sdk/src make online
uv venv build/room-env
uv pip install --python build/room-env/bin/python aiohttp==3.14.5
LD_LIBRARY_PATH=build/sdk/src build/room-env/bin/python server/play.py --save /path/to/world.marshal
```

Open `http://127.0.0.1:8787/` in two independent browsers. Omit `--save` to run an ephemeral in-memory room (useful for isolated tests and benchmarks).

- **Direct built-in room (default):** `server/room.c` feeds validated fixed-size `Command` inputs directly into the authoritative C simulation with zero loopback UDP sockets, captures one snapshot per 3 sim ticks (20 Hz) into a bounded history ring, and shares encoded 16-byte block deltas across guests sharing a baseline.
- **Limits & hardening:** Default `--limit` is `16` browser guests (configurable `1..383`). `server/play.py` enforces exact `Origin` matching (`--origin`), `Sec-WebSocket-Protocol` matching, optional `Content-Security-Policy: frame-ancestors` (`--frame-ancestor`), `--trust-cf-ip` for `CF-Connecting-IP` behind a loopback Cloudflare Tunnel, per-IP concurrent WebSocket caps (`--max-per-ip`, default `4`), bounded-memory token-bucket rate limits on WebSocket upgrades and HTTP requests, gzip + ETag caching for `Delve.html`, `/healthz` status reporting, and clean WebSocket `1001` shutdown.

To join an existing trusted native game instead, start **the same build** of Delve with `--host 7777 32` on a firewalled LAN and append `--upstream 127.0.0.1:7777` (or its LAN IPv4:port). `--save` cannot be combined with `--upstream` because the native host owns the world and save file. Never expose the unauthenticated UDP port to the Internet.

## Shared world persistence & recovery

Pass `--save /path/to/world.marshal` (and optionally `--save-interval 5.0`, range `0.1..3600` seconds) in built-in mode to keep the shared mine across server restarts. Do not load-balance or point two gateway processes at the same save file.

### Durable vs. transient state

- **Durable (`world.marshal`):** Uses Delve's existing self-describing Marshal v4 layout (`SAVE_VERSION = 4`), validated by `save_bind`, 64-bit FNV-1a `snapshot_checksum`, and semantic world invariants before binding. Preserves mined and placed terrain (`tiles`, `surface_y`), floor (`floor`, `portal_x`, `portal_y`, `run_seed`, `rng_state`), shared inventory (`inventory`, `gold`, `tonics`), shared upgrades and progression (`gear`, `level`, `xp`, `seals`, `wardens`, `kills`, `run_time`), live enemies (including the Hollow Warden), and ground pickups.
- **Transient (memory only):** Guest IDs, WebSocket sessions, command inputs, replication history rings, delta encode cache, bolts, and particles are never persisted. After any restart, `active_sessions == 0`, no ghost guests exist, and fresh players spawn cleanly into the preserved mine.

### Atomic two-generation commits

Checkpoints run on a dedicated background writer thread so the 60 Hz simulation never blocks on disk `fsync`. Checkpoints trigger periodically while players are active (`--save-interval`), immediately on floor descent, immediately when the last player disconnects (after which the empty room sleeps at 0% sim CPU and writes nothing), and synchronously on graceful `SIGTERM`/`SIGINT` shutdown (`room_stop()`).

Every commit uses two independent inodes in the same directory:
1. Write and `fsync` the full checksummed snapshot to `<path>.tmp`.
2. Copy the existing committed `<path>` onto an independent inode at `<path>.prev.tmp`, `fsync`, atomically `rename` to `<path>.prev`, and `fsync` the directory (a copy rather than a hardlink ensures in-place damage to `<path>` cannot damage `<path>.prev`).
3. Atomically `rename` `<path>.tmp` over `<path>` and `fsync` the directory.

### Recovery policy (never silently overwrite)

| On-disk state at startup | Server action |
| --- | --- |
| Neither `<path>` nor `<path>.prev` exists | Creates a new procedural world and synchronously commits the initial `<path>` (fails closed if the directory is not writable). |
| `<path>` is valid (Marshal v4 + layout + FNV-1a checksum + invariants) | Loads `<path>`. Stale interrupted `<path>.tmp` / `<path>.prev.tmp` files are logged and removed after validation. |
| `<path>` is damaged (truncated, corrupt Marshal header, checksum mismatch, or invalid tile/entity invariant) and `<path>.prev` is valid | Quarantines damaged `<path>` to `<path>.corrupt.<epoch>` (preserving evidence), atomically restores `<path>` from `<path>.prev`, loads the recovered world, logs a warning, and reports `"recovered": true` on `/healthz`. |
| `<path>` is missing and `<path>.prev` is valid | Atomically restores `<path>` from `<path>.prev`, loads it, and reports `"recovered": true` on `/healthz`. |
| `<path>` is incompatible (valid Marshal header with a different `save_version`, world size, or packed struct layout) | **Fails closed** (non-zero exit). Leaves all files untouched; never overwrites or downgrades. |
| Both `<path>` and `<path>.prev` are unusable (or `<path>` is damaged and no `<path>.prev` exists) | **Fails closed** (non-zero exit). Leaves all files untouched. |

### Operator recovery & intentional reset

- **Inspect health:** `curl -s http://127.0.0.1:8787/healthz` reports `persistent`, `saves_written`, `save_failures`, and `recovered`.
- **Manual restore from a backup copy:**
  1. Stop the gateway: `systemctl --user stop delve-public.service`
  2. Archive current files before touching anything: `mkdir -p backup && cp -a world.marshal* backup/`
  3. Copy the verified backup into place as `world.marshal` (and optionally remove stale `.prev` only after keeping the archive) and restart: `systemctl --user start delve-public.service`
- **Intentional world reset:** Stop `delve-public.service`, move `world.marshal` and `world.marshal.prev` into a dated archive folder, and start `delve-public.service` so it initializes a clean world.

## Public pilot with Cloudflare Tunnel & zero-reset cutover

1. Run an isolated staged copy of `Delve.html`, `room.so`, `libraylib.so.620`, and `server/play.py` under `build/public-pilot/` bound only to `127.0.0.1:8787` with `--origin https://delve.mihai-safta.dev --frame-ancestor https://mihai-safta.dev --trust-cf-ip --limit 16 --max-per-ip 4`.
2. Route **only** `delve.mihai-safta.dev` to `http://127.0.0.1:8787` via a named Cloudflare Tunnel (with catch-all `http_status:404`). Keep tunnel credentials outside git repositories, logs, and chat.
3. On the blog (`feat/delve-auto-join`), Play embeds `https://delve.mihai-safta.dev/` in an iframe, `/play/?delve` and `/play/delve/` redirect to `https://delve.mihai-safta.dev/`, and Stop uses cross-origin `postMessage` before removing the iframe.

### Carrying forward the live in-memory world (zero-reset cutover)

The currently running in-memory `delve-public` gateway already transmits the complete durable world state (`tiles`, `surface_y`, `floor`, `seed`, `gold`, `kills`, `level`, `xp`, `seals`, `gear`, `tonics`, `wardens`, `inventory`, `portal`, `enemies`, `pickups`, `run_time`) in its initial raw WebSocket `NetFrame` keyframe. Only `rng_state` and `spawn_timer` are freshly seeded on export (existing terrain, chests, and progression are preserved byte-for-byte).

When cutting over to persistent storage (with explicit approval):
1. Create the persistent data directory (e.g. `mkdir -p /home/mihai/delve/build/public-pilot/data`).
2. While the old gateway is still running (ideally at a quiet moment — any tile mined during the ~1 s gap between export and restart will not be in the captured frame), capture one validated `NetFrame` into a fresh Marshal v4 save:
   ```sh
   LD_LIBRARY_PATH=/home/mihai/delve/build/sdk/src \
     /home/mihai/delve/build/room-env/bin/python /home/mihai/delve/server/export_world.py \
     --url ws://127.0.0.1:8787/play/delve/room \
     --origin https://delve.mihai-safta.dev \
     --out /home/mihai/delve/build/public-pilot/data/world.marshal
   ```
3. Back up the current staged binaries (`build/public-pilot/build/room.so`, `build/public-pilot/server/play.py`, `build/public-pilot/run-gateway.sh`) before updating them.
4. Copy the newly built `build/room.so` and `server/play.py` into `build/public-pilot/`, add `--save "${PILOT_DIR}/data/world.marshal" --save-interval 5.0` to `build/public-pilot/run-gateway.sh`, and restart only `delve-public.service`:
   ```sh
   systemctl --user restart delve-public.service
   curl -s http://127.0.0.1:8787/healthz
   ```
5. Verify a fresh client sees the carried-forward mine and zero ghost guests.

### Rollback

- **Rollback persistence update only:** Stop `delve-public.service`, restore the backed-up `room.so`, `play.py`, and `run-gateway.sh` in `build/public-pilot/` (keeping `build/public-pilot/data/world.marshal*` archived on disk), and restart `delve-public.service`.
- **Full public pilot teardown:** Run `build/public-pilot/rollback.sh` to disable and remove only `delve-public.service` and `delve-cloudflared.service`. Private solo and co-op services on ports `8448`, `8449`, and `8450` (and solo saves) remain untouched.

## Automated checks

- C unit, direct-room & persistence/recovery tests: `CPATH=build/sdk/src LIBRARY_PATH=build/sdk/src LD_LIBRARY_PATH=build/sdk/src make test`
- Two-player browser & touch check (against a fresh `--peaceful` gateway): `uv run --with playwright python tests/online.py http://127.0.0.1:8787/`
- End-to-end persistence, restart, SIGKILL/interrupted-write, corruption-recovery, fail-closed, and carry-forward migration test: `uv run --with playwright python tests/persistence_test.py`
- Cross-origin HTTPS blog preview verification: run `build/https-blog.py` + `uv run --with playwright python build/blog-test.py`
- Local capacity benchmark (isolated only — never run against the public service): `LD_LIBRARY_PATH=build/sdk/src build/room-env/bin/python tests/measure_room.py --clients 8 16 --verify`
