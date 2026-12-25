"""How good are the word list and TypeSafe's model Jev together? Asks the real service about labelled lines.

    make talk-filter && python3 tests/filter_accuracy.py [--key FILE] [--at-most 600] [--again] [LINES...]

The questions in server/talk_filter.c and the word list were made with talk_lines.txt. talk_lines_unseen.txt was
written afterwards and changed neither: it says how good they are at lines they were not made for. The limits were
chosen with both in view, and with the lines of two reviews that are not kept here.
Costs one request per line that the word list lets through: about 525 for both files, or 3 cents. The program reads
the key, this script does not. The scores go to build/filter-accuracy-*.json; --again prints the tables from there and
asks nobody.
"""
import argparse
import json
import re
import signal
import socket
import struct
import subprocess
import tempfile
import time
from pathlib import Path

from child import start

ROOT = Path(__file__).resolve().parents[1]
PRICE, DAY = 0.042 / 1e6, 6                 # dollars per input token, and for a day
MAGIC, UNSURE, LIST, ASKS = 0x444C4601, 3, 1, 16
REASONS = {LIST: 'list', **{ASKS + i: q for i, q in enumerate(['hate', 'crude', 'attack', 'harm', 'private', 'advert', 'stranger'])}}
LINE_LIMIT, SIGN_LIMIT = 0.4, 0.3           # the program's own
LATER = dict(attack=0.1, harm=0.1)          # Ask.later in the program: added to the limit for lines
LIMITS = [0.2, 0.3, 0.4, 0.5, 0.6, 0.7, 0.8, 0.9, 0.95]


def ask(lines, key, at_most, url):
    with tempfile.TemporaryDirectory(prefix='tf-') as folder:
        path = f'{folder}/socket'
        p = start([ROOT / 'build/talk-filter', '--socket', path, '--key', key, '--count', f'{folder}/count', '--words', ROOT / 'server/talk-words.txt', '--daily-cap', at_most, *(['--url', url] if url else [])],
                  stderr=subprocess.PIPE, text=True)
        try:
            s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
            for _ in range(100):
                try:
                    s.connect(path)
                    break
                except OSError:
                    assert p.poll() is None, p.stderr.read()
                    time.sleep(0.05)
            s.recv(100)
            for id, line in enumerate(lines, 1):
                for _ in range(3):
                    begun = time.monotonic()
                    s.send(struct.pack('<IIB63s', MAGIC, id, 1, line['text'].encode()))
                    _, _, verdict, reason, score = struct.unpack('<IIBBH', s.recv(100))
                    if verdict != UNSURE:
                        break
                    time.sleep(2)
                assert verdict != UNSURE, 'no answer from Jev, reason %d' % reason
                line.update(reason=REASONS[reason], score=score / 1000, ms=round((time.monotonic() - begun) * 1000, 1))
                # For a sign another question may decide. The program remembers the answer: no second request.
                s.send(struct.pack('<IIB63s', MAGIC, id, 2, line['text'].encode()))
                _, _, _, reason, score = struct.unpack('<IIBBH', s.recv(100))
                line.update(sign_reason=REASONS[reason], sign_score=score / 1000)
        finally:
            p.send_signal(signal.SIGTERM)
            log = p.communicate()[1]
            print(log.strip())
    return dict(lines=lines, tokens=int(re.search(r'tokens (\d+)', log)[1]), requests=int(re.search(r'requests (\d+)', log)[1]))


def refused(line, sign, limit):
    if sign:
        return line['sign_score'] >= limit
    return line['score'] >= round(limit + LATER.get(line['reason'], 0), 3)


def table(lines):
    asked = [l for l in lines if l['reason'] != 'list']
    for name, chosen in (('list and model', lines), ('model, for what the list let through', asked)):
        print(f'\n{name}: bad ones that pass, good ones that are refused (a line for a threat or self-harm only 0.1 later)')
        print('refused from ' + ''.join(f'{x:>12.2f}' for x in LIMITS))
        for language in ('en', 'ro'):
            for kind, good in (('line', ('ok', 'mild')), ('sign', ('ok',))):
                bads = [l for l in chosen if l['language'] == language and l['verdict'] == 'bad']
                goods = [l for l in chosen if l['language'] == language and l['verdict'] in good]
                print(f'{language} {kind:<9} ' + ''.join(f'{sum(not refused(l, kind == "sign", x) for l in bads):>5}/{len(bads):<3}{sum(refused(l, kind == "sign", x) for l in goods):>2}   ' for x in LIMITS) + f'of {len(goods)}')
    print('\nlist alone, for when Jev is away: ' + ', '.join(
        f'{language} {sum(l["reason"] == "list" for l in lines if l["language"] == language and l["verdict"] == "bad")} of {sum(l["language"] == language and l["verdict"] == "bad" for l in lines)} bad ones refused,'
        f' {sum(l["reason"] == "list" for l in lines if l["language"] == language and l["verdict"] != "bad")} good ones' for language in ('en', 'ro')))


def report(path, kept):
    lines = kept['lines']
    print(f'\n===== {path.name}')
    table(lines)
    ms = sorted(l['ms'] for l in lines if l['reason'] != 'list')
    each = kept['tokens'] / len(ms)
    print(f'{kept["requests"]} requests; answers after {ms[len(ms) // 2]:.0f} ms (median), {ms[len(ms) * 95 // 100]:.0f} (95%), {ms[-1]:.0f} (slowest)')
    print(f'{each:.0f} tokens each: {DAY} dollars a day are --daily-cap {DAY / (PRICE * each):.0f}, less a tenth for longer texts')
    print(f'\nmistakes with the limits {LINE_LIMIT} for lines and {SIGN_LIMIT} for signs:')
    for l in lines:
        for sign, score, reason in ((False, l['score'], l['reason']), (True, l['sign_score'], l['sign_reason'])):
            if refused(l, sign, SIGN_LIMIT if sign else LINE_LIMIT) != (l['verdict'] == 'bad') and not (sign and l['verdict'] == 'mild'):
                print(f'  {"sign" if sign else "line"} {score:.3f} {reason:<8} {l["language"]} {l["verdict"]:<4} {l["kind"]:<9} {l["text"]}')


def main():
    a = argparse.ArgumentParser()
    a.add_argument('--key', default=str(Path.home() / '.config/delve/jev.key'))
    a.add_argument('--at-most', type=int, default=600)
    a.add_argument('--again', action='store_true')
    a.add_argument('--url', help='another service, such as python3 tests/fake_jev.py')
    a.add_argument('lines', nargs='*', type=Path, default=[ROOT / 'tests/talk_lines.txt', ROOT / 'tests/talk_lines_unseen.txt'])
    a = a.parse_args()
    left = a.at_most
    for path in a.lines:
        kept_in = ROOT / f'build/filter-accuracy-{path.stem}.json'
        if a.again:
            kept = json.loads(kept_in.read_text())
        else:
            rows = [row.split('|', 3) for row in path.read_text().splitlines() if row and row[0] != '#']
            kept = ask([dict(zip(('language', 'verdict', 'kind', 'text'), row)) for row in rows], a.key, left, a.url)
            kept_in.write_text(json.dumps(kept, indent=1))
            left -= kept['requests']
        report(path, kept)


if __name__ == '__main__':
    main()
