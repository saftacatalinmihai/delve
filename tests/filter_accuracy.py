"""How good are the word list and Google's model together? Asks the real service about tests/talk_lines.txt.

    make talk-filter && python3 tests/filter_accuracy.py [--key FILE] [--lines FILE] [--at-most 500] [--again]

The questions in server/talk_filter.c and the word list were made with talk_lines.txt. talk_lines_unseen.txt was
written afterwards and changed neither: it says how good they are at lines they were not made for. The limits
were set with both in view.
Costs one request per line that the word list lets through: about 350, or 4 cents. The program reads the key,
this script does not. The scores go to build/filter-accuracy.json; --again prints the table from there and asks nobody.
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

ROOT = Path(__file__).resolve().parents[1]
KEPT = ROOT / 'build/filter-accuracy.json'
MAGIC, UNSURE, LIST, GOOGLE, ASKS = 0x444C4601, 3, 1, 2, 16
REASONS = {LIST: 'list', GOOGLE: 'google', **{ASKS + i: q for i, q in enumerate(['hate', 'crude', 'attack', 'harm', 'private', 'advert'])}}
LINE_LIMIT, SIGN_LIMIT = 0.6, 0.3           # the program's own
LIMITS = [0.2, 0.3, 0.4, 0.5, 0.6, 0.7, 0.8, 0.9, 0.95]


def ask(lines, key, at_most):
    with tempfile.TemporaryDirectory(prefix='tf-') as folder:
        path = f'{folder}/socket'
        p = subprocess.Popen([ROOT / 'build/talk-filter', '--socket', path, '--key', key, '--count', f'{folder}/count', '--words', ROOT / 'server/talk-words.txt', '--daily-cap', str(at_most)],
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
                    start = time.monotonic()
                    s.send(struct.pack('<IIB63s', MAGIC, id, 1, line['text'].encode()))
                    _, _, verdict, reason, score = struct.unpack('<IIBBH', s.recv(100))
                    if verdict != UNSURE:
                        break
                    time.sleep(2)
                assert verdict != UNSURE, 'no answer from Google, reason %d' % reason
                line.update(reason=REASONS[reason], score=score / 1000, ms=round((time.monotonic() - start) * 1000, 1))
        finally:
            p.send_signal(signal.SIGTERM)
            log = p.communicate()[1]
            print(log.strip())
    return dict(lines=lines, tokens=int(re.search(r'tokens (\d+)', log)[1]), requests=int(re.search(r'requests (\d+)', log)[1]))


def table(lines):
    asked = [l for l in lines if l['reason'] != 'list']
    for name, chosen in (('list and model', lines), ('model, for what the list let through', asked)):
        print(f'\n{name}: bad ones that pass, good ones that are refused')
        print('refused from ' + ''.join(f'{x:>12.2f}' for x in LIMITS))
        for language in ('en', 'ro'):
            for kind, good in (('line', ('ok', 'mild')), ('sign', ('ok',))):
                bads = [l['score'] for l in chosen if l['language'] == language and l['verdict'] == 'bad']
                goods = [l['score'] for l in chosen if l['language'] == language and l['verdict'] in good]
                print(f'{language} {kind:<9} ' + ''.join(f'{sum(s < x for s in bads):>5}/{len(bads):<3}{sum(s >= x for s in goods):>2}   ' for x in LIMITS) + f'of {len(goods)}')
    print('\nlist alone, for when Google is away: ' + ', '.join(
        f'{language} {sum(l["reason"] == "list" for l in lines if l["language"] == language and l["verdict"] == "bad")} of {sum(l["language"] == language and l["verdict"] == "bad" for l in lines)} bad ones refused,'
        f' {sum(l["reason"] == "list" for l in lines if l["language"] == language and l["verdict"] != "bad")} good ones' for language in ('en', 'ro')))


def main():
    a = argparse.ArgumentParser()
    a.add_argument('--key', default=str(Path.home() / '.config/delve/gemini.key'))
    a.add_argument('--lines', default=str(ROOT / 'tests/talk_lines.txt'))
    a.add_argument('--at-most', type=int, default=500)
    a.add_argument('--again', action='store_true')
    a = a.parse_args()
    if a.again:
        kept = json.loads(KEPT.read_text())
    else:
        rows = [row.split('|', 3) for row in Path(a.lines).read_text().splitlines() if row and row[0] != '#']
        kept = ask([dict(zip(('language', 'verdict', 'kind', 'text'), row)) for row in rows], a.key, a.at_most)
        KEPT.write_text(json.dumps(kept, indent=1))
    lines = kept['lines']
    table(lines)
    ms = sorted(l['ms'] for l in lines if l['reason'] in REASONS.values() and l['reason'] not in ('list', 'google'))
    print(f'{kept["requests"]} requests, {kept["tokens"] / max(1, len(ms)):.0f} tokens each (Google reports none for a text its own filter blocks); answers after {ms[len(ms) // 2]:.0f} ms (median), {ms[len(ms) * 95 // 100]:.0f} (95%), {ms[-1]:.0f} (slowest)')
    print(f'\nmistakes with the limits {LINE_LIMIT} for lines and {SIGN_LIMIT} for signs (a bad line that passes in a bubble may still be refused on a sign):')
    for l in lines:
        wrong = l['score'] < LINE_LIMIT if l['verdict'] == 'bad' else l['score'] >= (LINE_LIMIT if l['verdict'] == 'mild' else SIGN_LIMIT)
        if wrong:
            print(f'  {l["score"]:.3f} {l["reason"]:<8} {l["language"]} {l["verdict"]:<4} {l["kind"]:<9} {l["text"]}')


if __name__ == '__main__':
    main()
