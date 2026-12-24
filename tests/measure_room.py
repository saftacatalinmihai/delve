"""Parameterized regression and capacity harness for the Delve WebSocket room.

Uses room.so's C decoder (room_decode_packet) so full payload decoding and state
validation stay fast even at 256-300 concurrent clients, and supports multi-process
client workers so the load generator is distinguishable from server limits.
"""
import argparse
import asyncio
import ctypes as c
import json
import multiprocessing as mp
import os
import socket
import statistics as stats
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from aiohttp import ClientSession, TCPConnector, WSMsgType

ROOT = Path(__file__).resolve().parents[1]
NET_FIRE = 3
NET_DIG_DOWN = 4
ACT_DASH = 1
WW_FLAG_RESET = 1 << 0
WW_FLAG_GLOBALS = 1 << 1
WW_FLAG_ENT_LZ4 = 1 << 2
WW_FLAG_FULL_WORLD = 1 << 3
GUEST_SIZE = 104  # sizeof(Guest)


def _load_room_lib():
    lib = c.CDLL(str(ROOT / 'build/room.so'))
    lib.room_schema.restype = c.c_uint32
    lib.room_frame_size.restype = c.c_uint32
    lib.room_decode_packet.argtypes = [
        c.c_void_p,
        c.POINTER(c.c_uint32),
        c.POINTER(c.c_uint32),
        c.POINTER(c.c_uint32),
        c.POINTER(c.c_uint16),
        c.c_int,
        c.c_void_p,
        c.c_uint32,
    ]
    lib.room_decode_packet.restype = c.c_int
    return lib


def mem_available_mib():
    for line in Path('/proc/meminfo').read_text().splitlines():
        if line.startswith('MemAvailable:'):
            return int(line.split()[1]) / 1024.0
    return 0.0


def proc_rss_mib(pid):
    try:
        for line in Path(f'/proc/{pid}/status').read_text().splitlines():
            if line.startswith('VmRSS:'):
                return int(line.split()[1]) / 1024.0
    except OSError:
        pass
    return 0.0


def proc_socket_count(pid):
    fd_dir = Path(f'/proc/{pid}/fd')
    count = 0
    try:
        for entry in fd_dir.iterdir():
            try:
                if os.readlink(entry).startswith('socket:'):
                    count += 1
            except OSError:
                pass
    except OSError:
        pass
    return count


def pct(values, q):
    if not values:
        return 0.0
    s = sorted(values)
    idx = min(len(s) - 1, max(0, int((len(s) - 1) * q)))
    return s[idx]


def build_command(scenario, seq, jump, action_tick, i, pos=None):
    phase = seq + i * 47
    use = 0
    actions = 0
    px = pos[0] if pos is not None else 400.0
    py = pos[1] if pos is not None else 80.0
    aim_x, aim_y = px + 2.0, py + 1.0
    if scenario == 'move':
        right = int(phase % 150 < 75)
        left = 1 - right
        if phase % 67 == 0:
            jump = seq
        held = int(phase % 67 < 20)
    elif scenario == 'dispersed':
        # Spread players genuinely across the 800-wide mine: run outward, jump over cliffs,
        # mine obstacles ahead if blocked, and dig down into staggered shafts across x=60..740.
        target_x = 60.0 + ((i * 53) % 680)
        if abs(px - target_x) > 8.0 and seq < 900:
            right = 1 if target_x > px else 0
            left = 1 - right
            if phase % 22 == 0:
                jump = seq
            held = int(phase % 22 < 12)
            if phase % 90 == 0:
                action_tick = seq
                actions = ACT_DASH
            # Mine ahead at chest/head height so cliffs/trees never stall traversal
            use = 1
            aim_x = min(798.0, max(2.0, px + (2.0 if right else -1.2)))
            aim_y = min(398.0, max(2.0, py + (0.6 if (phase % 16 < 8) else 1.4)))
        else:
            right = int(phase % 140 < 70)
            left = 1 - right
            if phase % 70 == 0:
                jump = seq
            held = int(phase % 70 < 16)
            if (i % 2 == 0) and (phase % 80 < 50):
                use = NET_DIG_DOWN
    elif scenario == 'mining':
        right = int(phase % 120 < 40)
        left = int(40 <= phase % 120 < 80)
        if phase % 90 == 0:
            jump = seq
        held = int(phase % 90 < 15)
        use = NET_DIG_DOWN
    elif scenario == 'combat':
        right = int(phase % 110 < 55)
        left = 1 - right
        if phase % 50 == 0:
            jump = seq
        held = int(phase % 50 < 16)
        use = NET_FIRE
        aim_x = 340.0 + ((phase * 3) % 120)
        aim_y = 50.0 + ((i * 7) % 60)
        if phase % 140 == 0:
            action_tick = seq
            actions = ACT_DASH
    else:
        right = int(phase % 150 < 75)
        left = 1 - right
        if phase % 67 == 0:
            jump = seq
        held = int(phase % 67 < 20)
    msg = struct.pack(
        '<IIff8BI4B',
        seq, jump, aim_x, aim_y,
        left, right, held, use, 0, 0, 255, 0,
        action_tick, actions, 0, 0, 0,
    )
    return msg, jump, action_tick


async def _worker_async(cfg):
    lib = _load_room_lib()
    schema = int(lib.room_schema())
    frame_size = int(lib.room_frame_size())
    t = time.monotonic

    url = cfg['url']
    indices = cfg['indices']
    scenario = cfg['scenario']
    verify = cfg['verify']
    slow_count = cfg['slow_count']
    measure_start_at = cfg['measure_start_at']
    measure_end_at = cfg['measure_end_at']
    connect_stagger = cfg['connect_stagger']

    ws_url = f'ws://{url}/play/delve/room'
    origin = f'http://{url}'

    samples = {i: [] for i in indices}
    join_ms = []
    join_bytes = []
    positions = {}
    counts_seen = set()
    client_errors = []
    churn_rejoins = 0
    lz4_frames = 0
    total_rx_frames = 0

    async def client_task(i, ws, t_conn_start, is_slow=False, slow_mode=None):
        nonlocal lz4_frames, total_rx_frames
        seq = 0
        jump = 0
        action_tick = 0
        expected_slot = None
        last_tick = 0
        recv_count = 0
        replica = c.create_string_buffer(frame_size) if verify else None
        slot_c = c.c_uint32(0)
        tick_c = c.c_uint32(0)
        count_c = c.c_uint32(0)
        flags_c = c.c_uint16(0)

        async def send_loop():
            nonlocal seq, jump, action_tick
            due = t()
            while True:
                seq += 1
                msg, jump, action_tick = build_command(scenario, seq, jump, action_tick, i, positions.get(i))
                await ws.send_bytes(msg)
                due = max(due + 1 / 60, t() - 0.03)
                await asyncio.sleep(max(0, due - t()))

        sender = asyncio.create_task(send_loop())
        try:
            async for msg in ws:
                now = t()
                if msg.type != WSMsgType.BINARY:
                    raise AssertionError(f'non-binary msg {msg.type}')
                data = msg.data
                if verify:
                    ok = lib.room_decode_packet(
                        c.byref(replica),
                        c.byref(slot_c),
                        c.byref(tick_c),
                        c.byref(count_c),
                        c.byref(flags_c),
                        1 if last_tick else 0,
                        data,
                        len(data),
                    )
                    if not ok:
                        raise AssertionError(f'decode failed on len={len(data)} recv={recv_count}')
                    slot = slot_c.value
                    tick = tick_c.value
                    flags = flags_c.value
                    counts_seen.add(count_c.value)
                    px, py = struct.unpack_from('<ff', replica.raw, slot * GUEST_SIZE)
                    positions[i] = (px, py)
                else:
                    ver, slot, flags, tick, _epoch = struct.unpack_from('<IHHII', data, 0)
                    if ver != schema or not tick or not slot:
                        raise AssertionError(f'bad header {(ver, slot, flags, tick)}')
                if expected_slot is None:
                    expected_slot = slot
                elif slot != expected_slot:
                    raise AssertionError(f'slot mismatch {slot} != {expected_slot}')
                if tick <= last_tick:
                    raise AssertionError(f'non-monotonic tick {tick} <= {last_tick}')
                last_tick = tick
                if recv_count == 0:
                    join_ms.append((now - t_conn_start) * 1000.0)
                    join_bytes.append(len(data))
                if flags & WW_FLAG_ENT_LZ4:
                    lz4_frames += 1
                total_rx_frames += 1
                samples[i].append((now, tick, len(data), slot, flags))
                recv_count += 1
                if is_slow:
                    tr = getattr(getattr(ws, '_conn', None), 'transport', None)
                    if recv_count == 1 and tr is not None:
                        sock = tr.get_extra_info('socket')
                        if sock is not None:
                            try:
                                sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 65536)
                            except OSError:
                                pass
                    if slow_mode == 'pause_delta' and recv_count == 60:
                        if tr is not None:
                            tr.pause_reading()
                        await asyncio.sleep(2.5)
                        if tr is not None:
                            tr.resume_reading()
                    elif slow_mode == 'pause_keyframe' and recv_count == 60:
                        if tr is not None:
                            tr.pause_reading()
                        await asyncio.sleep(5.0)
                        if tr is not None:
                            tr.resume_reading()
                    elif slow_mode == 'stall_drop' and recv_count == 60:
                        if tr is not None:
                            tr.pause_reading()
                        await asyncio.sleep(15.0)
        except asyncio.CancelledError:
            raise
        except Exception as exc:
            if not (is_slow and slow_mode == 'stall_drop'):
                client_errors.append((i, repr(exc)))
        finally:
            sender.cancel()
            await asyncio.gather(sender, return_exceptions=True)

    connector = TCPConnector(limit=0)
    async with ClientSession(connector=connector) as session:
        conns = {}
        tasks = {}

        async def connect_one(i):
            if connect_stagger > 0:
                await asyncio.sleep((i % 32) * connect_stagger)
            t0 = t()
            ws = await session.ws_connect(ws_url, protocols=[f'delve-{schema}'], origin=origin)
            conns[i] = ws
            is_slow = (scenario == 'slow' and i < slow_count)
            slow_mode = None
            if is_slow:
                modes = ('pause_delta', 'pause_keyframe', 'stall_drop')
                slow_mode = modes[i % len(modes)]
            tasks[i] = asyncio.create_task(client_task(i, ws, t0, is_slow, slow_mode))

        await asyncio.gather(*(connect_one(i) for i in indices))

        if scenario == 'churn' and 0 in indices:
            await asyncio.sleep(max(0.0, measure_start_at - t()))
            while t() < measure_end_at:
                await asyncio.sleep(min(0.8, max(0.0, measure_end_at - t())))
                if t() >= measure_end_at:
                    break
                tasks[0].cancel()
                await asyncio.gather(tasks[0], return_exceptions=True)
                await conns[0].close()
                t0 = t()
                conns[0] = await session.ws_connect(ws_url, protocols=[f'delve-{schema}'], origin=origin)
                tasks[0] = asyncio.create_task(client_task(0, conns[0], t0))
                churn_rejoins += 1
        else:
            await asyncio.sleep(max(0.0, measure_end_at - t()))

        healthy_ended = [
            i for i in indices
            if not (scenario == 'slow' and i < slow_count)
            and not (scenario == 'churn' and i == 0)
            and tasks[i].done()
        ]
        for task in tasks.values():
            task.cancel()
        await asyncio.gather(*tasks.values(), return_exceptions=True)
        await asyncio.gather(*(w.close() for w in conns.values()), return_exceptions=True)

    # Reduce window data per client before returning across process boundary
    healthy_stats = []
    all_window_bytes = 0
    all_window_frames = 0
    slots = set()
    for i in indices:
        s_all = samples[i]
        if s_all:
            slots.add(s_all[-1][3])
        win = [v for v in s_all if measure_start_at <= v[0] < measure_end_at]
        all_window_bytes += sum(v[2] for v in win)
        all_window_frames += len(win)
        is_healthy = not (scenario == 'slow' and i < slow_count) and not (scenario == 'churn' and i == 0)
        if is_healthy:
            hz = ((win[-1][1] - win[0][1]) / (win[-1][0] - win[0][0])) if (len(win) >= 2 and win[-1][0] > win[0][0]) else 0.0
            gaps = [(b[0] - a[0]) * 1000.0 for a, b in zip(win, win[1:])]
            healthy_stats.append({
                'hz': hz,
                'count': len(win),
                'bytes': sum(v[2] for v in win),
                'gaps': gaps,
            })

    return {
        'slots': list(slots),
        'healthy_stats': healthy_stats,
        'all_window_bytes': all_window_bytes,
        'all_window_frames': all_window_frames,
        'join_ms': join_ms,
        'join_bytes': join_bytes,
        'positions': list(positions.values()),
        'counts_seen': list(counts_seen),
        'client_errors': client_errors[:10],
        'healthy_ended': healthy_ended,
        'churn_rejoins': churn_rejoins,
        'lz4_frames': lz4_frames,
        'total_rx_frames': total_rx_frames,
    }


def _worker_entry(cfg, out_q):
    res = asyncio.run(_worker_async(cfg))
    out_q.put(res)


def run_tier(n, limit, warmup, duration, scenario, verify, peaceful, min_free_mib, slow_count,
             wire_flags=3, persistent=True, workers=1, connect_stagger=0.0):
    avail = mem_available_mib()
    if avail < min_free_mib:
        raise RuntimeError(f'Aborting tier {n}: MemAvailable {avail:.0f} MiB < {min_free_mib} MiB')

    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        port = sock.getsockname()[1]

    tmp_dir = tempfile.TemporaryDirectory(prefix='delve-bench-')
    stats_path = Path(tmp_dir.name) / 'stats.json'
    save_path = Path(tmp_dir.name) / 'world.marshal'

    cmd = [
        sys.executable, '-B', str(ROOT / 'server/play.py'),
        '--port', str(port),
        '--limit', str(limit),
        '--wire-flags', str(wire_flags),
        '--max-per-ip', '0',
        '--ws-rate', '0',
        '--global-ws-rate', '0',
        '--http-rate', '0',
        '--stats', str(stats_path),
    ]
    if persistent:
        cmd += ['--save', str(save_path), '--save-interval', '5.0']
    if peaceful:
        cmd.append('--peaceful')

    env = os.environ.copy()
    sdk = str(ROOT / 'build/sdk/src')
    env['LD_LIBRARY_PATH'] = sdk + (':' + env['LD_LIBRARY_PATH'] if env.get('LD_LIBRARY_PATH') else '')

    proc = subprocess.Popen(cmd, env=env, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
    t = time.monotonic
    url = f'127.0.0.1:{port}'

    rss_mib = 0.0
    server_sockets = 0
    worker_results = []
    try:
        time.sleep(0.8)
        if proc.poll() is not None:
            err = proc.stderr.read() if proc.stderr else ''
            raise RuntimeError(f'server exited early with {proc.returncode}: {err}')

        start_at = t() + warmup
        end_at = start_at + duration
        w_count = max(1, min(workers, n))
        buckets = [[] for _ in range(w_count)]
        for idx in range(n):
            buckets[idx % w_count].append(idx)

        if w_count == 1:
            worker_results.append(asyncio.run(_worker_async({
                'url': url, 'indices': buckets[0], 'scenario': scenario, 'verify': verify,
                'slow_count': slow_count, 'measure_start_at': start_at, 'measure_end_at': end_at,
                'connect_stagger': connect_stagger,
            })))
            rss_mib = proc_rss_mib(proc.pid)
            server_sockets = proc_socket_count(proc.pid)
        else:
            ctx = mp.get_context('spawn')
            q = ctx.Queue()
            procs = []
            for b in buckets:
                p = ctx.Process(target=_worker_entry, args=({
                    'url': url, 'indices': b, 'scenario': scenario, 'verify': verify,
                    'slow_count': slow_count, 'measure_start_at': start_at, 'measure_end_at': end_at,
                    'connect_stagger': connect_stagger,
                }, q))
                p.start()
                procs.append(p)
            # Sample RSS near end of measurement window while all clients are still connected!
            sleep_until = end_at - 0.3
            if sleep_until > t():
                time.sleep(sleep_until - t())
            rss_mib = proc_rss_mib(proc.pid)
            server_sockets = proc_socket_count(proc.pid)
            for _ in procs:
                worker_results.append(q.get(timeout=max(30.0, duration + 20.0)))
            for p in procs:
                p.join(timeout=10.0)
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=6)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()

    srv = json.loads(stats_path.read_text()) if stats_path.exists() and stats_path.stat().st_size else {}
    tmp_dir.cleanup()

    slots = set()
    healthy_stats = []
    all_window_bytes = 0
    all_window_frames = 0
    join_ms = []
    join_bytes = []
    positions = []
    errors = []
    healthy_ended = []
    churn_rejoins = 0
    lz4_frames = 0
    total_rx_frames = 0
    for wr in worker_results:
        slots.update(wr['slots'])
        healthy_stats.extend(wr['healthy_stats'])
        all_window_bytes += wr['all_window_bytes']
        all_window_frames += wr['all_window_frames']
        join_ms.extend(wr['join_ms'])
        join_bytes.extend(wr['join_bytes'])
        positions.extend(wr['positions'])
        errors.extend(wr['client_errors'])
        healthy_ended.extend(wr['healthy_ended'])
        churn_rejoins += wr['churn_rejoins']
        lz4_frames += wr['lz4_frames']
        total_rx_frames += wr['total_rx_frames']

    if healthy_ended:
        raise RuntimeError(f'healthy clients ended early: {healthy_ended[:10]} errors={errors[:5]}')
    if errors:
        raise RuntimeError(f'client errors: {errors[:5]}')

    hz_list = [h['hz'] for h in healthy_stats if h['hz'] > 0]
    gaps = [g for h in healthy_stats for g in h['gaps']]
    xs = [p[0] for p in positions]
    ys = [p[1] for p in positions]
    spread_x = (max(xs) - min(xs)) if xs else 0.0
    spread_y = (max(ys) - min(ys)) if ys else 0.0

    hits = srv.get('cache_hits', 0)
    misses = srv.get('cache_misses', 0)
    hit_pct = (hits * 100.0 / (hits + misses)) if (hits + misses) else 0.0
    avg_pkt_bytes = (all_window_bytes / all_window_frames) if all_window_frames else 0.0
    per_client_kbps = (sum(h['bytes'] for h in healthy_stats) * 8.0 / 1000.0 / duration / max(1, len(healthy_stats)))

    result = {
        'clients': n,
        'scenario': scenario,
        'wire_flags': wire_flags,
        'persistent': persistent,
        'workers': workers,
        'unique_slots': len(slots),
        'spread_tiles': [round(spread_x, 1), round(spread_y, 1)],
        'hz': round(stats.median(hz_list), 2) if hz_list else 0.0,
        'updates_per_s': round(stats.mean(h['count'] for h in healthy_stats) / duration, 2) if healthy_stats else 0.0,
        'gap_p50_ms': round(pct(gaps, 0.50), 1),
        'gap_p95_ms': round(pct(gaps, 0.95), 1),
        'gap_p99_ms': round(pct(gaps, 0.99), 1),
        'out_mbps': round(all_window_bytes * 8.0 / 1e6 / duration, 2),
        'per_client_kbps': round(per_client_kbps, 1),
        'avg_pkt_bytes': round(avg_pkt_bytes, 1),
        'join_bytes_avg': round(stats.mean(join_bytes), 1) if join_bytes else 0.0,
        'join_ms_p50': round(pct(join_ms, 0.50), 1),
        'join_ms_p95': round(pct(join_ms, 0.95), 1),
        'join_ms_p99': round(pct(join_ms, 0.99), 1),
        'lz4_pct': round(lz4_frames * 100.0 / max(1, total_rx_frames), 1),
        'rss_mib': round(rss_mib, 1),
        'server_sockets': server_sockets,
        'cpu_pct': srv.get('cpu_pct', 0.0),
        'sim_ms_p50': round(srv.get('sim_us_p50', 0.0) / 1000.0, 3),
        'sim_ms_p95': round(srv.get('sim_us_p95', 0.0) / 1000.0, 3),
        'sim_ms_p99': round(srv.get('sim_us_p99', 0.0) / 1000.0, 3),
        'cap_ms_p95': round(srv.get('capture_us_p95', 0.0) / 1000.0, 3),
        'enc_ms_p50': round(srv.get('encode_us_p50', 0.0) / 1000.0, 3),
        'enc_ms_p95': round(srv.get('encode_us_p95', 0.0) / 1000.0, 3),
        'enc_ms_p99': round(srv.get('encode_us_p99', 0.0) / 1000.0, 3),
        'cache_hit_pct': round(hit_pct, 1),
        'keyframes': srv.get('keyframes_sent', 0),
        'deltas': srv.get('deltas_sent', 0),
        'chunks_sent': srv.get('chunks_sent', 0),
        'tile_edits_sent': srv.get('tile_edits_sent', 0),
        'slow_resyncs': srv.get('slow_resyncs', 0),
        'saves_written': srv.get('saves_written', 0),
        'save_failures': srv.get('save_failures', 0),
        'drops': srv.get('send_timeouts', 0) + srv.get('send_errors', 0) + srv.get('host_timeouts', 0),
        'churn_rejoins': churn_rejoins,
    }
    print(
        f"Clients {result['clients']:3d} ({scenario:9s} wf={wire_flags}) | slots {result['unique_slots']:3d} | "
        f"spread {result['spread_tiles'][0]:5.1f}x{result['spread_tiles'][1]:4.1f} | "
        f"Hz {result['hz']:5.2f} | upd/s {result['updates_per_s']:5.2f} | "
        f"gap p50/95/99 {result['gap_p50_ms']:4.1f}/{result['gap_p95_ms']:4.1f}/{result['gap_p99_ms']:4.1f} ms | "
        f"out {result['out_mbps']:6.2f} Mbps ({result['per_client_kbps']:5.1f} kbps/p, {result['avg_pkt_bytes']:5.0f}B) | "
        f"join {result['join_bytes_avg']:5.0f}B ({result['join_ms_p95']:4.0f}ms) | "
        f"RSS {result['rss_mib']:5.1f} MiB | CPU {result['cpu_pct']:5.1f}% | "
        f"sim95 {result['sim_ms_p95']:.2f}ms enc95 {result['enc_ms_p95']:.2f}ms | "
        f"cache {result['cache_hit_pct']:4.1f}% lz4 {result['lz4_pct']:4.1f}% | "
        f"resync {result['slow_resyncs']} drops {result['drops']} saves {result['saves_written']}",
        flush=True,
    )
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--clients', type=int, nargs='+', default=[16, 32, 64])
    parser.add_argument('--limit', type=int, default=None, help='room admission limit (default max(clients))')
    parser.add_argument('--warmup', type=float, default=2.5)
    parser.add_argument('--duration', type=float, default=5.0)
    parser.add_argument('--scenario', choices=['move', 'dispersed', 'mining', 'combat', 'churn', 'slow'], default='move')
    parser.add_argument('--wire-flags', type=int, default=3, help='0=compact only, 1=spatial, 2=compress, 3=spatial+compress')
    parser.add_argument('--verify', action='store_true', help='decode and validate every packet via room_decode_packet')
    parser.add_argument('--peaceful', action='store_true', help='disable enemy spawns')
    parser.add_argument('--no-save', action='store_true', help='disable disposable persistent save')
    parser.add_argument('--workers', type=int, default=1, help='client load-generator worker processes')
    parser.add_argument('--connect-stagger', type=float, default=0.0, help='seconds stagger per mod-32 client')
    parser.add_argument('--min-free-mib', type=float, default=256.0)
    parser.add_argument('--slow-count', type=int, default=3)
    parser.add_argument('--json-out', help='optional path to dump full JSON results')
    args = parser.parse_args()

    results = []
    for n in args.clients:
        limit = args.limit if args.limit is not None else max(n, 16)
        res = run_tier(
            n=n,
            limit=limit,
            warmup=args.warmup,
            duration=args.duration,
            scenario=args.scenario,
            verify=args.verify,
            peaceful=args.peaceful,
            min_free_mib=args.min_free_mib,
            slow_count=args.slow_count,
            wire_flags=args.wire_flags,
            persistent=(not args.no_save),
            workers=args.workers,
            connect_stagger=args.connect_stagger,
        )
        results.append(res)
    if args.json_out:
        Path(args.json_out).write_text(json.dumps(results, indent=2) + '\n')


if __name__ == '__main__':
    main()
