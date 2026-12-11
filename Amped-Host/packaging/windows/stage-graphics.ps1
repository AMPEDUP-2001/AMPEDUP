param(
    [Parameter(Mandatory=$true)][string]$Runtime,
    [Parameter(Mandatory=$true)][string]$SdkRoot,
    [Parameter(Mandatory=$true)][string]$VCRedist,
    [Parameter(Mandatory=$true)][string]$Payload,
    [Parameter(Mandatory=$true)][string]$Bundle,
    [switch]$IncludeHeaders
)
$ErrorActionPreference = 'Stop'
$bin = Join-Path $Payload 'Amped-Host/bin'
$notices = Join-Path $Payload 'notices'
$hashes = @{
    'ampedup_fsr3_vk.dll' = '192a74f8f942e3be04770e71d55ff2d735588e234114b2d7ac7441fca5d30822'
    'ampedup_ngx_vk.dll' = '4b9bcf179c94590b270fd83aa7ca827990051a010d165203dc8791e5b8b7d9a6'
    'nvngx_dlss.dll' = 'd00b5b0ab29c3ca101b70c3a5ecb3a01b7ef33766a3383a28a18623083e6123e'
}
foreach ($name in $hashes.Keys) {
    $source = Join-Path $Runtime $name
    if ((Get-FileHash -LiteralPath $source).Hash -ne $hashes[$name]) { throw "Unexpected graphics runtime: $name" }
    Copy-Item -LiteralPath $source -Destination $bin
}
foreach ($name in 'msvcp140.dll','vcruntime140.dll','vcruntime140_1.dll') {
    Copy-Item -LiteralPath (Join-Path $VCRedist $name) -Destination $bin
}
$streamline = Join-Path $SdkRoot 'NVIDIA-Streamline-2.14.16'
$fsr = Join-Path $SdkRoot 'AMD-FSR-2.4.0'
Copy-Item -LiteralPath (Join-Path $streamline 'license.txt') -Destination (Join-Path $notices 'Streamline-LICENSE.txt')
Copy-Item -LiteralPath (Join-Path $SdkRoot 'NVIDIA-DLSS-SR-Compatibility-3.7.20/dlss-license.txt') -Destination (Join-Path $notices 'NVIDIA-DLSS-LICENSE.txt')
Copy-Item -LiteralPath (Join-Path $fsr 'Kits/FidelityFX/docs/license.md') -Destination (Join-Path $notices 'FidelityFX-LICENSE.md')
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'FSR3-NOTICE.txt') -Destination $notices
if ($IncludeHeaders) {
    $headers = Join-Path $Bundle 'windows-deps/graphics-sdk'
    foreach ($pair in @(
        @{ source = (Join-Path $streamline 'include'); target = 'streamline/include' },
        @{ source = (Join-Path $fsr 'Kits/FidelityFX/api/include'); target = 'fsr/Kits/FidelityFX/api/include' },
        @{ source = (Join-Path $fsr 'Kits/FidelityFX/upscalers/include'); target = 'fsr/Kits/FidelityFX/upscalers/include' }
    )) {
        $dest = Join-Path $headers $pair.target
        [void][IO.Directory]::CreateDirectory((Split-Path -Parent $dest))
        Copy-Item -LiteralPath $pair.source -Destination $dest -Recurse
    }
}
