"""A real browser comes back: refresh, closed and opened again, server restarted, another
profile, two tabs, and inside a page of another host of the same site.

  LD_LIBRARY_PATH=build/sdk/src uv run --with playwright==1.63.0 python tests/return_test.py [chromium|webkit]
  LD_LIBRARY_PATH=build/sdk/src xvfb-run -a uv run --with playwright==1.63.0 python tests/return_test.py firefox

From the root of the repo. Another Playwright looks for other builds of Firefox and WebKit than those installed.

Where a miner stands, how hurt it is and what it holds is read from the server's own
state (the loopback-only export), never from the page. Every server is a throwaway one, and
the HTTPS part goes through a proxy that knows no other hosts than *.delve.test here.
"""
import asyncio
import atexit
import ctypes
import json
import os
import random
import signal
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request
from pathlib import Path
from playwright.sync_api import sync_playwright

ROOT = Path(__file__).resolve().parents[1]
SERVER = ROOT / 'build/delve-server'
ENV = dict(os.environ, LD_LIBRARY_PATH=str(ROOT / 'build/sdk/src'))
LEDGE = 400
GUEST = struct.Struct('<6fi8f2B2x2ifI2I3f4x')        # Guest in src/multiplayer.h
errors = []


def free_port():
    """Below 32768: above it any outgoing connection may take the port before we do."""
    while True:
        port = random.randrange(20000, 30000)
        with socket.socket() as s:
            try:
                s.bind(('127.0.0.1', port))
                return port
            except OSError:
                pass


class Gateway:
    """One mine; start and stop it as often as you like."""
    def __init__(self, save, *options, origin=None):
        self.port, self.save, self.options, self.origin = free_port(), save, options, origin
        self.log = open(f'{save}.log', 'a+')
        atexit.register(lambda: self.proc.kill())        # also after a failed check
        self.start()

    def start(self):
        origin = ['--origin', self.origin] if self.origin else []
        self.proc = subprocess.Popen([SERVER, '--port', str(self.port), '--save', self.save, '--save-interval', '0.5', '--max-per-ip', '0', '--ws-rate', '0',
                                      '--global-ws-rate', '0', '--http-rate', '0', *self.options, *origin], env=ENV, stdout=subprocess.DEVNULL, stderr=self.log)
        for _ in range(100):
            try:
                return self.health()
            except OSError:
                assert self.proc.poll() is None, 'the server did not start'
                time.sleep(0.05)
        raise SystemExit('the server did not answer')

    def stop(self, how=signal.SIGTERM):
        self.proc.send_signal(how)
        assert self.proc.wait(10) == (0 if how == signal.SIGTERM else -how)

    def health(self):
        with urllib.request.urlopen(f'http://127.0.0.1:{self.port}/healthz', timeout=2) as r:
            return json.load(r)

    def wait_empty(self):
        end = time.monotonic() + 5
        while self.health()['players']:
            assert time.monotonic() < end, 'somebody is still there'
            time.sleep(0.05)

    def miners(self):
        """Every miner by slot, straight from the server's memory. An empty mine stands still and shows the last ones."""
        size = room.room_frame_size()
        with socket.create_connection(('127.0.0.1', self.port)) as s:
            s.settimeout(5)
            s.sendall((f'GET /play/delve/room HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nX-Delve-Export: 1\r\n'
                       f'Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Protocol: delve-export-{room.room_schema()}-{size}\r\n'
                       f'Origin: {self.origin or f"http://127.0.0.1:{self.port}"}\r\n\r\n').encode())
            data = b''
            while b'\r\n\r\n' not in data or len(data.split(b'\r\n\r\n', 1)[1]) < size + 10:
                chunk = s.recv(1 << 20)
                assert chunk, data[:300]
                data += chunk
        head, frame = data.split(b'\r\n\r\n', 1)
        assert b'Set-Cookie' not in head
        found = {}
        for slot in range(1, 65):
            g = GUEST.unpack_from(frame, 10 + slot * GUEST.size)
            if g[21]:
                found[slot] = dict(x=g[0], y=g[1], health=g[6], left=g[16], tool=g[20], id=g[21])
        return found


def miner(gateway, page):
    """The page's own miner, as the server has it."""
    return gateway.miners()[page.evaluate('Module.mine.slot')]


def play(page):
    page.wait_for_function('window.Module?.mine?.id > 0 && document.getElementById("join").hidden', timeout=30000)
    page.wait_for_timeout(400)
    return page


def watch(page):
    """Count the sockets a page opens: a second one would be a reconnect."""
    page.sockets = []
    page.on('websocket', lambda ws: page.sockets.append(ws.url))
    page.on('pageerror', lambda e: print(f'   (this machine: {e})') if 'Failed to start the audio device' in str(e) else errors.append(str(e)))
    return page


def dig_in(gateway, page):
    """The third tool, a walk away from the ledge, and a hole of three tiles. Every mine is another
    one: hop over what is in the way, and where digging stops (at a shrine it does) walk on."""
    keys = page if hasattr(page, 'keyboard') else page.page
    keys.keyboard.press('3', delay=120)
    for key in 'dddaaaaaaddddd':
        keys.keyboard.down(key)
        for _ in range(4):
            keys.keyboard.press('Space', delay=250)
        keys.keyboard.up(key)
        top = at_rest(gateway, page)
        if abs(top['x'] - LEDGE) < 6:
            continue
        keys.keyboard.down('s')
        for _ in range(60):
            keys.wait_for_timeout(60)
            if miner(gateway, page)['y'] > top['y'] + 3:
                break
        keys.keyboard.up('s')
        now = at_rest(gateway, page)
        if now['y'] > top['y'] + 2:
            assert now['tool'] == 2, now
            return now
    keys.screenshot(path=str(ROOT / 'build/return_test.png'))
    raise AssertionError('nowhere to dig, see build/return_test.png')


def at_rest(gateway, page):
    """There may be a cave below: wait for the landing."""
    keys = page if hasattr(page, 'keyboard') else page.page
    now, last = miner(gateway, page), None
    while now != last:
        keys.wait_for_timeout(300)
        now, last = miner(gateway, page), now
    return now


def explored(page):
    return page.evaluate('Module.delveSeen().reduce((a, b) => a + b, 0)')


def restart(gateway, page, how=signal.SIGTERM):
    """The page stays open and comes back by itself, on another socket."""
    page.evaluate('() => { window.before = Module.mine.ws; }')
    gateway.stop(how)
    gateway.start()
    page.wait_for_function('Module.mine.ws !== before && Module.mine.id > 0 && document.getElementById("join").hidden', timeout=20000)
    page.wait_for_timeout(1000)


def same(now, before, what):
    assert abs(now['x'] - before['x']) < 0.6 and abs(now['y'] - before['y']) < 1.2, (what, before, now)
    assert now['health'] == before['health'] and now['tool'] == before['tool'] and now['left'] == before['left'], (what, before, now)
    print(f'   {what}: ({before["x"]:.2f}, {before["y"]:.2f}) -> ({now["x"]:.2f}, {now["y"]:.2f}), health {now["health"]}, tool {now["tool"] + 1}')


def test_returning(browser, tmp):
    gateway = Gateway(f'{tmp}/world.marshal', '--peaceful')
    url = f'http://127.0.0.1:{gateway.port}/'
    options = dict(viewport={'width': 844, 'height': 390}, **LAUNCH[browser.name])
    home = browser.launch_persistent_context(f'{tmp}/anna', **options)
    page = watch(home.new_page())
    page.goto(url)
    play(page)
    assert abs(miner(gateway, page)['x'] - LEDGE) < 5
    before = dig_in(gateway, page)
    seen = explored(page)

    page.reload()
    play(page)
    page.wait_for_timeout(1000)                          # the page now says what it holds
    now = miner(gateway, page)
    same(now, before, 'refresh')
    assert now['id'] != before['id'] and len(gateway.miners()) == 1
    assert explored(page) >= seen, 'the map was lost'

    cookie = [c for c in home.cookies() if c['name'] == 'delve']
    assert len(cookie) == 1 and cookie[0]['httpOnly'] and cookie[0]['sameSite'] == 'Lax' and cookie[0]['path'] == '/', cookie
    days = (cookie[0]['expires'] - time.time()) / 86400
    assert (364 if browser.name == 'webkit' else 399) < days < 401, days       # WebKit keeps nothing longer than a year
    assert 'delve' not in page.evaluate('document.cookie')

    home.close()
    gateway.wait_empty()
    home = browser.launch_persistent_context(f'{tmp}/anna', **options)
    page = watch(home.new_page())
    page.goto(url)
    same(miner(gateway, play(page)), before, 'browser closed and opened')
    assert explored(page) >= seen, 'the map was lost'
    page.evaluate('() => { localStorage.setItem("delveMap", "nonsense"); Storage.prototype.setItem = () => {}; }')
    page.reload()
    same(miner(gateway, play(page)), before, 'damaged map in the browser')
    print(f'   map: {seen} tiles kept, {explored(page)} without')
    assert explored(page) < seen, 'the way here is still in sight, so this proves nothing'

    restart(gateway, page)
    same(miner(gateway, page), before, 'server restarted under an open page')

    home.close()
    gateway.stop()
    gateway.start()
    home = browser.launch_persistent_context(f'{tmp}/anna', **options)
    page = watch(home.new_page())
    page.goto(url)
    same(miner(gateway, play(page)), before, 'browser closed, server restarted, opened')

    page.wait_for_timeout(1500)                          # at least one save while playing
    restart(gateway, page, signal.SIGKILL)
    same(miner(gateway, page), before, 'server killed under an open page')

    page.keyboard.press('2', delay=120)                  # news that only a save while playing can keep
    page.wait_for_timeout(1500)
    before = miner(gateway, page)
    assert before['tool'] == 1, before
    gateway.stop(signal.SIGKILL)
    page.close()
    gateway.start()
    page = watch(home.new_page())
    page.goto(url)
    same(miner(gateway, play(page)), before, 'server killed while playing, then a new page')

    # somebody else
    other = browser.launch_persistent_context(f'{tmp}/boris', **options)
    his = watch(other.new_page())
    his.goto(url)
    play(his)
    assert abs(miner(gateway, his)['x'] - LEDGE) < 5 and miner(gateway, his)['tool'] == 0, miner(gateway, his)
    same(miner(gateway, page), before, 'a second profile starts at the ledge, the first is undisturbed')
    other.close()

    # two tabs of one browser: the second starts where the first stands, and both go on
    second = watch(home.new_page())
    second.goto(url)
    play(second)
    page.sockets.clear()
    same(miner(gateway, second), before, 'second tab')
    ticks = [p.evaluate('Module.mine.tick') for p in (page, second)]
    for _ in range(8):
        for p in (page, second):
            p.bring_to_front()
            p.wait_for_timeout(600)
    assert all(p.evaluate('Module.mine.tick') > t + 300 for p, t in zip((page, second), ticks)), 'a tab lost the mine'
    assert not page.sockets and len(second.sockets) == 1 and len(gateway.miners()) == 2, (page.sockets, second.sockets)
    print('   two tabs: both connected for 10 s, no reconnect')
    page.bring_to_front()
    page.keyboard.press('1', delay=120)
    page.wait_for_timeout(300)
    assert miner(gateway, page)['tool'] == 0 and miner(gateway, second)['tool'] == before['tool'] != 0
    second.close()
    page.wait_for_timeout(300)
    page.close()                                         # the older tab goes last and must not have the last word
    page = watch(home.new_page())
    page.goto(url)
    same(miner(gateway, play(page)), before, 'the newest tab is the one remembered')

    home.clear_cookies()
    page.reload()
    now = miner(gateway, play(page))
    assert abs(now['x'] - LEDGE) < 5 and now['tool'] == 0, now
    print('   cookies cleared: a new miner at the ledge')

    # the map belongs to one floor of one mine. Its far corner is never in sight from the ledge: mark it and see
    corner = 'Module.delveSeen()[0]'
    page.evaluate(f'() => {{ {corner} = 1; }}')
    page.reload()
    assert play(page).evaluate(corner) == 1, 'the map was lost'
    page.evaluate('() => { localStorage.delveMap = localStorage.delveMap.replace(/:[0-9]+ /, ":9 "); Storage.prototype.setItem = () => {}; }')
    page.reload()
    assert play(page).evaluate(corner) == 0, 'the map of another floor'
    page.evaluate(f'() => {{ {corner} = 1; }}')
    gateway.save = f'{tmp}/another.marshal'
    restart(gateway, page)
    assert page.evaluate(corner) == 0, 'the map of another mine'
    print('   map: kept by a refresh, dark on another floor and in another mine')
    home.close()
    gateway.stop()


def test_hurt(browser, tmp):
    """A slime waits seven tiles left of the ledge and comes to whoever stands still. (Who runs can pass under
    it and get away.) A refresh must not heal what it did."""
    gateway = Gateway(f'{tmp}/slime.marshal')
    window = browser.launch(**LAUNCH[browser.name])
    page = watch(window.new_page(viewport={'width': 844, 'height': 390}))
    page.goto(f'http://127.0.0.1:{gateway.port}/')
    play(page)
    full = miner(gateway, page)['health']
    end = time.monotonic() + 40                          # the longest wait in 3,000 mines was 12 s
    while miner(gateway, page)['health'] == full:
        assert time.monotonic() < end, 'no slime came'
        page.wait_for_timeout(50)
    page.keyboard.down('d')                              # away from it, and long enough to be remembered
    page.keyboard.press('Space', delay=250)
    page.wait_for_timeout(1500)
    page.keyboard.up('d')
    before = miner(gateway, page)['health']
    page.reload()
    now = miner(gateway, play(page))['health']
    assert 0 < now <= before < full, (full, before, now)
    print(f'   hurt by a slime ({before} of {full}), refresh: {now}')
    window.close()
    gateway.stop()


def tls_proxies(tmp, targets):
    """Threads with an event loop: HTTPS in front of each target, and a CONNECT proxy for *.delve.test."""
    subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '2', '-subj', '/CN=delve.test', '-addext',
                    'subjectAltName=DNS:*.delve.test', '-keyout', f'{tmp}/key.pem', '-out', f'{tmp}/cert.pem'], check=True, capture_output=True)
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(f'{tmp}/cert.pem', f'{tmp}/key.pem')
    proxy, ready = free_port(), threading.Event()

    async def pipe(a, b):
        try:
            while data := await a.read(65536):
                b.write(data)
                await b.drain()
        except (OSError, ssl.SSLError):
            pass
        b.close()

    async def join(reader, writer, port):
        try:
            back_reader, back_writer = await asyncio.open_connection('127.0.0.1', port)
        except OSError:
            return writer.close()
        await asyncio.gather(pipe(reader, back_writer), pipe(back_reader, writer))

    async def connect(reader, writer):
        try:
            host, port = (await reader.readuntil(b'\r\n\r\n')).split(b' ')[1].rsplit(b':', 1)
        except (asyncio.IncompleteReadError, ValueError, IndexError):
            return writer.close()
        if not host.endswith(b'.delve.test'):
            return writer.close()
        writer.write(b'HTTP/1.1 200 OK\r\n\r\n')
        await join(reader, writer, int(port))

    async def serve():
        for front, back in targets:
            await asyncio.start_server(lambda r, w, back=back: join(r, w, back), '127.0.0.1', front, ssl=context)
        await asyncio.start_server(connect, '127.0.0.1', proxy)
        ready.set()
        await asyncio.Event().wait()

    threading.Thread(target=lambda: asyncio.run(serve()), daemon=True).start()
    assert ready.wait(5)
    return proxy


def test_embedded(browser, tmp):
    """Like the blog: another host of the same site, over HTTPS, with the game in an iframe."""
    from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
    game_front, blog_front = free_port(), free_port()
    game, blog = f'https://game.delve.test:{game_front}', f'https://blog.delve.test:{blog_front}'
    gateway = Gateway(f'{tmp}/framed.marshal', '--peaceful', '--frame-ancestor', blog, origin=game)

    class Blog(BaseHTTPRequestHandler):
        def do_GET(self):
            self.send_response(200)
            self.send_header('Content-Type', 'text/html')
            self.end_headers()
            self.wfile.write(f'<!DOCTYPE html><p>A post</p><iframe src="{game}/" width=844 height=390></iframe>'.encode())

        def log_message(self, *_):
            pass
    blog_server = ThreadingHTTPServer(('127.0.0.1', 0), Blog)
    threading.Thread(target=blog_server.serve_forever, daemon=True).start()
    proxy = tls_proxies(tmp, [(game_front, gateway.port), (blog_front, blog_server.server_port)])

    options = dict(viewport={'width': 1000, 'height': 600}, ignore_https_errors=True, proxy={'server': f'http://127.0.0.1:{proxy}'}, **LAUNCH[browser.name])
    home = browser.launch_persistent_context(f'{tmp}/reader', **options)
    page = watch(home.new_page())

    def framed():
        page.wait_for_function('document.querySelector("iframe")', timeout=15000)
        for _ in range(100):
            inside = [f for f in page.frames if f.url.startswith(game)]
            if inside:
                break
            page.wait_for_timeout(100)
        return play(inside[0])

    page.goto(blog + '/')
    game_frame = framed()
    page.locator('iframe').click()                       # keys go to the frame. Not again below: a click aims, and that turns the miner
    before = dig_in(gateway, game_frame)
    page.reload()
    same(miner(gateway, framed()), before, 'refresh of the post around the game')
    cookie = [c for c in home.cookies(game) if 'delve' in c['name']]
    assert len(cookie) == 1 and cookie[0]['name'] == '__Host-delve' and cookie[0]['secure'] and cookie[0]['httpOnly'], cookie
    assert not [c for c in home.cookies(blog) if 'delve' in c['name']]
    page.goto(game + '/')
    same(miner(gateway, play(page)), before, 'the game by itself, after the post')
    home.close()
    home = browser.launch_persistent_context(f'{tmp}/reader', **options)
    page = watch(home.new_page())
    page.goto(blog + '/')
    same(miner(gateway, framed()), before, 'the post again, in a new browser')
    home.close()
    gateway.stop()
    blog_server.shutdown()


LAUNCH = {
    'chromium': dict(executable_path='/usr/bin/chromium', args=['--enable-unsafe-swiftshader', '--disable-dev-shm-usage']),
    'firefox': dict(headless=False, firefox_user_prefs={'webgl.force-enabled': True}),      # it has no WebGL without a window: xvfb-run -a
    'webkit': {},
}

if __name__ == '__main__':
    room = ctypes.CDLL(str(ROOT / 'build/room.so'))
    name = sys.argv[1] if len(sys.argv) > 1 else 'chromium'
    with sync_playwright() as pw:
        for test in (test_returning, test_hurt, test_embedded):
            if name == 'webkit' and test is test_embedded:
                print('embedded, webkit: NOT TESTED, its Linux build has no HTTPS without glib-networking')
                continue
            with tempfile.TemporaryDirectory(prefix='back_', ignore_cleanup_errors=True) as tmp:
                print(f'{test.__name__[5:]}, {name}:', flush=True)
                test(getattr(pw, name), tmp)
    assert not errors, errors
    print(f'RETURN TESTS PASSED ({name})')
