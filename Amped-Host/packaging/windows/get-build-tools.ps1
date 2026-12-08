param([scriptblock]$ReportStatus = {})
$ErrorActionPreference = 'Stop'

$tools = Join-Path $PSScriptRoot 'tool-archives'
$online = Test-Path -LiteralPath (Join-Path $PSScriptRoot 'download-build-tools.flag') -PathType Leaf
$archives = Get-Content -LiteralPath (Join-Path $PSScriptRoot 'build-tool-archives.json') -Raw | ConvertFrom-Json
if ($online) {
    Add-Type -AssemblyName System.Net.Http
    [void][IO.Directory]::CreateDirectory($tools)
    $ProgressPreference = 'SilentlyContinue'
    [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
}

foreach ($item in $archives) {
    $archive = Join-Path $tools $item.name
    if ((Test-Path -LiteralPath $archive -PathType Leaf) -and
        (Get-FileHash -LiteralPath $archive).Hash -eq $item.sha256) {
        continue
    }
    if (-not $online) { throw "Missing or changed build tool: $($item.name)" }

    $partial = $archive + '.download'
    for ($attempt = 1; $attempt -le 3; $attempt++) {
        $message = if ($attempt -eq 1) {
            "Downloading $($item.label)..."
        } else {
            "Retrying $($item.label) download ($attempt / 3)..."
        }
        & $ReportStatus $message
        try {
            $client = [Net.Http.HttpClient]::new()
            try {
                $client.Timeout = [TimeSpan]::FromSeconds(300)
                $client.DefaultRequestHeaders.ConnectionClose = $true
                $client.DefaultRequestHeaders.UserAgent.ParseAdd('AMPEDUP-Setup/0.8.4')
                $bytes = $client.GetByteArrayAsync($item.url).GetAwaiter().GetResult()
                [IO.File]::WriteAllBytes($partial, $bytes)
            } finally {
                $client.Dispose()
                $bytes = $null
            }
            if ((Get-FileHash -LiteralPath $partial).Hash -ne $item.sha256) {
                throw "Build tool SHA-256 did not match: $($item.name)."
            }
            Move-Item -LiteralPath $partial -Destination $archive -Force
            break
        } catch {
            if ($attempt -eq 3) {
                throw "Could not download and verify $($item.label) after 3 attempts. Check your internet connection or use the all-in-one installer. $($_.Exception.Message)"
            }
            Start-Sleep -Seconds $attempt
        } finally {
            if (Test-Path -LiteralPath $partial -PathType Leaf) { Remove-Item -LiteralPath $partial }
        }
    }
}
