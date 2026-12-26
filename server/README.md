# Hosting Delve online

**Play** opens the game on its dedicated origin (for example `https://delve.mihai-safta.dev/`) directly or inside an iframe on the blog. Opening the game immediately joins `/play/delve/room` on that same origin (`wss:` on HTTPS). Merely reading the blog post does not open an iframe or occupy a slot. Pressing **Stop** disconnects via `postMessage` (`delve-stop` -> `delve-stopped`) and removes the iframe cleanly across origins. `?solo` opens a separate browser-local run; a `file:` launch also plays solo.

## Run one room

From the Delve root on Linux with raylib, libzstd, zlib, and the web SDK installed (see the main README):

```sh
CPATH=build/sdk/src LIBRARY_PATH=build/sdk/src make online
LD_LIBRARY_PATH=build/sdk/src build/delve-server --save /path/to/world.marshal
```

Open `http://127.0.0.1:8787/` in two independent browsers. Omit `--save` to run an ephemeral in-memory room (useful for isolated tests and benchmarks). `--help` lists every option.

- **One C program, one thread.** `server/server.c` serves the page, the WebSockets and the mine. It sleeps until the next 60 Hz tick, collects what arrived, steps the simulation, and every third tick sends everyone the same snapshot. A connection costs one descriptor. Disk writes happen on the room's own thread.
- **Everybody sees everybody.** There is no area of interest and no cap on visible miners. See [How 1,000 miners fit](#how-1000-miners-fit).
- **Limits & hardening:** Default `--limit` is `16` players (configurable `1..1024`). The server enforces exact `Origin` matching (`--origin`), `Sec-WebSocket-Protocol` matching, optional `Content-Security-Policy: frame-ancestors` (`--frame-ancestor`), `--trust-cf-ip` for `CF-Connecting-IP` behind a loopback Cloudflare Tunnel, a cap on players per address (`--max-per-ip`, default `4`), token buckets per address on joins, page requests, and chat and signs (for these a whole IPv6 /48 is one address), gzip + ETag for `Delve.html`, `/healthz`, and a clean WebSocket `1001` on shutdown. It speaks plain HTTP/1.1 and belongs behind TLS.

To join an existing trusted native game instead, start **the same build** of Delve with `--host 7777 32` on a firewalled LAN and append `--upstream 127.0.0.1:7777` (or its LAN IPv4:port). `--save` cannot be combined with `--upstream` because the native host owns the world and save file. Never expose the unauthenticated UDP port to the Internet.

## How 1,000 miners fit

Sending every miner's position to every player grows with the square of the crowd: 1,000 players needed about 990 Mbit/s. So positions are not sent.

- The server and every browser hold the same `WireState` (`src/wire.h`): the whole world and every miner in it. All of them step it with the same movement code (`src/motion.h`) from the same button changes.
- A snapshot carries only what that prediction could not know: buttons that changed, tiles dug, hits, new arrows. An adaptive range coder packs it close to its information content, about 2 bits per miner. It is encoded once, and the same bytes go to every client.
- Each client also gets a few private bytes: the exact floats of its own miner, for prediction.
- Chat and signs travel in messages of their own (`WIRE_TALK`), only when something changed, and at most 20 changes a second for the whole room.
- Two bytes per snapshot check that both sides still agree. If they ever do not, the browser reconnects and gets a **key**: the whole state, 20 to 40 KB. So does anyone who joins, falls far behind, or changes floor.

This only works if x86-64 and WebAssembly compute the same bits. `src/motion.h` and `src/wire.h` therefore use only `+ - * /`, `sqrtf`, comparisons and `floorf`/`ceilf`/`fabsf`, and everything is built with `-ffp-contract=off`. Never use `-ffast-math`, `sinf` or `expf` there.

Changing floor sends every player a key at the same moment. With 1,000 players that is a burst of about 165 Mbit.

Pass `--save /path/to/world.marshal` (and optionally `--save-interval 5.0`, range `0.1..3600` seconds) in built-in mode to keep the shared mine across server restarts. Do not load-balance or point two gateway processes at the same save file.

### Durable vs. transient state

- **Durable (`world.marshal`):** Uses Delve's existing self-describing Marshal v4 layout (`SAVE_VERSION = 4`), validated by `save_bind`, 64-bit FNV-1a `snapshot_checksum`, and semantic world invariants before binding. Preserves mined and placed terrain (`tiles`, `surface_y`), floor (`floor`, `portal_x`, `portal_y`, `run_seed`, `rng_state`), shared inventory (`inventory`, `gold`, `tonics`), shared upgrades and progression (`gear`, `level`, `xp`, `seals`, `wardens`, `kills`, `run_time`), live enemies (including the Hollow Warden), and ground pickups.
- **Durable, but worth no more than a walk (`world.marshal.players`):** Where each player left their miner: position, health, facing, tool in hand, the seed and floor it was on, and when. See [Players who come back](#players-who-come-back).
- **Durable (`world.marshal.signs`):** what is written on signs, for the current floor. Written after the world whenever a sign changed. A missing, damaged or outdated file means no signs; it never keeps the mine from opening. Chat lines are never stored or logged.
- **Transient (memory only):** Guest IDs, WebSocket sessions, command inputs, the shared wire state, bolts, and particles are never persisted. After any restart, `active_sessions == 0`, no ghost guests exist, and new players spawn cleanly into the preserved mine.
- **In the player's browser (`localStorage`):** the explored part of the map, for the last floor visited.
- **Lost by a refresh:** the weapon in hand (back to the blade) and the settings (sound, zoom). They only ever lived in the page.

### Players who come back

A browser gets a random 128-bit token in a cookie and continues with the same miner after a refresh, a lost connection, a restart of the server, or days later.

- The cookie comes only with the answer to the WebSocket, never with the page, which may be cached: a cached cookie would make many people the same miner. On an `https` origin it is `__Host-delve` (`Secure`), on plain `http` it is `delve`. Both are `HttpOnly`, `SameSite=Lax` and last 400 days from the last join. The blog is on the same site, so its iframe and the game's own page share it.
- Only a token this server gave out and still knows counts. Anything else is a new player with a new token, never an error. The token is a secret: it is not logged, not on `/healthz`, and nothing made from it reaches other players.
- The miner continues in place if the seed and floor are the same and nobody has filled the spot. If somebody has, it starts at the ledge, still as hurt as it was. If the others went deeper meanwhile, it starts there like anybody else. The tool stays in hand in every case.
- The newest connection owns the miner. After a refresh the old connection is often still open; the new one starts from its miner. The old one is not thrown out, because it may be a second tab, but it is no longer remembered: with two tabs, the place of the newest one is kept, even if you play on in the older one and close it last.
- Somebody is remembered after holding buttons for a second in total. At most 8,192 players are kept, and a new one replaces the longest unseen. Without `--save` all this lasts until the server stops. `--upstream` has none of it.

The file is a Marshal handle of its own (`players_version`, `players`) followed by an 8-byte checksum of it, mode `0600` because of the tokens. The same thread writes it right after the world: in whole at every checkpoint while a remembered player is connected, and once more after the last one leaves. At most 394 KB. If it is missing, everybody starts at the ledge. If it is damaged or of another version, it is moved to `world.marshal.players.corrupt.<epoch>` and the same happens. It never keeps the mine from opening. Deleting it while the server is stopped is always safe.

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
- **Take down every sign:** `systemctl --user kill -s USR1 delve-public.service` (`kill -USR1` on the process). Nobody is disconnected, and the empty signs are saved with the next checkpoint. Give it a few seconds after a start, and never send it to a version without this line: there it ends the server.
- **Manual restore from a backup copy:**
  1. Stop the gateway: `systemctl --user stop delve-public.service`
  2. Archive current files before touching anything: `mkdir -p backup && cp -a world.marshal* backup/`
  3. Copy the verified backup into place as `world.marshal` (and optionally remove stale `.prev` only after keeping the archive) and restart: `systemctl --user start delve-public.service`
- **Intentional world reset:** Stop `delve-public.service`, move `world.marshal` and `world.marshal.prev` into a dated archive folder, and start `delve-public.service` so it initializes a clean world.

## The filter for chat and signs

With `--talk-filter SOCKET`, nobody sees a line or a sign before `talk-filter` has judged it. That is a second small program (`make talk-filter`, needs libcurl): a text goes to it over a Unix socket, and it asks the model [Jev](https://docs.typesafe.ai/introduction) of TypeSafe. The mine never waits: an order stands in a small table (`talk_gate.c`) until its verdict comes, typically an eighth of a second later. Without the option nothing is judged and nothing leaves the machine.

- **Sent to TypeSafe:** the text, at most 60 characters, and seven fixed yes-or-no questions about it (`ASKS` in `talk_filter.c`): hate, profanity and sex, attacks and threats, self-harm, personal data, advertising, and strangers who want to know or see a player. **Never sent:** who wrote it, cookies, addresses, the slot or the place. The server does not tell `talk-filter` either. The text field says that TypeSafe checks texts, and asks for no personal details.
- **Never stored:** texts are in no log, file or statistic. To recognise a repeated text the program keeps two hashes in memory.
- **The word list comes first** (`talk-words.txt`): a hit is refused without asking Jev. The server reads the same file for the time when the program is away.
- **Obvious personal data stays here:** seven digits, whatever signs stand between them, or nine with spaces (phones, cards, identity numbers), and e-mail addresses are refused like a listed word, by the server too. Dates like 25.12.2026 (but not 2026-12-25) and round numbers (`1000000`, `100 200 300`) may pass. Names, streets, schools, ages and numbers written in words are not recognised. They reach Jev, which refuses most of them.
- **Signs are judged more strictly than lines,** because they stay. Signs that stand when the program starts are looked at too, four at a time, and the refused ones are taken down.
- **Whoever wrote a text that nobody sees** reads "Message not shown" after four seconds, without a reason. The page notices by itself that its text never came back. It cannot know whether a word, a limit or an outage was the cause.

| | A new line | A new sign | An old sign |
| --- | --- | --- | --- |
| A word of the list, personal data, or a yes at least as likely as the limit | refused | refused | taken down |
| Jev slow (1.5 s), failing or at the day's cap | shown | refused | stays, asked about again every minute |
| `talk-filter` missing, dead or stuck (2 s) | list only, at once | refused | list only |

No player can switch the judging off by what he writes. When a text gets no usable answer, the program asks about a harmless one of its own, and only if that fails too, Jev counts as down. It then gets a rest of 1, 2, 4... up to 30 seconds between two such probes. "Too many requests" (429, 529) is no outage: requests pause for a quarter of a second, or as long as the service asks, but never for more than five, and the text is tried again after it.

**What it does not see:** each text is judged by itself, so a phrase split over two lines passes. The model makes mistakes both ways, more of them in Romanian and with odd spelling. Of 562 bad lines, half of them Romanian and some written to get round it, 31 passed as lines and 18 as signs. Of the harmless ones 11 of 550 were refused as lines and 28 of 486 as signs. The limits were chosen with these lines in view, so expect a little worse. The same text does not always get the same score either: near the middle it moves by about 0.1, sometimes by 0.3. So the operator still has to look at the signs now and then. While Jev is away only the word list and the rule for personal data are left, and they stop less than a quarter.

### What the operator owes the players

What TypeSafe's [customer agreement](https://typesafe.ai/legal/mca) (MCA) and [data processing addendum](https://typesafe.ai/legal/data-processing) (DPA) say in their versions of 17 December 2026:

- **Notices and consents are ours to get** (MCA 6, DPA 2.6): all that the law asks for before TypeSafe may process a text. The text field names TypeSafe and asks players to leave out personal details. It does not ask for consent, and it does not know anybody's age.
- **Not to be sent** (DPA 2.6), unless it is necessary for using the service and data protection law permits it: special categories of personal data under the GDPR (such as health, religion, ethnic origin, politics, sex life), government identification numbers, payment card data, precise location, biometric or genetic data, and personal data of children under 13, or under the higher age that a law sets. The rule for numbers above keeps back most card and identity numbers. Nothing keeps back "I am 11", an illness or a street.
- **What they may keep** (MCA 5.1): texts and answers "in perpetuity", to find fraud and abuse, to obey the law, and to derive telemetry. Telemetry is logs, hashes, statistics and the like, which they may use without restriction (MCA 5.3). When the agreement ends they delete personal data if we ask within 30 days, but not what they need against fraud and abuse, for a dispute, or have in backups (DPA 2.4).
- **No training** of models on it without our consent (MCA 5.1, DPA 2.7).
- The customer must be at least 18.

### Running it

`delve-talk-filter.service` is a user unit for it. It is not part of the game's service, and the game neither needs nor stops with it. Put `talk-filter` and `talk-words.txt` next to `delve-server`, and add `--talk-filter "${XDG_RUNTIME_DIR}/delve-talk-filter/socket"` to `run-gateway.sh`. The order of starting does not matter. Two things to look at first:

- `ldd talk-filter` finds `libcurl.so.4` (Debian: `libcurl4t64`).
- The folder of `talk-filter` and `delve-server` must stay writable by its owner alone. Whoever can replace the program gets the key.

After a crash it is back in five seconds. If it cannot start at all, it does not try again, and `systemctl --user status delve-talk-filter` shows one of two things:

- `inactive` and an unmet condition: the key file is missing or empty. systemd does not call that a failure.
- `failed`: the key file has the wrong mode or no key in it, there are no words, an option is wrong, or libcurl is missing. The journal says which.

Put it right and start it again. Until then the game goes by the word list.

- **The key** is alone in `~/.config/delve/jev.key`, mode `0600`. Only `talk-filter` reads it, by path. It must never be in a command line, an environment variable, a log or git. Without it the unit does not start.
- **Numbers:** `systemctl --user kill -s USR1 delve-talk-filter`, then `journalctl --user -u delve-talk-filter -n 3`: asked, passed, refused by whom, why unsure, requests and tokens, today's requests, median time. Send it to this unit only. The server's own counts (`talk_*`) are in its `--stats` file. `/healthz` says nothing about any of it.
- **Other words:** edit `talk-words.txt`, then `systemctl --user restart delve-talk-filter`. The server reads the file again when the program is back, and the signs are looked at again. Nobody has to leave.
- **Other limits:** `--line-limit` and `--sign-limit` in the unit, from 0 (refuse everything) to 1. Lower is stricter. Every question is held against the limit by itself. For lines, threats and self-harm have theirs 0.1 higher, because every fight sounds a little like them (`later` in `ASKS`). Then `systemctl --user daemon-reload` and restart it. `tests/filter_accuracy.py` shows what a limit does to 448 labelled lines.
- **Cost:** less than 6 dollars a day. A request with the seven questions has 1,280 tokens on average and 1,324 with the worst text we could think of (measured with `jev-1.16.0`). At the standard price of 0.042 dollars per million input tokens (output is free, and everything costs half until the end of 2026) 1,000 texts cost 5.4 cents. The formula is `cap = 6 / (tokens per text x 0.042 / 1,000,000)`, which gives 107,000 for the worst text. The default is `--daily-cap 100000`: 5.38 dollars, or 5.56 at worst. Measure again after changing a question: `tests/filter_accuracy.py` prints the tokens. A restart does not reset the count, a new day (UTC) does. Once the cap is reached, lines go by the word list alone and new signs are refused.
- **Credit:** TypeSafe is paid in advance. Every request takes from a balance that the account page shows. It may refuse to answer when that is down to one cent, and bought credit expires after 12 months ([credit terms](https://typesafe.ai/legal/credit-terms)). Refilling by itself (Auto Top-Up) is off until somebody turns it on there. Which HTTP status comes without credit is not documented. Most likely the journal says once `Jev does not answer (refused, HTTP ...)` with the number, and `Jev down` grows in the numbers above. If they use 429, it says `Jev has a limit on requests` instead, `too busy` grows, and `tokens` does not. Either way players see lines that the word list lets through, and no new signs, until there is credit again. Then the program comes back by itself within half a minute.
- **Who can use up the cap:** one IPv4 address, or one IPv6 /48, may say or write 12 things at once and then one every two seconds (`--talk-rate 0.5 --talk-burst 12` of `delve-server`). That is 43,200 in a whole day, or 2.32 dollars. Whoever has three of them reaches the cap in 18 hours, with five in 11, and more addresses are not hard to get: a free IPv6 tunnel comes with a /48 of its own. Words of the list and repeated texts cost nothing, and requests refused with 429 or 529 do not count.
- **Why a /48:** joins and players are counted per IPv6 /64, but a home has up to 256 of those and a tunnel 65,536. The price is that strangers whose provider puts them into the same /48, on phones for example, share those 12 texts.
- **Off:** `systemctl --user stop delve-talk-filter` leaves the word list for lines and allows no new signs, at once. To judge nothing at all, take `--talk-filter` out of `run-gateway.sh` and restart the game.

## Public pilot with Cloudflare Tunnel & zero-reset cutover

1. Run an isolated staged copy of `delve-server`, `Delve.html` and `libraylib.so.620` in one directory under `build/public-pilot/`, bound only to `127.0.0.1:8787` with `--origin https://delve.mihai-safta.dev --frame-ancestor https://mihai-safta.dev --trust-cf-ip --limit 1000 --max-per-ip 4 --global-ws-rate 40`. An IPv6 /64 counts as one address. The service needs a hard descriptor limit of at least 1,216.
2. Route **only** `delve.mihai-safta.dev` to `http://127.0.0.1:8787` via a named Cloudflare Tunnel (with catch-all `http_status:404`). Keep tunnel credentials outside git repositories, logs, and chat.
3. On the blog (`feat/delve-auto-join`), Play embeds `https://delve.mihai-safta.dev/` in an iframe, `/play/?delve` and `/play/delve/` redirect to `https://delve.mihai-safta.dev/`, and Stop uses cross-origin `postMessage` before removing the iframe.

### Updating

The save format is independent of the wire protocol. A world from the previous server loads in this one, and its current floor stays as it was made. **The other way round does not work since protocol 0x444c5608:** worlds have altars and carved stones now, and a server from before refuses to start with kinds of tiles and foes it does not know. To go back past that version, restore the archived `data/world.marshal*` along with the binaries.

1. Build and test from a clean checkout. Rebuilding does not deploy.
2. Archive the staged binaries, `run-gateway.sh` and `data/world.marshal*`, which includes the players' file. Keep that archive private.
3. Replace the staged binaries together. The page and the server must have the same protocol (`delve-server --schema`); an open tab from an older version reloads itself once.
4. `systemctl --user restart delve-public.service`, then check `/healthz` and join with two browsers.

To roll back, stop the service, restore the archived binaries and `run-gateway.sh`, keep the **current** `data/world.marshal*` (except as said above), and start it again. A server from before `world.marshal.players` ignores that file and the cookie, and the next one that knows them picks both up again.

### Carrying a world out of a running server

`server/export_world.py` (needs Python with `aiohttp`, and `make room`) captures one native `NetFrame` from a gateway on this machine, built from the same source, into a new Marshal v4 save. Only `rng_state` and `spawn_timer` are seeded afresh.

```sh
LD_LIBRARY_PATH=build/sdk/src build/room-env/bin/python server/export_world.py \
  --url ws://127.0.0.1:8787/play/delve/room --origin https://delve.mihai-safta.dev --out /path/to/new.marshal
```

## Automated checks

- C unit, direct-room & persistence/recovery tests: `CPATH=build/sdk/src LIBRARY_PATH=build/sdk/src LD_LIBRARY_PATH=build/sdk/src make test`
- Two-player browser & touch check (against a fresh `--peaceful` gateway): `uv run --with playwright python tests/online.py http://127.0.0.1:8787/`
- End-to-end persistence, restart, SIGKILL/interrupted-write, corruption-recovery, fail-closed, and carry-forward migration test: `uv run --with playwright python tests/persistence_test.py`
- Cross-origin HTTPS blog preview verification: run `build/https-blog.py` + `uv run --with playwright python build/blog-test.py`
- Players who come back, in a real browser (refresh, reopened, server restarted or killed, second profile, two tabs, inside another host's page), from the root of the repo: `LD_LIBRARY_PATH=build/sdk/src xvfb-run -a uv run --with playwright==1.63.0 python tests/return_test.py firefox`. For `chromium` and `webkit` without `xvfb-run -a`. Another Playwright looks for other builds of Firefox and WebKit than those installed.
- Chat and signs between a desktop and a phone, with a server restart: `LD_LIBRARY_PATH=build/sdk/src uv run --with playwright==1.63.0 python tests/talk_test.py`
- The filter: words, Jev's answers and the program against a pretended Jev: `make test-talk-filter`. In the page: `make online talk-filter`, then `LD_LIBRARY_PATH=build/sdk/src uv run --with playwright==1.63.0 python tests/talk_filter_page_test.py`. The server's side is in `room_test`, and what one address may say in `python3 tests/talk_allowance_test.py`. How good it is, with the real key and about 460 requests: `python3 tests/filter_accuracy.py`
- The touch controls on a phone held both ways, with several fingers at once: `LD_LIBRARY_PATH=build/sdk/src uv run --with playwright==1.63.0 python tests/touch_test.py`
- Entry, rate limits, silent clients, hostile requests and cookies, and browser messages: `uv run --with playwright --with aiohttp python tests/entry_test.py`
- A crowd over real WebSockets, against a disposable local gateway only: `make build/crowd`, then `build/crowd PORT MINERS SECONDS`
- What a crowd costs without sockets, with every snapshot decoded and compared: `make build/bench_wire`, then `build/bench_wire 1000 crowd human 20`
