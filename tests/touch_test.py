"""The thumbs of a phone in a real browser: climb on blocks and dash without a finger on the world.

    LD_LIBRARY_PATH=build/sdk/src uv run --with playwright==1.63.0 python tests/touch_test.py

Starts its own server on a free port with a disposable world. Screenshots go to build/touch-*.png.
"""
import os
import socket
import tempfile
from pathlib import Path
from playwright.sync_api import sync_playwright
from talk_test import ROOT, start


def layout(w, h):
    """The same places as touch_layout_make in src/game.c, for the two screens used here."""
    s = min(w, h) / 420
    if w >= 680:
        s = min(s, (w / 2 - 156) / 245)
        return dict(move=(100 * s, h - 90 * s), aim=(w - 178 * s, h - 90 * s), dash=(w - 56 * s, h - 160 * s), reach=55 * s)
    return dict(move=(90 * s, h - 90 * s), aim=(w - 90 * s, h - 90 * s), dash=(w - 154 * s, h - 212 * s), reach=55 * s)


def slot_at(w, h, r):
    """The middle of the fourth quick slot, the planks."""
    size, gap = max(44, 44 * r / 55), 8 * r / 55
    return w / 2 + size + gap + size / 2, (h - size - 60 if w >= 680 else 124) + size / 2


class Thumbs:
    """Several fingers at once, each with its own name."""
    def __init__(self, page):
        self.cdp, self.down = page.context.new_cdp_session(page), {}

    def send(self, kind):
        self.cdp.send('Input.dispatchTouchEvent', dict(type='touch' + kind, touchPoints=[
            dict(x=x, y=y, id=i) for i, (x, y) in self.down.items()]))

    def put(self, finger, at, dx=0, dy=0):
        kind = 'Move' if finger in self.down else 'Start'
        self.down[finger] = (at[0] + dx, at[1] + dy)
        self.send(kind)

    def lift(self, finger):
        del self.down[finger]
        self.send('End')


def play(browser, port, name, w, h, errors):
    page = browser.new_context(viewport=dict(width=w, height=h), has_touch=True, is_mobile=True, device_scale_factor=2).new_page()
    page.on('pageerror', lambda e: errors.append(str(e)))
    page.goto(f'http://127.0.0.1:{port}/')
    page.wait_for_function('Module.mine?.id > 0', timeout=20000)
    page.wait_for_timeout(3500)                 # the floor's name fades out
    at, thumbs = layout(w, h), Thumbs(page)
    r = at['reach']
    where = lambda: page.evaluate('[Module.mine.x, Module.mine.y]')

    def tap(finger, spot):
        thumbs.put(finger, spot)
        page.wait_for_timeout(120)
        thumbs.lift(finger)
        page.wait_for_timeout(120)

    # Digging down hides the slots in landscape: a stray tap there must not turn on
    # building: the tap on the planks further down would turn it off again, and nothing would climb.
    if w >= 680:
        height = where()[1]
        thumbs.put(2, at['aim'])
        thumbs.put(2, at['aim'], dy=r)
        page.wait_for_timeout(150)
        tap(3, slot_at(w, h, r))
        page.wait_for_function('y => Module.mine.y > y + .9', arg=height, timeout=6000)
        thumbs.lift(2)
        page.wait_for_timeout(600)

    # Planks, then both sticks apart: up on the left, down on the right, and hold.
    page.screenshot(path=ROOT / f'build/touch-{name}.png')
    tap(1, slot_at(w, h, r))
    ground = where()[1]
    thumbs.put(1, at['move'])
    thumbs.put(1, at['move'], dy=-r)
    thumbs.put(2, at['aim'])
    thumbs.put(2, at['aim'], dy=r)
    page.wait_for_timeout(450)
    page.screenshot(path=ROOT / f'build/touch-{name}-climb.png')
    page.wait_for_function('y => Module.mine.y < y - 8.9', arg=ground, timeout=9000)
    thumbs.lift(1)
    thumbs.lift(2)
    page.wait_for_timeout(1200)
    top = where()[1]
    page.screenshot(path=ROOT / f'build/touch-{name}-top.png')
    assert ground - 10.2 < top < ground - 8.8, f'ten planks should lift the miner by nine or ten tiles: {ground - top}'

    # The dash button while the left thumb stays where it is, then two pushes of the stick.
    def dashed(what, run):
        before = where()[0]
        run()
        page.wait_for_timeout(700)
        moved = where()[0] - before
        assert moved < -3.4, f'{what} moved {moved}'
        page.wait_for_timeout(1300)

    def button():
        thumbs.put(1, at['move'], dx=-r * .3)       # a slow walk to the left
        thumbs.put(2, at['dash'])
        page.wait_for_timeout(100)
        thumbs.lift(2)
        thumbs.lift(1)

    def flick():
        thumbs.put(1, at['move'], dx=-r)
        page.wait_for_timeout(50)
        thumbs.put(1, at['move'])
        page.wait_for_timeout(50)
        thumbs.put(1, at['move'], dx=-r)
        page.wait_for_timeout(50)
        thumbs.lift(1)

    dashed('Dash', button)
    dashed('A double push', flick)
    print(f'{name}: climbed {ground - top:.1f} tiles, dashed with the button and with the stick')
    page.context.close()


def main():
    errors = []
    with tempfile.TemporaryDirectory() as folder, sync_playwright() as p:
        browser = p.chromium.launch(executable_path=os.environ.get('CHROMIUM'),
                                    args=['--use-gl=angle', '--use-angle=swiftshader', '--enable-unsafe-swiftshader'])
        for name, w, h in (('landscape', 844, 390), ('portrait', 390, 844)):
            with socket.socket() as s:
                s.bind(('127.0.0.1', 0))
                port = s.getsockname()[1]
            server = start(str(Path(folder) / f'{name}.marshal'), port)
            try:
                play(browser, port, name, w, h, errors)
            finally:
                server.terminate()
                server.wait(10)
        browser.close()
    assert not errors, errors


if __name__ == '__main__':
    main()
