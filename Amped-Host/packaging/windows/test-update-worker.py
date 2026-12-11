"""Worker orchestration tests with a tiny builder fixture, never original assets.

Run without another AMPEDUP game/update process: the real named mutex is tested.
The separate installed-update smoke test exercises the actual source compiler.
"""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

source = Path(__file__).resolve().parent
output = Path(sys.argv[1]).resolve()
old_launcher = Path(sys.argv[2]).resolve()
new_launcher = Path(sys.argv[3]).resolve()
output.mkdir(parents=True, exist_ok=False)
ps = r'C:\Windows\System32\WindowsPowerShell\v1.0\powershell.exe'
env = dict(os.environ, PSModulePath=r'C:\Windows\System32\WindowsPowerShell\v1.0\Modules;C:\Program Files\WindowsPowerShell\Modules')
env.pop('RECOMPLAUNCHER', None)
passed = []


def sha(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def fixture(name, mode='success', version='0.9.0.0'):
    root = output / name / 'installed game'
    bundle = output / name / 'bundle'
    (root / 'Amped-Host/run-game').mkdir(parents=True)
    (root / 'profile/saves').mkdir(parents=True)
    (root / 'profile/custom-music/Genre').mkdir(parents=True)
    (root / '.ampedup-update-cache/tool-archives').mkdir(parents=True)
    (bundle / 'payload/Amped-Host/bin').mkdir(parents=True)
    (bundle / 'windows-deps').mkdir()
    for path in ('update.ps1', 'update-core.ps1', 'get-build-tools.ps1'):
        shutil.copyfile(source / path, bundle / path)
    shutil.copyfile(old_launcher, root / 'AMPEDUP!.exe')
    shutil.copyfile(new_launcher, bundle / 'payload/AMPEDUP!.exe')
    (root / 'Amped-Host/run-game/default.xbe').write_bytes(b'verified original fixture')
    (root / 'launch.ps1').write_text('old program')
    (bundle / 'payload/launch.ps1').write_text('new program')
    for path in ('profile/settings.toml', 'profile/saves/career.dat', 'profile/custom-music/Genre/song.wav', 'my-user-notes.txt'):
        (root / path).write_bytes(b'preserve this user file: ' + path.encode())
    before = {p: sha(root / p) for p in ('profile/settings.toml', 'profile/saves/career.dat',
                                       'profile/custom-music/Genre/song.wav', 'my-user-notes.txt', 'Amped-Host/run-game/default.xbe')}
    (bundle / 'source.zip').write_bytes(b'tiny builder fixture, not a real source package')
    (bundle / 'source-revision.txt').write_text('test fixture')
    (bundle / 'native-build-id.txt').write_text(hashlib.sha256(b'fixture native inputs').hexdigest())
    (bundle / 'download-build-tools.flag').touch()
    (root / '.ampedup-update-cache/tool-archives/fixture.zip').write_bytes(b'verified tool')
    (bundle / 'build-tool-archives.json').write_text(json.dumps([
        dict(name='fixture.zip', label='fixture', sha256=hashlib.sha256(b'verified tool').hexdigest(), url='https://invalid.example/must-not-download')]))
    original = root / 'Amped-Host/run-game/default.xbe'
    (bundle / 'disc-manifest.json').write_text(json.dumps(dict(files=[
        dict(path='default.xbe', size=original.stat().st_size, sha256=sha(original))])))
    builder = '''param([string]$Xbe,[string]$Executable,[string]$Destination,[string]$BuildLog)
$ErrorActionPreference='Stop'
[IO.File]::WriteAllText($BuildLog,'fixture builder ran')
'''
    if mode == 'build-failure':
        builder += "throw 'intentional fixture compilation failure'\n"
    else:
        builder += "[IO.File]::WriteAllBytes($Executable,[byte[]]@(77,90,1,2,3))\n"
        builder += """foreach ($name in @('Amped-Host/bin/snow-summit-visible.ahd','overrides/standard/Menus.res',
            'overrides/wide/Menus.res','overrides/Shell.res','hud-patches.json')) {
    $file = Join-Path $Destination $name
    [void][IO.Directory]::CreateDirectory((Split-Path -Parent $file))
    [IO.File]::WriteAllText($file,'generated fixture')
}
"""
    (bundle / 'build-from-disc.ps1').write_text(builder)
    if mode == 'protected-payload':
        (bundle / 'payload/profile').mkdir()
        (bundle / 'payload/profile/settings.toml').write_text('must never replace player settings')
    inputs = [dict(path=p.relative_to(bundle).as_posix(), sha256=sha(p))
              for p in sorted(bundle.rglob('*')) if p.is_file()]
    recipe = hashlib.sha256(json.dumps(inputs, sort_keys=True).encode()).hexdigest()
    (bundle / 'update-release.json').write_text(json.dumps(dict(schema=1, version=version, recipe=recipe, inputs=inputs)))
    return root, bundle, before


def run(case, expect_success, extra_env=None):
    root, bundle, before = case
    result = subprocess.run([ps, '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', str(bundle / 'update.ps1'),
                             '-InstallRoot', str(root), '-StatusFile', str(bundle / 'status.json')],
                            capture_output=True, timeout=30, env=dict(env, **(extra_env or {})))
    (bundle / 'stdout.log').write_bytes(result.stdout)
    (bundle / 'stderr.log').write_bytes(result.stderr)
    assert (result.returncode == 0) == expect_success, result.stderr.decode(errors='replace')
    for path, digest in before.items():
        assert sha(root / path) == digest, f'Player/original file changed: {path}'
    assert not (root / '.ampedup-update.json').exists(), 'No pending transaction expected after this test'
    return result


success = fixture('success')
run(success, True)
root, bundle, _ = success
assert (root / 'launch.ps1').read_text() == 'new program'
assert json.loads((root / 'ampedup-install.json').read_text(encoding='utf-8-sig'))['version'] == '0.9.0.0'
workspace = next(p for p in root.glob('.ampedup-update-*') if p.name != '.ampedup-update-cache')
assert (workspace / 'backup/launch.ps1').read_text() == 'old program'
assert not (workspace / 'build').exists() and not (workspace / 'stage').exists()
passed.append('Successful worker update preserves data, retains old program bytes and removes temporary build files')
rerun = run(success, True)
assert b'Already up to date' in rerun.stdout
passed.append('Repeated updater run skips compilation when recipe/program hashes match')
(root / 'launch.ps1').write_text('corrupted program')
assert b'Skipping compilation' in run(success, True).stdout
assert (root / 'launch.ps1').read_text() == 'new program'
passed.append('Changed owned program file is repaired on rerun')
(root / 'overrides/wide/Menus.res').unlink()
assert b'Building this release' in run(success, True).stdout
assert (root / 'overrides/wide/Menus.res').read_text() == 'generated fixture'
passed.append('Missing generated menu forces rebuild even for the same release')

for mode in ('build-failure', 'protected-payload'):
    case = fixture(mode, mode)
    run(case, False)
    assert sha(case[0] / 'AMPEDUP!.exe') == sha(old_launcher)
    assert (case[0] / 'launch.ps1').read_text() == 'old program'
    passed.append(mode + ': old working program and player data preserved')

case = fixture('managed-file')
(case[0] / 'recomplauncher.json').write_text('{}')
run(case, False)
passed.append('RecompLauncher manifest blocks standalone updates')
case = fixture('managed-environment')
run(case, False, {'RECOMPLAUNCHER': '1'})
passed.append('RECOMPLAUNCHER environment blocks standalone updates')
run(fixture('older-updater', version='0.8.0.0'), False)
passed.append('Accidental downgrade refused')
case = fixture('corrupt-bundle')
(case[1] / 'payload/launch.ps1').write_text('changed after packaging')
run(case, False)
passed.append('Changed package input rejected before any installation changes')
case = fixture('bad-original')
(case[0] / 'Amped-Host/run-game/default.xbe').write_bytes(b'unsupported disc')
case[2]['Amped-Host/run-game/default.xbe'] = sha(case[0] / 'Amped-Host/run-game/default.xbe')
run(case, False)
passed.append('Unsupported original files rejected without changing them')

# Hold the actual cross-process game mutex while invoking a real worker.
case = fixture('game-running')
lock_script = output / 'hold-lock.ps1'
lock_ready = output / 'lock-ready'
lock_script.write_text("$m=New-Object Threading.Mutex($true,'Local\\AmpedRecompUnified'); "
                       f"[IO.File]::WriteAllText('{lock_ready}','ready'); Start-Sleep -Seconds 10; $m.ReleaseMutex()")
holder = subprocess.Popen([ps, '-NoProfile', '-File', str(lock_script)], env=env)
try:
    import time
    deadline = time.monotonic() + 5
    while not lock_ready.exists() and time.monotonic() < deadline:
        time.sleep(0.05)
    assert lock_ready.exists()
    run(case, False)
    passed.append('Active game/update mutex blocks update without changing files')
finally:
    holder.wait(timeout=15)

(output / 'results.json').write_text(json.dumps(dict(passed=passed), indent=2))
for line in passed:
    print('PASS:', line)
