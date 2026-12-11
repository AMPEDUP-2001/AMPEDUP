# Inputs that change the local build must change its ID, even across versions
# where every staged file is newly timestamped and the ZIP is repacked.
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.IO.Compression.FileSystem
$root = [IO.Directory]::CreateDirectory((Join-Path ([IO.Path]::GetTempPath()) ('ampedup-build-id-' + [guid]::NewGuid().ToString('N')))).FullName
$tree = Join-Path $root 'input'
function Put([string]$Path, [string]$Text) {
    $target = Join-Path $root $Path
    [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($target))
    [IO.File]::WriteAllText($target, $Text)
}
function Identity {
    $archive = Join-Path $root 'source.zip'
    [IO.File]::Delete($archive)
    [IO.Compression.ZipFile]::CreateFromDirectory($tree, $archive)
    & (Join-Path $PSScriptRoot 'native-build-id.ps1') $root
}
try {
    $nativeInputs = @('input/Amped-Host/src/main.c','input/Amped-Host/packaging/windows/build_native_menus.py',
        'input/Amped-Host/packaging/release/visual/texture.png','windows-deps/header.h',
        'payload/Amped-Host/bin/SDL2.dll','build-from-disc.ps1','build-tool-archives.json','disc-manifest.json')
    foreach ($path in $nativeInputs) { Put $path 'original' }
    $baseline = Identity
    foreach ($path in @('input/docs/screenshots/preview.png','input/Amped-Host/toolkit/src/input/README.md',
                        'input/Amped-Host/packaging/windows/Bootstrap.cs','input/Amped-Host/packaging/windows/launch.ps1')) {
        Put $path 'launcher or documentation'
    }
    if ((Identity) -ne $baseline) { throw 'Launcher, docs or release media changed the native ID' }
    foreach ($path in $nativeInputs) {
        Put $path 'changed'
        if ((Identity) -eq $baseline) { throw "Missed build dependency: $path" }
        Put $path 'original'
    }
    if ((Identity) -ne $baseline) { throw 'Repacking identical inputs changed the native ID' }
    'Build identity checks passed for repacking, launcher, docs, media and eight native dependencies.'
} finally {
    # Private directory created above under a fresh GUID, with only test files.
    [IO.Directory]::Delete($root, $true)
}
