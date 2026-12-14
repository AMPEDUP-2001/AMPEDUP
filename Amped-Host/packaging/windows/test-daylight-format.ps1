# Exercise the schema layer independently of the outer, pinned ZIP digest.
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'daylight-zip.ps1')
function New-TestArchive($Case) {
    $payload = '{"strength":90,"warmth":40}'
    switch ($Case) {
        'bounds' { $payload = '{"strength":0,"warmth":40}' }
        'type' { $payload = '{"strength":"90","warmth":40}' }
        'extra' { $payload = '{"strength":90,"warmth":40,"material":1}' }
        'duplicateKey' { $payload = '{"strength":70,"strength":90,"warmth":40}' }
        'large' { $payload = 'a' * 4097 }
    }
    $bytes = $dayAscii.GetBytes($payload + [char]10)
    $m = [ordered]@{
        id='ampedup.alpine-daylight';schema=1;version='1.0.0'
        hostApi=[ordered]@{min=1;max=1};requires=@('daylight.v1');presets=@('high')
        files=@([ordered]@{path='presets/high.json';sha256=(Get-DayHash $bytes)})
    }
    $entry = 'alpine/presets/high.json'
    switch ($Case) {
        'schema' { $m.schema = 2 }
        'capability' { $m.requires = @('future.v2') }
        'host' { $m.hostApi.min = 2 }
        'digest' { $m.files[0].sha256 = '0' * 64 }
        'path' { $entry = 'alpine/../high.json' }
        'unsupported' { $entry = 'alpine/lighting.dll' }
        'image' { $entry = 'alpine/image.png' }
    }
    $stream = [IO.MemoryStream]::new()
    $zip = [IO.Compression.ZipArchive]::new($stream,'Create',$true)
    try {
        $manifest = $dayAscii.GetBytes((ConvertTo-Json -InputObject $m -Compress -Depth 8) + [char]10)
        foreach ($name in @('alpine/manifest.json',$entry)) {
            $data = if ($name -eq $entry) { $bytes } else { $manifest }
            $part = $zip.CreateEntry($name)
            if ($Case -eq 'link') { $part.ExternalAttributes = 40960 -shl 16 }
            $s = $part.Open()
            try { $s.Write($data,0,$data.Length) } finally { $s.Dispose() }
        }
        if ($Case -eq 'duplicate') { $null = $zip.CreateEntry($entry) }
    } finally { $zip.Dispose() }
    try { return ,$stream.ToArray() } finally { $stream.Dispose() }
}
$control = ConvertFrom-DayArchive (New-TestArchive 'valid')
if ($control.Presets.high -notmatch 'strength=090') { throw 'Invalid control' }
$bad = @{
    bounds='lighting values';type='lighting values';extra='fields';duplicateKey='canonical|duplicate'
    large='Oversized';schema='schema';capability='capability';host='host API';digest='digest'
    path='ZIP path';unsupported='ZIP path';image='ZIP path';link='ZIP links';duplicate='duplicate ZIP'
}
foreach ($case in $bad.Keys) {
    $bytes = New-TestArchive $case
    try { $null = ConvertFrom-DayArchive $bytes }
    catch {
        if ($_.Exception.Message -notmatch $bad[$case]) { throw }
        continue
    }
    throw "Accepted an invalid $case fixture."
}
"Daylight archive checks passed. One valid control and $($bad.Count) rejected inputs."
