"""Host-only real-process replacement acceptance. Never contacts the physical Touch."""
import ipaddress
import json
from pathlib import Path
import shutil
import socket
import subprocess
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.request import build_opener, ProxyHandler

root = Path(__file__).resolve().parents[1]
exe = root / 'out/TouchPlay.exe'
fixture = root / '.cache/taglib-2.1.1/tests/data/lame_cbr.mp3'
# Route lookup only; UDP connect sends no packet.
with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as route:
    route.connect(('10.0.0.2', 80))
    host = route.getsockname()[0]
assert ipaddress.ip_address(host).is_private and not host.startswith('127.')
lock = threading.Lock()
sessions = []
state = 'paused'
checks = []
opener = build_opener(ProxyHandler({}))
def fetch(url):
    with opener.open(url, timeout=3) as response:
        return response.read()
def wait_for(predicate, message, timeout=12):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if predicate():
            return
        time.sleep(.05)
    raise AssertionError(message)
def identity(n):
    return dict(api_version=1, boot_id='aabb', session_id=f'aabb-{n}', generation=n,
                revision=100, state=state if n == len(sessions) else 'preempted')
class API(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass
    def handle_request(self):
        global state
        body = json.loads(self.rfile.read(int(self.headers.get('Content-Length', 0))) or b'{}')
        status = 200
        with lock:
            if self.path.endswith('/capabilities'):
                reply = dict(api_version=1, ready=True, boot_id='aabb')
            elif self.path == '/api/local-playback/sessions':
                if len(sessions) == 1:
                    assert fetch(sessions[-1]['audio_url']) == fixture.read_bytes(), 'old file unavailable before acceptance'
                    checks.append('old audio available until replacement acceptance')
                sessions.append(body)
                reply = identity(len(sessions))
                status = 202
            else:
                n = int(self.path.split('/')[4].split('-')[1])
                if self.path.endswith('/commands'):
                    assert body['generation'] == n and body['boot_id'] == 'aabb'
                    assert n == len(sessions), 'stale command after replacement'
                    if body['action'] == 'stop':
                        state = 'stopped'
                reply = identity(n)
                if self.command == 'POST':
                    status = 202
        encoded = json.dumps(reply).encode()
        self.send_response(status)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(encoded)))
        self.end_headers()
        self.wfile.write(encoded)
    do_GET = handle_request
    do_POST = handle_request
server = ThreadingHTTPServer((host, 0), API)
thread = threading.Thread(target=server.serve_forever, daemon=True)
thread.start()
base = [str(exe), '--console', '--device', host, '--port', str(server.server_port), '--']
primary = None
temporary = tempfile.TemporaryDirectory(prefix='TouchPlay-forward-')
try:
    directory = temporary.name
    directory = Path(directory)
    first = directory / 'first.mp3'
    second = directory / 'Björk & 100% ^ (live) !.mp3'
    bad = directory / 'broken.mp3'
    shutil.copyfile(fixture, first)
    shutil.copyfile(fixture, second)
    bad.write_bytes(b'not audio')
    with (directory / 'primary.log').open('w+b') as log:
        primary = subprocess.Popen(base + [str(first)], stdout=log, stderr=log, creationflags=subprocess.CREATE_NO_WINDOW)
        wait_for(lambda: len(sessions) == 1, 'first file did not start')
        first_url = sessions[0]['audio_url']
        def launch(path):
            child = subprocess.run(base + [str(path)], capture_output=True, timeout=10, creationflags=subprocess.CREATE_NO_WINDOW)
            assert child.returncode == 0, child.stderr.decode(errors='replace')
            assert b'queued' in child.stderr
        launch(bad)
        def rejected():
            log.seek(0)
            return b'Replacement rejected' in log.read()
        wait_for(rejected, 'bad replacement not validated')
        assert len(sessions) == 1 and primary.poll() is None
        assert fetch(first_url) == fixture.read_bytes()
        checks.append('invalid replacement preserves paused session and audio bytes')
        launch(second)
        wait_for(lambda: len(sessions) == 2, 'valid replacement did not start')
        second_url = sessions[-1]['audio_url']
        assert second_url != first_url and fetch(second_url) == fixture.read_bytes()
        def closed(url):
            try:
                fetch(url)
                return False
            except Exception:
                return True
        wait_for(lambda: closed(first_url), 'old listener survived accepted replacement')
        checks.append('Unicode/metacharacter launch replaces track and closes old listener')
        with lock:
            state = 'completed'
        assert primary.wait(timeout=12) == 0
        assert closed(second_url)
        checks.append('confirmed completion exits owner and closes new listener')
        # A fresh process must acquire the same per-device key after cleanup.
        with lock:
            state = 'playing'
        primary = subprocess.Popen(base + [str(first)], stdout=log, stderr=log, creationflags=subprocess.CREATE_NO_WINDOW)
        wait_for(lambda: len(sessions) == 3, 'new owner could not start after exit')
        with lock:
            state = 'completed'
        assert primary.wait(timeout=12) == 0
        checks.append('fresh owner starts after prior owner exits')
finally:
    if primary is not None and primary.poll() is None:
        primary.kill()
        primary.wait()
    server.shutdown()
    server.server_close()
    thread.join()
    temporary.cleanup()
print(json.dumps(dict(status='passed', physical_touch_accessed=False, checks=checks), indent=2))
