param([Parameter(Mandatory)][string]$Tools)
$ErrorActionPreference = 'Stop'
$root = Join-Path ([IO.Path]::GetTempPath()) ('AMPEDUP-Daylight-' + [guid]::NewGuid().ToString('N'))
$scriptPath = Join-Path $PSScriptRoot 'daylight-pack.ps1'
$file = Join-Path $root 'settings.toml'
$mods = Join-Path $root 'mods'
$target = Join-Path $mods 'alpine-daylight.ampmod'
$other = Join-Path $mods 'other.ampmod'
$custom = Join-Path $root 'test.ampmod'
$save = Join-Path $root 'career.test'
$sample = [IO.File]::ReadAllText((Join-Path $PSScriptRoot 'Alpine-Daylight.ampmod')).Replace([string][char]13,'')
function Check-Pack($Action, $Expected) {
    $result = & $scriptPath -Action $Action -Profile $root -Tools $Tools
    if (!$result.StartsWith($Expected)) { throw "$Action returned $result instead of $Expected" }
}
[void][IO.Directory]::CreateDirectory($root)
try {
    Check-Pack Status 'Not installed'
    [void][IO.Directory]::CreateDirectory($mods)
    [IO.File]::WriteAllText($target,$sample)
    Check-Pack Status 'Disabled  |  legacy/custom'
    Check-Pack Install 'Disabled  |  1.1.0/high'
    if (Test-Path -LiteralPath $file) { throw 'Installing changed the profile.' }
    $original = @'
[graphics]
render_scale = 4
alpine_lighting = "aurora"
alpine_daylight = false # leave this comment
amped_hd_textures = true
[game]
language = "german"
[custom]
key = "unrelated"
'@
    [IO.File]::WriteAllText($file,$original)
    [IO.File]::WriteAllText($other,'other')
    [IO.File]::WriteAllText($save,'career')
    Check-Pack Enable 'Enabled'
    $active = $original.Replace('daylight = false','daylight = true')
    if ([IO.File]::ReadAllText($file) -cne $active) { throw 'Unrelated setting changed.' }
    $hash = (Get-FileHash -LiteralPath $target).Hash
    foreach ($bad in @($sample.Replace('/1','/2'),$sample.Replace('090','000'),$sample.Replace('040','101'),
                        ($sample + 'warmth=001'),$sample.Trim(),($sample + [char]0),('x' * 8192))) {
        [IO.File]::WriteAllText($custom,$bad)
        $rejected = $false
        try { & $scriptPath -Action Install -Pack $custom -Profile $root -Tools $Tools }
        catch { $rejected = $_.Exception.Message -match 'Unknown or damaged|Oversized' }
        if (!$rejected -or (Get-FileHash -LiteralPath $target).Hash -ne $hash) { throw 'Bad update accepted.' }
    }
    $updated = & $scriptPath -Action Preset -Preset soft -Profile $root -Tools $Tools
    if ($updated -notlike 'Enabled*strength=055*warmth=015*') { throw 'Preset lost the activation or data.' }
    [IO.File]::WriteAllText($file,$active.Replace('[graphics]',('[graphics]'+[Environment]::NewLine+'amped_potato_mode = true')))
    Check-Pack Status 'Suspended'
    [IO.File]::WriteAllText($file,$active)
    Check-Pack Disable 'Disabled'
    Check-Pack Enable 'Enabled'
    [IO.File]::Delete($target)
    Check-Pack Status 'Not installed'
    Check-Pack Install 'Disabled'
    Check-Pack Enable 'Enabled'
    [IO.File]::WriteAllText($target,'bad')
    Check-Pack Status 'Inactive'
    Check-Pack Remove 'Not installed'
    Check-Pack Remove 'Not installed'
    if ([IO.File]::ReadAllText($file) -cne $original -or [IO.File]::ReadAllText($save) -cne 'career' -or
        [IO.File]::ReadAllText($other) -cne 'other') { throw 'Removal affected other data.' }
    'Daylight lifecycle, malformed updates, preference retention and removal passed'
} finally {
    if ([IO.Directory]::Exists((Join-Path $mods 'alpine-daylight'))) {
        $null = & $scriptPath -Action Remove -Profile $root -Tools $Tools
    }
    foreach ($path in @($file,$custom,$target,$other,$save)) { [IO.File]::Delete($path) }
    if ([IO.Directory]::Exists($mods)) { [IO.Directory]::Delete($mods) }
    [IO.Directory]::Delete($root)
}
