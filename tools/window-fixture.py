"""Interactive host-only fake Touch for native-window acceptance.

Run after building. Emits a JSON snapshot per stdin command: snapshot, replace,
invalid, complete, fail, offline, launch, new, quit. Operate the actual window's controls with
the desktop UI. No physical Touch requests or firewall/registry changes.
"""
import json
import hashlib
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

root = Path(__file__).resolve().parents[1]
with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as route:
    route.connect(('10.0.0.2', 80))  # Route lookup sends no packet.
    host = route.getsockname()[0]
lock = threading.Lock()
sessions, commands = [], []
volume_inputs = []
remote_client = None
state, revision = 'playing', 1
offline = False
class API(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass
    def request(self):
        global state, revision, remote_client
        body = json.loads(self.rfile.read(int(self.headers.get('Content-Length', 0))) or b'{}')
        if offline:
            self.send_response(503)
            self.send_header('Content-Length', '2')
            self.end_headers()
            self.wfile.write(b'{}')
            return
        with lock:
            status = 200 if self.command == 'GET' else 202
            if self.path.endswith('/capabilities'):
                reply = dict(api_version=1, ready=True, boot_id='aabb')
            elif self.path == '/api/remote/session':
                remote_client = body['client']
                status, reply = 200, dict(ok=True, readonly=False, lease_seconds=15)
            elif self.path == '/api/remote/input':
                assert remote_client and body['client'] == remote_client and body['phase'] == 'short'
                assert body['control'] in ('volume_up', 'volume_down')
                volume_inputs.append(body)
                reply = dict(ok=True)
            else:
                if self.path == '/api/local-playback/sessions':
                    sessions.append(body)
                    state = 'playing'
                n = len(sessions) if self.path == '/api/local-playback/sessions' else int(self.path.split('/')[4].split('-')[1])
                if self.path.endswith('/commands'):
                    assert body['boot_id'] == 'aabb' and body['generation'] == n == len(sessions)
                    commands.append(body)
                    state = {'pause': 'paused', 'play': 'playing', 'stop': 'stopped'}[body['action']]
                revision += 1
                reply = dict(api_version=1, boot_id='aabb', session_id=f'aabb-{n}', generation=n,
                             revision=revision, state=state if n == len(sessions) else 'preempted',
                             position_ms=37000, terminal_reason='fixture_failure' if state == 'failed' else '')
        encoded = json.dumps(reply).encode()
        self.send_response(status)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(encoded)))
        self.end_headers()
        self.wfile.write(encoded)
    do_GET = request
    do_POST = request

server = ThreadingHTTPServer((host, 0), API)
threading.Thread(target=server.serve_forever, daemon=True).start()
temporary = tempfile.TemporaryDirectory(prefix='TouchPlay-window-')
directory = Path(temporary.name)
source = root / '.cache/taglib-2.1.1/tests/data/lame_cbr.mp3'
def track(name, title):
    path = directory / name
    # ID3v2.3 UTF-16 text fields; independent of developer/tagging tools.
    def frame(key, value):
        data = b'\x01' + value.encode('utf-16')
        return key.encode() + len(data).to_bytes(4, 'big') + b'\0\0' + data
    frames = frame('TIT2', title) + frame('TPE1', 'Björk & Friends') + frame('TALB', 'Window acceptance album')
    n = len(frames)
    size = bytes([(n >> 21) & 127, (n >> 14) & 127, (n >> 7) & 127, n & 127])
    path.write_bytes(b'ID3\x03\0\0' + size + frames + source.read_bytes())
    return path
first = track('first.mp3', 'TouchPlay window test')
second = track('Björk & 100% ^ (live) !.mp3', 'Successor — Unicode & punctuation')
bad = directory / 'broken.mp3'
bad.write_bytes(b'not audio')
base = [str(root / 'out/TouchPlay.exe'), '--device', host, '--port', str(server.server_port), '--']
processes = []
history = []
def launch(path):
    p = subprocess.Popen(base + [str(path)], creationflags=subprocess.CREATE_NO_WINDOW)
    processes.append(p)
    return p
primary = launch(first)
def snapshot():
    with lock:
        value = dict(host=host, port=server.server_port, pid=primary.pid, exit_code=primary.poll(),
                    state=state, sessions=sessions, commands=commands, volume_inputs=volume_inputs,
                    executable_sha256=hashlib.sha256((root / 'out/TouchPlay.exe').read_bytes()).hexdigest())
        value['listeners'] = []
        for session in sessions:
            from urllib.parse import urlsplit
            port = urlsplit(session['audio_url']).port
            with socket.socket() as probe:
                probe.settimeout(.2)
                value['listeners'].append(dict(port=port, open=probe.connect_ex((host, port)) == 0))
        history.append(json.loads(json.dumps(value)))
        if len(sys.argv) == 2:
            Path(sys.argv[1]).write_text(json.dumps(dict(physical_touch_accessed=False, snapshots=history), indent=2), encoding='utf-8')
        return value
try:
    print(json.dumps(snapshot()), flush=True)
    for line in sys.stdin:
        command = line.strip()
        if command in ('complete', 'fail'):
            with lock:
                state = 'completed' if command == 'complete' else 'failed'
        elif command == 'replace':
            assert launch(second).wait(timeout=10) == 0
        elif command == 'invalid':
            assert launch(bad).wait(timeout=10) == 0
        elif command == 'offline':
            offline = True
        elif command in ('launch', 'new'):
            if command == 'launch':
                assert primary.poll() is not None
            offline = False
            primary = launch(first)
        elif command == 'quit':
            break
        print(json.dumps(snapshot()), flush=True)
finally:
    for p in processes:
        if p.poll() is None:
            p.kill()
        p.wait()
    server.shutdown()
    server.server_close()
    temporary.cleanup()
