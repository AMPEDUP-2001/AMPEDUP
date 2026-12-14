# Run at packaging time. Hash extracted source bytes, so release versions,
# archive timestamps, compression and entry order do not affect build identity.
param([Parameter(Mandatory=$true)][string]$Bundle)
$ErrorActionPreference = 'Stop'
$Bundle = (Resolve-Path -LiteralPath $Bundle).Path.TrimEnd('\')
Add-Type -AssemblyName System.IO.Compression.FileSystem
$hashes = [Collections.Generic.SortedDictionary[string,string]]::new([StringComparer]::Ordinal)
$sha = [Security.Cryptography.SHA256]::Create()
$launcherFiles = @('Bootstrap.cs','ampedup.ico','README.txt','launch.ps1','launcher-wizard.ps1',
    'alpine-edition-ui.ps1','daylight-pack.ps1','daylight-store.ps1','daylight-zip.ps1','build-daylight.py','test-alpine-installed.ps1',
    'launcher-graphics.ps1','play-shortcuts.ps1','initial-settings.toml','package-options.json',
    'game-language.ps1','setup.ps1','setup-wizard.ps1','update.ps1','update-wizard.ps1','update-core.ps1')
try {
    $zip = [IO.Compression.ZipFile]::OpenRead((Join-Path $Bundle 'source.zip'))
    try {
        foreach ($entry in $zip.Entries) {
            $name = $entry.FullName.Replace('\','/')
            if ($name.EndsWith('/') -or $name -match '(^|/)docs/|\.md$' -or
                $name.StartsWith('media/') -or $name -eq 'recomplauncher.json') { continue }
            if ($name.StartsWith('Amped-Host/packaging/windows/') -and
                $name.Substring('Amped-Host/packaging/windows/'.Length) -in $launcherFiles) { continue }
            $stream = $entry.Open()
            try { $hashes.Add("src/$name", [BitConverter]::ToString($sha.ComputeHash($stream))) }
            finally { $stream.Dispose() }
        }
    } finally { $zip.Dispose() }
    foreach ($item in @('windows-deps','payload/Amped-Host/bin','build-from-disc.ps1',
                         'build-tool-archives.json','disc-manifest.json')) {
        foreach ($file in (Get-ChildItem -LiteralPath (Join-Path $Bundle $item) -File -Recurse)) {
            $name = $file.FullName.Substring($Bundle.Length + 1).Replace('\','/')
            $hashes.Add($name, (Get-FileHash -LiteralPath $file.FullName).Hash)
        }
    }
    $lines = foreach ($entry in $hashes.GetEnumerator()) { $entry.Key + ':' + $entry.Value }
    $bytes = [Text.Encoding]::UTF8.GetBytes(($lines -join "`n"))
    [BitConverter]::ToString($sha.ComputeHash($bytes)).Replace('-','').ToLowerInvariant()
} finally { $sha.Dispose() }
