param([string]$OutputRoot = (Join-Path ([IO.Path]::GetTempPath()) ('AMPEDUP-UpdateTests-' + [Guid]::NewGuid().ToString('N'))))
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'update-core.ps1')
[void][IO.Directory]::CreateDirectory($OutputRoot)
$script:passed = 0
function Check([bool]$Condition, [string]$Name) {
    if (-not $Condition) { throw "FAILED: $Name" }
    $script:passed++; Write-Output "PASS: $Name"
}
function Reject([scriptblock]$Action, [string]$Name) {
    $rejected = $false
    try { & $Action | Out-Null } catch { $rejected = $true }
    Check $rejected $Name
}
function Put([string]$Root, [string]$Path, [string]$Value) {
    $file = Join-Path $Root $Path
    [void][IO.Directory]::CreateDirectory((Split-Path -Parent $file))
    [IO.File]::WriteAllText($file, $Value)
}
function Fixture([string]$Name) {
    $root = Join-Path $OutputRoot $Name
    $id = '.ampedup-update-' + [Guid]::NewGuid().ToString('N')
    Put $root 'AMPEDUP!.exe' 'old launcher'
    Put $root 'launch.ps1' 'old script'
    Put $root 'profile/saves/career.dat' 'saved career'
    Put $root 'profile/settings.toml' 'player settings'
    Put $root 'profile/music/genre/song.wav' 'custom music'
    Put $root 'Amped-Host/run-game/default.xbe' 'original disc'
    Put $root 'my-mod/notes.txt' 'unknown user file'
    Put $root 'README.txt' 'unchanged program file'
    Put $root ($id + '/stage/AMPEDUP!.exe') 'new launcher'
    Put $root ($id + '/stage/launch.ps1') 'new script'
    Put $root ($id + '/stage/tools/new.exe') 'new tool'
    Put $root ($id + '/stage/README.txt') 'unchanged program file'
    return @{ root = $root; id = $id }
}
function CheckData($Fixture) {
    foreach ($pair in @(@('profile/saves/career.dat','saved career'), @('profile/settings.toml','player settings'),
        @('profile/music/genre/song.wav','custom music'), @('Amped-Host/run-game/default.xbe','original disc'), @('my-mod/notes.txt','unknown user file'))) {
        Check (([IO.File]::ReadAllText((Join-Path $Fixture.root $pair[0]))) -eq $pair[1]) ("Player/original file preserved: " + $pair[0])
    }
}
$f = Fixture 'success'
$journal = New-UpdateJournal $f.root $f.id
Check ($journal.files.Count -eq 3) 'Unchanged program file skipped'
Check ($journal.files[0].path -eq 'AMPEDUP!.exe') 'Recovery launcher installed first'
Install-UpdateFiles $f.root $journal
Check (-not (Test-Path -LiteralPath (Join-Path $f.root '.ampedup-update.json'))) 'Completed journal retired'
Check (([IO.File]::ReadAllText((Join-Path $f.root 'launch.ps1'))) -eq 'new script') 'Updated program installed'
Check (([IO.File]::ReadAllText((Join-Path $f.root ($f.id + '/backup/launch.ps1')))) -eq 'old script') 'Previous program retained'
CheckData $f

# Simulate process/power loss immediately before/after each atomic file move.
foreach ($boundary in 0..3) {
    $f = Fixture ('interrupt-' + $boundary)
    $j = New-UpdateJournal $f.root $f.id
    for ($i = 0; $i -lt $boundary; $i++) {
        $file = $j.files[$i]
        $src = Join-Path $f.root ($f.id + '/stage/' + $file.path)
        $dst = Join-Path $f.root $file.path
        $bak = Join-Path $f.root ($f.id + '/backup/' + $file.path)
        [void][IO.Directory]::CreateDirectory((Split-Path -Parent $dst))
        [void][IO.Directory]::CreateDirectory((Split-Path -Parent $bak))
        if ($file.old_sha256) { [IO.File]::Replace($src, $dst, $bak) } else { [IO.File]::Move($src, $dst) }
    }
    $null = Restore-PendingUpdate $f.root
    Check (([IO.File]::ReadAllText((Join-Path $f.root 'AMPEDUP!.exe'))) -eq 'old launcher') "Launcher restored at interruption boundary $boundary"
    Check (([IO.File]::ReadAllText((Join-Path $f.root 'launch.ps1'))) -eq 'old script') "Program restored at interruption boundary $boundary"
    Check (-not (Test-Path -LiteralPath (Join-Path $f.root 'tools/new.exe'))) "New file removed from active install at boundary $boundary"
    Check ((Restore-PendingUpdate $f.root) -eq 'No pending update.') "Repeated recovery is safe at boundary $boundary"
    Check (-not (Test-Path -LiteralPath (Join-Path $f.root ($f.id + '/stage')))) "Recovered temporary stage removed at boundary $boundary"
    CheckData $f
}
$f = Fixture 'changed-stage'
$j = New-UpdateJournal $f.root $f.id
Put $f.root ($f.id + '/stage/launch.ps1') 'changed after verification'
Reject { Install-UpdateFiles $f.root $j } 'Changed stage detected after the launcher was replaced'
$null = Restore-PendingUpdate $f.root
Check (([IO.File]::ReadAllText((Join-Path $f.root 'AMPEDUP!.exe'))) -eq 'old launcher') 'Failed update rolled back'

$f = Fixture 'user-edit-during-recovery'
$j = New-UpdateJournal $f.root $f.id
Put $f.root 'launch.ps1' 'a newer user edit'
Reject { Restore-PendingUpdate $f.root } 'Unexpected user edit blocks recovery without overwriting it'
Check (([IO.File]::ReadAllText((Join-Path $f.root 'launch.ps1'))) -eq 'a newer user edit') 'Unexpected user edit preserved'

$f = Fixture 'committed-interruption'
$j = New-UpdateJournal $f.root $f.id
Install-UpdateFiles $f.root $j
[IO.File]::Move((Join-Path $f.root ($f.id + '/completed.json')), (Join-Path $f.root '.ampedup-update.json'))
Check ((Restore-PendingUpdate $f.root) -eq 'The completed update was verified.') 'Interrupted commit finalized instead of reverted'
Check (([IO.File]::ReadAllText((Join-Path $f.root 'launch.ps1'))) -eq 'new script') 'Committed program kept'

$f = Fixture 'cleanup-boundary'
$outside = Join-Path $OutputRoot 'keep-cleanup-target'
Put $outside 'important.txt' 'unrelated data'
$linked = Join-Path $f.root ($f.id + '/build')
$null = New-Item -ItemType Junction -Path $linked -Target $outside
Clear-UpdateWorkspace $f.root $f.id 3>$null
Check (([IO.File]::ReadAllText((Join-Path $outside 'important.txt'))) -eq 'unrelated data') 'Cleanup refuses a workspace junction and preserves its target'
Reject { Clear-UpdateWorkspace $f.root '../outside' } 'Cleanup rejects a non-transaction path'

foreach ($path in @('../outside.txt','tools/../../profile/settings.toml','C:/outside.txt','tools/a:stream','tools/a.','tools/NUL.txt','tools//a')) {
    Reject { Assert-UpdatePath $OutputRoot $path } "Unsafe path rejected: $path"
}
foreach ($path in @('profile/settings.toml','Amped-Host/run-game/default.xbe','mods/texture.ahd','recomplauncher.json')) {
    Reject { Assert-UpdateOwnedPath $path } "Protected path rejected: $path"
}
$f = Fixture 'protected-payload'
Put $f.root ($f.id + '/stage/profile/settings.toml') 'must never be installed'
Reject { New-UpdateJournal $f.root $f.id } 'Payload cannot include player settings'
Check (-not (Test-Path -LiteralPath (Join-Path $f.root '.ampedup-update.json'))) 'Rejected payload made no update journal'

$linkTarget = Join-Path $OutputRoot 'link-target'
[void][IO.Directory]::CreateDirectory($linkTarget)
$link = Join-Path $OutputRoot 'junction'
$null = New-Item -ItemType Junction -Path $link -Target $linkTarget
Reject { Assert-UpdatePath $link 'tools/test.exe' } 'Installation junction rejected'

# Use actual Windows EXE recovery to prove the helper waits for the mapped EXE
# to exit before restoring the previous launcher. No game/profile is launched.
$f = Fixture 'bootstrap-recovery'
$csc = Join-Path $env:WINDIR 'Microsoft.NET/Framework64/v4.0.30319/csc.exe'
$old = Join-Path $f.root 'AMPEDUP!.exe'
$new = Join-Path $f.root ($f.id + '/stage/AMPEDUP!.exe')
$refs = @('/nologo','/target:winexe','/platform:x64','/reference:System.Windows.Forms.dll','/reference:System.IO.Compression.dll','/reference:System.IO.Compression.FileSystem.dll')
& $csc @refs "/out:$old" (Join-Path $PSScriptRoot 'Bootstrap.cs')
Check ($LASTEXITCODE -eq 0) 'Old bootstrap compiled'
& $csc @refs "/resource:$PSScriptRoot\update-core.ps1,AMPEDUP.Recovery.ps1" "/out:$new" (Join-Path $PSScriptRoot 'Bootstrap.cs')
Check ($LASTEXITCODE -eq 0) 'Recovery-aware bootstrap compiled'
$oldHash = Get-UpdateHash $old
$j = New-UpdateJournal $f.root $f.id
$backup = Join-Path $f.root ($f.id + '/backup/AMPEDUP!.exe')
[void][IO.Directory]::CreateDirectory((Split-Path -Parent $backup))
[IO.File]::Replace($new, $old, $backup)
$process = Start-Process -FilePath $old -ArgumentList '--recover-only' -PassThru -Wait
Check ($process.ExitCode -eq 0) 'Bootstrap handed recovery to helper'
$deadline = [DateTime]::UtcNow.AddSeconds(15)
while ((Test-Path -LiteralPath (Join-Path $f.root '.ampedup-update.json')) -and [DateTime]::UtcNow -lt $deadline) { Start-Sleep -Milliseconds 100 }
Check ((Get-UpdateHash $old) -eq $oldHash) 'Helper restored the actual launcher EXE after it exited'
Check (-not (Test-Path -LiteralPath (Join-Path $f.root '.ampedup-update.json'))) 'Bootstrap recovery completed'
CheckData $f
@{ passed = $script:passed; output = $OutputRoot; timestamp = [DateTime]::UtcNow.ToString('o') } | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $OutputRoot 'results.json') -Encoding UTF8
Write-Output "$script:passed checks passed. Fixtures: $OutputRoot"
