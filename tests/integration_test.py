"""Runs the real proxy against a local origin server. Usage: python3 tests/integration_test.py build/proxy"""
import http.server, socket, subprocess, sys, threading, time, unittest
from collections import Counter
from concurrent.futures import ThreadPoolExecutor

BINARY = sys.argv.pop(1)
hits = Counter()


class Origin(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass

    def reply(self, body, **headers):
        self.send_response(200)
        for k, v in headers.items(): self.send_header(k.replace('_', '-'), v)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        hits[self.path] += 1
        if self.path == '/cut':
            self.send_response(200); self.send_header('Content-Length', '100'); self.end_headers()
            self.wfile.write(b'short'); return
        if self.path == '/private': return self.reply(b'p', Cache_Control='private')
        if self.path == '/slow': time.sleep(0.5)
        if self.path == '/big': return self.reply(bytes(range(256)) * 40000)
        self.reply(('body of ' + self.path).encode())

    def do_POST(self):
        self.reply(self.rfile.read(int(self.headers['Content-Length']))[::-1])


class Server(http.server.ThreadingHTTPServer):
    request_queue_size = 256


origin = Server(('127.0.0.1', 0), Origin)
threading.Thread(target=origin.serve_forever, daemon=True).start()
BASE = 'http://127.0.0.1:%d' % origin.server_port


class Running:
    def __init__(self, *args): self.args = args

    def __enter__(self):
        self.p = subprocess.Popen([BINARY, '--port', '0', *self.args], stdout=subprocess.PIPE, text=True)
        self.port = int(self.p.stdout.readline().split(':')[1].split()[0])
        return self

    def __exit__(self, *a):
        self.p.terminate()
        self.stats = self.p.communicate(timeout=20)[0]
        self.code = self.p.returncode

    def raw(self, data):
        with socket.create_connection(('127.0.0.1', self.port), timeout=20) as s:
            s.sendall(data)
            out = b''
            while part := s.recv(65536): out += part
        return out

    def get(self, path, extra=''):
        return self.raw(f'GET {BASE}{path} HTTP/1.1\r\nHost: x\r\n{extra}\r\n'.encode())


class Tests(unittest.TestCase):
    def setUp(self): hits.clear()

    def test_cache(self):
        with Running() as p:
            first, second = p.get('/a'), p.get('/a')
            self.assertTrue(first.endswith(b'body of /a'))
            self.assertEqual(first, second)
            self.assertEqual(hits['/a'], 1)
            for path, extra in (('/private', ''), ('/cut', ''), ('/b', 'Cookie: s=1\r\n')):
                p.get(path, extra); p.get(path, extra)
                self.assertEqual(hits[path], 2, path)
        self.assertEqual(p.code, 0)
        self.assertIn('hits=1 ', p.stats)

    def test_cache_off(self):
        with Running('--cache-mb', '0') as p:
            p.get('/a'); p.get('/a')
        self.assertEqual(hits['/a'], 2)

    def test_large_body_and_post(self):
        with Running() as p:
            self.assertEqual(p.get('/big').split(b'\r\n\r\n', 1)[1], bytes(range(256)) * 40000)
            body = b'abc' * 50000
            out = p.raw(f'POST {BASE}/p HTTP/1.1\r\nContent-Length: {len(body)}\r\n\r\n'.encode() + body)
            self.assertEqual(out.split(b'\r\n\r\n', 1)[1], body[::-1])

    def test_errors(self):
        with Running() as p:
            self.assertIn(b' 400 ', p.raw(b'nonsense\r\n\r\n'))
            self.assertIn(b' 403 ', p.raw(b'CONNECT 127.0.0.1:25 HTTP/1.1\r\n\r\n'))
            self.assertIn(b' 502 ', p.raw(b'GET http://127.0.0.1:1/ HTTP/1.1\r\n\r\n'))

    def test_slow_requests_run_in_parallel(self):
        with Running('--threads', '8') as p, ThreadPoolExecutor(8) as ex:
            start = time.time()
            list(ex.map(lambda i: p.get('/slow', 'Cookie: x\r\n'), range(8)))
            self.assertLess(time.time() - start, 2)  # one after another would take 4 seconds

    def test_overload_is_refused(self):
        with Running('--threads', '1', '--queue', '1') as p, ThreadPoolExecutor(8) as ex:
            out = list(ex.map(lambda i: p.get('/slow', 'Cookie: x\r\n'), range(8)))
        self.assertTrue(any(b' 503 ' in o for o in out))
        self.assertTrue(any(b' 200 ' in o for o in out))

    def test_many_clients(self):
        with Running() as p, ThreadPoolExecutor(32) as ex:
            out = list(ex.map(lambda i: (i, p.get('/%d' % (i % 50))), range(2000)))
        self.assertTrue(all(o.endswith(b'body of /%d' % (i % 50)) for i, o in out))


if __name__ == '__main__':
    unittest.main()
