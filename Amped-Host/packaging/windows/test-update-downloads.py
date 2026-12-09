"""Pinned-tool cache/download regressions; only uses a local HTTP server."""
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import threading
import time

source = Path(__file__).with_name('get-build-tools.ps1')
output = Path(sys.argv[1]).resolve()
output.mkdir(parents=True, exist_ok=False)
payload = b'AMPEDUP verified tool archive fixture'
digest = hashlib.sha256(payload).hexdigest()
calls = {}


class Handler(BaseHTTPRequestHandler):
    def do_GET(self):
        calls[self.path] = calls.get(self.path, 0) + 1
        if self.path == '/timeout':
            self.send_response(200)
            self.send_header('Content-Length', '1000')
            self.end_headers()
            self.wfile.flush()
            time.sleep(2)
            return
        good = self.path == '/good' or self.path == '/recovery' and calls[self.path] == 3
        body = payload if good else b'incomplete transfer'
        self.send_response(200)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *_):
        pass


server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
threading.Thread(target=server.serve_forever, daemon=True).start()
env = dict(os.environ, PSModulePath=r'C:\Windows\System32\WindowsPowerShell\v1.0\Modules;C:\Program Files\WindowsPowerShell\Modules')
ps = r'C:\Windows\System32\WindowsPowerShell\v1.0\powershell.exe'
passed = []


def fixture(name, mode):
    root = output / name
    root.mkdir()
    text = source.read_text(encoding='utf-8-sig')
    if mode == 'timeout':
        text = text.replace('FromSeconds(300)', 'FromSeconds(0.2)')
    (root / source.name).write_text(text)
    (root / 'download-build-tools.flag').touch()
    (root / 'build-tool-archives.json').write_text(json.dumps([
        dict(name='fixture.zip', label='fixture', sha256=digest,
             url=f'http://127.0.0.1:{server.server_port}/{mode}')]))
    return root


def run(root, cache, success=True):
    result = subprocess.run([ps, '-NoProfile', '-File', str(root / source.name), '-CacheRoot', str(cache)],
                            capture_output=True, timeout=15, env=env)
    (root / 'stdout.log').write_bytes(result.stdout)
    (root / 'stderr.log').write_bytes(result.stderr)
    assert (result.returncode == 0) == success, result.stderr.decode(errors='replace')
    assert not (root / 'tool-archives/fixture.zip.download').exists()
    return result


try:
    cache = output / 'cache'
    first = fixture('first-download', 'good')
    run(first, cache)
    assert (cache / 'fixture.zip').read_bytes() == payload and calls['/good'] == 1
    passed.append('First verified download persisted in cache')
    second = fixture('new-release-reuses-cache', 'failure')
    run(second, cache)
    assert '/failure' not in calls and (second / 'tool-archives/fixture.zip').read_bytes() == payload
    passed.append('A new bundle reused the verified cache without network requests')
    (cache / 'fixture.zip').write_bytes(b'corrupted cache')
    recovery = fixture('corrupt-cache-recovery', 'recovery')
    run(recovery, cache)
    assert calls['/recovery'] == 3 and (cache / 'fixture.zip').read_bytes() == payload
    passed.append('Corrupt cache and two corrupt transfers rejected; third verified transfer cached')
    for mode in ('failure', 'timeout'):
        root = fixture(mode, mode)
        began = time.monotonic()
        run(root, output / (mode + '-cache'), success=False)
        assert calls['/' + mode] == 3 and not (root / 'tool-archives/fixture.zip').exists()
        if mode == 'timeout':
            assert time.monotonic() - began < 8
        passed.append(mode + ': three attempts rejected; partial file removed')
    offline = fixture('offline-cache', 'failure')
    (offline / 'download-build-tools.flag').unlink()
    run(offline, cache)
    assert (offline / 'tool-archives/fixture.zip').read_bytes() == payload
    passed.append('Verified persistent cache works offline')
finally:
    server.shutdown()
    server.server_close()

(output / 'results.json').write_text(json.dumps(dict(passed=passed, requests=calls), indent=2))
for line in passed:
    print('PASS:', line)
