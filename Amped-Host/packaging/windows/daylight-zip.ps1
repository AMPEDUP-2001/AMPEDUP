# Only the trusted preview distribution supplies this catalog. Never take
# a digest, host build ID or install path from a companion download.
Add-Type -AssemblyName System.IO.Compression
$dayReleases = @{
    '1.0.0' = '9f9247624f3d48796764878931680935059f8d035a9026592c6c2c0e1c96ac88'
    '1.1.0' = '707ca3bdddf5825ce5824bce117fe7759bf7cc47c40fbf147dde2f9b2b855075'
}
$dayHostBuild = 'E49BEA3BB98F3287E9DD01DAF769AB8CA25D85E6A52F7C573B89A7C29E3A1AB5'
$dayLatest = '1.1.0'
$dayWeather = [ordered]@{
    low='Low'; medium='Medium'; high='High'; flurries='High + Snow'; golden='Golden Hour'
    golden_snow='Golden + Snow'; aurora='Aurora'; aurora_snow='Aurora + Snow'; twilight='Twilight'
}
$dayLayers = [ordered]@{lighting=1;slopes=3;full=7}
if ($Edition) {
    $dayReleases['2.0.0'] = '7c1000f8e860b4c85b7d66cb6e0de286b76c7e6e07fbde25fcae3bbf2feb6f41'
    $dayHostBuild = '710E4AB71668599005C8CC405BAAE9EC863E8893C3E99574AB0EE92673B5F773'
    $dayLatest = '2.0.0'
    if ($Integrated) { $dayHostBuild = 'ADF4F34ACAE17088F7EBB14F744C4549CA75FA9F1C1A41C3C774DE31A3A99B20' }
}
$dayAscii = [Text.Encoding]::ASCII

function Assert-DayHost($Exe) {
    Assert-RegularPath $Exe $false
    $expected = $dayHostBuild
    if ($Installed) {
        # Local builds are compiled from the player's disc. Match the host
        # against the local setup receipt, never a value supplied by a mod.
        if ($managedInstall) {
            $receipt = Join-Path $runtimeRoot '.ampedup-runtime-r19'
            Assert-RegularPath $receipt $false
            if (![IO.File]::Exists($receipt)) { throw 'Finish setup in RecompLauncher first.' }
            $lines = [IO.File]::ReadAllLines($receipt)
            if ($lines.Count -ne 2 -or $lines[0] -ne '19') { throw 'Unexpected runtime revision.' }
            $expected = $lines[1]
        } else {
            $receipt = Join-Path $runtimeRoot 'ampedup-install.json'
            Assert-RegularPath $receipt $false
            $installedBuild = [IO.File]::ReadAllText($receipt) | ConvertFrom-Json
            $native = @($installedBuild.native.files | Where-Object path -eq 'Amped-Host/bin/amped_recomp.exe')
            if ($native.Count -ne 1) { throw 'Missing game build receipt. Run setup again.' }
            $expected = $native[0].sha256
        }
        if ($expected -notmatch '^[a-f0-9]{64}$') { throw 'Invalid game build receipt.' }
    }
    $build = ''
    if ([IO.File]::Exists($Exe)) {
        $inputFile = [IO.File]::OpenRead($Exe)
        $sha = [Security.Cryptography.SHA256]::Create()
        try { $build = [BitConverter]::ToString($sha.ComputeHash($inputFile)).Replace('-','') }
        finally { $inputFile.Dispose(); $sha.Dispose() }
    }
    if ($build -ne $expected) {
        if ($Installed) { throw 'Game files changed. Repair the installation before adding packs.' }
        throw 'Incompatible game build. Use the matching Alpine preview.'
    }
}

function Get-DayHash([byte[]]$Bytes) {
    $sha = [Security.Cryptography.SHA256]::Create()
    try { return [BitConverter]::ToString($sha.ComputeHash($Bytes)).Replace('-','').ToLowerInvariant() }
    finally { $sha.Dispose() }
}

function Read-DayBytes($Stream, [int]$Limit) {
    $bytes = [byte[]]::new($Limit + 1)
    $used = 0
    do {
        $count = $Stream.Read($bytes,$used,$bytes.Length-$used)
        $used += $count
        if ($used -gt $Limit) { throw 'Oversized daylight data.' }
    } while ($count)
    if (!$used) { throw 'Empty daylight data.' }
    [Array]::Resize([ref]$bytes,$used)
    return ,$bytes
}

function Read-DayFile($Path, $Limit) {
    Assert-RegularPath $Path $false
    $s = [IO.File]::OpenRead($Path)
    try { return ,(Read-DayBytes $s $Limit) } finally { $s.Dispose() }
}

function ConvertFrom-DayJson([byte[]]$Bytes) {
    # Flat, canonical ASCII JSON. Reject alternate interpretations, including
    # duplicate properties, comments, coercions and deeply nested payloads.
    $text = $dayAscii.GetString($Bytes)
    if ($text -cmatch '[^ -~\n]' -or $text -cmatch '[?\\]' -or
        ([regex]::Matches($text,'[\{\[]')).Count -gt 20) { throw 'Invalid daylight JSON.' }
    $value = ConvertFrom-Json -InputObject $text -ErrorAction Stop
    if (((ConvertTo-Json -InputObject $value -Depth 8 -Compress) + [char]10) -cne $text) {
        throw 'Daylight JSON is not canonical.'
    }
    return $value
}

function Assert-DayKeys($Object,[string[]]$Names) {
    $keys = @($Object.PSObject.Properties.Name)
    if ($keys.Count -ne $Names.Count) { throw 'Unexpected daylight fields.' }
    foreach ($name in $Names) {
        if ($name -cnotin $keys) { throw "Missing field $name." }
    }
}

function Test-DayInteger($Value,$Min,$Max) {
    return (($Value -is [int] -or $Value -is [long]) -and $Value -ge $Min -and $Value -le $Max)
}

function ConvertFrom-DayArchive([byte[]]$Bytes) {
    $stream = [IO.MemoryStream]::new($Bytes,$false)
    $archive = $null
    try {
        $archive = [IO.Compression.ZipArchive]::new($stream,[IO.Compression.ZipArchiveMode]::Read)
        $parts = @{}
        if ($archive.Entries.Count -lt 2 -or $archive.Entries.Count -gt 10) { throw 'Unexpected ZIP entry count.' }
        foreach ($entry in $archive.Entries) {
            $name = $entry.FullName
            if ($name -cnotmatch '\Aalpine/(manifest\.json|presets/[a-z_]{1,16}\.json)\z' -or
                $parts.ContainsKey($name)) { throw 'Invalid or duplicate ZIP path.' }
            $type = ($entry.ExternalAttributes -shr 16) -band 61440
            if ($type -notin @(0,32768) -or ($entry.ExternalAttributes -band 1040)) { throw 'ZIP links and directories are forbidden.' }
            if ($entry.Length -gt 4096) { throw 'Oversized ZIP entry.' }
            $src = $entry.Open()
            try { $parts[$name] = Read-DayBytes $src 4096 } finally { $src.Dispose() }
            if ($parts[$name].Length -ne $entry.Length) { throw 'Invalid ZIP entry length.' }
        }
    } finally {
        if ($archive) { $archive.Dispose() }
        $stream.Dispose()
    }
    $m = ConvertFrom-DayJson $parts['alpine/manifest.json']
    Assert-DayKeys $m @('id','schema','version','hostApi','requires','presets','files')
    Assert-DayKeys $m.hostApi @('min','max')
    $v2 = $m.version -ceq '2.0.0'
    $schema = if ($v2) { 2 } else { 1 }
    $required = if ($v2) { @('weather.v2','slopes.v2','materials.v2') } else { 'daylight.v1' }
    if ($m.id -isnot [string] -or $m.id -cne 'ampedup.alpine-daylight' -or !(Test-DayInteger $m.schema $schema $schema) -or
        $m.version -isnot [string] -or !$dayReleases.ContainsKey($m.version)) { throw 'Unsupported pack ID, version or schema.' }
    if (!(Test-DayInteger $m.hostApi.min 1 $schema) -or !(Test-DayInteger $m.hostApi.max $schema 999) -or
        $m.requires -isnot [array] -or $m.requires.Count -ne @($required).Count) {
        throw 'Unsupported host API or required capability.'
    }
    for ($i=0; $i -lt $m.requires.Count; $i++) {
        if ($m.requires[$i] -isnot [string] -or $m.requires[$i] -cne @($required)[$i]) { throw 'Unsupported required capability.' }
    }
    if ($v2 -and $m.files.Count -ne $dayWeather.Count) { throw 'Incomplete Alpine preset inventory.' }
    if ($m.files -isnot [array] -or $m.presets -isnot [array] -or $m.files.Count -ne $parts.Count-1 -or
        $m.presets.Count -ne $m.files.Count -or $m.presets[0] -cne 'high') { throw 'Invalid preset inventory.' }
    $presets = @{}
    $names = if ($v2) { @($dayWeather.Keys) } else { @('high','soft') }
    $seen = @{}
    for ($i=0; $i -lt $m.files.Count; $i++) {
        $item = $m.files[$i]
        $id = $m.presets[$i]
        Assert-DayKeys $item @('path','sha256')
        if ($id -isnot [string] -or $id -cnotin $names -or $seen.ContainsKey($id) -or
            $item.path -isnot [string] -or $item.sha256 -isnot [string] -or
            $item.path -cne "presets/$id.json" -or !$parts.ContainsKey("alpine/presets/$id.json")) {
            throw 'Invalid preset path.'
        }
        $payload = $parts["alpine/presets/$id.json"]
        if ($item.sha256 -cne (Get-DayHash $payload)) { throw 'Preset digest mismatch.' }
        $values = ConvertFrom-DayJson $payload
        $seen[$id] = $true
        if ($v2) {
            Assert-DayKeys $values @('lighting','groups')
            $level = [array]::IndexOf($names,$id) + 1
            if (!(Test-DayInteger $values.lighting $level $level) -or $values.groups -isnot [array] -or
                $values.groups.Count -ne $dayLayers.Count) { throw 'Invalid Alpine preset.' }
            $g = 0
            foreach ($layer in $dayLayers.Keys) {
                $bits = $values.groups[$g++]
                if (!(Test-DayInteger $bits $dayLayers[$layer] $dayLayers[$layer])) { throw 'Unknown Alpine layer.' }
                $presets["$id@$layer"] = ("AMPEDUP-ALPINE/2{0}lighting={1:000}{0}groups={2:000}{0}" -f [char]10,$values.lighting,$bits)
            }
            continue
        }
        Assert-DayKeys $values @('strength','warmth')
        if (!(Test-DayInteger $values.strength 1 100) -or !(Test-DayInteger $values.warmth 0 100)) {
            throw 'Invalid lighting values.'
        }
        $presets[$id] = ("AMPEDUP-DAYLIGHT/1{0}strength={1:000}{0}warmth={2:000}{0}" -f [char]10,$values.strength,$values.warmth)
    }
    return [pscustomobject]@{Version=$m.version; Presets=$presets; Bytes=$Bytes}
}

function Read-DayRelease($Path, [string]$Expected) {
    # Verify the exact bytes which are parsed. Never extract paths from a ZIP.
    $bytes = Read-DayFile $Path 65536
    $hash = Get-DayHash $bytes
    if ($hash -cnotin $dayReleases.Values) { throw 'Unknown or damaged Alpine Daylight ZIP. Check the release and try again.' }
    $release = ConvertFrom-DayArchive $bytes
    if ($dayReleases[$release.Version] -cne $hash -or ($Expected -and $Expected -cne $release.Version)) {
        throw 'The package version does not match the release.'
    }
    return $release
}
