"""Parameterized regression and capacity harness for the Delve WebSocket room."""
import argparse
import asyncio
import json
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
SCHEMA = 0x444c5602
NET_DIG_DOWN = 4
NET_FIRE = 3
ACT_DASH = 1


def mem_available_mib():
    for line in Path('/proc/meminfo').read_text().splitlines():
        if line.startswith('MemAvailable:'):
            return int(line.split()[1]) / 1024.0
    return 0.0


def proc_rss_mib(pid):
    for line in Path(f'/proc/{pid}/status').read_text().splitlines():
        if line.startswith('VmRSS:'):
            return int(line.split()[1]) / 1024.0
    return 0.0


def proc_socket_count(pid):
    fd_dir = Path(f'/proc/{pid}/fd')
    count = 0
    for entry in fd_dir.iterdir():
        try:
            if os.readlink(entry).startswith('socket:'):
                count += 1
        except OSError:
            pass
    return count


def pct(values, q):
    if not values:
        return 0.0
    s = sorted(values)
    idx = min(len(s) - 1, max(0, int((len(s) - 1) * q)))
    return s[idx]


def apply_frame(buf, data, expected_slot):
    if len(data) < 17:
        raise AssertionError(f'short packet {len(data)}')
    version, slot, tick, size = struct.unpack_from('<IIII', data, 0)
    if version != SCHEMA or not tick or not slot:
        raise AssertionError(f'bad header {(version, slot, tick, size)}')
    if expected_slot is not None and slot != expected_slot:
        raise AssertionError(f'slot leak: expected {expected_slot}, got {slot}')
    fmt = data[16]
    if buf is None:
        buf = bytearray(size)
    if fmt == 0:
        if len(data) != size + 17:
            raise AssertionError(f'bad raw len {len(data)} != {size + 17}')
        buf[:] = data[17:]
    elif fmt == 2:
        i = 17
        end = 0
        mv = memoryview(data)
        while i < len(data):
            if i + 2 > len(data):
                raise AssertionError('truncated block offset')
            at = (data[i] + data[i + 1] * 256) * 16
            i += 2
            n = min(16, size - at)
            if at < end or n <= 0 or i + n > len(data):
                raise AssertionError(f'bad block offset {at} end {end} n {n}')
            buf[at:at + n] = mv[i:i + n]
            i += n
            end = at + n
    else:
        raise AssertionError(f'unexpected format {fmt}')
    return buf, slot, tick, fmt


def build_command(scenario, seq, jump, action_tick, i):
    phase = seq + i * 47
    use = 0
    actions = 0
    aim_x, aim_y = 400.0, 80.0
    if scenario == 'move':
        right = int(phase % 150 < 75)
        left = 1 - right
        if phase % 67 == 0:
            jump = seq
        held = int(phase % 67 < 20)
    elif scenario == 'dispersed':
        # Half go left, half go right, spreading out across the world.
        right = 1 if (i % 2 == 0) else 0
        left = 1 - right
        if phase % 53 == 0:
            jump = seq
        held = int(phase % 53 < 18)
        if phase % 180 == 0:
            action_tick = seq
            actions = ACT_DASH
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
        aim_x = 120.0 + ((phase * 3) % 160)
        aim_y = 40.0 + ((i * 7) % 60)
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


async def run_tier(n, limit, warmup, duration, scenario, verify, peaceful, min_free_mib, slow_count):
    avail = mem_available_mib()
    if avail < min_free_mib:
        raise RuntimeError(f'Aborting tier {n}: MemAvailable {avail:.0f} MiB < {min_free_mib} MiB')

    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        port = sock.getsockname()[1]

    with tempfile.NamedTemporaryFile(prefix='delve-stats-', suffix='.json', delete=False) as tf:
        stats_path = Path(tf.name)

    cmd = [
        sys.executable, '-B', str(ROOT / 'server/play.py'),
        '--port', str(port),
        '--limit', str(limit),
        '--max-per-ip', '0',
        '--ws-rate', '0',
        '--global-ws-rate', '0',
        '--http-rate', '0',
        '--stats', str(stats_path),
    ]
    if peaceful:
        cmd.append('--peaceful')

    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL)
    t = time.monotonic
    url = f'127.0.0.1:{port}'
    samples = [[] for _ in range(n)]
    formats = [0, 0, 0]  # raw, unused, blocks
    client_errors = []

    async def client_task(i, ws, is_slow=False, slow_mode=None):
        seq = 0
        jump = 0
        action_tick = 0
        buf = None
        expected_slot = None
        recv_count = 0

        async def send_loop():
            nonlocal seq, jump, action_tick
            due = t()
            while True:
                seq += 1
                msg, jump, action_tick = build_command(scenario, seq, jump, action_tick, i)
                await ws.send_bytes(msg)
                due = max(due + 1 / 60, t() - 0.03)
                await asyncio.sleep(max(0, due - t()))

        sender = asyncio.create_task(send_loop())
        try:
            async for msg in ws:
                if msg.type != WSMsgType.BINARY:
                    raise AssertionError(f'non-binary msg {msg.type}')
                if verify:
                    buf, slot, tick, fmt = apply_frame(buf, msg.data, expected_slot)
                    expected_slot = slot
                else:
                    _, slot, tick, _ = struct.unpack_from('<IIII', msg.data, 0)
                    fmt = msg.data[16]
                    if expected_slot is None:
                        expected_slot = slot
                    elif slot != expected_slot:
                        raise AssertionError(f'slot mismatch {slot} != {expected_slot}')
                if fmt in (0, 2):
                    formats[fmt] += 1
                samples[i].append((t(), tick, len(msg.data), slot, fmt))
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

    churn_rejoins = 0
    try:
        await asyncio.sleep(0.6)
        if proc.poll() is not None:
            raise RuntimeError(f'server exited early with {proc.returncode}')

        connector = TCPConnector(limit=0)
        async with ClientSession(connector=connector) as session:
            ws_url = f'ws://{url}/play/delve/room'
            conns = await asyncio.gather(*(
                session.ws_connect(ws_url, protocols=[f'delve-{SCHEMA}'], origin=f'http://{url}')
                for _ in range(n)
            ))
            tasks = []
            for i, w in enumerate(conns):
                is_slow = False
                slow_mode = None
                if scenario == 'slow' and i < slow_count:
                    is_slow = True
                    modes = ('pause_delta', 'pause_keyframe', 'stall_drop')
                    slow_mode = modes[i % len(modes)]
                tasks.append(asyncio.create_task(client_task(i, w, is_slow, slow_mode)))

            await asyncio.sleep(warmup)
            if not all(samples):
                missing = sum(1 for x in samples if not x)
                raise RuntimeError(f'{missing}/{n} clients received 0 frames during warmup; errors={client_errors[:5]}')

            unique_slots = len({x[-1][3] for x in samples if x})
            start = t()

            if scenario == 'churn':
                # Periodically disconnect & reconnect client 0 while others stay active.
                churn_end = start + duration
                while t() < churn_end:
                    await asyncio.sleep(min(0.8, max(0.0, churn_end - t())))
                    if t() >= churn_end:
                        break
                    tasks[0].cancel()
                    await asyncio.gather(tasks[0], return_exceptions=True)
                    await conns[0].close()
                    conns[0] = await session.ws_connect(
                        ws_url, protocols=[f'delve-{SCHEMA}'], origin=f'http://{url}'
                    )
                    tasks[0] = asyncio.create_task(client_task(0, conns[0]))
                    churn_rejoins += 1
            else:
                await asyncio.sleep(duration)

            end = t()
            rss_mib = proc_rss_mib(proc.pid)
            server_sockets = proc_socket_count(proc.pid)

            healthy_indices = [
                i for i in range(n)
                if not (scenario == 'slow' and i < slow_count) and not (scenario == 'churn' and i == 0)
            ]
            data = [[v for v in samples[i] if start <= v[0] < end] for i in healthy_indices]
            all_data = [[v for v in samples[i] if start <= v[0] < end] for i in range(n)]

            for i in healthy_indices:
                if tasks[i].done():
                    raise RuntimeError(f'healthy client {i} ended early: {client_errors}')
            if client_errors:
                raise RuntimeError(f'client errors: {client_errors[:5]}')

            elapsed = end - start
            hz_list = [
                (x[-1][1] - x[0][1]) / (x[-1][0] - x[0][0])
                for x in data if len(x) >= 2 and x[-1][0] > x[0][0]
            ]
            gaps = [(b[0] - a[0]) * 1000.0 for x in data for a, b in zip(x, x[1:])]
            total_bytes = sum(v[2] for x in all_data for v in x)

            for task in tasks:
                task.cancel()
            await asyncio.gather(*tasks, return_exceptions=True)
            await asyncio.gather(*(w.close() for w in conns), return_exceptions=True)
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=6)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()

    srv = json.loads(stats_path.read_text()) if stats_path.exists() and stats_path.stat().st_size else {}
    stats_path.unlink(missing_ok=True)

    hits = srv.get('cache_hits', 0)
    misses = srv.get('cache_misses', 0)
    hit_pct = (hits * 100.0 / (hits + misses)) if (hits + misses) else 0.0
    result = {
        'clients': n,
        'scenario': scenario,
        'unique_slots': unique_slots,
        'hz': round(stats.median(hz_list), 2) if hz_list else 0.0,
        'updates_per_s': round(stats.mean(len(x) for x in data) / elapsed, 2) if data else 0.0,
        'gap_p50_ms': round(pct(gaps, 0.50), 1),
        'gap_p95_ms': round(pct(gaps, 0.95), 1),
        'gap_p99_ms': round(pct(gaps, 0.99), 1),
        'out_mbps': round(total_bytes * 8.0 / 1e6 / elapsed, 2),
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
        'slow_resyncs': srv.get('slow_resyncs', 0),
        'drops': srv.get('send_timeouts', 0) + srv.get('send_errors', 0) + srv.get('host_timeouts', 0),
        'churn_rejoins': churn_rejoins,
    }
    print(
        f"Clients {result['clients']:3d} ({scenario:9s}) | slots {result['unique_slots']:3d} | "
        f"Hz {result['hz']:5.2f} | upd/s {result['updates_per_s']:5.2f} | "
        f"gap p50/p95/p99 {result['gap_p50_ms']:4.1f}/{result['gap_p95_ms']:4.1f}/{result['gap_p99_ms']:4.1f} ms | "
        f"out {result['out_mbps']:6.2f} Mbps | RSS {result['rss_mib']:5.1f} MiB | "
        f"CPU {result['cpu_pct']:5.1f}% | sim p50/p95/p99 {result['sim_ms_p50']:.3f}/{result['sim_ms_p95']:.3f}/{result['sim_ms_p99']:.3f} ms | "
        f"enc p50/p95/p99 {result['enc_ms_p50']:.3f}/{result['enc_ms_p95']:.3f}/{result['enc_ms_p99']:.3f} ms | "
        f"cache {result['cache_hit_pct']:5.1f}% | resync {result['slow_resyncs']} | drops {result['drops']}",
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
    parser.add_argument('--verify', action='store_true', help='decode and validate every frame/delta payload')
    parser.add_argument('--peaceful', action='store_true', help='disable enemy spawns')
    parser.add_argument('--min-free-mib', type=float, default=512.0)
    parser.add_argument('--slow-count', type=int, default=3)
    parser.add_argument('--json-out', help='optional path to dump full JSON results')
    args = parser.parse_args()

    results = []
    for n in args.clients:
        limit = args.limit if args.limit is not None else max(n, 16)
        res = asyncio.run(run_tier(
            n=n,
            limit=limit,
            warmup=args.warmup,
            duration=args.duration,
            scenario=args.scenario,
            verify=args.verify,
            peaceful=args.peaceful,
            min_free_mib=args.min_free_mib,
            slow_count=args.slow_count,
        ))
        results.append(res)
    if args.json_out:
        Path(args.json_out).write_text(json.dumps(results, indent=2) + '\n')


if __name__ == '__main__':
    main()
