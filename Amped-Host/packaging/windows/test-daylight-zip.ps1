param([Parameter(Mandatory)][string]$Tools,[string]$Settings)
$ErrorActionPreference = 'Stop'
$root = Join-Path ([IO.Path]::GetTempPath()) ('AMPEDUP-Zip-' + [guid]::NewGuid().ToString('N'))
$scriptPath = Join-Path $PSScriptRoot 'daylight-pack.ps1'
$baseDir = [IO.DirectoryInfo]::new([IO.Path]::GetFullPath($Tools)).Parent.FullName
$packs = Join-Path $baseDir 'Daylight-Packs'
$first = Join-Path $packs 'Alpine-Daylight-1.0.0.zip'
$latest = Join-Path $packs 'Alpine-Daylight-1.1.0.zip'
$file = Join-Path $root 'settings.toml'
$mods = Join-Path $root 'mods'
$store = Join-Path $mods 'alpine-daylight'
$target = Join-Path $mods 'alpine-daylight.ampmod'
$other = Join-Path $mods 'keep-me.ampmod'
$saves = Join-Path $root 'saves'
$bad = Join-Path $root 'bad.zip'
$old = Join-Path $store 'v1.0.0/package.zip'
$new = Join-Path $store 'v1.1.0/package.zip'
$opts = @{Profile=$root;Tools=$Tools}
function Expect($Pattern,$Result) {
    if ($Result -notlike $Pattern) { throw "Expected $Pattern, got $Result" }
}
function Reject($Pattern,[scriptblock]$Test) {
    try { $null = & $Test } catch {
        if ($_.Exception.Message -notmatch $Pattern) { throw }
        return
    }
    throw "Accepted an invalid operation ($Pattern)"
}
function Hash-File($Name) { return (Get-FileHash -LiteralPath $Name -Algorithm SHA256).Hash }
[void][IO.Directory]::CreateDirectory($mods)
[void][IO.Directory]::CreateDirectory($saves)
$save = Join-Path $saves 'career.save'
$music = Join-Path $root 'music-folders.txt'
if (!$Settings) { $Settings = Join-Path $Tools 'initial-settings.toml' }
[IO.File]::Copy($Settings,$file)
foreach ($p in @($other,$save,$music)) { [IO.File]::WriteAllText($p,'test fixture') }
try {
    $original = [IO.File]::ReadAllText($file)
    Reject 'Incompatible game build' { & $scriptPath @opts -Action Install -HostExe (Join-Path $baseDir 'bin/lens3.exe') }
    if (Test-Path -LiteralPath $store) { throw 'Incompatible host created files.' }
    Expect 'Disabled*1.0.0/high*' (& $scriptPath @opts -Action Install -Pack $first)
    if ([IO.File]::ReadAllText($file) -cne $original) { throw 'Installation changed settings.' }
    Expect 'Enabled*1.0.0*' (& $scriptPath @opts -Action Enable)
    $prev = Hash-File $target
    $active = Hash-File $file
    $bytes = [IO.File]::ReadAllBytes($latest)
    $bytes[40] = $bytes[40] -bxor 1
    [IO.File]::WriteAllBytes($bad,$bytes)
    Reject 'damaged' { & $scriptPath @opts -Action Install -Pack $bad }
    if ((Hash-File $target) -ne $prev -or (Test-Path $new)) { throw 'Damaged update modified live release.' }
    # Hold the last destination open without delete sharing. The ZIP and receipt
    # are committed, but Windows must refuse the final atomic snapshot swap.
    $lock = [IO.File]::Open($target,'Open','Read','Read')
    try {
        Reject 'Replace' { & $scriptPath @opts -Action Install -Preset soft }
    } finally { $lock.Dispose() }
    Expect 'Enabled*1.0.0/high*previous=-' (& $scriptPath @opts -Action Status)
    if ((Hash-File $target) -ne $prev -or !(Test-Path $new)) { throw 'Activation failure corrupted the old release.' }
    [IO.File]::WriteAllText("$target.stage",'partial')
    Expect 'Enabled*1.1.0/soft*previous=1.0.0/high' (& $scriptPath @opts -Action Install -Preset soft)
    $newTime = [IO.File]::GetLastWriteTimeUtc($new)
    $soft = Hash-File $target
    if ($prev -eq $soft -or (Test-Path "$target.stage")) { throw 'Retry did not commit the new data.' }
    Expect 'Enabled*1.1.0/soft*previous=1.0.0/high' (& $scriptPath @opts -Action Install -Pack $latest)
    if ([IO.File]::GetLastWriteTimeUtc($new) -ne $newTime) { throw 'Duplicate package rewrote immutable data.' }
    # Damage only the retained version. Rollback must re-verify the cached ZIP.
    [IO.File]::WriteAllBytes($old,$bytes)
    Reject 'damaged' { & $scriptPath @opts -Action Rollback }
    if ((Hash-File $target) -ne $soft) { throw 'Bad rollback damaged active data.' }
    [IO.File]::Copy($first,$old,$true)
    Expect 'Enabled*1.0.0/high*previous=1.1.0/soft' (& $scriptPath @opts -Action Rollback)
    if ((Hash-File $target) -ne $prev) { throw 'Rollback did not restore exact data.' }
    Expect 'Enabled*1.1.0/soft*' (& $scriptPath @opts -Action Rollback)
    Expect 'Enabled*1.0.0/high*' (& $scriptPath @opts -Action Install -Pack $first)
    Expect 'Enabled*1.1.0/high*previous=1.0.0/high' (& $scriptPath @opts -Action Install)
    Expect 'Enabled*1.0.0/high*previous=1.1.0/high' (& $scriptPath @opts -Action Rollback)
    Reject 'does not include' { & $scriptPath @opts -Action Preset -Preset soft }
    if ((Hash-File $file) -ne $active) { throw 'Update changed settings.' }
    Expect 'Not installed' (& $scriptPath @opts -Action Remove)
    if ((Test-Path $target) -or (Test-Path $store)) { throw 'Uninstall left owned data.' }
    foreach ($p in @($other,$save,$music)) {
        if ([IO.File]::ReadAllText($p) -cne 'test fixture') { throw "Unrelated file changed $p" }
    }
    $after = [IO.File]::ReadAllText($file) -creplace '(?m)^alpine_daylight = false\r?\n',''
    if ($after -cne $original) { throw 'Other settings changed on uninstall.' }
    'ZIP compatibility, interrupt, retry, duplicate, rollback, downgrade, removal and profile checks passed'
} finally {
    if (Test-Path -LiteralPath $store) { $null = & $scriptPath @opts -Action Remove }
    foreach ($p in @($other,$save,$music,$file,$bad)) { [IO.File]::Delete($p) }
    foreach ($p in @($mods,$saves,$root)) { [IO.Directory]::Delete($p) }
}
