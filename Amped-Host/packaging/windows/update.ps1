param(
    [Parameter(Mandatory=$true)][string]$InstallRoot,
    [string]$StatusFile
)
$ErrorActionPreference = 'Stop'
$root = [IO.Path]::GetFullPath($InstallRoot).TrimEnd('\')
$statusPath = $StatusFile
. (Join-Path $PSScriptRoot 'update-core.ps1')
$mutex = $null
$transaction = $null
function Set-UpdateStatus([string]$Message, [int]$Percent) {
    Write-Output $Message
    if ($statusPath) { Write-UpdateJson $statusPath @{ message = $Message; percent = $Percent } }
}
try {
    if ($env:RECOMPLAUNCHER -eq '1' -or (Test-Path -LiteralPath (Join-Path $root 'recomplauncher.json'))) {
        throw 'This installation is managed by RecompLauncher. Use its Update action instead of the standalone updater.'
    }
    $launcher = Assert-UpdatePath $root 'AMPEDUP!.exe'
    if (-not (Test-Path -LiteralPath $launcher -PathType Leaf)) { throw 'Choose the existing AMPEDUP! installation folder containing AMPEDUP!.exe.' }
    $mutex = Enter-UpdateLock
    if (Get-Process -Name 'amped_recomp' -ErrorAction SilentlyContinue) { throw 'Close the running game before updating, including any game started directly from the bin folder.' }
    $null = Restore-PendingUpdate $root
    $currentVersion = [Reflection.AssemblyName]::GetAssemblyName($launcher).Version
    $release = Get-Content -LiteralPath (Join-Path $PSScriptRoot 'update-release.json') -Raw -Encoding UTF8 | ConvertFrom-Json
    if ($release.schema -ne 1 -or $release.recipe -notmatch '^[a-f0-9]{64}$') { throw 'The updater package is incomplete. Download it again from the official release.' }
    $targetVersion = [version]$release.version
    if ($currentVersion -gt $targetVersion) { throw "This updater is older than your installed version ($currentVersion). Download the latest updater." }
    Set-UpdateStatus 'Checking the update package...' 2
    foreach ($inputFile in $release.inputs) {
        if ((Get-UpdateHash (Assert-UpdatePath $PSScriptRoot $inputFile.path)) -ne $inputFile.sha256) { throw "Update package verification failed: $($inputFile.path). Download it again." }
    }
    $metadataPath = Assert-UpdatePath $root 'ampedup-install.json'
    $buildId = (Get-Content -LiteralPath (Join-Path $PSScriptRoot 'native-build-id.txt') -Raw).Trim()
    if ($buildId -notmatch '^[a-f0-9]{64}$') { throw 'Invalid native build identity in the updater.' }
    $reuse = $false
    $generated = @(Get-NativeBuildPaths)
    if (Test-Path -LiteralPath $metadataPath -PathType Leaf) {
        $installed = Get-Content -LiteralPath $metadataPath -Raw -Encoding UTF8 | ConvertFrom-Json
        if ($installed.schema -eq 1) { $reuse = Test-NativeBuildReceipt $root $installed.native $buildId }
        if ($reuse -and $installed.recipe -eq $release.recipe -and $installed.version -eq $release.version) {
            $unchanged = $true
            foreach ($file in $release.inputs) {
                if (-not $file.path.StartsWith('payload/')) { continue }
                $relative = $file.path.Substring(8)
                Assert-UpdateOwnedPath $relative
                if ($relative -notin $generated -and (Get-UpdateHash (Assert-UpdatePath $root $relative)) -ne $file.sha256) { $unchanged = $false; break }
            }
            if ($unchanged) { Set-UpdateStatus 'Already up to date. No files were changed.' 100; exit 0 }
        }
    }
    Set-UpdateStatus 'Verifying your installed game files. Your ISO is not needed...' 5
    $disc = Get-Content -LiteralPath (Join-Path $PSScriptRoot 'disc-manifest.json') -Raw -Encoding UTF8 | ConvertFrom-Json
    $count = 0
    foreach ($file in $disc.files) {
        $path = Assert-UpdatePath $root ('Amped-Host/run-game/' + $file.path)
        if (-not (Test-Path -LiteralPath $path -PathType Leaf) -or (Get-Item -LiteralPath $path).Length -ne $file.size -or
            (Get-UpdateHash $path) -ne $file.sha256) { throw "The installed original file $($file.path) is missing or changed. Repair the installation using your supported disc image. Your saves and settings have not been changed." }
        $count++
        if ($count % 50 -eq 0) { Set-UpdateStatus "Verifying original game files ($count / $($disc.files.Count))..." (5 + [int](20 * $count / $disc.files.Count)) }
    }
    $transaction = '.ampedup-update-' + [Guid]::NewGuid().ToString('N')
    $workspace = Assert-UpdatePath $root $transaction
    $stage = Assert-UpdatePath $root ($transaction + '/stage')
    $build = Assert-UpdatePath $root ($transaction + '/build')
    [void][IO.Directory]::CreateDirectory($stage)
    Copy-Item -Path (Join-Path $PSScriptRoot 'payload/*') -Destination $stage -Recurse
    if ($reuse) {
        Set-UpdateStatus 'Verified installed game build. Skipping compilation and build-tool downloads.' 40
        $native = $installed.native
        # The generated HUD manifest supersedes the template in the payload.
        foreach ($relative in $generated) {
            $template = Assert-UpdatePath $stage $relative
            if (Test-Path -LiteralPath $template -PathType Leaf) { [IO.File]::Delete($template) }
        }
    } else {
        [void][IO.Directory]::CreateDirectory($build)
        foreach ($name in @('source.zip', 'source-revision.txt', 'build-from-disc.ps1', 'get-build-tools.ps1', 'build-tool-archives.json', 'download-build-tools.flag', 'windows-deps')) {
            Copy-Item -LiteralPath (Join-Path $PSScriptRoot $name) -Destination $build -Recurse
        }
        $cache = Assert-UpdatePath $root '.ampedup-update-cache/tool-archives'
        Set-UpdateStatus 'Preparing verified build tools (downloaded once, then reused)...' 28
        & (Join-Path $build 'get-build-tools.ps1') -CacheRoot $cache -ReportStatus { param($message) Set-UpdateStatus $message 30 }
        Set-UpdateStatus 'Building this release from your installed game. This may take several minutes...' 40
        & (Join-Path $build 'build-from-disc.ps1') -Xbe (Join-Path $root 'Amped-Host/run-game/default.xbe') `
            -Executable (Join-Path $stage 'Amped-Host/bin/amped_recomp.exe') -Destination $stage -BuildLog (Join-Path $workspace 'build.log')
        if (-not (Test-Path -LiteralPath (Join-Path $stage 'Amped-Host/bin/amped_recomp.exe') -PathType Leaf)) { throw 'The new game executable was not produced. The working version has not been changed.' }
        $native = Get-NativeBuildReceipt $stage $buildId
    }
    $programFiles = @(Get-ChildItem -LiteralPath $stage -Recurse -File | Sort-Object FullName | ForEach-Object {
        $relative = $_.FullName.Substring($stage.Length + 1).Replace('\','/')
        Assert-UpdateOwnedPath $relative
        @{ path = $relative; sha256 = Get-UpdateHash $_.FullName }
    })
    if ($reuse) { $programFiles += @($native.files) }
    Write-UpdateJson (Join-Path $stage 'ampedup-install.json') @{ schema = 1; version = $release.version; recipe = $release.recipe; files = $programFiles; native = $native }
    Set-UpdateStatus 'Installing the verified update. Keeping a rollback copy of changed program files...' 90
    $journal = New-UpdateJournal $root $transaction
    Install-UpdateFiles $root $journal
    Set-UpdateStatus "Update complete. AMPEDUP! $($targetVersion.ToString(3)) is ready. Saves, settings and music were kept." 100
} catch {
    $message = $_.Exception.Message
    if ($mutex -and (Test-Path -LiteralPath (Join-Path $root '.ampedup-update.json') -PathType Leaf)) {
        try { $message += ' ' + (Restore-PendingUpdate $root) }
        catch { $message += ' Recovery needs attention: ' + $_.Exception.Message + ' Run the launcher or this updater again. Keep the update backup.' }
    }
    if ($statusPath) { Write-UpdateJson $statusPath @{ message = $message; percent = 0; failed = $true } }
    Write-Error $message
    exit 1
} finally {
    if ($transaction) {
        # Only remove generated source/tool workspaces belonging to this run.
        # Backups and build.log remain available for recovery and diagnosis.
        Clear-UpdateWorkspace $root $transaction
    }
    if ($mutex) { $mutex.ReleaseMutex(); $mutex.Dispose() }
}
