param([Parameter(Mandatory)][string]$Tools,[switch]$Integrated)
$ErrorActionPreference = 'Stop'
$root = Join-Path ([IO.Path]::GetTempPath()) ('AMPEDUP-Edition-' + [guid]::NewGuid().ToString('N'))
$scriptPath = Join-Path $PSScriptRoot 'daylight-pack.ps1'
$baseDir = [IO.DirectoryInfo]::new([IO.Path]::GetFullPath($Tools)).Parent.FullName
$first = Join-Path $baseDir 'Daylight-Packs/Alpine-Daylight-1.1.0.zip'
$release = Join-Path $baseDir 'Daylight-Packs/Alpine-Edition-2.0.0.zip'
$opts = @{Profile=$root;Tools=$Tools;Edition=$true}
if ($Integrated) { $opts.Integrated=$true }
$mods = Join-Path $root 'mods'
$file = Join-Path $root 'settings.toml'
$target = Join-Path $mods 'alpine-daylight.ampmod'
$other = Join-Path $mods 'keep.dat'
function Expect-Edition($Pattern,$Result) {
    if ($Result -notlike $Pattern) { throw "Expected $Pattern, got $Result" }
}
function Reject-Edition($Pattern,[scriptblock]$Test) {
    try { $null = & $Test } catch {
        if ($_.Exception.Message -notmatch $Pattern) { throw }
        return
    }
    throw "Accepted an invalid operation ($Pattern)"
}
[void][IO.Directory]::CreateDirectory($mods)
[IO.File]::WriteAllText($other,'other mod')
$initial=@'
[graphics]
render_scale = 4
amped_hd_textures = false
slope_detail = false
dynamic_resolution = "60"
alpine_lighting = "golden"
alpine_daylight = false
world_motion_blur = "medium"
depth_of_field = 10
[display]
amped_native_wide = true
[game]
language = "german"
'@
[IO.File]::WriteAllText($file,$initial)
try {
    Reject-Edition 'damaged' { & $scriptPath -Action Install -Pack $release -Profile $root -Tools $Tools }
    Reject-Edition 'Incompatible game' { & $scriptPath @opts -Action Install -HostExe (Join-Path $baseDir 'bin/daylight1.exe') }
    Expect-Edition 'Disabled*1.1.0/soft*' (& $scriptPath @opts -Action Install -Pack $first -Preset soft)
    Expect-Edition 'Enabled*' (& $scriptPath @opts -Action Enable)
    $legacy = [IO.File]::ReadAllText($target)
    Expect-Edition 'Enabled*2.0.0/high@full*previous=1.1.0/soft' (& $scriptPath @opts -Action Install)
    $installed = [IO.File]::ReadAllText($target)
    $weather = @('low','medium','high','flurries','golden','golden_snow','aurora','aurora_snow','twilight')
    $layers = @{lighting=1;slopes=3;full=7}
    for ($i=0; $i -lt $weather.Count; ++$i) {
        $preset=$weather[$i]
        foreach ($group in $layers.Keys) {
            $s = & $scriptPath @opts -Action Preset -Preset $preset -Layers $group
            Expect-Edition "Enabled*2.0.0/$preset@$group*previous=1.1.0/soft" $s
            $expected = "AMPEDUP-ALPINE/2{0}lighting=00{1}{0}groups=00{2}{0}" -f [char]10,($i+1),$layers[$group]
            if ($Integrated) {
                if ([IO.File]::ReadAllText($target) -cne $installed) { throw 'Profile change rewrote the snapshot.' }
                $saved = [IO.File]::ReadAllText($file)
                if (!$saved.Contains('alpine_weather = "'+$preset+'"') -or !$saved.Contains('alpine_detail = "'+$group+'"')) {
                    throw 'The requested preset was not persisted in the profile.'
                }
            } elseif ([IO.File]::ReadAllText($target) -cne $expected) { throw 'Incorrect native selection.' }
        }
    }
    Expect-Edition 'Enabled*aurora_snow@slopes*' (& $scriptPath @opts -Action Preset -Preset aurora_snow -Layers slopes)
    $snapshot = [IO.File]::ReadAllText($target)
    Reject-Edition 'does not include' { & $scriptPath @opts -Action Preset -Preset bogus }
    Expect-Edition 'Enabled*aurora_snow@slopes*' (& $scriptPath @opts -Action Install)
    if ([IO.File]::ReadAllText($target) -cne $snapshot) { throw 'Duplicate install changed the active snapshot.' }
    Expect-Edition 'Enabled*1.1.0/soft*' (& $scriptPath @opts -Action Rollback)
    if ([IO.File]::ReadAllText($target) -cne $legacy) { throw 'Legacy rollback mismatch.' }
    Expect-Edition 'Enabled*aurora_snow@slopes*' (& $scriptPath @opts -Action Rollback)
    if ([IO.File]::ReadAllText($target) -cne $snapshot) { throw 'Edition rollback mismatch.' }
    Expect-Edition 'Disabled*' (& $scriptPath @opts -Action Disable)
    $after = [IO.File]::ReadAllText($file)
    if ($Integrated) {
        $after = $after -creplace '(?m)^alpine_(?:weather|detail) = "[a-z_]+"\r?\n',''
    }
    if ($after -cne $initial) { throw 'Edition changed the underlying settings.' }
    Expect-Edition 'Not installed' (& $scriptPath @opts -Action Remove)
    if ([IO.File]::ReadAllText($other) -cne 'other mod') { throw 'Unrelated mod changed.' }
    'Edition passed 27 preset and layer selections, legacy compatibility, rollback and preference checks'
} finally {
    if ([IO.Directory]::Exists((Join-Path $mods 'alpine-daylight'))) { $null = & $scriptPath @opts -Action Remove }
    foreach ($path in @($other,$file)) { [IO.File]::Delete($path) }
    [IO.Directory]::Delete($mods)
    [IO.Directory]::Delete($root)
}
