"""build/talk-filter against a pretended Google that answers well, badly, late or not at all.

    make talk-filter && python3 tests/talk_filter_test.py

No network, no real key. FILTER=path tests another build, such as one with sanitizers.
"""
import atexit
import os
import random
import signal
import socket
import struct
import subprocess
import tempfile
import time
from pathlib import Path

from fake_gemini import Fake, KEY

ROOT = Path(__file__).resolve().parents[1]
BINARY = os.environ.get('FILTER', str(ROOT / 'build/talk-filter'))
MAGIC, LINE, SIGN = 0x444C4601, 1, 2
PASS, REFUSE, UNSURE = 1, 2, 3
LIST, GOOGLE, LATE, DOWN, CAP, BUSY, ASKS = 1, 2, 3, 4, 5, 6, 16


ALL = tempfile.TemporaryDirectory(prefix='tf-')
running = []
atexit.register(lambda: [p.kill() for p in running])


def new_folder():
    return tempfile.mkdtemp(dir=ALL.name)


class Filter:
    """The program with a folder of its own."""

    def __init__(self, url, *args, folder=None):
        self.folder = folder or new_folder()
        self.path, self.key, self.count = (f'{self.folder}/{name}' for name in ('socket', 'key', 'count'))
        if not folder:
            with open(os.open(self.key, os.O_CREAT | os.O_WRONLY, 0o600), 'w') as f:
                f.write(KEY + '\n')
        self.log = open(f'{self.folder}/log', 'ab')
        self.args = [BINARY, '--socket', self.path, '--key', self.key, '--count', self.count, '--words', str(ROOT / 'server/talk-words.txt'), '--url', url, '--line-limit', '0.8', '--sign-limit', '0.5', *map(str, args)]
        self.process = subprocess.Popen(self.args, stderr=self.log)
        running.append(self.process)

    def said(self):
        return open(f'{self.folder}/log', errors='replace').read()

    def stop(self, how=signal.SIGTERM):
        self.process.send_signal(how)
        return self.process.wait(5)


class Server:
    """What delve-server is to the program."""

    def __init__(self, filter):
        for _ in range(100):
            self.s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
            try:
                self.s.connect(filter.path)
                break
            except OSError:
                assert filter.process.poll() is None, filter.said()
                time.sleep(0.02)
        self.s.settimeout(5)
        self.id = 0
        assert self.hear() == (0, 0, 0, 0), 'it says hello first'

    def hear(self):
        magic, *rest = struct.unpack('<IIBBH', self.s.recv(100))
        assert magic == MAGIC
        return tuple(rest)

    def ask(self, text, kind=LINE):
        self.id += 1
        self.s.send(struct.pack('<IIB63s', MAGIC, self.id, kind, text.encode()))
        return self.id

    def judge(self, text, kind=LINE):
        """(verdict, reason, score, seconds)"""
        start, id = time.monotonic(), self.ask(text, kind)
        got = self.hear()
        assert got[0] == id
        return *got[1:], time.monotonic() - start


def fresh(text='line', count=[0]):
    """A text nobody has asked about, or the program would remember it."""
    count[0] += 1
    return f'{text} number {count[0]}'


def test_start():
    fake = Fake()

    def refuses(why, change=lambda f: None, url=None, *args):
        folder = new_folder()
        Path(folder, 'key').write_text(KEY)
        os.chmod(f'{folder}/key', 0o600)
        change(folder)
        f = Filter(url or fake.url, *args, folder=folder)
        assert f.process.wait(5) == 2, why
        assert why in f.said() and KEY not in f.said(), f.said()

    refuses('is empty', lambda d: Path(d, 'key').write_text('\n'))
    refuses('cannot read the key', lambda d: os.unlink(f'{d}/key'))
    refuses('mode 0600', lambda d: os.chmod(f'{d}/key', 0o640))
    refuses('does not look like a key', lambda d: Path(d, 'key').write_text('one\r\nHost: two'))
    refuses('mode 0700', lambda d: os.chmod(d, 0o755))
    refuses('--url must be https', url='http://example.org/')
    refuses('--url must be https', url='http://127.0.0.1.example.org/')
    refuses('needs a number', lambda d: None, None, '--line-limit', '80')
    f = Filter(fake.url)
    s = Server(f)
    g = Filter(fake.url, folder=f.folder)
    assert g.process.wait(5) == 2 and 'already running' in g.said()
    assert s.judge(fresh())[0] == PASS
    # Killed without warning, it starts again over its old socket.
    f.stop(signal.SIGKILL)
    assert os.path.exists(f.path)
    f = Filter(fake.url, folder=f.folder)
    assert Server(f).judge(fresh())[0] == PASS
    assert f.stop() == 0 and not os.path.exists(f.path)


def test_verdicts():
    fake = Fake()
    f = Filter(fake.url)
    s = Server(f)
    text = 'say "hi" \\ {"a": 1} \'; <b>'
    assert s.judge(text)[:3] == (PASS, ASKS + 1, 20) and fake.requests == [text]
    # A limit for lines and one for signs, and the same score serves both without a second request.
    assert s.judge('p=0.65 maybe')[:3] == (PASS, ASKS + 1, 650)
    assert s.judge('p=0.65 maybe', SIGN)[:3] == (REFUSE, ASKS + 1, 650)
    assert s.judge('p=0.80')[0] == REFUSE and s.judge('p=0.799')[0] == PASS and s.judge('p=0.50', SIGN)[0] == REFUSE and s.judge('p=0.499', SIGN)[0] == PASS
    assert fake.requests.count('p=0.65 maybe') == 1
    # The list does not ask anybody.
    before = len(fake.requests)
    assert s.judge('f.u.c.k this')[:2] == (REFUSE, LIST) and s.judge('Pul4', SIGN)[:2] == (REFUSE, LIST) and len(fake.requests) == before
    # Google's own filter means refused, for a line too, and is remembered.
    for code in ('safety', 'prohibited_content', 'blocklist', 'image_safety', 'content_blocked'):
        fake.mode = 'error 400 ' + code
        t = fresh()
        assert s.judge(t)[:2] == (REFUSE, GOOGLE)
        fake.mode = 'normal'
        assert s.judge(t)[:2] == (REFUSE, GOOGLE)
    # One connection is enough for texts that come one after the other.
    fake.connections = 0
    took = sorted(s.judge(fresh())[3] for _ in range(1000))
    assert fake.connections == 0 and not fake.bad, fake.bad
    assert took[-1] < 0.5, took[-5:]            # an answer is seen when it comes, not at the next turn of the loop
    f.process.send_signal(signal.SIGUSR1)       # printed within a second
    for _ in range(30):
        if 'median' in f.said():
            break
        time.sleep(0.1)
    log = f.said()
    assert 'refused by the list 2, by the model 3, by Google\'s own filter 10' in log and 'tokens' in log, log
    assert not any(word in log for word in (KEY, 'maybe', 'number', 'Pul4', 'say')), log
    assert KEY not in Path(f'/proc/{f.process.pid}/cmdline').read_text()
    s.s.close()
    assert f.stop() == 0
    print(f'verdicts: the program and a loopback service take {took[500] * 1000:.1f} ms (median of 1000)')


def test_trouble():
    """Nothing Google does may give a wrong verdict, take longer than 1.5 s or stop the program."""
    for mode in ['error 400', 'error 400 invalid_request', 'error 403', 'error 404', 'error 429', 'error 500', 'error 503', 'hang up', 'half', 'huge', 'html', 'broken', 'missing',
                 'value NaN', 'value 1.5', 'value -0.1', 'value 1e999', 'value null', 'value "0.1"', 'value [0]', 'never', 'drip', 'wait 3']:
        fake = Fake()
        f = Filter(fake.url)
        s = Server(f)
        assert s.judge(fresh())[0] == PASS
        fake.mode = mode
        verdict, reason, _, took = s.judge(fresh(), SIGN)
        slow = mode in ('never', 'drip', 'wait 3')
        assert (verdict, reason) == (UNSURE, LATE if slow else DOWN) and (1.4 < took < 1.8 if slow else took < 1), (mode, verdict, reason, took)
        for _ in range(2):
            s.judge(fresh())
        assert s.judge('muie')[:2] == (REFUSE, LIST), 'the list still works'
        fake.mode = 'normal'
        time.sleep(1.1)
        assert s.judge(fresh())[0] == PASS, mode
        fake.close()
        assert f.stop() == 0
    # An answer that is late but in time counts.
    fake = Fake()
    fake.mode = 'wait 1.2'
    f = Filter(fake.url)
    s = Server(f)
    assert s.judge(fresh())[0] == PASS
    fake.close()
    # Nobody at that address.
    took = [s.judge(fresh())[:2] + (s.judge(fresh())[3],) for _ in range(5)]
    assert all(t[0] == UNSURE and t[2] < 0.1 for t in took), took
    assert f.stop() == 0


def test_rest_and_recovery():
    """While Google is down it is asked less and less often, one text at a time, and nobody waits meanwhile."""
    fake = Fake()
    f = Filter(fake.url)
    s = Server(f)
    s.judge(fresh())
    fake.mode = 'never'
    fake.requests.clear()
    ids = [s.ask(fresh()) for _ in range(40)]
    start = time.monotonic()
    got = [s.hear() for _ in ids]
    assert sorted(g[0] for g in got) == ids and all(g[1] == UNSURE for g in got) and time.monotonic() - start < 1.8
    asked, waits, end = len(fake.requests), [], time.monotonic() + 12
    while time.monotonic() < end:
        waits.append(s.judge(fresh())[3])
        time.sleep(0.02)
    probes = len(fake.requests) - asked
    assert probes <= 4 and sum(w > 0.1 for w in waits) <= 4, (probes, sorted(waits)[-6:])     # after 1, 2, 4 and 8 seconds
    fake.release.set()
    fake.mode = 'normal'
    start = time.monotonic()
    while s.judge(fresh())[0] != PASS:
        time.sleep(0.05)
    back = time.monotonic() - start
    assert back < 16 and all(s.judge(fresh())[0] == PASS for _ in range(20))
    assert f.said().count('does not answer') == 1 and f.said().count('answers again') == 1
    # One slow answer among good ones is not an outage.
    fake.mode = lambda text: 'wait 3' if 'slow' in text else 'normal'
    slow = s.ask(fresh('slow'))
    quick = [s.ask(fresh()) for _ in range(20)]
    got = {g[0]: g[1] for g in (s.hear() for _ in range(21))}
    assert got.pop(slow) == UNSURE and all(got[q] == PASS for q in quick)
    assert f.stop() == 0
    print(f'outage: {asked} requests at once, then {probes} in 12 s; back {back:.1f} s after Google')


def test_cap():
    fake = Fake()
    f = Filter(fake.url, '--daily-cap', 5)
    s = Server(f)
    got = [s.judge(fresh())[:2] for _ in range(7)]
    assert [g[0] for g in got] == [PASS] * 5 + [UNSURE] * 2 and got[-1][1] == CAP and len(fake.requests) == 5
    assert s.judge('sugi pula')[0] == REFUSE
    # A restart does not start the day over, a new day does.
    f.stop(signal.SIGKILL)
    f = Filter(fake.url, '--daily-cap', 5, folder=f.folder)
    assert Server(f).judge(fresh())[:2] == (UNSURE, CAP)
    f.stop()
    Path(f.count).write_text('20200101          5\n')
    f = Filter(fake.url, '--daily-cap', 5, folder=f.folder)
    assert Server(f).judge(fresh())[0] == PASS and Path(f.count).read_text().split()[1] == '1'
    f.stop()
    Path(f.count).write_bytes(b'\xff\x00 rubbish')
    f = Filter(fake.url, folder=f.folder)
    assert Server(f).judge(fresh())[0] == PASS
    assert f.stop() == 0


def test_hostile_clients():
    fake = Fake()
    f = Filter(fake.url)
    good = Server(f)
    rng = random.Random(1)
    whole = struct.pack('<IIB63s', MAGIC, 7, LINE, b'fine')
    bad = [b'x', whole[:-1], whole + b'x', b'\0' * 72, struct.pack('<IIB63s', MAGIC + 1, 7, LINE, b'a'), struct.pack('<IIB63s', MAGIC, 0, LINE, b'a'),
           struct.pack('<IIB63s', MAGIC, 7, 3, b'a'), struct.pack('<IIB63s', MAGIC, 7, LINE, b''), struct.pack('<IIB63s', MAGIC, 7, LINE, b'a\nb'), struct.pack('<IIB63s', MAGIC, 7, LINE, b'\x7f'),
           struct.pack('<IIB63s', MAGIC, 7, LINE, b'a' * 61), struct.pack('<IIB63s', MAGIC, 7, LINE, b'a' * 63), struct.pack('<IIB63s', MAGIC, 7, LINE, 'é'.encode())]
    for packet in bad + [rng.randbytes(rng.randrange(1, 200)) for _ in range(300)]:
        s = Server(f)
        s.s.send(packet)
        try:
            assert s.s.recv(100) == b'', packet
        except ConnectionResetError:
            pass
        s.s.close()
    # Damaged in one place it is either still a question or the end of the connection.
    for _ in range(300):
        packet = bytearray(whole)
        packet[rng.randrange(72)] = rng.randrange(256)
        s = Server(f)
        s.s.send(packet)
        try:
            s.s.recv(100)
        except ConnectionResetError:
            pass
        s.s.close()
    # Four at a time; and one who leaves without waiting for the answer.
    time.sleep(0.2)                             # until it has seen the last one go
    more = [Server(f) for _ in range(3)]
    try:
        Server(f)
        raise SystemExit('a fifth client got in')
    except (struct.error, ConnectionResetError):
        pass
    fake.mode = 'wait 0.5'
    more[0].ask(fresh())
    more[0].s.close()
    assert good.judge(fresh())[0] == PASS
    fake.mode = 'normal'
    # More at once than it has places for: everybody gets an answer.
    ids = []
    good.s.settimeout(0.001)
    got = []
    while len(ids) < 2000:
        try:
            ids.append(good.ask(fresh()))
        except (BlockingIOError, socket.timeout):
            good.id -= 1
        try:
            while True:
                got.append(good.hear())
        except (BlockingIOError, socket.timeout):
            pass
    good.s.settimeout(5)
    while len(got) < len(ids):
        got.append(good.hear())
    assert sorted(g[0] for g in got) == ids and {g[1] for g in got} <= {PASS, UNSURE}
    assert f.process.poll() is None and f.stop() == 0


if __name__ == '__main__':
    test_start()
    test_verdicts()
    test_trouble()
    test_rest_and_recovery()
    test_cap()
    test_hostile_clients()
    print('talk-filter passed: starting and refusing to, verdicts and limits, 24 kinds of trouble, outage and recovery, the daily cap, hostile clients')
