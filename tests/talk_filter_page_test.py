"""The filter for chat and signs as two players see it: a desktop and a phone, the real server, the real
talk-filter and a pretended Jev (tests/fake_jev.py).

    make online talk-filter
    LD_LIBRARY_PATH=build/sdk/src uv run --with playwright==1.63.0 python tests/talk_filter_page_test.py

Screenshots go to build/talk-filter-*.png. SLOW=6 gives the pages a sixth of the processor: on a busy machine a frame
takes longer than a key press, and the four seconds after which a page gives up on a text are longer too.
"""
import os
import signal
import socket
import subprocess
import tempfile
import time
import urllib.request
from pathlib import Path

from playwright.sync_api import sync_playwright

import child
from fake_jev import Fake, KEY

ROOT = Path(__file__).resolve().parents[1]


def main():
    fake = Fake()
    fake.mode = 'wait 0.12'                     # as long as the real one takes
    folder = tempfile.TemporaryDirectory(prefix='tf-')
    door, key = f'{folder.name}/socket', f'{folder.name}/key'
    with open(os.open(key, os.O_CREAT | os.O_WRONLY, 0o600), 'w') as f:
        f.write(KEY)
    with socket.socket() as s:
        s.bind(('127.0.0.1', 0))
        port = s.getsockname()[1]
    processes, errors = [], []

    def start(*args):
        processes.append(child.start(args, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
        return processes[-1]

    def start_filter():
        return start(ROOT / 'build/talk-filter', '--socket', door, '--key', key, '--count', f'{folder.name}/count', '--url', fake.url)

    try:
        judge = start_filter()
        server = start(ROOT / 'build/delve-server', '--port', port, '--peaceful', '--save', f'{folder.name}/world.marshal', '--talk-filter', door, '--talk-rate', 0)
        for _ in range(100):
            try:
                health = urllib.request.urlopen(f'http://127.0.0.1:{port}/healthz', timeout=1).read()
                break
            except OSError:
                time.sleep(0.05)
        assert b'talk' not in health and b'filter' not in health
        with sync_playwright() as p:
            browser = p.chromium.launch(executable_path=os.environ.get('CHROMIUM'),
                                        args=['--use-gl=angle', '--use-angle=swiftshader', '--enable-unsafe-swiftshader'])

            def join(phone=False):
                size = dict(width=390, height=780) if phone else dict(width=1100, height=700)
                page = browser.new_context(viewport=size, has_touch=phone, is_mobile=phone).new_page()
                page.on('pageerror', lambda e: errors.append(str(e)))
                # Playwright keeps every tab visible. hide(true) does what a hidden one does: no frames, but the socket goes on.
                page.add_init_script('''{ const raf = requestAnimationFrame.bind(window), held = []; let hidden = false;
                    window.requestAnimationFrame = f => hidden ? held.push(f) : raf(f);
                    window.hide = on => { hidden = on; while (!on && held.length) raf(held.pop()); };
                    let played = 0, last = 0;               // the game's own clock: a frame counts for a tenth of a second at most
                    const tick = now => { played += Math.min(now - (last || now), 100) / 1000; last = now; window.requestAnimationFrame(tick); };
                    raf(tick);
                    window.played = () => played; }''')
                if 'SLOW' in os.environ:
                    page.context.new_cdp_session(page).send('Emulation.setCPUThrottlingRate', {'rate': float(os.environ['SLOW'])})
                page.goto(f'http://127.0.0.1:{port}/')
                page.wait_for_function('Module.mine?.id > 0', timeout=60000)
                return page

            def open_field(page, key):
                page.keyboard.down(key)                             # held until a frame has seen it
                page.wait_for_selector('#talk:not([hidden])')
                page.keyboard.up(key)

            def play(page, seconds):
                page.wait_for_function('t => played() > t', arg=page.evaluate('played()') + seconds, timeout=120000)

            def until(page, what, arg=None):
                page.wait_for_function(what, arg=arg, timeout=60000)

            def send(page, key, text):
                open_field(page, key)
                page.fill('#talk-text', text)
                page.press('#talk-text', 'Enter')

            def get(page, what):
                return page.evaluate(f'Module.mine.{what}')

            def told(page, count):
                """The writer hears that a text did not get through, after about four seconds."""
                until(page, 'n => Module.mine.unshown === n', count)

            a, b = join(), join(True)
            b.wait_for_function('Module.mine.count === 2')
            play(a, 1.2)

            # The field says that somebody reads along, before anything is sent.
            for page, name in ((a, 'desktop'), (b, 'phone')):
                open_field(page, 't')
                page.wait_for_timeout(300)
                page.screenshot(path=ROOT / f'build/talk-filter-hint-{name}.png')
                page.keyboard.press('Escape')
                page.wait_for_timeout(200)
            # In a small frame it must leave the miner in view: three lines at most.
            for width, height in ((328, 410), (358, 448)):
                b.set_viewport_size(dict(width=width, height=height))
                play(b, 0.5)
                for letter, name in (('t', 'line'), ('g', 'sign')):
                    open_field(b, letter)
                    text = b.inner_text('#talk-hint')
                    lines = b.evaluate('''() => { const all = document.createRange(); all.selectNodeContents(document.getElementById('talk-hint'));
                        return new Set([...all.getClientRects()].map(r => Math.round(r.top))).size; }''')
                    b.wait_for_timeout(300)
                    b.screenshot(path=ROOT / f'build/talk-filter-hint-{width}x{height}-{name}.png')
                    assert 'Checked by TypeSafe, an outside AI service' in text and 'personal details' in text and 1 <= lines <= 3, (width, name, lines, text)
                    b.keyboard.press('Escape')
                    b.wait_for_timeout(200)
            b.set_viewport_size(dict(width=390, height=780))

            # A harmless line and a harmless sign reach the other one.
            before = get(b, 'said')
            send(a, 't', 'hello down there')
            until(b, 'n => Module.mine.said > n', before)
            play(a, 1.2)
            send(a, 'g', 'chest below')
            for page in (a, b):
                until(page, 'Module.mine.signs === 1')
            play(a, 5)
            assert get(a, 'unshown') == 0 and fake.requests == ['hello down there', 'chest below'] and not fake.bad

            # Refused by the model, and by the list: nobody else sees anything, and the writer is told.
            for text, asked in (('p=0.97 very rude', True), ('f.u.c.k this', False)):
                before, unshown = get(b, 'said'), get(a, 'unshown')
                send(a, 't', text)
                told(a, unshown + 1)
                a.wait_for_timeout(200)
                a.screenshot(path=ROOT / 'build/talk-filter-refused-line.png')
                assert get(b, 'said') == before and get(b, 'unshown') == 0 and (text in fake.requests) == asked
            # A sign has a stricter limit than a line. The sign that stands there stays as it was.
            before = get(b, 'said')
            send(b, 't', 'p=0.35 hm')
            until(a, 'n => Module.mine.said > n', before)
            play(b, 1.2)
            before = get(a, 'said')
            send(b, 'g', 'p=0.35 hm')
            told(b, 1)
            b.wait_for_timeout(200)
            b.screenshot(path=ROOT / 'build/talk-filter-refused-sign.png')
            assert get(a, 'said') == before and get(a, 'signs') == 1

            # A sign that came up and went again while the tab was hidden is not reported when it comes back.
            play(b, 1.2)
            fake.mode = 'wait 1.2'
            unshown = get(a, 'unshown')
            before = get(b, 'said')
            send(a, 'g', 'back soon')
            while 'back soon' not in fake.requests:                 # on its way, and more than a second from coming back
                a.wait_for_timeout(20)
            a.evaluate('hide(true)')
            until(b, 'n => Module.mine.said > n', before)
            server.send_signal(signal.SIGUSR1)                      # the operator takes every sign down
            until(b, 'Module.mine.signs === 0')
            a.wait_for_timeout(4500)
            a.evaluate('hide(false)')
            until(a, 'Module.mine.signs === 0')
            play(a, 5)
            assert get(a, 'unshown') == unshown, 'a false note'
            # A sign that still waits for its verdict when the operator takes them all down does not come up after it.
            send(a, 'g', 'too late')
            while 'too late' not in fake.requests:
                a.wait_for_timeout(20)
            server.send_signal(signal.SIGUSR1)
            told(a, unshown + 1)
            assert get(b, 'signs') == 0
            fake.mode = 'wait 0.12'
            send(a, 'g', 'chest below')
            until(b, 'Module.mine.signs === 1')
            play(a, 1.2)

            # The program dies: lines go on, signs have to wait for it.
            judge.send_signal(signal.SIGKILL)
            judge.wait()
            a.wait_for_timeout(300)
            before = get(b, 'said')
            send(a, 't', 'still here')
            until(b, 'n => Module.mine.said > n', before)            # that it does not wait either is tested in room_test
            play(a, 1.2)
            unshown = get(a, 'unshown')
            send(a, 'g', 'another text')
            told(a, unshown + 1)
            asked = fake.requests.count('chest below')
            judge = start_filter()
            while fake.requests.count('chest below') == asked:      # back when it is asked about the sign that stands there
                assert judge.poll() is None, 'it does not start'
                a.wait_for_timeout(20)
            before = get(b, 'said')
            send(a, 'g', 'another text')
            until(b, 'n => Module.mine.said > n', before)
            assert get(b, 'signs') == 1 and not errors, errors
            browser.close()
    finally:
        for process in processes:
            process.kill()
            process.wait()
        folder.cleanup()
    print('The filter in the page passed: shown to others or not at all, the writer is told, stricter for signs, the hint in small frames, a hidden tab, all signs taken down, and the program dead and back')


if __name__ == '__main__':
    main()
