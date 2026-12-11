param(
    [switch]$RecoverOnly,
    [string]$InstallRoot,
    [int]$ParentPid,
    [ValidateSet('none','launcher','play')][string]$ResumeMode = 'none'
)
# This file is also embedded in the launcher, so recovery does not depend on
# scripts that may have been interrupted halfway through an update.
$ErrorActionPreference = 'Stop'

function Get-UpdateHash([string]$Path) {
    if (Test-Path -LiteralPath $Path -PathType Leaf) { return (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToLowerInvariant() }
    return $null
}

# The disc builder emits these together. hud-patches.json replaces a template
# of the same name in the payload and must travel with the generated menus.
function Get-NativeBuildPaths {
    'Amped-Host/bin/amped_recomp.exe', 'Amped-Host/bin/snow-summit-visible.ahd',
    'overrides/standard/Menus.res', 'overrides/wide/Menus.res', 'overrides/Shell.res', 'hud-patches.json'
}

function Get-NativeBuildReceipt([string]$Root, [string]$BuildId) {
    if ($BuildId -notmatch '^[a-f0-9]{64}$') { throw 'Invalid native build identity.' }
    $files = foreach ($relative in Get-NativeBuildPaths) {
        $digest = Get-UpdateHash (Assert-UpdatePath $Root $relative)
        if (-not $digest) { throw "Missing native build output: $relative" }
        @{path = $relative; sha256 = $digest}
    }
    return @{ id = $BuildId; files = @($files) }
}

function Test-NativeBuildReceipt([string]$Root, $Receipt, [string]$BuildId) {
    if (-not $Receipt -or $Receipt.id -ne $BuildId) { return $false }
    $paths = @(Get-NativeBuildPaths)
    if (@($Receipt.files).Count -ne $paths.Count) { return $false }
    foreach ($relative in $paths) {
        $matchesForPath = @($Receipt.files | Where-Object path -eq $relative)
        if ($matchesForPath.Count -ne 1 -or $matchesForPath[0].sha256 -notmatch '^[a-f0-9]{64}$' -or
            (Get-UpdateHash (Assert-UpdatePath $Root $relative)) -ne $matchesForPath[0].sha256) { return $false }
    }
    return $true
}

function Assert-UpdatePath([string]$Root, [string]$Relative) {
    if (-not $Relative -or [IO.Path]::IsPathRooted($Relative) -or $Relative -match '[:*?"<>|\x00-\x1f]') {
        throw "Invalid update path: $Relative"
    }
    $parts = @($Relative -split '[\\/]')
    foreach ($part in $parts) {
        if (-not $part -or $part -in @('.', '..') -or $part -match '[. ]$' -or $part -match '^(?i:con|prn|aux|nul|com[1-9]|lpt[1-9])(\.|$)') { throw "Invalid update path: $Relative" }
    }
    $fullRoot = [IO.Path]::GetFullPath($Root).TrimEnd('\')
    $path = [IO.Path]::GetFullPath((Join-Path $fullRoot $Relative))
    if (-not $path.StartsWith($fullRoot + '\', [StringComparison]::OrdinalIgnoreCase)) { throw 'Update path escapes the installation.' }
    $ancestor = $path
    while ($ancestor) {
        if (Test-Path -LiteralPath $ancestor) {
            if ((Get-Item -LiteralPath $ancestor -Force).Attributes -band [IO.FileAttributes]::ReparsePoint) { throw "Updates cannot follow junctions or symbolic links: $ancestor" }
        }
        $parent = Split-Path -Parent $ancestor
        if ($parent -eq $ancestor) { break }
        $ancestor = $parent
    }
    return $path
}

function Assert-UpdateOwnedPath([string]$Relative) {
    $normalized = $Relative.Replace('\','/')
    $rootFiles = @('AMPEDUP!.exe', 'ampedup.ico', 'README.txt', 'launch.ps1', 'launcher-wizard.ps1',
        'game-language.ps1', 'package-options.json', 'prepare-assets.ps1', 'hud-patches.json', 'ampedup-install.json')
    if ($normalized -notin $rootFiles -and $normalized -notmatch '^(?i:tools|notices|overrides)/[^/].*$' -and
        $normalized -notmatch '^(?i:Amped-Host/bin)/[^/].*$') {
        throw "The updater cannot change player data or original game files: $Relative"
    }
}

function Write-UpdateJson([string]$Path, $Value) {
    $temporary = $Path + '.tmp-' + [Guid]::NewGuid().ToString('N')
    $bytes = [Text.Encoding]::UTF8.GetBytes(($Value | ConvertTo-Json -Depth 10))
    $stream = [IO.File]::Open($temporary, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write, [IO.FileShare]::None)
    try { $stream.Write($bytes, 0, $bytes.Length); $stream.Flush($true) } finally { $stream.Dispose() }
    if (Test-Path -LiteralPath $Path -PathType Leaf) { [IO.File]::Replace($temporary, $Path, [NullString]::Value) }
    else { [IO.File]::Move($temporary, $Path) }
}

function Enter-UpdateLock {
    $mutex = New-Object Threading.Mutex($false, 'Local\AmpedRecompUnified')
    $acquired = $false
    try { $acquired = $mutex.WaitOne(0) } catch [Threading.AbandonedMutexException] { $acquired = $true }
    if (-not $acquired) { $mutex.Dispose(); throw 'Close AMPEDUP! and any other setup or update window, then try again.' }
    return $mutex
}

function Read-UpdateJournal([string]$Root) {
    $path = Assert-UpdatePath $Root '.ampedup-update.json'
    if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { return $null }
    $journal = Get-Content -LiteralPath $path -Raw -Encoding UTF8 | ConvertFrom-Json
    if ($journal.schema -ne 1 -or $journal.transaction -notmatch '^\.ampedup-update-[0-9a-f]{32}$' -or
        $journal.phase -notin @('applying','committed') -or -not @($journal.files).Count) { throw 'The pending update record is invalid. Keep this folder and contact support.' }
    $null = Assert-UpdatePath $Root $journal.transaction
    $seen = @{}
    foreach ($file in $journal.files) {
        Assert-UpdateOwnedPath $file.path
        $null = Assert-UpdatePath $Root $file.path
        $null = Assert-UpdatePath $Root ($journal.transaction + '/backup/' + $file.path)
        $key = $file.path.Replace('\','/')
        if ($seen.ContainsKey($key) -or $file.sha256 -notmatch '^[a-f0-9]{64}$' -or
            ($file.old_sha256 -and $file.old_sha256 -notmatch '^[a-f0-9]{64}$')) { throw 'The pending update file record is invalid.' }
        $seen[$key] = $true
    }
    return $journal
}

function Complete-UpdateJournal([string]$Root, $Journal, [string]$Outcome) {
    $record = Assert-UpdatePath $Root ($Journal.transaction + '/' + $Outcome + '.json')
    [IO.File]::Move((Join-Path $Root '.ampedup-update.json'), $record)
}

function Clear-UpdateWorkspace([string]$Root, [string]$Transaction) {
    if ($Transaction -notmatch '^\.ampedup-update-[0-9a-f]{32}$') { throw 'Invalid update workspace.' }
    # Never remove the transaction itself: it holds old program bytes and logs.
    foreach ($folder in @('stage','build')) {
        try {
            $scratch = Assert-UpdatePath $Root ($Transaction + '/' + $folder)
            if (Test-Path -LiteralPath $scratch -PathType Container) {
                foreach ($entry in (Get-ChildItem -LiteralPath $scratch -Force -Recurse)) {
                    if ($entry.Attributes -band [IO.FileAttributes]::ReparsePoint) { throw 'Refusing to clean a workspace containing a link.' }
                }
                [IO.Directory]::Delete($scratch, $true)
            }
        } catch { Write-Warning "Temporary build files were kept: $($_.Exception.Message)" }
    }
}

function Restore-PendingUpdate([string]$Root) {
    $journal = Read-UpdateJournal $Root
    if (-not $journal) { return 'No pending update.' }
    if ($journal.phase -eq 'committed') {
        foreach ($file in $journal.files) {
            if ((Get-UpdateHash (Assert-UpdatePath $Root $file.path)) -ne $file.sha256) { throw "A completed update file has changed: $($file.path). No player data was changed." }
        }
        Complete-UpdateJournal $Root $journal 'completed'
        Clear-UpdateWorkspace $Root $journal.transaction
        return 'The completed update was verified.'
    }
    # Validate all recovery inputs before restoring anything. Unexpected user
    # edits are preserved and reported, rather than silently overwritten.
    $files = @($journal.files)
    [array]::Reverse($files)
    foreach ($file in $files) {
        $current = Get-UpdateHash (Assert-UpdatePath $Root $file.path)
        $backup = Get-UpdateHash (Assert-UpdatePath $Root ($journal.transaction + '/backup/' + $file.path))
        if ($current -and $current -ne $file.sha256 -and $current -ne $file.old_sha256) { throw "Recovery stopped because $($file.path) was changed outside the updater. Your files were preserved." }
        if ($file.old_sha256 -and $current -ne $file.old_sha256 -and $backup -ne $file.old_sha256) { throw "The previous copy of $($file.path) could not be verified. Keep the update backup." }
    }
    foreach ($file in $files) {
        $destination = Assert-UpdatePath $Root $file.path
        $current = Get-UpdateHash $destination
        if ($file.old_sha256) {
            if ($current -eq $file.old_sha256) { continue }
            $backup = Assert-UpdatePath $Root ($journal.transaction + '/backup/' + $file.path)
            if (Test-Path -LiteralPath $destination -PathType Leaf) { [IO.File]::Replace($backup, $destination, [NullString]::Value) }
            else { [IO.File]::Move($backup, $destination) }
        } elseif ($current) {
            $discard = Assert-UpdatePath $Root ($journal.transaction + '/discarded/' + $file.path)
            [void][IO.Directory]::CreateDirectory((Split-Path -Parent $discard))
            [IO.File]::Move($destination, $discard)
        }
    }
    Complete-UpdateJournal $Root $journal 'rolled-back'
    Clear-UpdateWorkspace $Root $journal.transaction
    return 'The previous working version was restored.'
}

function New-UpdateJournal([string]$Root, [string]$Transaction) {
    if ($Transaction -notmatch '^\.ampedup-update-[0-9a-f]{32}$') { throw 'Invalid update workspace.' }
    if (Test-Path -LiteralPath (Join-Path $Root '.ampedup-update.json')) { throw 'Recover the previous update before starting another.' }
    $stage = Assert-UpdatePath $Root ($Transaction + '/stage')
    $files = @()
    foreach ($item in (Get-ChildItem -LiteralPath $stage -Recurse -File -Force)) {
        $relative = $item.FullName.Substring($stage.Length + 1).Replace('\','/')
        Assert-UpdateOwnedPath $relative
        $source = Assert-UpdatePath $Root ($Transaction + '/stage/' + $relative)
        $destination = Assert-UpdatePath $Root $relative
        if (Test-Path -LiteralPath $destination -PathType Container) { throw "An update file is occupied by a folder: $relative" }
        $parent = Split-Path -Parent $destination
        while ($parent.Length -gt $Root.Length) {
            if (Test-Path -LiteralPath $parent -PathType Leaf) { throw "An update folder is occupied by a file: $relative" }
            $parent = Split-Path -Parent $parent
        }
        $newHash = Get-UpdateHash $source
        $oldHash = Get-UpdateHash $destination
        if ($newHash -ne $oldHash) { $files += [ordered]@{ path = $relative; sha256 = $newHash; old_sha256 = $oldHash } }
    }
    if (-not $files.Count) { throw 'There are no changed program files to install.' }
    # Install the recovery-aware bootstrap before changing any scripts/runtime.
    $files = @($files | Sort-Object @{ Expression = { if ($_.path -eq 'AMPEDUP!.exe') { 0 } else { 1 } } }, path)
    $journal = [ordered]@{ schema = 1; transaction = $Transaction; phase = 'applying'; files = $files }
    Write-UpdateJson (Join-Path $Root '.ampedup-update.json') $journal
    return Read-UpdateJournal $Root
}

function Install-UpdateFiles([string]$Root, $Journal) {
    foreach ($file in $Journal.files) {
        $source = Assert-UpdatePath $Root ($Journal.transaction + '/stage/' + $file.path)
        $destination = Assert-UpdatePath $Root $file.path
        $backup = Assert-UpdatePath $Root ($Journal.transaction + '/backup/' + $file.path)
        if ((Get-UpdateHash $source) -ne $file.sha256 -or (Get-UpdateHash $destination) -ne $file.old_sha256) { throw "A program file changed during the update: $($file.path)" }
        [void][IO.Directory]::CreateDirectory((Split-Path -Parent $destination))
        [void][IO.Directory]::CreateDirectory((Split-Path -Parent $backup))
        if ($file.old_sha256) { [IO.File]::Replace($source, $destination, $backup) }
        else { [IO.File]::Move($source, $destination) }
        if ((Get-UpdateHash $destination) -ne $file.sha256) { throw "The installed program file could not be verified: $($file.path)" }
    }
    $Journal.phase = 'committed'
    Write-UpdateJson (Join-Path $Root '.ampedup-update.json') $Journal
    Complete-UpdateJournal $Root $Journal 'completed'
}

if ($RecoverOnly) {
    $mutex = $null
    try {
        if ($ParentPid -gt 0) {
            $parent = Get-Process -Id $ParentPid -ErrorAction SilentlyContinue
            if ($parent -and -not $parent.WaitForExit(30000)) { throw 'The launcher has not closed. Try again after closing AMPEDUP!.' }
        }
        $mutex = Enter-UpdateLock
        $null = Restore-PendingUpdate ([IO.Path]::GetFullPath($InstallRoot).TrimEnd('\'))
        $mutex.ReleaseMutex(); $mutex.Dispose(); $mutex = $null
        if ($ResumeMode -ne 'none') {
            if ($ResumeMode -eq 'play') { Start-Process -FilePath (Join-Path $InstallRoot 'AMPEDUP!.exe') -ArgumentList '--play' -WorkingDirectory $InstallRoot }
            else { Start-Process -FilePath (Join-Path $InstallRoot 'AMPEDUP!.exe') -WorkingDirectory $InstallRoot }
        }
    } catch {
        if ($ResumeMode -ne 'none') {
            Add-Type -AssemblyName System.Windows.Forms
            [void][Windows.Forms.MessageBox]::Show($_.Exception.Message, 'AMPEDUP! update recovery', 'OK', 'Error')
        }
        Write-Error $_
        exit 1
    } finally {
        if ($mutex) { $mutex.ReleaseMutex(); $mutex.Dispose() }
        if ($ParentPid -gt 0 -and (Split-Path -Leaf $PSScriptRoot) -match '^AMPEDUP-Recover-[0-9a-f]{32}$') {
            # Only the single helper file created by our bootstrap is temporary.
            [IO.File]::Delete($PSCommandPath)
            if (-not (Get-ChildItem -LiteralPath $PSScriptRoot -Force)) { [IO.Directory]::Delete($PSScriptRoot) }
        }
    }
}
