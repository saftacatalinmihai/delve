"""Delve browser gateway. Run a single process per mine, behind TLS for a blog."""
import argparse
import asyncio
from collections import OrderedDict
import ctypes as c
import gzip
import hashlib
import ipaddress
import json
import os
import socket
import sys
from pathlib import Path
from time import monotonic
from aiohttp import web, WSMsgType


class RoomStats(c.Structure):
    _fields_ = [
        ('sim_ticks', c.c_uint64),
        ('snapshots', c.c_uint64),
        ('frames_sent', c.c_uint64),
        ('keyframes_sent', c.c_uint64),
        ('deltas_sent', c.c_uint64),
        ('slow_resyncs', c.c_uint64),
        ('cache_hits', c.c_uint64),
        ('cache_misses', c.c_uint64),
        ('encode_calls', c.c_uint64),
        ('active_sessions', c.c_uint32),
        ('limit', c.c_uint32),
        ('last_sim_us', c.c_uint32),
        ('last_capture_us', c.c_uint32),
        ('last_encode_us', c.c_uint32),
        ('sim_tick', c.c_uint32),
        ('snap_tick', c.c_uint32),
        ('saves_written', c.c_uint64),
        ('save_failures', c.c_uint64),
        ('recovered_from_prev', c.c_uint32),
        ('last_save_us', c.c_uint32),
        ('bytes_sent', c.c_uint64),
        ('compressed_blobs', c.c_uint64),
        ('chunks_sent', c.c_uint64),
        ('tile_edits_sent', c.c_uint64),
        ('wire_flags', c.c_uint32),
    ]


class RateLimiter:
    """Bounded-memory token bucket limiter keyed by client IP (or a single global key)."""

    def __init__(self, rate, burst, max_entries=4096):
        self.rate = float(rate)
        self.burst = float(burst)
        self.max_entries = int(max_entries)
        self.buckets = OrderedDict()

    def allow(self, key, now=None):
        if self.rate <= 0 or self.burst <= 0:
            return True
        if now is None:
            now = monotonic()
        entry = self.buckets.get(key)
        if entry is None:
            tokens = self.burst
        else:
            prev_tokens, prev_time = entry
            tokens = min(self.burst, prev_tokens + max(0.0, now - prev_time) * self.rate)
        if tokens < 1.0:
            self.buckets[key] = (tokens, now)
            self.buckets.move_to_end(key)
            return False
        self.buckets[key] = (tokens - 1.0, now)
        self.buckets.move_to_end(key)
        while len(self.buckets) > self.max_entries:
            self.buckets.popitem(last=False)
        return True


build = Path(__file__).resolve().parents[1] / 'build'
room = c.CDLL(str(build / 'room.so'))
room.room_schema.restype = c.c_uint32
room.room_input_size.restype = c.c_uint32
room.room_limit.restype = c.c_uint32
room.room_max_limit.restype = c.c_uint32
room.room_wire_flags.restype = c.c_uint32
room.room_set_limit.argtypes = [c.c_uint]
room.room_set_limit.restype = c.c_int
room.room_set_wire_flags.argtypes = [c.c_uint32]
room.room_set_wire_flags.restype = c.c_int
room.room_set_session_full.argtypes = [c.c_uint, c.c_int]
room.room_set_session_full.restype = c.c_int
room.room_set_save_path.argtypes = [c.c_char_p]
room.room_set_save_path.restype = c.c_int
room.room_set_save_interval.argtypes = [c.c_double]
room.room_set_save_interval.restype = c.c_int
room.room_save_now.argtypes = []
room.room_save_now.restype = c.c_int
room.room_export_frame.argtypes = []
room.room_export_frame.restype = c.c_void_p
room.room_frame_size.restype = c.c_uint32
room.room_start.argtypes = [c.c_char_p, c.c_ushort, c.c_int]
room.room_start.restype = c.c_int
room.room_stop.argtypes = []
room.room_stop.restype = None
room.room_tick.argtypes = [c.c_double]
room.room_tick.restype = None
room.room_snapshot.argtypes = []
room.room_snapshot.restype = None
room.room_leave.argtypes = [c.c_uint]
room.room_leave.restype = None
room.room_frame.argtypes = [c.c_uint, c.POINTER(c.c_void_p)]
room.room_frame.restype = c.c_int
room.room_command.argtypes = [c.c_uint, c.c_char_p, c.c_uint, c.c_double]
room.room_command.restype = c.c_int
room.room_stats.argtypes = [c.POINTER(RoomStats)]
room.room_stats.restype = None
class _ClientConn:
    """Per-guest gateway connection state for snapshot waking and stalled-send detection."""
    __slots__ = ('ws', 'transport', 'signal', 'sending_since', 'timed_out')

    def __init__(self, ws, transport, signal):
        self.ws = ws
        self.transport = transport
        self.signal = signal
        self.sending_since = 0.0
        self.timed_out = False


protocol = 'delve-' + str(room.room_schema())
export_protocol = f'delve-export-{room.room_schema()}-{room.room_frame_size()}'
input_size = room.room_input_size()
clients = {}
active_ws = set()
ip_conns = {}
in_flight_ws = 0
metrics = None


def _new_metrics():
    return {
        'sim_us': [],
        'capture_us': [],
        'encode_us': [],
        'tick_wall_us': [],
        'full_rejects': 0,
        'invalid_inputs': 0,
        'send_timeouts': 0,
        'send_errors': 0,
        'host_timeouts': 0,
        'origin_rejects': 0,
        'rate_limited': 0,
        'per_ip_rejects': 0,
        'start_wall': monotonic(),
        'start_cpu': os.times(),
    }


def _pct(values, q):
    if not values:
        return 0.0
    s = sorted(values)
    idx = min(len(s) - 1, max(0, int((len(s) - 1) * q)))
    return round(s[idx], 2)


def _write_metrics(path):
    if not metrics or not path:
        return
    st = RoomStats()
    room.room_stats(c.byref(st))
    end_wall = monotonic()
    end_cpu = os.times()
    wall_s = max(1e-6, end_wall - metrics['start_wall'])
    cpu_user = end_cpu.user - metrics['start_cpu'].user
    cpu_sys = end_cpu.system - metrics['start_cpu'].system
    summary = {
        'wall_s': round(wall_s, 3),
        'cpu_user_s': round(cpu_user, 3),
        'cpu_sys_s': round(cpu_sys, 3),
        'cpu_pct': round((cpu_user + cpu_sys) * 100.0 / wall_s, 2),
        'sim_ticks': st.sim_ticks,
        'snapshots': st.snapshots,
        'frames_sent': st.frames_sent,
        'keyframes_sent': st.keyframes_sent,
        'deltas_sent': st.deltas_sent,
        'slow_resyncs': st.slow_resyncs,
        'cache_hits': st.cache_hits,
        'cache_misses': st.cache_misses,
        'encode_calls': st.encode_calls,
        'limit': st.limit,
        'saves_written': st.saves_written,
        'save_failures': st.save_failures,
        'recovered_from_prev': st.recovered_from_prev,
        'last_save_us': st.last_save_us,
        'bytes_sent': st.bytes_sent,
        'compressed_blobs': st.compressed_blobs,
        'chunks_sent': st.chunks_sent,
        'tile_edits_sent': st.tile_edits_sent,
        'wire_flags': st.wire_flags,
        'sim_us_p50': _pct(metrics['sim_us'], 0.50),
        'sim_us_p95': _pct(metrics['sim_us'], 0.95),
        'sim_us_p99': _pct(metrics['sim_us'], 0.99),
        'sim_us_max': round(max(metrics['sim_us'], default=0), 2),
        'capture_us_p50': _pct(metrics['capture_us'], 0.50),
        'capture_us_p95': _pct(metrics['capture_us'], 0.95),
        'capture_us_p99': _pct(metrics['capture_us'], 0.99),
        'encode_us_p50': _pct(metrics['encode_us'], 0.50),
        'encode_us_p95': _pct(metrics['encode_us'], 0.95),
        'encode_us_p99': _pct(metrics['encode_us'], 0.99),
        'encode_us_max': round(max(metrics['encode_us'], default=0), 2),
        'tick_wall_us_p50': _pct(metrics['tick_wall_us'], 0.50),
        'tick_wall_us_p95': _pct(metrics['tick_wall_us'], 0.95),
        'tick_wall_us_p99': _pct(metrics['tick_wall_us'], 0.99),
        'full_rejects': metrics['full_rejects'],
        'invalid_inputs': metrics['invalid_inputs'],
        'send_timeouts': metrics['send_timeouts'],
        'send_errors': metrics['send_errors'],
        'host_timeouts': metrics['host_timeouts'],
        'origin_rejects': metrics['origin_rejects'],
        'rate_limited': metrics['rate_limited'],
        'per_ip_rejects': metrics['per_ip_rejects'],
    }
    Path(path).write_text(json.dumps(summary, indent=2) + '\n')


def _is_loopback(addr):
    if not addr:
        return False
    try:
        return ipaddress.ip_address(addr).is_loopback
    except ValueError:
        return False


def _client_ip(request):
    remote = request.remote or ''
    if request.app[trust_cf_ip_key] and _is_loopback(remote):
        cf_ip = request.headers.get('CF-Connecting-IP', '').strip()
        if cf_ip:
            try:
                return str(ipaddress.ip_address(cf_ip))
            except ValueError:
                pass
    return remote or 'unknown'


def _security_headers(app, cache_control):
    headers = {
        'Cache-Control': cache_control,
        'X-Content-Type-Options': 'nosniff',
        'Referrer-Policy': 'strict-origin-when-cross-origin',
    }
    csp = app[frame_csp_key]
    if csp:
        headers['Content-Security-Policy'] = csp
    return headers


async def simulation():
    due = monotonic()
    tick = 0
    st = RoomStats()
    had_snapshot = False
    while True:
        now = monotonic()
        room.room_tick(now)
        tick += 1
        if metrics is not None:
            room.room_stats(c.byref(st))
            if st.active_sessions:
                metrics['sim_us'].append(st.last_sim_us)
        if tick % 3 == 0:
            if metrics is not None and had_snapshot:
                room.room_stats(c.byref(st))
                if st.active_sessions:
                    metrics['encode_us'].append(st.last_encode_us)
            room.room_snapshot()
            if metrics is not None:
                room.room_stats(c.byref(st))
                if st.active_sessions:
                    metrics['capture_us'].append(st.last_capture_us)
                    had_snapshot = True
            for conn in list(clients.values()):
                conn.signal.set()
        if tick % 15 == 0 and clients:
            for conn in list(clients.values()):
                if conn.sending_since and now - conn.sending_since > 4.0:
                    conn.timed_out = True
                    conn.sending_since = 0.0
                    if metrics is not None:
                        metrics['send_timeouts'] += 1
                    if conn.transport is not None:
                        conn.transport.abort()
                    else:
                        asyncio.create_task(conn.ws.close())
        if metrics is not None and clients:
            metrics['tick_wall_us'].append((monotonic() - now) * 1e6)
        due = max(now - .05, due + 1/60)
        await asyncio.sleep(max(0, due - monotonic()))


async def close_websockets(app):
    for ws in list(active_ws):
        if not ws.closed:
            await ws.close(code=1001, message=b'Server restarting')


async def run_room(app):
    task = asyncio.create_task(simulation())
    try:
        yield
    finally:
        task.cancel()
        await asyncio.gather(task, return_exceptions=True)
        stats_path = app.get(stats_file_key)
        if stats_path:
            _write_metrics(stats_path)
        room.room_stop()


async def snapshots(conn, slot):
    ws = conn.ws
    signal = conn.signal
    out = c.c_void_p()
    last = monotonic()
    try:
        while not ws.closed:
            await signal.wait()
            signal.clear()
            n = room.room_frame(slot, c.byref(out))
            if n < 0:
                await ws.close(code=1013, message=b'Mine full')
                return
            if n:
                # Copy before yielding: the C scratch buffer is shared.
                payload = c.string_at(out, n)
                conn.sending_since = monotonic()
                await ws.send_bytes(payload)
                conn.sending_since = 0.0
                last = monotonic()
            elif monotonic() - last > 6:
                if metrics is not None:
                    metrics['host_timeouts'] += 1
                await ws.close(code=1011, message=b'Host unavailable')
                return
    except TimeoutError:
        if metrics is not None and not conn.timed_out:
            metrics['send_timeouts'] += 1
        await ws.close()
    except ConnectionError:
        if metrics is not None and not conn.timed_out:
            metrics['send_errors'] += 1
        await ws.close()
    finally:
        conn.sending_since = 0.0


async def join(request):
    global in_flight_ws
    if request.headers.get('Origin') not in request.app[origins]:
        if metrics is not None:
            metrics['origin_rejects'] += 1
        raise web.HTTPForbidden()
    requested = request.headers.get('Sec-WebSocket-Protocol')
    if requested == export_protocol:
        if (not _is_loopback(request.remote) or not _is_loopback(request.url.host) or
                request.headers.get('X-Delve-Export') != '1' or
                any(h in request.headers for h in ('Forwarded', 'X-Forwarded-For', 'X-Real-IP', 'CF-Connecting-IP'))):
            raise web.HTTPForbidden()
    elif requested != protocol:
        raise web.HTTPBadRequest(text='Refresh Delve to match the server.')

    ip = _client_ip(request)
    now = monotonic()
    if not request.app[ws_ip_limiter_key].allow(ip, now) or not request.app[ws_global_limiter_key].allow('global', now):
        if metrics is not None:
            metrics['rate_limited'] += 1
        raise web.HTTPTooManyRequests(
            text='Too many connection attempts. Try again shortly.',
            headers={'Retry-After': '5', 'Cache-Control': 'no-store'},
        )

    max_per_ip = request.app[max_per_ip_key]
    if max_per_ip > 0 and ip_conns.get(ip, 0) >= max_per_ip:
        if metrics is not None:
            metrics['per_ip_rejects'] += 1
        raise web.HTTPTooManyRequests(
            text='Too many active connections from this network.',
            headers={'Retry-After': '5', 'Cache-Control': 'no-store'},
        )

    max_total_ws = room.room_limit() + 8
    if in_flight_ws >= max_total_ws:
        if metrics is not None:
            metrics['full_rejects'] += 1
        raise web.HTTPServiceUnavailable(
            text='Mine busy. Try again shortly.',
            headers={'Retry-After': '3', 'Cache-Control': 'no-store'},
        )

    in_flight_ws += 1
    ip_conns[ip] = ip_conns.get(ip, 0) + 1
    ws = None
    slot = -1
    writer = None
    try:
        ws = web.WebSocketResponse(protocols=[requested], max_msg_size=input_size + 1,
                                   heartbeat=15, compress=False)
        await ws.prepare(request)
        active_ws.add(ws)
        if requested == export_protocol:
            frame = room.room_export_frame()
            if not frame:
                await ws.close(code=1008, message=b'Built-in rooms only')
            else:
                await ws.send_bytes(c.string_at(frame, room.room_frame_size()))
                await ws.close()
            return ws
        if request.transport is not None:
            request.transport.set_write_buffer_limits(high=65536, low=16384)
            sock = request.transport.get_extra_info('socket')
            if sock is not None:
                try:
                    # Spatial joins are ~3-5 KiB; 128 KiB bounds per-socket memory
                    # while leaving generous burst headroom and triggering backpressure.
                    sock.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 131072)
                except OSError:
                    pass
        slot = room.room_join()
        if slot < 0:
            if metrics is not None:
                metrics['full_rejects'] += 1
            await ws.close(code=1013, message=b'Mine full')
            return ws
        if (request.query.get('full') == '1' and _is_loopback(request.remote) and
                not request.headers.get('CF-Connecting-IP')):
            room.room_set_session_full(slot, 1)
        conn = _ClientConn(ws, request.transport, asyncio.Event())
        clients[slot] = conn
        writer = asyncio.create_task(snapshots(conn, slot))
        try:
            start, packets = monotonic(), 0
            async for message in ws:
                now = monotonic()
                if now - start >= 1:
                    start, packets = now, 0
                packets += 1
                if (packets > 150 or message.type != WSMsgType.BINARY or
                        not room.room_command(slot, message.data, len(message.data), now)):
                    if metrics is not None:
                        metrics['invalid_inputs'] += 1
                    await ws.close(code=1008, message=b'Invalid input')
                    break
        except (TimeoutError, ConnectionError):
            pass
        return ws
    finally:
        if writer is not None:
            writer.cancel()
        if slot >= 0:
            clients.pop(slot, None)
        if writer is not None:
            await asyncio.gather(writer, return_exceptions=True)
        if slot >= 0:
            room.room_leave(slot)
        if ws is not None:
            active_ws.discard(ws)
        in_flight_ws -= 1
        remaining = ip_conns.get(ip, 1) - 1
        if remaining <= 0:
            ip_conns.pop(ip, None)
        else:
            ip_conns[ip] = remaining


async def play(request):
    ip = _client_ip(request)
    if not request.app[http_ip_limiter_key].allow(ip):
        if metrics is not None:
            metrics['rate_limited'] += 1
        raise web.HTTPTooManyRequests(
            text='Too many requests. Try again shortly.',
            headers={'Retry-After': '5', 'Cache-Control': 'no-store'},
        )
    asset = request.app[html_asset_key]
    headers = _security_headers(request.app, 'no-cache')
    headers['ETag'] = asset['etag']
    headers['Vary'] = 'Accept-Encoding'
    inm = request.headers.get('If-None-Match', '')
    if asset['etag'] in (tag.strip() for tag in inm.split(',')):
        return web.Response(status=304, headers=headers)
    accept_enc = request.headers.get('Accept-Encoding', '')
    if 'gzip' in accept_enc.lower():
        headers['Content-Encoding'] = 'gzip'
        return web.Response(body=asset['gzip'], content_type='text/html', charset='utf-8', headers=headers)
    return web.Response(body=asset['raw'], content_type='text/html', charset='utf-8', headers=headers)


async def healthz(request):
    ip = _client_ip(request)
    if not request.app[http_ip_limiter_key].allow(ip):
        raise web.HTTPTooManyRequests(headers={'Retry-After': '5', 'Cache-Control': 'no-store'})
    st = RoomStats()
    room.room_stats(c.byref(st))
    max_per_ip = request.app[max_per_ip_key]
    payload = {
        'ok': True,
        'players': len(clients),
        'limit': int(room.room_limit()),
        'max_per_ip': int(max_per_ip),
        'ip_full': bool(max_per_ip > 0 and ip_conns.get(ip, 0) >= max_per_ip),
        'schema': protocol,
        'persistent': bool(request.app.get(save_path_key)),
        'saves_written': int(st.saves_written),
        'save_failures': int(st.save_failures),
        'recovered': bool(st.recovered_from_prev),
    }
    headers = _security_headers(request.app, 'no-store')
    return web.json_response(payload, headers=headers)


def _load_html_asset(path):
    raw = Path(path).read_bytes()
    etag = '"' + hashlib.sha256(raw).hexdigest()[:16] + '"'
    compressed = gzip.compress(raw, compresslevel=6)
    return {'raw': raw, 'gzip': compressed, 'etag': etag}


origins = web.AppKey('origins', set)
stats_file_key = web.AppKey('stats_file', str)
trust_cf_ip_key = web.AppKey('trust_cf_ip', bool)
max_per_ip_key = web.AppKey('max_per_ip', int)
ws_ip_limiter_key = web.AppKey('ws_ip_limiter', RateLimiter)
ws_global_limiter_key = web.AppKey('ws_global_limiter', RateLimiter)
http_ip_limiter_key = web.AppKey('http_ip_limiter', RateLimiter)
frame_csp_key = web.AppKey('frame_csp', str)
html_asset_key = web.AppKey('html_asset', dict)
save_path_key = web.AppKey('save_path', str)

if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--peaceful', action='store_true', help='Turn off random enemies in the built-in mine')
    parser.add_argument('--bind', default='127.0.0.1')
    parser.add_argument('--port', type=int, default=8787)
    parser.add_argument('--limit', type=int, default=None,
                        help=f'max browser guests (1..{room.room_max_limit()}, default {room.room_limit()})')
    parser.add_argument('--origin', action='append', help='exact browser origin, repeatable')
    parser.add_argument('--frame-ancestor', action='append',
                        help='allowed frame-ancestors origin for CSP (repeatable; always includes self)')
    parser.add_argument('--trust-cf-ip', action='store_true',
                        help='trust CF-Connecting-IP when peer address is loopback (for Cloudflare Tunnel)')
    parser.add_argument('--max-per-ip', type=int, default=4,
                        help='max concurrent WebSockets per client IP (default 4, 0 disables)')
    parser.add_argument('--ws-rate', type=float, default=0.25,
                        help='sustained WebSocket upgrade rate per IP in req/s (default 0.25, 0 disables)')
    parser.add_argument('--ws-burst', type=int, default=8,
                        help='WebSocket upgrade burst per IP (default 8)')
    parser.add_argument('--global-ws-rate', type=float, default=2.0,
                        help='sustained global WebSocket upgrade rate in req/s (default 2.0, 0 disables)')
    parser.add_argument('--global-ws-burst', type=int, default=24,
                        help='global WebSocket upgrade burst (default 24)')
    parser.add_argument('--http-rate', type=float, default=1.0,
                        help='sustained HTTP request rate per IP in req/s (default 1.0, 0 disables)')
    parser.add_argument('--http-burst', type=int, default=20,
                        help='HTTP request burst per IP (default 20)')
    parser.add_argument('--html', default=str(build / 'Delve.html'),
                        help='path to standalone Delve.html served on / and /play/delve/')
    parser.add_argument('--save', default='',
                        help='path to persistent Marshal v4 world file (built-in mode only; keeps .prev backup)')
    parser.add_argument('--save-interval', type=float, default=5.0,
                        help='seconds between periodic checkpoints while players are active (0.1..3600, default 5.0)')
    parser.add_argument('--upstream', help='trusted LAN Delve host IPv4:port instead of built-in room')
    parser.add_argument('--wire-flags', type=int, default=None,
                        help='bitmask: 1=spatial AOI, 2=selective LZ4 (default 3=both)')
    parser.add_argument('--stats', help='write JSON timing/encode/CPU metrics to this path on exit')
    args = parser.parse_args()
    if args.limit is not None:
        if not room.room_set_limit(args.limit):
            parser.error(f'--limit must be between 1 and {room.room_max_limit()}')
    if args.wire_flags is not None:
        if not room.room_set_wire_flags(args.wire_flags):
            parser.error('--wire-flags must be 0..3 (1=spatial, 2=compress)')
    if args.max_per_ip < 0:
        parser.error('--max-per-ip must be >= 0')
    if args.save and args.upstream:
        parser.error('--save cannot be combined with --upstream')
    if args.save:
        save_path_resolved = str(Path(args.save).resolve())
        if not room.room_set_save_path(save_path_resolved.encode()):
            parser.error(f'Invalid --save path (too long): {save_path_resolved}')
        if not room.room_set_save_interval(args.save_interval):
            parser.error('--save-interval must be between 0.1 and 3600.0')
    else:
        save_path_resolved = ''
        room.room_set_save_path(None)
    remote, number = None, 0
    if args.upstream:
        ip, port = args.upstream.split(':')
        remote, number = str(ipaddress.IPv4Address(ip)).encode(), int(port)
        if not 1 <= number <= 65535:
            parser.error('Invalid upstream port')
    html_asset = _load_html_asset(args.html)
    if not room.room_start(remote, number, args.peaceful):
        raise SystemExit('Cannot start Delve room')
    if args.stats:
        metrics = _new_metrics()
    app = web.Application(client_max_size=4096)
    allowed_origins = set(args.origin or [f'http://{args.bind}:{args.port}'])
    app[origins] = allowed_origins
    app[trust_cf_ip_key] = bool(args.trust_cf_ip)
    app[max_per_ip_key] = args.max_per_ip
    app[ws_ip_limiter_key] = RateLimiter(args.ws_rate, args.ws_burst)
    app[ws_global_limiter_key] = RateLimiter(args.global_ws_rate, args.global_ws_burst)
    app[http_ip_limiter_key] = RateLimiter(args.http_rate, args.http_burst)
    app[html_asset_key] = html_asset
    app[save_path_key] = save_path_resolved
    if args.frame_ancestor:
        ancestors = ' '.join(dict.fromkeys(["'self'", *args.frame_ancestor]))
        app[frame_csp_key] = f'frame-ancestors {ancestors}'
    else:
        app[frame_csp_key] = ''
    if args.stats:
        app[stats_file_key] = args.stats
    app.on_shutdown.append(close_websockets)
    app.cleanup_ctx.append(run_room)
    app.router.add_get('/play/delve/room', join)
    app.router.add_get('/play/delve/', play)
    app.router.add_get('/', play)
    app.router.add_get('/healthz', healthz)
    listen_backlog = max(512, int(room.room_limit()) * 2)
    print(
        f'Delve gateway ready on http://{args.bind}:{args.port}/ '
        f'(limit={room.room_limit()}, max_per_ip={args.max_per_ip}, backlog={listen_backlog}, '
        f'trust_cf_ip={args.trust_cf_ip}, origins={sorted(allowed_origins)}, '
        f'save={save_path_resolved or "memory-only"}, '
        f'etag={html_asset["etag"]}, html_gz={len(html_asset["gzip"])}B)',
        file=sys.stderr,
        flush=True,
    )
    web.run_app(app, host=args.bind, port=args.port, access_log=None, shutdown_timeout=2, backlog=listen_backlog)
