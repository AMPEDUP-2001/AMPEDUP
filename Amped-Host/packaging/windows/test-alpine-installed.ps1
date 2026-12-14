param([Parameter(Mandatory)][string]$InstallRoot)
# Run against a prepared RecompLauncher or standalone installation. Only
# the private, disposable profile below is modified.
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path -LiteralPath $InstallRoot).Path
$tools = Join-Path $root 'tools'
$reader = Join-Path $tools 'hud_settings_reader.exe'
$initial = Join-Path $tools 'initial-settings.toml'
$manager = Join-Path $tools 'daylight-pack.ps1'
$manifest = Join-Path $root 'recomplauncher.json'
if (![IO.File]::Exists($manifest)) { $manifest = Join-Path $tools 'graphics-options.json' }
$data = Get-Content -Raw -Encoding UTF8 -LiteralPath $manifest | ConvertFrom-Json
$settings = @{}
foreach ($s in $data.settings) { $settings[$s.id] = $s }
if ($data.prepare.done -match 'mods|alpine' -or
    $data.folders.mods[0].path -cne '{install}/profile/mods' -or
    !($data.actions | Where-Object open -eq 'mods')) { throw 'Incorrect optional mods integration' }
. (Join-Path $tools 'launcher-graphics.ps1')
$scratch = Join-Path ([IO.Path]::GetTempPath()) ('AMPEDUP-AlpineQA-' + [guid]::NewGuid().ToString('N'))
$opts = @{ Installed=$true; Tools=$tools; Profile=$scratch }
$file = Join-Path $scratch 'settings.toml'
$snapshot = Join-Path $scratch 'mods/alpine-daylight.ampmod'
$other = Join-Path $scratch 'mods/other.txt'
function Set-LauncherChoice($id,$index) {
    $choice = $settings[$id].choices[$index].set
    $key = $choice.PSObject.Properties.Name.Replace('/','.')
    $value = $choice.PSObject.Properties.Value
    $state = Read-GraphicsProfile $reader $file @($key)
    Write-GraphicsProfile $reader $file $initial $state @{$key=$value}
    if ((Read-GraphicsProfile $reader $file @($key))[$key].value -cne $value) { throw "Setting rejected: $id/$index" }
}
function Assert-PackStatus($pattern) {
    $got = & $manager @opts -Action Status
    if ($got -cnotmatch $pattern) { throw "Expected $pattern, received $got" }
}
try {
    [void][IO.Directory]::CreateDirectory((Join-Path $scratch 'mods'))
    Copy-Item -LiteralPath $initial -Destination $file
    [IO.File]::WriteAllText($other,'keep')
    & $manager @opts -Action Ensure
    Assert-PackStatus '^Not installed$'
    Set-LauncherChoice alpine-edition 1
    Set-LauncherChoice potato-mode 1
    & $manager @opts -Action Ensure
    Assert-PackStatus '^Not installed$'
    Set-LauncherChoice potato-mode 0
    Set-LauncherChoice alpine-weather 8
    Set-LauncherChoice alpine-detail 1
    $before = (Get-FileHash -LiteralPath $file).Hash
    & $manager @opts -Action Ensure
    Assert-PackStatus '^Enabled .*2\.0\.0/twilight@slopes '
    if ((Get-FileHash -LiteralPath $file).Hash -ne $before) { throw 'Install changed preferences' }
    $stamp = [IO.File]::GetLastWriteTimeUtc($snapshot)
    foreach ($i in 0..8) {
        Set-LauncherChoice alpine-weather $i
        $sky = $settings['alpine-weather'].choices[$i].set.'graphics/alpine_weather'.Trim('"')
        foreach ($j in 0..2) {
            Set-LauncherChoice alpine-detail $j
            $detail = $settings['alpine-detail'].choices[$j].set.'graphics/alpine_detail'.Trim('"')
            Assert-PackStatus "^Enabled .*2\.0\.0/$sky@$detail "
        }
    }
    Set-LauncherChoice potato-mode 1
    Assert-PackStatus '^Suspended by Potato Mode'
    Set-LauncherChoice potato-mode 0
    Set-LauncherChoice alpine-edition 0
    & $manager @opts -Action Ensure
    Assert-PackStatus '^Disabled '
    if ([IO.File]::GetLastWriteTimeUtc($snapshot) -ne $stamp) { throw 'Preferences rewrote the snapshot' }
    & $manager @opts -Action Enable | Out-Null
    & $manager @opts -Action Remove | Out-Null
    & $manager @opts -Action Ensure
    Assert-PackStatus '^Not installed$'
    & $manager @opts -Action Install | Out-Null
    Assert-PackStatus '^Disabled .*2\.0\.0/twilight@full '
    & $manager @opts -Action Remove | Out-Null
    if ([IO.File]::ReadAllText($other) -cne 'keep') { throw 'Unrelated mod changed' }
    Write-Host 'PASS: installed manager, launcher values, 27 combinations, Potato Mode, disable, remove, reinstall'
} finally {
    if ([IO.Directory]::Exists($scratch) -and [IO.Directory]::GetParent($scratch).FullName -eq [IO.Path]::GetFullPath([IO.Path]::GetTempPath()).TrimEnd('\')) {
        Remove-Item -LiteralPath $scratch -Recurse -Force
    }
}
