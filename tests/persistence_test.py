"""End-to-end persistence, restart, crash/interrupted-save, corruption-recovery,
fail-closed, and zero-reset carry-forward test for Delve's shared browser room.

Run with:
  UV_CACHE_DIR=/home/mihai/.cache/uv uv run --offline --with playwright python tests/persistence_test.py
"""
import json
import os
import signal
import subprocess
import sys
import tempfile
import time
import urllib.request
from pathlib import Path
from playwright.sync_api import sync_playwright

ROOT = Path(__file__).resolve().parents[1]
ROOM_PY = ROOT / 'build/room-env/bin/python'
PLAY_PY = ROOT / 'server/play.py'
EXPORT_PY = ROOT / 'server/export_world.py'
SDK_LIB = str(ROOT / 'build/sdk/src')


def env_with_sdk():
    env = os.environ.copy()
    env['LD_LIBRARY_PATH'] = SDK_LIB
    return env


def wait_healthz(port: int, timeout: float = 8.0) -> dict:
    deadline = time.monotonic() + timeout
    url = f'http://127.0.0.1:{port}/healthz'
    last_err = None
    while time.monotonic() < deadline:
        try:
            with urllib.request.urlopen(url, timeout=1.0) as r:
                if r.status == 200:
                    return json.loads(r.read().decode('utf-8'))
        except Exception as e:
            last_err = e
        time.sleep(0.1)
    raise RuntimeError(f'Gateway on :{port} did not become healthy: {last_err}')


def start_gateway(port: int, save_path: Path | None, save_interval: float = 0.5) -> subprocess.Popen:
    cmd = [
        str(ROOM_PY), '-B', str(PLAY_PY),
        '--bind', '127.0.0.1',
        '--port', str(port),
        '--peaceful',
        '--max-per-ip', '0',
        '--ws-rate', '0',
        '--global-ws-rate', '0',
        '--http-rate', '0',
    ]
    if save_path is not None:
        cmd += ['--save', str(save_path), '--save-interval', str(save_interval)]
    return subprocess.Popen(cmd, env=env_with_sdk(), stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)


def stop_gateway(proc: subprocess.Popen, sig=signal.SIGTERM) -> tuple[int, str]:
    if proc.poll() is None:
        proc.send_signal(sig)
    try:
        _, err = proc.communicate(timeout=6)
    except subprocess.TimeoutExpired:
        proc.kill()
        _, err = proc.communicate(timeout=4)
    return proc.returncode, err


def wait_saves(port: int, min_saves: int, timeout: float = 6.0) -> dict:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        h = wait_healthz(port, timeout=2.0)
        if h.get('saves_written', 0) >= min_saves:
            return h
        time.sleep(0.15)
    raise RuntimeError(f'Timed out waiting for saves_written >= {min_saves}: {wait_healthz(port)}')


def read_state(page) -> dict:
    return page.evaluate("""() => {
      const {id, slot, x, y, count, seed, seals, gear, tick, kills} = Module.mine;
      return {id, slot, x, y, count, seed, seals, gear, tick, kills};
    }""")


def main():
    port = 18811
    legacy_port = 18812
    errors = []

    with tempfile.TemporaryDirectory(prefix='delve_persist_e2e_') as tmp:
        tmp_dir = Path(tmp)
        save_path = tmp_dir / 'world.marshal'
        prev_path = tmp_dir / 'world.marshal.prev'
        tmp_save_path = tmp_dir / 'world.marshal.tmp'

        with sync_playwright() as pw:
            browser = pw.chromium.launch(
                executable_path='/usr/bin/chromium',
                args=['--enable-unsafe-swiftshader', '--disable-dev-shm-usage'],
            )

            def open_client(target_port: int, touch: bool = False):
                ctx = browser.new_context(
                    viewport={'width': 844, 'height': 390},
                    has_touch=touch,
                    is_mobile=touch,
                )
                page = ctx.new_page()
                page.on('pageerror', lambda e: errors.append(str(e)))
                page.goto(f'http://127.0.0.1:{target_port}/')
                page.wait_for_function('window.Module && Module.delveSaveReady', timeout=10000)
                page.wait_for_function('Module.mine?.id > 0', timeout=10000)
                return ctx, page

            # 1. Fresh disposable room: earn real gameplay progress (chest seal, forged drill, dug pit).
            gw = start_gateway(port, save_path, save_interval=0.5)
            try:
                h0 = wait_healthz(port)
                assert h0['persistent'] is True and h0['recovered'] is False and h0['players'] == 0
                assert save_path.is_file() and save_path.stat().st_size > 100000

                ctx_a, a = open_client(port, touch=False)
                ctx_b, b = open_client(port, touch=True)
                for p in (a, b):
                    p.wait_for_function('Module.mine.count === 2', timeout=6000)

                # B opens first sun chest with right touch stick -> seals === 1.
                cdp = ctx_b.new_cdp_session(b)
                def thumb(kind, x=0, y=0):
                    cdp.send('Input.dispatchTouchEvent', {
                        'type': 'touch' + kind,
                        'touchPoints': [] if kind == 'End' else [{'x': x, 'y': y, 'id': 1}],
                    })
                thumb('Start', 679, 306)
                thumb('Move', 720, 306)
                a.wait_for_function('Module.mine.seals === 1', timeout=6000)
                thumb('End')
                b.wait_for_function('Module.mine.seals === 1', timeout=4000)

                # A forges Copper Drill -> gear & 1.
                a.keyboard.down('c'); a.wait_for_timeout(180); a.keyboard.up('c')
                a.keyboard.down('Enter'); a.wait_for_timeout(180); a.keyboard.up('Enter')
                b.wait_for_function('Module.mine.gear & 1', timeout=4000)
                a.keyboard.down('c'); a.wait_for_timeout(180); a.keyboard.up('c')

                # A digs a vertical pit directly below spawn (using S key).
                spawn_a = read_state(a)
                a.keyboard.down('s')
                a.wait_for_function('y => Module.mine.y > y + 2.5', arg=spawn_a['y'], timeout=6000)
                a.keyboard.up('s')
                dug_a = read_state(a)

                # Wait for periodic checkpoint so both world.marshal and world.marshal.prev exist on distinct inodes.
                h_saved = wait_saves(port, 2)
                assert prev_path.is_file()
                assert save_path.stat().st_ino != prev_path.stat().st_ino
                print(f'1. Earned gameplay progress & checkpointed: seed={dug_a["seed"]} seals={dug_a["seals"]} gear={dug_a["gear"]} y={dug_a["y"]:.2f} (from {spawn_a["y"]:.2f}), saves={h_saved["saves_written"]}')

                ctx_a.close()
                ctx_b.close()
            finally:
                rc, err = stop_gateway(gw, signal.SIGTERM)
                assert rc == 0, f'Clean SIGTERM failed ({rc}): {err}'

            # 2. Clean restart: fresh client verifies exact terrain (falls into dug pit!), progression, and ZERO ghost guests.
            gw = start_gateway(port, save_path, save_interval=0.5)
            try:
                h1 = wait_healthz(port)
                assert h1['players'] == 0 and h1['persistent'] is True and h1['recovered'] is False
                ctx_c, c = open_client(port, touch=False)
                # Fresh guest spawns at spawn_x directly over A's pit and falls into it WITHOUT digging!
                c.wait_for_function('y => Module.mine.y > y + 2.0', arg=spawn_a['y'], timeout=5000)
                st_c = read_state(c)
                assert st_c['count'] == 1, f'Ghost guest detected! {st_c}'
                assert st_c['seed'] == dug_a['seed']
                assert st_c['seals'] == 1
                assert st_c['gear'] & 1
                print(f'2. Clean restart verified exact pit + progression + 0 ghosts: count={st_c["count"]} seed={st_c["seed"]} seals={st_c["seals"]} gear={st_c["gear"]} y={st_c["y"]:.2f}')

                # 3. Dig deeper, wait for another checkpoint (putting previous good state in .prev),
                #    leave a truncated interrupted .tmp file, and SIGKILL the server!
                before_deeper_y = st_c['y']
                c.keyboard.down('s')
                c.wait_for_function('y => Module.mine.y > y + 2.0', arg=before_deeper_y, timeout=6000)
                c.keyboard.up('s')
                deeper_y = read_state(c)['y']
                # Wait for 2 checkpoints after restart so BOTH latest and .prev contain the post-pit world!
                wait_saves(port, 2)
                tmp_save_path.write_bytes(b'interrupted-partial-write-garbage')
                ctx_c.close()
            finally:
                stop_gateway(gw, signal.SIGKILL)

            # Restart after SIGKILL + interrupted .tmp file -> loads valid latest world cleanly.
            gw = start_gateway(port, save_path, save_interval=0.5)
            try:
                h2 = wait_healthz(port)
                assert h2['players'] == 0 and h2['recovered'] is False
                assert not tmp_save_path.exists(), 'Stale .tmp file should have been cleaned after valid load'
                ctx_d, d = open_client(port, touch=False)
                d.wait_for_function('y => Module.mine.y > y + 4.0', arg=spawn_a['y'], timeout=5000)
                st_d = read_state(d)
                assert st_d['count'] == 1 and st_d['seed'] == dug_a['seed'] and st_d['seals'] == 1 and (st_d['gear'] & 1)
                print(f'3. SIGKILL + interrupted .tmp recovery OK: deeper pit y={st_d["y"]:.2f} (was {deeper_y:.2f}), count=1')
                ctx_d.close()
            finally:
                stop_gateway(gw, signal.SIGTERM)

            # 4. Corrupt the latest world.marshal in-place -> server must quarantine it and recover from .prev!
            assert prev_path.is_file()
            raw = bytearray(save_path.read_bytes())
            raw[300000] ^= 0xAA
            raw[300001] ^= 0x55
            save_path.write_bytes(bytes(raw))

            gw = start_gateway(port, save_path, save_interval=0.5)
            try:
                h3 = wait_healthz(port)
                assert h3['players'] == 0 and h3['recovered'] is True
                quarantined = list(tmp_dir.glob('world.marshal.corrupt.*'))
                assert len(quarantined) == 1, f'Expected 1 quarantined corrupt file, got {quarantined}'
                ctx_e, e = open_client(port, touch=False)
                e.wait_for_function('y => Module.mine.y > y + 2.0', arg=spawn_a['y'], timeout=5000)
                st_e = read_state(e)
                assert st_e['count'] == 1 and st_e['seed'] == dug_a['seed'] and st_e['seals'] == 1 and (st_e['gear'] & 1)
                print(f'4. Damaged latest snapshot recovered from .prev: quarantined={quarantined[0].name}, count=1, y={st_e["y"]:.2f}')
                ctx_e.close()
            finally:
                stop_gateway(gw, signal.SIGTERM)

            # 5. Unrecoverable (both latest and .prev damaged) MUST fail closed without overwriting either file!
            save_path.write_bytes(b'corrupt-latest-never-overwrite')
            prev_path.write_bytes(b'corrupt-prev-never-overwrite')
            gw_bad = start_gateway(port, save_path, save_interval=0.5)
            _, bad_err = gw_bad.communicate(timeout=6)
            assert gw_bad.returncode != 0, 'Server must refuse to start when both snapshots are corrupt!'
            assert 'REFUSING TO START' in bad_err, f'Missing diagnostic in stderr: {bad_err}'
            assert save_path.read_bytes() == b'corrupt-latest-never-overwrite'
            assert prev_path.read_bytes() == b'corrupt-prev-never-overwrite'
            print('5. Fail-closed on unrecoverable saves (files left untouched): OK')

            # 6. Zero-reset carry-forward migration from legacy in-memory gateway -> persistent gateway!
            migrated_path = tmp_dir / 'migrated.marshal'
            gw_legacy = start_gateway(legacy_port, save_path=None)
            try:
                h_leg = wait_healthz(legacy_port)
                assert h_leg['persistent'] is False
                ctx_l, l = open_client(legacy_port, touch=True)
                cdp_l = ctx_l.new_cdp_session(l)
                cdp_l.send('Input.dispatchTouchEvent', {'type': 'touchStart', 'touchPoints': [{'x': 679, 'y': 306, 'id': 1}]})
                cdp_l.send('Input.dispatchTouchEvent', {'type': 'touchMove', 'touchPoints': [{'x': 720, 'y': 306, 'id': 1}]})
                l.wait_for_function('Module.mine.seals === 1', timeout=6000)
                cdp_l.send('Input.dispatchTouchEvent', {'type': 'touchEnd', 'touchPoints': []})
                leg_state = read_state(l)
                ctx_l.close()

                # Export live world over WS while legacy gateway is still running!
                res = subprocess.run(
                    [
                        str(ROOM_PY), '-B', str(EXPORT_PY),
                        '--url', f'ws://127.0.0.1:{legacy_port}/play/delve/room',
                        '--origin', f'http://127.0.0.1:{legacy_port}',
                        '--out', str(migrated_path),
                    ],
                    env=env_with_sdk(), capture_output=True, text=True, check=True,
                )
                assert migrated_path.is_file()
            finally:
                stop_gateway(gw_legacy, signal.SIGTERM)

            gw_mig = start_gateway(legacy_port, save_path=migrated_path, save_interval=0.5)
            try:
                h_mig = wait_healthz(legacy_port)
                assert h_mig['persistent'] is True and h_mig['players'] == 0
                ctx_m, m = open_client(legacy_port, touch=False)
                st_m = read_state(m)
                assert st_m['count'] == 1 and st_m['seed'] == leg_state['seed'] and st_m['seals'] == 1
                print(f'6. Zero-reset carry-forward migration OK: seed={st_m["seed"]} seals={st_m["seals"]} count=1')
                ctx_m.close()
            finally:
                stop_gateway(gw_mig, signal.SIGTERM)

            browser.close()

    assert not errors, f'Page errors observed: {errors}'
    print('ALL END-TO-END PERSISTENCE, RECOVERY & MIGRATION CHECKS PASSED (0 page errors)')


if __name__ == '__main__':
    main()
