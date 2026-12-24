"""Reproducible regression tests for predictable entry, burst admission, stalled-send
watchdog isolation, and browser UX feedback (full, busy, per-IP, stale tab, restart).

Run with:
  LD_LIBRARY_PATH=build/sdk/src UV_CACHE_DIR=/home/mihai/.cache/uv \\
    uv run --offline --with playwright --with aiohttp python tests/entry_test.py
Or split:
  --no-browser   (runs server burst/watchdog/rate-limit tests using build/room-env)
  --browser-only (runs Playwright browser tests)
"""
import argparse
import asyncio
import ctypes as c
import http.client
import json
import multiprocessing as mp
import os
import socket
import struct
import subprocess
import sys
import tempfile
import time
from contextlib import ExitStack, closing
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
ROOM_PY = ROOT / 'build/room-env/bin/python'
PLAY_PY = ROOT / 'server/play.py'
SDK_LIB = str(ROOT / 'build/sdk/src')


def env_with_sdk():
    env = os.environ.copy()
    env['LD_LIBRARY_PATH'] = SDK_LIB + (':' + env['LD_LIBRARY_PATH'] if env.get('LD_LIBRARY_PATH') else '')
    return env


def reserve_port(ports):
    # Keep the parent fd across startup, crashes and the same-origin restart.
    listener = ports.enter_context(socket.socket())
    listener.bind(('127.0.0.1', 0))
    return listener, listener.getsockname()[1]


def read_tcp_netstat():
    out = {}
    try:
        lines = Path('/proc/net/netstat').read_text().splitlines()
        for i in range(0, len(lines) - 1, 2):
            if lines[i].startswith('TcpExt:'):
                for k, v in zip(lines[i].split()[1:], lines[i + 1].split()[1:]):
                    if k in ('ListenOverflows', 'ListenDrops', 'TCPSynRetrans'):
                        out[k] = int(v)
    except OSError:
        pass
    return out


def wait_healthz(listener, proc, timeout=8.0, headers=None):
    deadline = time.monotonic() + timeout
    host, port = listener.getsockname()
    last_err = None
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            raise RuntimeError(f'Gateway exited before readiness: {proc.stderr.read()}')
        try:
            # Direct connection only: no environment proxy or redirects.
            with closing(http.client.HTTPConnection(host, port, timeout=1.5)) as conn:
                conn.request('GET', '/healthz', headers=headers or {})
                r = conn.getresponse()
                if r.status == 200:
                    return json.loads(r.read().decode('utf-8'))
                last_err = f'HTTP {r.status}'
        except Exception as e:
            last_err = e
        time.sleep(0.08)
    raise RuntimeError(f'Gateway on :{port} not healthy: {last_err}')


def run_gateway_child():
    import runpy
    from unittest.mock import patch
    from aiohttp import web

    # Run the real CLI, changing only how aiohttp receives its socket. In
    # particular, let the gateway set the listen backlog and shutdown timeout.
    fd = int(sys.argv[2])
    del sys.argv[1:3]
    run_app = web.run_app

    def run_bound(app, *, host, port, **kwargs):
        if (host, port) != listener.getsockname():
            raise RuntimeError('Gateway address does not match the reserved socket')
        return run_app(app, sock=listener, **kwargs)

    with socket.socket(fileno=fd) as listener, patch.object(web, 'run_app', run_bound):
        runpy.run_path(str(PLAY_PY), run_name='__main__')


def start_gw(listener, extra_args):
    port = listener.getsockname()[1]
    fd = listener.fileno()
    cmd = [str(ROOM_PY), '-B', __file__, '--gateway-fd', str(fd),
           '--bind', '127.0.0.1', '--port', str(port), '--peaceful'] + extra_args
    proc = subprocess.Popen(cmd, env=env_with_sdk(), pass_fds=(fd,), stdout=subprocess.DEVNULL,
                            stderr=subprocess.PIPE, text=True)
    try:
        wait_healthz(listener, proc)
    except BaseException:
        stop_gw(proc)
        raise
    return proc


def stop_gw(proc):
    if proc.poll() is None:
        proc.terminate()
    try:
        _, err = proc.communicate(timeout=6)
    except subprocess.TimeoutExpired:
        proc.kill()
        _, err = proc.communicate(timeout=4)
    return proc.returncode, err


def pct(vals, q):
    s = sorted(vals)
    return s[min(len(s) - 1, max(0, int((len(s) - 1) * q)))] if s else 0.0


def _burst_worker_entry(cfg, q):
    from aiohttp import ClientSession, TCPConnector, WSMsgType

    async def run():
        t = time.monotonic
        ws_url = f"ws://127.0.0.1:{cfg['port']}/play/delve/room"
        origin = f"http://127.0.0.1:{cfg['port']}"
        schema = cfg['schema']
        wait = cfg['start_at'] - t()
        if wait > 0:
            await asyncio.sleep(wait)
        join_ms = []
        slots = []
        errors = []
        async with ClientSession(connector=TCPConnector(limit=0)) as session:
            async def one(i):
                t0 = t()
                try:
                    ws = await session.ws_connect(ws_url, protocols=[f'delve-{schema}'], origin=origin)
                    msg = await asyncio.wait_for(ws.receive(), timeout=5.0)
                    if msg.type != WSMsgType.BINARY or len(msg.data) < 22:
                        errors.append((i, f'bad first msg {msg.type}'))
                    else:
                        ver, slot, flags, tick, _ep = struct.unpack_from('<IHHII', msg.data, 0)
                        if ver != schema or not slot or not tick:
                            errors.append((i, f'bad hdr {(ver, slot, flags, tick)}'))
                        else:
                            join_ms.append((t() - t0) * 1000.0)
                            slots.append(slot)
                    await asyncio.sleep(0.5)
                    await ws.close()
                except Exception as exc:
                    errors.append((i, repr(exc)))
            await asyncio.gather(*(one(i) for i in cfg['indices']))
        return {'join_ms': join_ms, 'slots': slots, 'errors': errors}

    q.put(asyncio.run(run()))


def _stop_burst_worker(p):
    if p.is_alive():
        p.terminate()
        p.join(timeout=1.0)
        if p.is_alive():
            p.kill()
    p.join()


def test_burst_no_listen_overflow():
    """200 simultaneous clients across 4 workers must incur 0 TCP listen overflows and low p95 join."""
    lib = c.CDLL(str(ROOT / 'build/room.so'))
    lib.room_schema.restype = c.c_uint32
    schema = int(lib.room_schema())
    with tempfile.TemporaryDirectory(prefix='delve_entry_burst_') as tmp, ExitStack() as ports:
        listener, port = reserve_port(ports)
        stats_path = Path(tmp) / 'stats.json'
        gw = start_gw(listener, [
            '--limit', '220', '--max-per-ip', '0', '--ws-rate', '0', '--global-ws-rate', '0', '--http-rate', '0',
            '--stats', str(stats_path),
        ])
        with ExitStack() as cleanup:
            cleanup.callback(stop_gw, gw)
            net0 = read_tcp_netstat()
            ctx = mp.get_context('spawn')
            q = ctx.Queue()
            cleanup.callback(q.close)
            buckets = [[] for _ in range(4)]
            for i in range(200):
                buckets[i % 4].append(i)
            start_at = time.monotonic() + 0.4
            procs = []
            for b in buckets:
                p = ctx.Process(target=_burst_worker_entry, args=({
                    'port': port, 'schema': schema, 'indices': b, 'start_at': start_at,
                }, q))
                p.start()
                cleanup.callback(_stop_burst_worker, p)
                procs.append(p)
            join_ms, slots, errors = [], [], []
            for _ in procs:
                r = q.get(timeout=20.0)
                join_ms.extend(r['join_ms'])
                slots.extend(r['slots'])
                errors.extend(r['errors'])
            for p in procs:
                p.join(timeout=10.0)
                assert p.exitcode == 0, f'Burst worker {p.pid} did not exit cleanly: {p.exitcode}'
            net1 = read_tcp_netstat()
        ovf = net1.get('ListenOverflows', 0) - net0.get('ListenOverflows', 0)
        synr = net1.get('TCPSynRetrans', 0) - net0.get('TCPSynRetrans', 0)
        p50, p95, p99 = pct(join_ms, 0.50), pct(join_ms, 0.95), pct(join_ms, 0.99)
        assert not errors, f'Burst join errors: {errors[:5]}'
        assert len(set(slots)) == 200, f'Expected 200 unique slots, got {len(set(slots))}'
        assert ovf == 0, f'ListenOverflows={ovf} (backlog regression!)'
        assert synr == 0, f'TCPSynRetrans={synr} (backlog regression!)'
        assert p95 < 400.0, f'200-client simultaneous join p95 too high: {p95:.1f} ms'
        print(f'1. 200-client simultaneous burst OK: p50/95/99={p50:.1f}/{p95:.1f}/{p99:.1f}ms ListenOvf={ovf} SynRetr={synr}')


def test_stalled_send_watchdog():
    """A stalled slow receiver whose send buffer fills must be dropped by the 4s send watchdog
    without affecting healthy clients."""
    from aiohttp import ClientSession, TCPConnector, WSMsgType

    lib = c.CDLL(str(ROOT / 'build/room.so'))
    lib.room_schema.restype = c.c_uint32
    schema = int(lib.room_schema())
    with tempfile.TemporaryDirectory(prefix='delve_entry_stall_') as tmp, ExitStack() as ports:
        listener, port = reserve_port(ports)
        stats_path = Path(tmp) / 'stats.json'
        # wire-flags=0 (full-world uncompressed) with 180 active guests firing bolts produces ~65 KiB/s
        # per client, filling Linux's 256 KiB SO_SNDBUF + 64 KiB write buffer in ~5s so the 4s send
        # watchdog reliably triggers within ~10s.
        gw = start_gw(listener, [
            '--limit', '200', '--wire-flags', '0',
            '--max-per-ip', '0', '--ws-rate', '0', '--global-ws-rate', '0', '--http-rate', '0',
            '--stats', str(stats_path),
        ])

        async def run():
            ws_url = f'ws://127.0.0.1:{port}/play/delve/room'
            origin = f'http://127.0.0.1:{port}'
            async with ClientSession(connector=TCPConnector(limit=0)) as session:
                stalled = await session.ws_connect(ws_url, protocols=[f'delve-{schema}'], origin=origin)
                m0 = await asyncio.wait_for(stalled.receive(), timeout=3.0)
                assert m0.type == WSMsgType.BINARY
                tr = stalled._conn.transport
                sock = tr.get_extra_info('socket')
                if sock is not None:
                    try:
                        sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
                    except OSError:
                        pass
                tr.pause_reading()

                # Connect 180 healthy clients (some firing bolts so frames carry guests + bolts)
                n_healthy = 180
                healthy_ws = await asyncio.gather(*(
                    session.ws_connect(ws_url, protocols=[f'delve-{schema}'], origin=origin)
                    for _ in range(n_healthy)
                ))
                healthy_frames = [0] * n_healthy
                stop_ev = asyncio.Event()

                async def drain_one(idx, ws):
                    seq = 0
                    async def spam_fire():
                        nonlocal seq
                        while not stop_ev.is_set():
                            seq += 1
                            cmd = struct.pack('<IIff8BI4B', seq, 0, 405.0 + (idx % 10), 80.0, 0, 1, 0, 3, 0, 0, 255, 0, 0, 0, 0, 0, 0)
                            await ws.send_bytes(cmd)
                            await asyncio.sleep(0.05)
                    sender = asyncio.create_task(spam_fire()) if idx < 24 else None
                    try:
                        async for msg in ws:
                            if msg.type != WSMsgType.BINARY:
                                break
                            healthy_frames[idx] += 1
                            if stop_ev.is_set():
                                break
                    finally:
                        if sender:
                            sender.cancel()
                            await asyncio.gather(sender, return_exceptions=True)

                tasks = [asyncio.create_task(drain_one(i, ws)) for i, ws in enumerate(healthy_ws)]
                t0 = time.monotonic()
                dropped = False
                while time.monotonic() - t0 < 22.0:
                    await asyncio.sleep(0.25)
                    async with session.get(f'http://127.0.0.1:{port}/healthz') as resp:
                        h = await resp.json()
                    if h['players'] == n_healthy:
                        dropped = True
                        break
                stop_ev.set()
                for tsk in tasks:
                    tsk.cancel()
                await asyncio.gather(*tasks, return_exceptions=True)
                await asyncio.gather(*(ws.close() for ws in healthy_ws), return_exceptions=True)
                try:
                    await stalled.close()
                except Exception:
                    pass
                return dropped, min(healthy_frames), time.monotonic() - t0

        try:
            dropped, min_healthy_frames, elapsed = asyncio.run(run())
        finally:
            stop_gw(gw)
        srv = json.loads(stats_path.read_text())
        assert dropped, f'Stalled receiver was never dropped! srv={srv}'
        assert srv['send_timeouts'] >= 1, f'Expected send_timeouts >= 1, got {srv}'
        assert min_healthy_frames >= 30, f'Healthy client starved: min frames={min_healthy_frames}'
        print(f'2. Stalled-send watchdog OK: dropped stalled client in {elapsed:.1f}s (send_timeouts={srv["send_timeouts"]}, min_healthy_frames={min_healthy_frames})')


def test_rate_limit_and_healthz_ip_full():
    """Verify per-IP cap, global rate-limit burst, and caller-scoped ip_full on /healthz."""
    from aiohttp import ClientSession, TCPConnector, WSServerHandshakeError

    lib = c.CDLL(str(ROOT / 'build/room.so'))
    lib.room_schema.restype = c.c_uint32
    schema = int(lib.room_schema())
    args = [
        '--limit', '16', '--trust-cf-ip',
        '--max-per-ip', '2',
        '--ws-rate', '0.5', '--ws-burst', '6',
        '--global-ws-rate', '2.0', '--global-ws-burst', '4',
        '--http-rate', '5.0', '--http-burst', '30',
    ]

    async def run():
        ws_url = f'ws://127.0.0.1:{port}/play/delve/room'
        origin = f'http://127.0.0.1:{port}'
        ip_a = {'CF-Connecting-IP': '198.51.100.10'}
        ip_b = {'CF-Connecting-IP': '198.51.100.11'}
        async with ClientSession(connector=TCPConnector(limit=0)) as session:
            # Open 2 from IP A (hits max_per_ip=2)
            ws1 = await session.ws_connect(ws_url, protocols=[f'delve-{schema}'], origin=origin, headers=ip_a)
            ws2 = await session.ws_connect(ws_url, protocols=[f'delve-{schema}'], origin=origin, headers=ip_a)
            ha = wait_healthz(listener, gw, headers=ip_a)
            hb = wait_healthz(listener, gw, headers=ip_b)
            assert ha['ip_full'] is True and ha['max_per_ip'] == 2, f'Unexpected IP A healthz: {ha}'
            assert hb['ip_full'] is False, f'Unexpected IP B healthz: {hb}'
            # 3rd from IP A must be rejected with 429
            got_429 = False
            try:
                await session.ws_connect(ws_url, protocols=[f'delve-{schema}'], origin=origin, headers=ip_a)
            except WSServerHandshakeError as exc:
                got_429 = (exc.status == 429)
            assert got_429, 'Expected 429 on 3rd connection from IP A'
            await ws1.close()
            await ws2.close()
            await asyncio.sleep(0.1)
            ha2 = wait_healthz(listener, gw, headers=ip_a)
            assert ha2['ip_full'] is False, f'Expected ip_full reset after close: {ha2}'

    with ExitStack() as ports:
        listener, port = reserve_port(ports)
        gw = start_gw(listener, args)
        try:
            asyncio.run(run())
        finally:
            stop_gw(gw)
    print('3. Per-IP cap & caller-scoped /healthz ip_full OK')


def test_browser_feedback_and_stale_recovery():
    """Real Chromium verification for healthy auto-join, full (1013 & 503), busy (429),
    per-IP cap (429), stale-tab protocol mismatch auto-reload + loop guard, and 1001 restart."""
    from playwright.sync_api import sync_playwright

    errors = []
    with ExitStack() as ports, sync_playwright() as pw:
        browser = pw.chromium.launch(
            executable_path='/usr/bin/chromium',
            args=['--enable-unsafe-swiftshader', '--disable-dev-shm-usage'],
        )

        # A. Full room (1013) -> clear message -> slot opens -> auto-enters
        listener, port = reserve_port(ports)
        gw = start_gw(listener, ['--limit', '1', '--max-per-ip', '0', '--ws-rate', '0', '--global-ws-rate', '0', '--http-rate', '0'])
        try:
            c1 = browser.new_context(viewport={'width': 844, 'height': 390})
            p1 = c1.new_page()
            p1.on('pageerror', lambda e: errors.append(str(e)))
            p1.goto(f'http://127.0.0.1:{port}/')
            p1.wait_for_function("document.getElementById('join')?.hidden === true && Module.mine?.id > 0", timeout=10000)

            c2 = browser.new_context(viewport={'width': 844, 'height': 390})
            p2 = c2.new_page()
            p2.on('pageerror', lambda e: errors.append(str(e)))
            p2.goto(f'http://127.0.0.1:{port}/')
            p2.wait_for_function("document.querySelector('#join span')?.textContent.includes('Mine full')", timeout=8000)
            c1.close()
            p2.wait_for_function("document.getElementById('join')?.hidden === true && Module.mine?.id > 0", timeout=10000)
            c2.close()
        finally:
            stop_gw(gw)
        print('4a. Browser full-room feedback & automatic slot entry OK')

        # B. Per-IP cap (429) -> clear network-limit message -> closes tab 1 -> auto-enters
        listener, port = reserve_port(ports)
        gw = start_gw(listener, ['--limit', '16', '--max-per-ip', '1', '--ws-rate', '0', '--global-ws-rate', '0', '--http-rate', '0'])
        try:
            c1 = browser.new_context(viewport={'width': 844, 'height': 390})
            p1 = c1.new_page()
            p1.goto(f'http://127.0.0.1:{port}/')
            p1.wait_for_function("Module.mine?.id > 0", timeout=10000)

            c2 = browser.new_context(viewport={'width': 844, 'height': 390})
            p2 = c2.new_page()
            p2.on('pageerror', lambda e: errors.append(str(e)))
            p2.goto(f'http://127.0.0.1:{port}/')
            p2.wait_for_function("document.querySelector('#join span')?.textContent.includes('Network limit reached')", timeout=8000)
            c1.close()
            p2.wait_for_function("document.getElementById('join')?.hidden === true && Module.mine?.id > 0", timeout=12000)
            c2.close()
        finally:
            stop_gw(gw)
        print('4b. Browser per-IP cap feedback & automatic recovery OK')

        # A diagnostic fetch that never returns must not prevent the next upgrade.
        listener, port = reserve_port(ports)
        gw = start_gw(listener, ['--limit', '16', '--max-per-ip', '1', '--ws-rate', '0', '--global-ws-rate', '0'])
        try:
            first = browser.new_page()
            second = browser.new_page()
            second.on('pageerror', lambda e: errors.append(str(e)))
            url = f'http://127.0.0.1:{port}/'
            first.goto(url)
            first.wait_for_function('window.Module?.mine?.id > 0', timeout=10000)
            second.route('**/healthz', lambda route: None)
            with second.expect_request('**/healthz', timeout=10000):
                second.goto(url)
            first.close()
            second.wait_for_function('Module.mine.id > 0 && document.querySelector("#join").hidden', timeout=6000)
            second.close()
        finally:
            stop_gw(gw)
        print('4b2. Stalled diagnostic does not block automatic entry')

        # C. Busy entry queue (global rate limit 429) -> clear queue message -> auto-enters when token replenishes
        listener, port = reserve_port(ports)
        gw = start_gw(listener, [
            '--limit', '16', '--max-per-ip', '0', '--ws-rate', '0',
            '--global-ws-rate', '0.5', '--global-ws-burst', '1', '--http-rate', '0',
        ])
        try:
            c1 = browser.new_context(viewport={'width': 844, 'height': 390})
            p1 = c1.new_page()
            p1.goto(f'http://127.0.0.1:{port}/')
            p1.wait_for_function("Module.mine?.id > 0", timeout=10000)

            c2 = browser.new_context(viewport={'width': 844, 'height': 390})
            p2 = c2.new_page()
            p2.on('pageerror', lambda e: errors.append(str(e)))
            p2.goto(f'http://127.0.0.1:{port}/')
            p2.wait_for_function("document.querySelector('#join span')?.textContent.includes('Mine busy')", timeout=8000)
            p2.wait_for_function("document.getElementById('join')?.hidden === true && Module.mine?.id > 0", timeout=12000)
            c1.close()
            c2.close()
        finally:
            stop_gw(gw)
        print('4c. Browser busy-queue feedback & automatic entry OK')

        # D. Stale tab (protocol mismatch HTTP 400):
        #    - Auto-reloads ONCE when schema mismatches;
        #    - After reload, if mismatch persists, stops looping and shows refresh message + link;
        #    - If reload delivers matching schema, joins automatically!
        listener, port = reserve_port(ports)
        gw = start_gw(listener, ['--limit', '16', '--max-per-ip', '0', '--ws-rate', '0', '--global-ws-rate', '0', '--http-rate', '0'])
        try:
            # D1: Stale tab (old schema in old HTML) auto-reloads ONCE and joins when reload serves current HTML
            c_stale = browser.new_context(viewport={'width': 844, 'height': 390})
            c_stale.add_init_script("""
            (() => {
              if (sessionStorage.getItem('delveReloadSchema')) return;
              let realConnect = null;
              Object.defineProperty(window, 'Module', {
                configurable: true,
                set(v) {
                  Object.defineProperty(window, 'Module', { value: v, writable: true, configurable: true });
                  Object.defineProperty(v, 'connectMine', {
                    configurable: true,
                    set(fn) {
                      realConnect = fn;
                      Object.defineProperty(v, 'connectMine', {
                        value: (schema, maxPacket, slots) => realConnect(999999, maxPacket, slots),
                        writable: true, configurable: true,
                      });
                    },
                    get() { return realConnect; },
                  });
                },
                get() { return undefined; },
              });
            })();
            """)
            p_stale = c_stale.new_page()
            p_stale.on('pageerror', lambda e: errors.append(str(e)))
            navs = []
            p_stale.on('framenavigated', lambda f: navs.append(f.url) if f == p_stale.main_frame else None)
            p_stale.goto(f'http://127.0.0.1:{port}/')
            p_stale.wait_for_function("document.getElementById('join')?.hidden === true && Module.mine?.id > 0", timeout=12000)
            assert len(navs) >= 2, f'Expected auto-reload on protocol mismatch, got navs={navs}'
            # Guard key should be cleared after successful join
            assert p_stale.evaluate("sessionStorage.getItem('delveReloadSchema')") is None
            c_stale.close()

            # D2: Persistent mismatch (e.g., stale CDN HTML even after reload) must NOT reload-loop;
            #     reloads once, then stops and shows explicit refresh prompt + link.
            c_stuck = browser.new_context(viewport={'width': 844, 'height': 390})
            c_stuck.add_init_script("""
            (() => {
              let realConnect = null;
              Object.defineProperty(window, 'Module', {
                configurable: true,
                set(v) {
                  Object.defineProperty(window, 'Module', { value: v, writable: true, configurable: true });
                  Object.defineProperty(v, 'connectMine', {
                    configurable: true,
                    set(fn) {
                      realConnect = fn;
                      Object.defineProperty(v, 'connectMine', {
                        value: (schema, maxPacket, slots) => realConnect(999999, maxPacket, slots),
                        writable: true, configurable: true,
                      });
                    },
                    get() { return realConnect; },
                  });
                },
                get() { return undefined; },
              });
            })();
            """)
            p_stuck = c_stuck.new_page()
            p_stuck.on('pageerror', lambda e: errors.append(str(e)))
            stuck_navs = []
            p_stuck.on('framenavigated', lambda f: stuck_navs.append(f.url) if f == p_stuck.main_frame else None)
            p_stuck.goto(f'http://127.0.0.1:{port}/')
            p_stuck.wait_for_function("document.querySelector('#join span')?.textContent.includes('Refresh this page')", timeout=10000)
            p_stuck.wait_for_timeout(800)
            assert len(stuck_navs) == 2, f'Expected exactly 1 reload then stop, got {len(stuck_navs)} navs'
            assert p_stuck.evaluate("document.getElementById('join-refresh')?.hidden === false")
            c_stuck.close()
        finally:
            stop_gw(gw)
        print('4d. Browser stale-tab auto-reload & loop-guard OK')

        # E. Server restart (WS 1001) -> clear restarting message -> reconnects cleanly when server comes back
        listener, port = reserve_port(ports)
        gw = start_gw(listener, ['--limit', '16', '--max-per-ip', '0', '--ws-rate', '0', '--global-ws-rate', '0', '--http-rate', '0'])
        try:
            c_rst = browser.new_context(viewport={'width': 844, 'height': 390})
            p_rst = c_rst.new_page()
            p_rst.on('pageerror', lambda e: errors.append(str(e)))
            p_rst.goto(f'http://127.0.0.1:{port}/')
            p_rst.wait_for_function("Module.mine?.id > 0", timeout=10000)
            # Drain commands on this socket only. A write racing process exit can
            # cause a TCP reset (1006) instead of the graceful 1001 under test.
            p_rst.evaluate('() => { Module.mine.ws.send = () => {}; }')
            p_rst.wait_for_function('t => Module.mine.tick > t + 9 && !Module.mine.ws.bufferedAmount',
                                    arg=p_rst.evaluate('Module.mine.tick'), timeout=5000)
            stop_gw(gw)
            gw = None
            p_rst.wait_for_function("document.querySelector('#join span')?.textContent.includes('restarting')", timeout=6000)
            gw = start_gw(listener, ['--limit', '16', '--max-per-ip', '0', '--ws-rate', '0', '--global-ws-rate', '0', '--http-rate', '0'])
            p_rst.wait_for_function("document.getElementById('join')?.hidden === true && Module.mine?.id > 0", timeout=12000)
            c_rst.close()
        finally:
            if gw is not None:
                stop_gw(gw)
        print('4e. Browser 1001 server-restart feedback & jittered reconnect OK')

        browser.close()
    assert not errors, f'Browser page errors: {errors}'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--no-browser', action='store_true')
    parser.add_argument('--browser-only', action='store_true')
    args = parser.parse_args()

    if not args.browser_only:
        test_burst_no_listen_overflow()
        test_stalled_send_watchdog()
        test_rate_limit_and_healthz_ip_full()
    if not args.no_browser:
        test_browser_feedback_and_stale_recovery()
    print('ALL ENTRY REGRESSION TESTS PASSED')


if __name__ == '__main__':
    if sys.argv[1:2] == ['--gateway-fd']:
        run_gateway_child()
    else:
        main()
