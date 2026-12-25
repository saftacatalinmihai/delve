"""Reproducible regression tests for predictable entry, burst admission, silent
clients, hostile requests, and browser UX feedback (full, busy, per-IP, stale tab, restart).

Run with:
  LD_LIBRARY_PATH=build/sdk/src UV_CACHE_DIR=/home/mihai/.cache/uv \\
    uv run --offline --with playwright --with aiohttp python tests/entry_test.py
Or split:
  --no-browser   (runs the server burst/watchdog/rate-limit tests)
  --browser-only (runs Playwright browser tests)
"""
import argparse
import asyncio
import http.client
import json
import multiprocessing as mp
import os
import random
import re
import socket
import struct
import subprocess
import sys
import tempfile
import time
from contextlib import ExitStack, closing
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SERVER = ROOT / 'build/delve-server'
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


def server_schema():
    return int(subprocess.run([str(SERVER), '--schema'], env=env_with_sdk(), capture_output=True, text=True, check=True).stdout)


def first_message_slot(data, schema):
    """The slot in a newcomer's key (see wire.h): kind, private size, private part, schema and world."""
    if len(data) < 14 or data[0] != 1 or struct.unpack_from('<I', data, 2 + data[1])[0] != schema:
        return 0
    at = 4 if data[2] & 128 else 3
    while data[at] & 128:
        at += 1
    return struct.unpack_from('<H', data, at + 5)[0] if data[2] & 1 else 0


def start_gw(listener, extra_args):
    port = listener.getsockname()[1]
    fd = listener.fileno()
    cmd = [str(SERVER), '--listen-fd', str(fd),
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
                    slot = first_message_slot(msg.data, schema) if msg.type == WSMsgType.BINARY else 0
                    if not slot:
                        errors.append((i, f'bad first msg {msg.type}'))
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
    schema = server_schema()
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


def test_silent_clients_are_dropped():
    """A connection that stops answering, and one that never finishes asking, must go away
    without anybody else noticing."""
    from aiohttp import ClientSession, TCPConnector, WSMsgType

    schema = server_schema()
    with tempfile.TemporaryDirectory(prefix='delve_entry_stall_') as tmp, ExitStack() as ports:
        listener, port = reserve_port(ports)
        stats_path = Path(tmp) / 'stats.json'
        gw = start_gw(listener, [
            '--limit', '64', '--max-per-ip', '0', '--ws-rate', '0', '--global-ws-rate', '0', '--http-rate', '0',
            '--stats', str(stats_path),
        ])

        async def run():
            ws_url = f'ws://127.0.0.1:{port}/play/delve/room'
            origin = f'http://127.0.0.1:{port}'
            half = socket.create_connection(('127.0.0.1', port))
            half.sendall(b'GET / HTTP/1.1\r\nHost: x\r\n')
            async with ClientSession(connector=TCPConnector(limit=0)) as session:
                stalled = await session.ws_connect(ws_url, protocols=[f'delve-{schema}'], origin=origin)
                assert (await asyncio.wait_for(stalled.receive(), timeout=3.0)).type == WSMsgType.BINARY
                stalled._conn.transport.pause_reading()
                healthy = await asyncio.gather(*(
                    session.ws_connect(ws_url, protocols=[f'delve-{schema}'], origin=origin) for _ in range(30)))
                gaps, frames = [0.0] * 30, [0] * 30

                async def drain(i, ws):
                    last = time.monotonic()
                    async for msg in ws:
                        now = time.monotonic()
                        gaps[i] = max(gaps[i], now - last)
                        last = now
                        frames[i] += 1

                tasks = [asyncio.create_task(drain(i, ws)) for i, ws in enumerate(healthy)]
                t0 = time.monotonic()
                dropped = 0
                while time.monotonic() - t0 < 24 and not dropped:
                    await asyncio.sleep(0.25)
                    async with session.get(f'http://127.0.0.1:{port}/healthz') as resp:
                        if (await resp.json())['players'] == 30:
                            dropped = time.monotonic() - t0
                assert all(not t.done() for t in tasks), 'a healthy, silent spectator was dropped'
                for t in tasks:
                    t.cancel()
                await asyncio.gather(*tasks, return_exceptions=True)
                await asyncio.gather(*(ws.close() for ws in healthy), return_exceptions=True)
                half.settimeout(1)
                assert half.recv(100) == b'', 'half a request held its connection'
                half.close()
                return dropped, max(gaps), min(frames)

        try:
            dropped, gap, frames = asyncio.run(run())
        finally:
            code, err = stop_gw(gw)
        srv = json.loads(stats_path.read_text())
        assert code == 0, err
        assert dropped, f'Stalled receiver was never dropped! srv={srv}'
        assert srv['send_timeouts'] == 1, srv
        assert frames >= 19 * dropped and gap < 0.4, f'Healthy clients suffered: {frames} frames, {gap:.3f}s gap'
        print(f'2. Silent client dropped after {dropped:.1f}s; 30 others kept 20 updates/s (longest gap {gap * 1000:.0f} ms)')


def test_hostile_requests():
    """The server parses HTTP and WebSocket frames itself: nonsense must cost only its sender."""
    schema = server_schema()
    with ExitStack() as ports:
        listener, port = reserve_port(ports)
        gw = start_gw(listener, ['--limit', '4', '--max-per-ip', '0', '--ws-rate', '0', '--global-ws-rate', '0', '--http-rate', '0'])

        def talk(data, wait=1.5, then=b''):
            with socket.create_connection(('127.0.0.1', port)) as s:
                s.settimeout(wait)
                got = b''
                try:
                    s.sendall(data)
                    if then:
                        got = s.recv(65536)
                        s.sendall(then)
                    while chunk := s.recv(65536):
                        got += chunk
                except (TimeoutError, ConnectionError):
                    pass
                return got

        def ask(protocol=f'delve-{schema}', origin=f'http://127.0.0.1:{port}', key='dGhlIHNhbXBsZSBub25jZQ==', extra=''):
            return (f'GET /play/delve/room HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nUpgrade: websocket\r\nConnection: keep-alive, Upgrade\r\n'
                    f'Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Protocol: {protocol}\r\n'
                    f'Origin: {origin}\r\n{extra}\r\n').encode()

        def frame(op, data, first=0x80):
            return bytes([first | op, 0x80 | len(data), 1, 2, 3, 4]) + bytes(b ^ (1, 2, 3, 4)[i % 4] for i, b in enumerate(data))

        def status(data):
            return data[9:12]

        try:
            assert status(talk(b'POST / HTTP/1.1\r\n\r\n')) == b'405'
            assert status(talk(b'GET /../../etc/passwd HTTP/1.1\r\n\r\n')) == b'404'
            assert status(talk(b'GET /\r\n\r\n')) == b'400'
            assert status(talk(b'\r\n\r\n')) == b'405'
            assert status(talk(b'GET / HTTP/1.1\r\nX: ' + b'a' * 9000)) == b'431'
            assert b'Content-Length' in talk(b'HEAD / HTTP/1.1\r\n\r\n') and not talk(b'HEAD / HTTP/1.1\r\n\r\n').split(b'\r\n\r\n', 1)[1]
            assert status(talk(ask(origin='https://evil.example'))) == b'403'
            assert status(talk(ask(protocol='delve-1'))) == b'400'
            assert status(talk(ask(key='short'))) == b'400'
            good = talk(ask(), wait=0.4)
            assert good.startswith(b'HTTP/1.1 101') and b'Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=' in good
            # Each of these may cost the sender its connection, and nobody else theirs.
            for bad in (frame(2, b'\xff' * 40), frame(2, b''), frame(2, b'\x00'), b'\x82\x05hello', b'\x82\xfe\x7f\xff' + b'x' * 200,
                        frame(2, b'\x00\x01', first=0x00), frame(1, b'text'), frame(3, b'x'), frame(2, b'\x01\x01\xff'), frame(2, b'\x02' + b'\xff' * 9)):
                reply = talk(ask(), wait=1.0, then=bad)
                assert reply.startswith(b'HTTP/1.1 101') and (b'\x88' in reply), (bad[:12], reply[-40:])
            assert talk(ask() + b'x' * 200) == b''        # no browser talks that much before it is let in
            # A frame split into single bytes, a ping, and a polite goodbye.
            with socket.create_connection(('127.0.0.1', port)) as s:
                s.settimeout(3)
                s.sendall(ask())
                for b in frame(2, b'\x00\x01') + frame(9, b'hi') + frame(8, b'\x03\xe8'):
                    s.sendall(bytes([b]))
                    time.sleep(0.002)
                got = b''
                while chunk := s.recv(65536):
                    got += chunk
                assert b'\x8a\x02hi' in got and b'\x88\x02\x03\xe8' in got[-8:]
            h = wait_healthz(listener, gw)
            assert h['ok'] and h['players'] == 0, h
        finally:
            code, err = stop_gw(gw)
        assert code == 0, err
    print('2b. Malformed HTTP, upgrades and frames refused; server unharmed')


def test_cookies():
    """The token comes with the WebSocket, never with the page. Whatever a visitor sends as a
    cookie, they get in; only a token this server gave out and still knows is kept."""
    schema = server_schema()

    def upgrade(port, extra=b'', origin=None):
        """An open socket, the answer's head and the token in it."""
        s = socket.create_connection(('127.0.0.1', port))
        s.settimeout(3)
        s.sendall(f'GET /play/delve/room HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\n'
                  f'Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Protocol: delve-{schema}\r\n'
                  f'Origin: {origin or f"http://127.0.0.1:{port}"}\r\n'.encode() + extra + b'\r\n')
        head = b''
        while b'\r\n\r\n' not in head and (chunk := s.recv(4096)):
            head += chunk
        head = head.split(b'\r\n\r\n')[0].decode()
        found = re.findall(r'^Set-Cookie: (?:__Host-)?delve=([0-9a-f]{32});', head, re.M)
        return s, head, found[0] if len(found) == 1 else None

    def page(port, path, method='GET'):
        with socket.create_connection(('127.0.0.1', port)) as s:
            s.sendall(f'{method} {path} HTTP/1.1\r\nHost: x\r\n\r\n'.encode())
            data = b''
            while chunk := s.recv(65536):
                data += chunk
            return data

    limits = ['--limit', '64', '--max-per-ip', '0', '--ws-rate', '0', '--global-ws-rate', '0', '--http-rate', '0']
    given = set()
    with ExitStack() as ports:
        listener, port = reserve_port(ports)
        gw = start_gw(listener, limits)
        try:
            me, head, mine = upgrade(port)               # stays connected, so the server knows this token
            assert f'Set-Cookie: delve={mine}; Path=/; HttpOnly; SameSite=Lax; Max-Age=34560000' in head.split('\r\n'), head
            for path in ('/', '/play/delve/', '/healthz', '/nothing'):
                assert b'set-cookie' not in page(port, path).lower(), path

            t = mine.encode()
            cf = b'__cf_bm=' + b'x' * 400 + b'; cf_clearance=' + b'y' * 600
            for good in (b'Cookie: delve=' + t, b'cookie:delve=' + t, b'Cookie: ' + cf + b'; delve=' + t + b';\tother=1',
                         b'Cookie: ' + cf + b'\r\nCookie: delve=' + t, b'Cookie: big=' + b'z' * 7000 + b';delve=' + t):
                s, head, token = upgrade(port, good + b'\r\n')
                assert token == mine, (good[:60], head)
                me.close()
                me = s                                   # the newest one holds it
            other = b'0123456789abcdef' * 2
            for bad in (b'', b';', b';;; ;', b'delve', b'delve=', b'delve=;', b'=' + t, b'delve= ' + t, b'delve =' + t, b'xdelve=' + t, b'Delve=' + t,
                        b'delve=' + t[:31], b'delve=' + t + b'0', b'delve=' + t + b' ;a=1', b'delve="' + t + b'"', b'delve=' + t.upper().replace(b'0', b'A'),
                        b'delve=' + t[:31] + b'g', b'delve=' + t[:31] + b'\0', b'delve=' + b'\xff' * 32, b'delve=' + b'0' * 32, b'delve=' + b'-' * 32,
                        b'delve=' + b'a' * 7000, b'delve=' + t + b'; delve=' + t, b'delve=' + t + b'; delve=' + other, b'delve=; delve=' + t,
                        b'delve=' + t + b'\r\nCookie: delve=' + t, b'__Host-delve=' + t, b'delve=' + other, b'\x01\x02\x7f' * 50, b'a' * 7000, b'; ' * 3000):
                s, head, token = upgrade(port, b'Cookie: ' + bad + b'\r\n')
                assert head.startswith('HTTP/1.1 101') and token and token != mine and token not in given and token.encode() not in bad, (bad[:80], head)
                given.add(token)
                s.close()
            rng = random.Random(7)
            for _ in range(1500):                        # guesses, and noise of every length
                guess = b'delve=%032x' % rng.getrandbits(128) if rng.random() < 0.5 else bytes(
                    c for c in rng.choices(b'delve=; \t0123456789abcdef__Host-\xff\x00"', k=rng.randrange(120)))
                s, head, token = upgrade(port, b'Cookie: ' + guess + b'\r\n')
                assert head.startswith('HTTP/1.1 101') and token and token != mine and token not in given and token.encode() not in guess, (guess, head)
                given.add(token)
                s.close()
                me.sendall(b'\x8a\x80\0\0\0\0')          # a pong: still here
            with socket.create_connection(('127.0.0.1', port)) as s:
                s.sendall(b'GET /play/delve/room HTTP/1.1\r\nCookie: delve=' + b'a' * 9000)
                assert s.recv(12)[9:] == b'431'
            time.sleep(0.2)
            health = page(port, '/healthz').decode()
            assert json.loads(health.split('\r\n\r\n')[1])['players'] == 1, health
            assert not any(token in health for token in given | {mine})
            me.close()
        finally:
            code, err = stop_gw(gw)
        assert code == 0, err
        assert not any(token in err for token in given | {mine}), 'a token was logged'

        # Behind HTTPS the cookie is tied to this host, and the plain one means nothing.
        listener, port = reserve_port(ports)
        gw = start_gw(listener, limits + ['--origin', 'https://game.delve.test'])
        try:
            me, head, mine = upgrade(port, origin='https://game.delve.test')
            assert f'Set-Cookie: __Host-delve={mine}; Path=/; Secure; HttpOnly; SameSite=Lax; Max-Age=34560000' in head.split('\r\n'), head
            s, head, token = upgrade(port, f'Cookie: __Host-delve={mine}\r\n'.encode(), origin='https://game.delve.test')
            assert token == mine
            s, head, token = upgrade(port, f'Cookie: delve={mine}\r\n'.encode(), origin='https://game.delve.test')
            assert token and token != mine
        finally:
            code, err = stop_gw(gw)
        assert code == 0, err
    print(f'2d. {len(given)} odd or guessed cookies: all let in as strangers, one real one recognised, none logged')


def test_one_home_cannot_take_everything():
    """A /64 of IPv6 is one visitor, and pages nobody reads are limited and reclaimed."""
    schema = server_schema()
    with ExitStack() as ports:
        listener, port = reserve_port(ports)
        gw = start_gw(listener, ['--limit', '8', '--trust-cf-ip', '--max-per-ip', '2', '--ws-rate', '0', '--global-ws-rate', '0', '--http-rate', '0'])

        def ask(path, ip, extra=''):
            s = ports.enter_context(socket.socket())
            s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
            s.settimeout(3)
            s.connect(('127.0.0.1', port))
            s.sendall(f'GET {path} HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nCF-Connecting-IP: {ip}\r\n{extra}\r\n'.encode())
            return s.recv(12)[9:]

        upgrade = ('Upgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n'
                   f'Sec-WebSocket-Protocol: delve-{schema}\r\nOrigin: http://127.0.0.1:{port}\r\n')
        try:
            home = [ask('/play/delve/room', f'2001:db8:1:2:{i}::{i}', upgrade) for i in range(1, 5)]
            assert home == [b'101', b'101', b'429', b'429'], home
            assert ask('/play/delve/room', '2001:db8:1:3::1', upgrade) == b'101'
            assert ask('/play/delve/room', '::ffff:198.51.100.7', upgrade) == b'101'

            unread = [ask('/', '198.51.100.8') for _ in range(18)]
            assert unread == [b'200'] * 16 + [b'429'] * 2, unread
            assert ask('/', '198.51.100.9') == b'200'
        finally:
            code, err = stop_gw(gw)
        assert code == 0, err
    print('2c. One IPv6 network counts once; unfinished downloads are limited per address')


def test_rate_limit_and_healthz_ip_full():
    """Verify per-IP cap, global rate-limit burst, and caller-scoped ip_full on /healthz."""
    from aiohttp import ClientSession, TCPConnector, WSServerHandshakeError

    schema = server_schema()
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
        test_silent_clients_are_dropped()
        test_hostile_requests()
        test_cookies()
        test_one_home_cannot_take_everything()
        test_rate_limit_and_healthz_ip_full()
    if not args.no_browser:
        test_browser_feedback_and_stale_recovery()
    print('ALL ENTRY REGRESSION TESTS PASSED')


if __name__ == '__main__':
    main()
