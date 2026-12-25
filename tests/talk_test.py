"""Chat and signs between real browsers: a desktop and a phone in one mine.

    LD_LIBRARY_PATH=build/sdk/src uv run --with playwright==1.63.0 python tests/talk_test.py

Starts its own server on a free port with a disposable world. Screenshots go to build/talk-*.png.
"""
import os
import socket
import subprocess
import tempfile
import time
import urllib.request
from pathlib import Path
from playwright.sync_api import sync_playwright

ROOT = Path(__file__).resolve().parents[1]


def start(world, port):
    server = subprocess.Popen([ROOT / 'build/delve-server', '--port', str(port), '--peaceful', '--save', world],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for _ in range(100):
        try:
            urllib.request.urlopen(f'http://127.0.0.1:{port}/healthz', timeout=1).read()
            return server
        except OSError:
            time.sleep(0.05)
    raise RuntimeError('the server did not start')


def main():
    with socket.socket() as s:
        s.bind(('127.0.0.1', 0))
        port = s.getsockname()[1]
    folder = tempfile.TemporaryDirectory()
    world = str(Path(folder.name) / 'world.marshal')
    server = start(world, port)
    errors = []
    try:
        with sync_playwright() as p:
            browser = p.chromium.launch(executable_path=os.environ.get('CHROMIUM'),
                                        args=['--use-gl=angle', '--use-angle=swiftshader', '--enable-unsafe-swiftshader'])

            def join(phone=False):
                size = dict(width=844, height=390) if phone else dict(width=1100, height=700)
                page = browser.new_context(viewport=size, has_touch=phone, is_mobile=phone).new_page()
                page.on('pageerror', lambda e: errors.append(str(e)))
                page.goto(f'http://127.0.0.1:{port}/')
                page.wait_for_function('Module.mine?.id > 0', timeout=20000)
                return page

            def press(page, key):
                page.keyboard.down(key)
                page.wait_for_timeout(400)     # longer than a frame, also on a busy machine
                page.keyboard.up(key)

            def said(page):
                return page.evaluate('Module.mine.said')

            def signs(page, count):
                page.wait_for_function('n => Module.mine.signs === n', arg=count, timeout=5000)

            a, b = join(), join(True)
            b.wait_for_function('Module.mine.count === 2')

            # Desktop: T opens the field, what is typed stays out of the game.
            x, before = a.evaluate('Module.mine.x'), said(b)
            press(a, 't')
            a.wait_for_selector('#talk:not([hidden])')
            assert a.evaluate('document.activeElement.id') == 'talk-text'
            a.keyboard.type('Salută! dig down here, c x', delay=30)
            assert a.input_value('#talk-text') == 'Salută! dig down here, c x'
            a.keyboard.press('Enter')
            b.wait_for_function('n => Module.mine.said > n', arg=before, timeout=5000)
            assert a.is_hidden('#talk') and abs(a.evaluate('Module.mine.x') - x) < 0.01, 'typing moved the miner'
            b.wait_for_timeout(400)
            a.screenshot(path=ROOT / 'build/talk-desktop.png')
            b.screenshot(path=ROOT / 'build/talk-phone.png')

            # The game has the keyboard back.
            a.keyboard.down('d')
            a.wait_for_function('x => Module.mine.x > x + 1', arg=x, timeout=5000)
            a.keyboard.up('d')

            # Phone: the button focuses the field inside the touch, which is what brings up the keyboard.
            button = b.evaluate('Module.talkButton')
            at = (844 * (button[0] + button[2] / 2), 390 * (button[1] + button[3] / 2))
            b.evaluate("""() => { const f = document.getElementById('talk-text'), focus = f.focus.bind(f);
                          f.focus = () => { Module.focusedIn = window.event?.type; focus(); }; }""")
            b.touchscreen.tap(*at)
            b.wait_for_selector('#talk:not([hidden])')
            assert b.evaluate('Module.focusedIn') == 'touchend'
            b.wait_for_timeout(400)
            assert b.evaluate('document.activeElement.id') == 'talk-text', 'the field lost the focus again'
            b.screenshot(path=ROOT / 'build/talk-phone-field.png')
            before = said(a)
            b.keyboard.type('ok, on my way')
            b.tap('#talk-say')
            a.wait_for_function('n => Module.mine.said > n', arg=before, timeout=5000)
            a.wait_for_timeout(300)
            a.screenshot(path=ROOT / 'build/talk-answer.png')

            # A sign from the phone. Everybody sees it, also after a restart of the server.
            # The server only remembers the place of a miner that has played for a second. Without
            # this jump the restart puts the phone wherever the order of reconnecting says.
            b.keyboard.down(' ')
            b.wait_for_timeout(1500)
            b.keyboard.up(' ')
            b.wait_for_timeout(1200)
            b.touchscreen.tap(*at)
            b.keyboard.type('Sun chest to the right')
            b.tap('#talk-sign')
            signs(a, 1)
            signs(b, 1)
            b.wait_for_timeout(300)
            b.screenshot(path=ROOT / 'build/talk-sign.png')
            server.terminate()
            server.wait(10)
            server = start(world, port)
            a.wait_for_function('Module.mine.id > 0', timeout=15000)
            signs(a, 1)

            # Its text comes back for editing, and an empty one takes it down.
            b.wait_for_function('Module.mine.id > 0', timeout=15000)
            signs(b, 1)
            press(b, 'g')
            b.wait_for_selector('#talk:not([hidden])')
            assert b.input_value('#talk-text') == 'Sun chest to the right'
            b.fill('#talk-text', '')
            b.keyboard.press('Enter')
            signs(a, 0)

            # Nothing that the font lacks is sent as an empty text.
            press(a, 'g')
            a.wait_for_selector('#talk:not([hidden])')
            a.fill('#talk-text', '你好')
            a.keyboard.press('Enter')
            assert a.is_visible('#talk') and 'plain letters' in a.inner_text('#talk-hint')
            a.keyboard.press('Escape')
            assert a.is_hidden('#talk')
            assert not errors, errors
            browser.close()
    finally:
        server.kill()
        folder.cleanup()
    print('Chat and signs passed: desktop and phone, typing kept from the game, focus inside the touch, restart, editing, removal')


if __name__ == '__main__':
    main()
