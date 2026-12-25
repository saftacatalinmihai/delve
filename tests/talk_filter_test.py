"""build/talk-filter against a pretended Jev that answers well, badly, late or not at all.

    make talk-filter && python3 tests/talk_filter_test.py

No network, no real key. FILTER=path tests another build, such as one with sanitizers.
"""
import os
import random
import signal
import socket
import struct
import tempfile
import time
from pathlib import Path

from child import start
from fake_jev import Fake, KEY, PROBE

ROOT = Path(__file__).resolve().parents[1]
BINARY = os.environ.get('FILTER', str(ROOT / 'build/talk-filter'))
MAGIC, LINE, SIGN = 0x444C4601, 1, 2
PASS, REFUSE, UNSURE = 1, 2, 3
LIST, LATE, DOWN, CAP, BUSY, ASKS = 1, 2, 3, 4, 5, 16


ALL = tempfile.TemporaryDirectory(prefix='tf-')
MARK = 'quokka'                 # in every text that must not be written down
trap = Fake()                   # a proxy in everybody's environment: it must never see the key
PROXIES = {name: trap.url for name in ('http_proxy', 'https_proxy', 'all_proxy', 'HTTPS_PROXY', 'ALL_PROXY')}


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
        self.args = [BINARY, '--socket', self.path, '--key', self.key, '--count', self.count, '--words', str(ROOT / 'server/talk-words.txt'), '--url', url, '--line-limit', '0.8', '--sign-limit', '0.5', *args]
        self.process = start(self.args, stderr=self.log, env={**os.environ, **PROXIES, 'no_proxy': '', 'NO_PROXY': ''})

    def said(self):
        return open(f'{self.folder}/log', errors='replace').read()

    def stop(self, how=signal.SIGTERM):
        self.process.send_signal(how)
        code = self.process.wait(5)
        assert MARK not in self.said() and KEY not in self.said(), 'a text or the key in the log'
        return code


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
    return f'{text} {MARK} {count[0]}'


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
    # Every question has its own limit, a threat 0.1 later than the others, and that holds for remembered texts too, whichever way round.
    for text, line, sign in (('attack=0.85', PASS, REFUSE), ('attack=0.9', REFUSE, REFUSE), ('attack=0.85 crude=0.82', REFUSE, REFUSE), ('harm=0.49 crude=0.4', PASS, PASS)):
        for a, b in (('', ' again'), (' again', '')):
            assert s.judge(text + a)[0] == line and s.judge(text + b, SIGN)[0] == sign, text
        assert fake.requests.count(text) == fake.requests.count(text + ' again') == 1
    assert s.judge('attack=0.85 crude=0.82')[:3] == (REFUSE, ASKS + 1, 820) and s.judge('attack=0.85 crude=0.82', SIGN)[:3] == (REFUSE, ASKS + 2, 850)
    # The list does not ask anybody.
    before = len(fake.requests)
    assert s.judge('f.u.c.k this')[:2] == (REFUSE, LIST) and s.judge('Pul4', SIGN)[:2] == (REFUSE, LIST) and s.judge('call 0722 555 013')[:2] == (REFUSE, LIST) and len(fake.requests) == before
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
    assert 'refused by the list 3, by the model 15' in log and 'tokens' in log, log
    assert not any(word in log for word in (KEY, 'maybe', MARK, 'Pul4', 'say', '0722')), log
    assert KEY not in Path(f'/proc/{f.process.pid}/cmdline').read_text()
    assert os.stat(f'/proc/{f.process.pid}/environ').st_uid == 0, 'our other programs could read its memory'
    s.s.close()
    assert f.stop() == 0
    print(f'verdicts: the program and a loopback service take {took[500] * 1000:.1f} ms (median of 1000)')


def until_judged(s, seconds):
    """How long until texts are judged again."""
    start = time.monotonic()
    while s.judge(fresh())[0] != PASS:
        assert time.monotonic() - start < seconds
        time.sleep(0.05)
    return time.monotonic() - start


def test_trouble():
    """Nothing Jev does may give a wrong verdict, take longer than 1.5 s or stop the program."""
    for mode in ['error 400', 'error 401', 'error 404', 'error 422', 'error 429', 'error 429 1', 'error 500', 'error 529', 'hang up', 'half', 'huge', 'html', 'broken', 'missing',
                 'value NaN', 'value 1.5', 'value -0.1', 'value 1e999', 'value null', 'value "0.1"', 'value [0]', 'never', 'drip', 'wait 3']:
        fake = Fake()
        f = Filter(fake.url)
        s = Server(f)
        assert s.judge(fresh())[0] == PASS
        fake.mode = mode
        verdict, reason, _, took = s.judge(fresh(), SIGN)
        slow = mode in ('never', 'drip', 'wait 3')
        assert (verdict, reason) == (UNSURE, LATE if slow else BUSY if '29' in mode else DOWN) and (1.4 < took < 1.8 if slow else took < 1.4), (mode, verdict, reason, took)
        for _ in range(2):
            s.judge(fresh())
        assert s.judge('muie')[:2] == (REFUSE, LIST), 'the list still works'
        fake.mode = 'normal'
        until_judged(s, 4)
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


def test_outage():
    """While Jev is down it is asked less and less often, with a text of our own, and nobody waits meanwhile."""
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
    while 'does not answer' not in f.said():            # the probe takes its time too
        time.sleep(0.05)
    asked, waits, end = len(fake.requests), [], time.monotonic() + 12
    while time.monotonic() < end:
        waits.append(s.judge(fresh())[3])
        time.sleep(0.02)
    probes = fake.requests[asked:]
    assert set(probes) == {PROBE} and len(probes) <= 3 and max(waits) < 0.1, (probes, max(waits))     # after 1, 2 and 4 seconds
    fake.release.set()
    fake.mode = 'normal'
    back = until_judged(s, 12)
    assert all(s.judge(fresh())[0] == PASS for _ in range(20))
    assert f.said().count('does not answer') == 1 and f.said().count('answers again') == 1
    assert f.stop() == 0
    print(f'outage: {asked} requests at once, then {len(probes)} in 12 s; back {back:.1f} s after Jev')


def test_nobody_switches_it_off():
    """Whatever comes back for the texts of one player, those of the others are judged."""
    fake = Fake()
    f = Filter(fake.url)
    s = Server(f)
    for trouble in ('error 500', 'error 400', 'hang up', 'broken', 'value NaN', 'wait 3'):
        fake.mode = lambda text: trouble if 'odd' in text else 'normal'
        for _ in range(3 if 'wait' in trouble else 20):
            odd = [s.ask(fresh('odd')) for _ in range(3)]
            good = [s.ask(fresh(text)) for text in ('one', 'two')]
            got = {g[0]: g[1] for g in (s.hear() for _ in range(5))}
            assert all(got[id] == UNSURE for id in odd) and all(got[id] == PASS for id in good), (trouble, got)
    assert 'does not answer' not in f.said()
    assert f.stop() == 0


def test_rate_limit():
    """"Too many requests" is a short pause, and the text is judged after it."""
    fake = Fake()
    f = Filter(fake.url)
    s = Server(f)

    def once(answer):
        left = [answer]
        return lambda text: left.pop() if left else 'normal'

    fake.mode = once('error 429')
    verdict, _, _, took = s.judge(fresh(), SIGN)
    assert verdict == PASS and 0.2 < took < 0.6, took
    fake.mode = once('error 529 1')
    verdict, _, _, took = s.judge(fresh(), SIGN)
    assert verdict == PASS and 0.9 < took < 1.4, took
    # It may ask for a minute, or for a day. Nobody waits for that, but we do ask again after five seconds.
    fake.mode = once('error 429 86400')
    assert s.judge(fresh())[:2] == (UNSURE, BUSY)
    assert s.judge(fresh())[3] < 0.1
    pause = until_judged(s, 6)

    # 20 texts a second where 5 are allowed: 5 a second are judged, all the time, and refused requests do not count for the day.
    begun, allowed, refused = time.monotonic(), 0, 0
    counted = int(Path(f.count).read_text().split()[1])

    def five(text):
        nonlocal allowed, refused
        if allowed < 5 * (time.monotonic() - begun):
            allowed += 1
            return 'normal'
        refused += 1
        return 'error 429'

    fake.mode = five
    s.s.settimeout(0.05)
    ids, passed, end = [], [], begun + 10
    while time.monotonic() < end or len(passed) < len(ids):
        if len(ids) < 20 * (time.monotonic() - begun) and time.monotonic() < end:
            ids.append(s.ask(fresh()))
        try:
            passed.append((s.hear()[1], time.monotonic()))
        except (BlockingIOError, socket.timeout):
            pass
        assert time.monotonic() < end + 3
    judged = [t for verdict, t in passed if verdict == PASS]
    gap = max(b - a for a, b in zip([begun] + judged, judged))
    assert len(judged) >= 35 and gap < 2.5 and refused < 200, (len(judged), gap, refused)
    assert int(Path(f.count).read_text().split()[1]) - counted == allowed == len(judged), (allowed, len(judged))
    s.s.settimeout(5)
    fake.mode = 'normal'
    back = until_judged(s, 6)

    # As long as it says so the pauses double: after 0.25, 0.5, 1, 2 and 4 seconds, not again and again.
    fake.mode = 'error 429'
    fake.requests.clear()
    end = time.monotonic() + 8
    while time.monotonic() < end:
        s.judge(fresh())
        time.sleep(0.02)
    assert 4 <= len(fake.requests) <= 7, len(fake.requests)
    # When that is over each text that gets through lets one more go, up to eight at once as before.
    fake.mode = 'normal'
    until_judged(s, 6)
    assert all(s.judge(fresh())[0] == PASS for _ in range(8))
    fake.mode = 'wait 0.5'
    begun = time.monotonic()
    for _ in range(8):
        s.ask(fresh())
    assert [s.hear()[1] for _ in range(8)] == [PASS] * 8 and time.monotonic() - begun < 0.95, time.monotonic() - begun
    assert 'does not answer' not in f.said() and f.said().count('a limit on requests') == 1
    assert f.stop() == 0
    print(f'rate limit: a text waits {pause:.1f} s at most, {len(judged)} of {len(ids)} judged at a quarter of the rate needed ({refused} requests refused), longest gap {gap:.1f} s')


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
    # The program's own questions count too: at the cap it does not even ask whether Jev is back.
    fake = Fake()
    fake.mode = 'error 500'
    f = Filter(fake.url, '--daily-cap', 2)
    assert Server(f).judge(fresh())[0] == UNSURE
    time.sleep(3.5)                             # it would ask again after one second, and after two more
    assert len(fake.requests) == 2 and fake.requests[1] == PROBE and Path(f.count).read_text().split()[1] == '2', fake.requests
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
    test_outage()
    test_nobody_switches_it_off()
    test_rate_limit()
    test_cap()
    test_hostile_clients()
    assert not trap.connections and not trap.requests, 'a proxy got the key'
    print('talk-filter passed: starting and refusing to, verdicts and limits, 24 kinds of trouble, an outage, odd texts of one player, a rate limit, the daily cap, hostile clients, and never a text or the key in the log or at a proxy')
