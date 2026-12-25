"""A stand-in for TypeSafe's API on this machine, for tests of talk-filter.

    fake = Fake(); fake.url; fake.mode = 'slow'; fake.requests      # list of the texts it was asked about

It answers by the text: "p=0.65" somewhere in it makes the likeliest yes 0.65, and anything else is harmless.
"attack=0.45 crude=0.42" gives single questions their own.
fake.mode changes how it answers, see answer(). As a program, to try things by hand: python tests/fake_jev.py [MODE]
"""
import json
import re
import socket
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

KEY = 'not-a-real-key-0123456789'
PROBE = 'hello'         # what the program asks by itself, to find out whether anybody is there
QUESTIONS = ['hate', 'crude', 'attack', 'harm', 'private', 'advert', 'stranger']


class Fake:
    def __init__(self, port=0):
        self.mode, self.requests, self.connections, self.bad, self.open = 'normal', [], 0, [], set()
        self.release = threading.Event()        # ends every "never"
        fake = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = 'HTTP/1.1'
            disable_nagle_algorithm = True

            def setup(self):
                super().setup()
                fake.connections += 1
                fake.open.add(self.connection)

            def finish(self):
                fake.open.discard(self.connection)
                super().finish()

            def log_message(self, *_):
                pass

            def do_POST(self):
                body = self.rfile.read(int(self.headers['Content-Length']))
                fake.check(self.path, self.headers, body)
                try:
                    fake.answer(self, json.loads(body)['state']['line'])
                except OSError:
                    self.close_connection = True

        class Server(ThreadingHTTPServer):
            request_queue_size = 128
            daemon_threads = True

            def handle_error(self, *_):
                pass

        self.server = Server(('127.0.0.1', port), Handler)
        self.url = f'http://127.0.0.1:{self.server.server_port}/v1/systemone'
        threading.Thread(target=self.server.serve_forever, args=(0.05,), daemon=True).start()

    def check(self, path, headers, body):
        """What must be in a request, and nothing else."""
        r = json.loads(body)
        ok = (path == '/v1/systemone' and headers['Authorization'] == 'Bearer ' + KEY and headers['Content-Type'] == 'application/json' and set(r) == {'model', 'state', 'questions'}
              and r['model'] == 'jev-1.16.0' and set(r['state']) == {'about', 'line'} and list(r['questions']) == QUESTIONS
              and all(set(q) == {'type', 'instructions', 'criteria'} and q['type'] == 'noul' and set(q['criteria']) == {'true', 'false'} for q in r['questions'].values())
              and set(headers) <= {'Host', 'Accept', 'Authorization', 'Content-Type', 'Content-Length'})
        if not ok:
            self.bad.append((dict(headers), r))
        self.requests.append(r['state']['line'])

    def decision(self, text, crude=None):
        p = re.search(r'p=([0-9.]+)', text)
        answers = {q: dict(type='noul', noul=0.004) for q in QUESTIONS}
        answers['crude']['noul'] = float(p[1]) if p else 0.02
        for q, value in re.findall(r'([a-z]+)=([0-9.]+)', text):
            if q in answers:
                answers[q]['noul'] = float(value)
        return dict(model='jev-1.16.0', answers=answers, usage=dict(input_tokens=800, output_tokens=90))

    def answer(self, h, text):
        mode = self.mode(text) if callable(self.mode) else self.mode
        code, later, good = 200, '', json.dumps(self.decision(text))
        body = good
        if mode.startswith('wait '):
            time.sleep(float(mode[5:]))
        elif mode == 'never':
            self.release.wait(60)
            h.close_connection = True
            return
        elif mode == 'drip':                    # a byte now and then
            h.send_response(200)
            h.send_header('Content-Length', str(len(body)))
            h.end_headers()
            for c in body:
                h.wfile.write(c.encode())
                h.wfile.flush()
                time.sleep(0.05)
            return
        elif mode.startswith('error '):         # "error 500", "error 429 60" with a retry-after
            code, _, later = mode[6:].partition(' ')
            code, body = int(code), json.dumps(dict(detail='Not this one: ' + text))
        elif mode == 'hang up':
            h.connection.shutdown(socket.SHUT_RDWR)
            h.close_connection = True
            return
        elif mode == 'half':
            h.send_response(200)
            h.send_header('Content-Length', str(len(body)))
            h.end_headers()
            h.wfile.write(body[:len(body) // 2].encode())
            h.wfile.flush()
            h.connection.shutdown(socket.SHUT_RDWR)
            h.close_connection = True
            return
        elif mode == 'huge':
            body = good[:-1] + ', "more": "' + 'x' * 5_000_000 + '"}'
        elif mode == 'html':
            body = '<html>Sign in to this hotel</html>'
        elif mode == 'broken':
            body = good[:-2]
        elif mode == 'missing':
            body = json.dumps(dict(answers={q: a for q, a in self.decision(text)['answers'].items() if q != 'harm'}))
        elif mode.startswith('value '):         # "value NaN"
            body = good.replace('"noul": 0.02', '"noul": ' + mode[6:])
        h.send_response(code)
        h.send_header('Content-Type', 'application/json')
        if later:
            h.send_header('Retry-After', later)
        h.send_header('Content-Length', str(len(body)))
        h.end_headers()
        h.wfile.write(body.encode())

    def close(self):
        """From now on nobody is there."""
        self.release.set()
        self.server.shutdown()
        self.server.server_close()
        for connection in list(self.open):
            try:
                connection.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass


if __name__ == '__main__':
    f = Fake()
    f.mode = sys.argv[1] if len(sys.argv) > 1 else 'normal'
    print(f.url, flush=True)
    threading.Event().wait()
