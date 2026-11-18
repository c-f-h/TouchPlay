"""Interactive host-only fake Touch for native-window acceptance.

Run after building. Emits a JSON snapshot per stdin command: snapshot, replace,
seekable, unknown, invalid, complete, fail, offline, launch, new, quit. Operate
the real window's controls from the desktop. No physical Touch requests or
firewall/registry changes.
"""
import json
import hashlib
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import zlib

root = Path(__file__).resolve().parents[1]
with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as route:
    route.connect(('10.0.0.2', 80))  # Route lookup sends no packet.
    host = route.getsockname()[0]
lock = threading.Lock()
sessions, commands = [], []
volume_inputs = []
remote_client = None
state, revision = 'playing', 1
position, seek_id = 0, ''
offline = False
class API(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass
    def request(self):
        global state, revision, remote_client, position, seek_id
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
                reply = dict(api_version=1, ready=True, boot_id='aabb', controls=['seek'])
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
                    position = body['track'].get('duration_ms', 0) // 3
                    seek_id = ''
                n = len(sessions) if self.path == '/api/local-playback/sessions' else int(self.path.split('/')[4].split('-')[1])
                if self.path.endswith('/commands'):
                    assert body['boot_id'] == 'aabb' and body['generation'] == n == len(sessions)
                    commands.append(body)
                    if body['action'] == 'seek':
                        assert sessions[-1]['seekable']
                        assert 0 <= body['target_ms'] < sessions[-1]['track']['duration_ms']
                        position, seek_id = body['target_ms'], body['command_id']
                    else:
                        state = {'pause': 'paused', 'play': 'playing', 'stop': 'stopped'}[body['action']]
                revision += 1
                reply = dict(api_version=1, boot_id='aabb', session_id=f'aabb-{n}', generation=n,
                             revision=revision, state=state if n == len(sessions) else 'preempted',
                             position_ms=position, terminal_reason=(
                                 'The fake Touch reported an audio playback error. '
                                 'This longer diagnostic should wrap below the playback controls.' if state == 'failed' else ''))
                if seek_id:
                    reply.update(seek_id=seek_id, seek_state='applied')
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


def flac_variant(name, with_metadata):
    # Reuse the audio frames and supply known metadata for the window checks.
    source = (root / '.cache/taglib-2.1.1/tests/data/sinewave.flac').read_bytes()
    offset = 4
    while True:
        last = source[offset] & 0x80
        offset += 4 + int.from_bytes(source[offset + 1:offset + 4], 'big')
        if last:
            break
    info = bytearray(source[8:42])
    blocks = [(0, info)]
    if with_metadata:
        comments = ['TITLE=The Quiet Between — a long title for the Mini Player',
                    'ARTIST=Aster Coast & Friends', 'ALBUM=Blue Hour — The Full Sessions']
        entries = [entry.encode() for entry in comments]
        vorbis = struct.pack('<II', 0, len(entries))
        vorbis += b''.join(struct.pack('<I', len(entry)) + entry for entry in entries)
        blocks.append((4, vorbis))
        width, height = 30, 60

        def chunk(kind, data):
            return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data))

        pixels = b''.join(b'\0' + bytes((25 + y * 2, 55 + y, 105 + y)) * width for y in range(height))
        png = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 2, 0, 0, 0))
        png += chunk(b'IDAT', zlib.compress(pixels)) + chunk(b'IEND', b'')
        picture = struct.pack('>II', 3, len(b'image/png')) + b'image/png'
        picture += struct.pack('>IIIIII', 0, width, height, 24, 0, len(png)) + png
        blocks.append((6, picture))
    else:
        # A zero STREAMINFO sample count means the duration is unspecified.
        info[13] &= 0xf0
        info[14:18] = bytes(4)
    headers = b''.join(bytes([kind | (0x80 if i == len(blocks) - 1 else 0)]) +
                       len(data).to_bytes(3, 'big') + data for i, (kind, data) in enumerate(blocks))
    path = directory / name
    path.write_bytes(b'fLaC' + headers + source[offset:])
    return path


seekable = flac_variant('portrait.flac', True)
unknown = flac_variant('Unknown duration.flac', False)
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
        elif command in ('replace', 'invalid', 'seekable', 'unknown'):
            path = dict(replace=second, invalid=bad, seekable=seekable, unknown=unknown)[command]
            assert launch(path).wait(timeout=10) == 0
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
