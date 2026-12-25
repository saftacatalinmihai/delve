"""Talk per address, over real WebSockets: a few addresses cannot talk everybody else down, and a household can still talk.

    make server && python3 tests/talk_allowance_test.py

With the public server's limits. SERVER=path tests another build; one from before the allowance fails, and prints how badly.
"""
import os
import select
import socket
import struct
import subprocess
import tempfile
import time
from pathlib import Path

from child import start

ROOT = Path(__file__).resolve().parents[1]
SERVER = os.environ.get('SERVER', str(ROOT / 'build/delve-server'))
ENV = dict(os.environ, LD_LIBRARY_PATH=str(ROOT / 'build/sdk/src'))
SCHEMA = subprocess.run([SERVER, '--schema'], env=ENV, capture_output=True, text=True).stdout.replace('\0', '').split()[-1]


def varint(n):
    out = b''
    while n > 127:
        out += bytes([n & 127 | 128])
        n >>= 7
    return out + bytes([n])


def varint_read(b, at):
    n = shift = 0
    while True:
        n |= (b[at] & 127) << shift
        shift, at = shift + 7, at + 1
        if b[at - 1] < 128:
            return n, at


class Miner:
    """Talks and listens. The mine itself goes past it."""

    def __init__(self, port, ip):
        self.buf, self.sequence, self.heard = b'', 0, []
        self.s = socket.create_connection(('127.0.0.1', port), 5)
        self.s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.s.sendall(f'GET /play/delve/room HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\n'
                       f'Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Protocol: delve-{SCHEMA}\r\nOrigin: http://127.0.0.1:{port}\r\nCF-Connecting-IP: {ip}\r\n\r\n'.encode())
        while b'\r\n\r\n' not in self.buf:
            self.buf += self.s.recv(65536) or b'\r\n\r\n'
        head, _, self.buf = self.buf.partition(b'\r\n\r\n')
        self.playing = b' 101 ' in head
        self.s.setblocking(False)

    def command(self, text=None):
        """The next command: still here, and perhaps a line."""
        self.sequence += 6
        data = bytes([64 if text else 0]) + varint(6)
        if text:
            data += varint(0) + bytes([1, len(text)]) + text.encode()
        self.s.sendall(bytes([0x82, 0x80 | len(data), 0, 0, 0, 0]) + data)

    def read(self):
        while True:
            try:
                data = self.s.recv(1 << 20)
            except BlockingIOError:
                break
            assert data, 'thrown out'
            self.buf += data
        while len(self.buf) >= 10:
            n, at = self.buf[1] & 127, 2
            if n > 125:
                n, at = (struct.unpack_from('>H', self.buf, 2)[0], 4) if n == 126 else (struct.unpack_from('>Q', self.buf, 2)[0], 10)
            if len(self.buf) < at + n:
                break
            data, self.buf = self.buf[at:at + n], self.buf[at + n:]
            if n and data[0] == 3:                                  # talk: which place in the list, its serial, slot, length, text
                _, at = varint_read(data, 3)
                while at < n:
                    place = data[at]
                    _, at = varint_read(data, at + 1)
                    at += 2 if place < 16 else 4
                    if place < 16:
                        self.heard.append(data[at + 1:at + 1 + data[at]].decode())
                    at += 1 + data[at]


def run(miners, seconds, each):
    end, still = time.monotonic() + seconds, 0
    while (now := time.monotonic()) < end:
        select.select([m.s for m in miners], [], [], 0.02)
        for m in miners:
            m.read()
        each(now)
        if now > still:
            still = now + 0.1
            for m in miners:
                m.command()


def many_networks(port):
    """IPv6: everybody of one /48 speaks from one allowance, and two /48 have two."""
    listener = join(port, '203.0.113.9')
    near, far = ([join(port, f'2001:db8:{home}:{i:x}::1') for i in range(10)] for home in ('a', 'b'))
    count, due = 0, 0

    def everybody_talks(now):                                       # one after the other: the page keeps sixteen lines
        nonlocal count, due
        if now > due:
            due = now + 0.08
            count += 1
            name, miners = (('near', near), ('far', far))[count % 2]
            miners[count // 2 % 10].command(f'{name} {count}')

    def heard(name):
        return sum(line.startswith(name) for line in listener.heard)
    run([listener] + near + far, 10, everybody_talks)
    first = heard('near'), heard('far')
    # While they are silent, 12,000 other addresses come by: more than the server remembers. The /48 must not be forgotten.
    visitor, begun = 0, time.monotonic()

    def others_come_by(now):
        nonlocal visitor
        visits = [socket.create_connection(('127.0.0.1', port), 5) for _ in range(100)]    # answered at the next tick, all together
        for s in visits:
            visitor += 1
            s.sendall(f'GET /healthz HTTP/1.1\r\nHost: x\r\nCF-Connecting-IP: 2001:db8:c:{visitor:x}::1\r\n\r\n'.encode())
        for s in visits:
            assert b' 200 ' in s.recv(4096)
            s.close()
    while visitor < 12000:
        run([listener] + near + far, 0.1, others_come_by)
    silent, due = time.monotonic() - begun, 0
    run([listener] + near + far, 3, everybody_talks)
    then = heard('near') - first[0], heard('far') - first[1]
    print(f'IPv6, twice ten players with a /64 each of one /48: {first[0]} and {first[1]} lines in 10 s, {then[0]} and {then[1]} in 3 s after {silent:.0f} s of silence and {visitor} strangers', flush=True)
    assert all(12 <= n <= 19 for n in first), first                 # twelve and one every two seconds, not twelve for each /64
    assert all(n <= (silent + 4) / 2 + 2 for n in then), (silent, then)     # what has come back meanwhile, not a new dozen
    for m in [listener] + near + far:
        m.s.close()


def join(port, ip):
    for _ in range(40):
        m = Miner(port, ip)
        if m.playing:
            return m
        time.sleep(0.5)
    raise SystemExit('cannot join')


def measure(port):
    honest, loud, results = [join(port, f'203.0.113.{i}') for i in range(4)], [], {}
    count = 0
    print('addresses  loud ones  lines a second in the room  lines of four honest players that everybody heard')
    for addresses in (0, 1, 5):
        while len(loud) < 4 * addresses:
            loud.append(join(port, f'198.51.100.{len(loud) // 4}'))
        begun, next_loud, next_honest, said, before = time.monotonic(), 0, 0, [], len(honest[0].heard)

        def each(now):
            nonlocal count, next_loud, next_honest
            if now > next_loud:
                next_loud = now + 0.1
                for m in loud:
                    count += 1
                    m.command(f'spam {count}')
            if now > next_honest and now < begun + 28:
                next_honest = now + 0.75                            # one of them every three seconds
                count += 1
                said.append(f'honest {count}')
                honest[len(said) % 4].command(said[-1])
        run(honest + loud, 30, each)
        heard = honest[0].heard[before:]
        results[addresses] = sum(line in heard for line in said), len(said), len(heard) / 30
        print(f'{addresses:9}  {len(loud):9}  {results[addresses][2]:26.1f}  {results[addresses][0]} of {results[addresses][1]}', flush=True)

    # The allowance belongs to the address: coming back under the same one does not fill it up.
    loud.pop(0).s.close()
    time.sleep(0.2)
    m, before, due = join(port, '198.51.100.0'), len(honest[0].heard), 0

    def as_often_as_a_miner_may(now):                               # ten times; every try costs, so trying more often hides a full allowance
        nonlocal due
        if now > due:
            due = now + 0.85
            m.command('again')
    run(honest + [m], 8, as_often_as_a_miner_may)
    again = honest[0].heard[before:].count('again')

    # Four people in one home: two lines each to begin with, then one every seven and a half seconds each.
    home, said, begun = [join(port, '192.0.2.7') for _ in range(4)], [], time.monotonic()
    plan = [(begun + i * 0.3 + k * 1.2, i) for i in range(4) for k in range(2)] + [(begun + 8 + i * 1.7 + k * 7.5, i) for i in range(4) for k in range(7)]
    plan.sort()

    def talk(now):
        while plan and now > plan[0][0]:
            _, i = plan.pop(0)
            said.append(f'home {len(said)}')
            home[i].command(said[-1])
    run(honest + home, 62, talk)
    at_home = sum(line in honest[0].heard for line in said)
    print(f'coming back after a flood: {again} lines in 8 s. Four people in one home: {at_home} of {len(said)} lines in a minute heard', flush=True)
    assert all(results[n][0] == results[n][1] for n in (0, 1)) and results[5][0] >= 0.9 * results[5][1] and results[5][2] < 6, results
    assert again <= 6 and at_home == len(said) == 36
    many_networks(port)
    print('talk allowance passed: honest players are heard among 20 loud ones from five addresses, a new connection brings nothing, a home can talk, an IPv6 /48 is one address')


def main():
    with socket.socket() as s:
        s.bind(('127.0.0.1', 0))
        port = s.getsockname()[1]
    with tempfile.TemporaryDirectory(prefix='ta-') as folder:
        server = start([SERVER, '--port', port, '--html', ROOT / 'build/Delve.html', '--save', f'{folder}/world.marshal', '--trust-cf-ip',
                                   '--limit', '1000', '--global-ws-rate', '40', '--peaceful'], env=ENV, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            for _ in range(100):
                try:
                    socket.create_connection(('127.0.0.1', port), 1).close()
                    break
                except OSError:
                    assert server.poll() is None, 'the server did not start'
                    time.sleep(0.05)
            measure(port)
        finally:
            server.terminate()
            server.wait(20)


if __name__ == '__main__':
    main()
