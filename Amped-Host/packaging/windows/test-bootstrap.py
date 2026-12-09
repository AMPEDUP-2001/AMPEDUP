"""Exercise launcher/installer/updater routing without running the game or UI."""
import json
import os
from pathlib import Path
import subprocess
import sys
import time
import zipfile

source = Path(__file__).resolve().parent
output = Path(sys.argv[1]).resolve()
output.mkdir(parents=True, exist_ok=False)
csc = Path(os.environ['WINDIR']) / 'Microsoft.NET/Framework64/v4.0.30319/csc.exe'
env = dict(os.environ)
env.pop('RECOMPLAUNCHER', None)
passed = []


def build(root, resource=None):
    root.mkdir(exist_ok=True)
    exe = root / 'AMPEDUP!.exe'
    args = [str(csc), '/nologo', '/target:winexe', '/platform:x64',
            '/reference:System.Windows.Forms.dll', '/reference:System.IO.Compression.dll',
            '/reference:System.IO.Compression.FileSystem.dll', f'/out:{exe}']
    if resource:
        args.append(f'/resource:{resource[0]},{resource[1]}')
    subprocess.run(args + [str(source / 'Bootstrap.cs')], check=True, capture_output=True)
    return exe


def run(exe, arguments, label, expected=0, extra_env=None):
    marker = output / (label + '.json')
    result = subprocess.run([str(exe), *arguments], capture_output=True, timeout=15,
                            env=dict(env, AMPEDUP_TEST_MARKER=str(marker), **(extra_env or {})))
    assert result.returncode == expected, (label, result.returncode, result.stderr)
    if expected:
        assert not marker.exists()
        passed.append(label)
        return None
    deadline = time.monotonic() + 10
    while not marker.exists() and time.monotonic() < deadline:
        time.sleep(0.05)
    assert marker.exists(), label
    # Non-waited GUI launch path can be finishing the marker write.
    deadline = time.monotonic() + 5
    while True:
        try:
            data = json.loads(marker.read_text(encoding='utf-8-sig'))
            break
        except (json.JSONDecodeError, PermissionError):
            if time.monotonic() >= deadline:
                raise
            time.sleep(0.05)
    passed.append(label)
    return data


script = '''param([switch]$Managed,[switch]$Headless,[string]$Game,
 [string]$InstallRoot,[switch]$NonInteractive,[string]$SelfTestImage,
 [string]$SelfTestDestination,[string]$SelfTestDesktop,[switch]$SelfTestNoShortcut)
@{managed=[bool]$Managed; headless=[bool]$Headless; game=$Game; install=$InstallRoot;
 noninteractive=[bool]$NonInteractive; image=$SelfTestImage; destination=$SelfTestDestination;
 desktop=$SelfTestDesktop; noShortcut=[bool]$SelfTestNoShortcut} |
 ConvertTo-Json | Set-Content -LiteralPath $env:AMPEDUP_TEST_MARKER -Encoding UTF8
exit 0
'''
normal = output / 'normal'
exe = build(normal)
for name in ('launcher-wizard.ps1', 'launch.ps1', 'prepare-for-launcher.ps1'):
    (normal / name).write_text(script)
assert not run(exe, [], 'standalone-launcher')['managed']
assert run(exe, ['--play'], 'standalone-direct-play')['headless']
assert run(exe, [], 'managed-environment-launcher', extra_env={'RECOMPLAUNCHER': '1'})['managed']
(normal / 'recomplauncher.json').write_text('{}')
assert run(exe, ['--play'], 'managed-direct-play')['managed']
game_path = str(output / 'my game image.iso')
assert run(exe, ['--prepare', '--game', game_path], 'managed-prepare')['game'] == game_path
run(exe, ['--prepare'], 'invalid-prepare-rejected', expected=1)

for mode, resource_name in (('setup', 'AMPEDUP.Setup.zip'), ('update', 'AMPEDUP.Update.zip')):
    bundle = output / (mode + '.zip')
    with zipfile.ZipFile(bundle, 'w') as archive:
        archive.writestr(mode + '-wizard.ps1', script)
    packaged = build(output / mode, (bundle, resource_name))
    if mode == 'setup':
        args = ['-SelfTestImage', game_path, '-SelfTestDestination', str(output / 'install folder'),
                '-SelfTestDesktop', str(output / 'desktop folder'), '-SelfTestNoShortcut']
        result = run(packaged, args, 'setup-selftest-routing')
        assert result['image'] == game_path and result['noShortcut']
        run(packaged, ['--invalid'], 'invalid-setup-argument-rejected', expected=1)
    else:
        path = str(output / 'existing install')
        result = run(packaged, ['--install', path, '--noninteractive'], 'update-unattended-routing')
        assert result['install'] == path and result['noninteractive']
        result = run(packaged, ['--install', path + '\\'], 'update-trailing-backslash-quoting')
        assert result['install'].rstrip('\\') == path
        run(packaged, ['--unknown'], 'invalid-update-argument-rejected', expected=1)

failed_bundle = output / 'update-failure.zip'
with zipfile.ZipFile(failed_bundle, 'w') as archive:
    archive.writestr('update-wizard.ps1', "param([switch]$NonInteractive)\n[Console]::Error.WriteLine('intentional worker failure'); exit 7")
failed_exe = build(output / 'update-failure', (failed_bundle, 'AMPEDUP.Update.zip'))
result = subprocess.run([str(failed_exe), '--noninteractive'], capture_output=True, timeout=15, env=env)
assert result.returncode == 7 and b'intentional worker failure' in result.stderr
passed.append('Unattended worker failure preserves exit code and actionable stderr')

(output / 'results.json').write_text(json.dumps(dict(passed=passed), indent=2))
for line in passed:
    print('PASS:', line)
