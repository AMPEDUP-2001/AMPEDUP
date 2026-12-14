# Windows visual pack manager. The renderer reads one verified lighting snapshot.
param(
    [ValidateSet('Status','Install','Enable','Disable','Remove','Rollback','Preset','Manage','Ensure')]
    [string]$Action = 'Manage',
    [Parameter(Mandatory)][string]$Profile,
    [Parameter(Mandatory)][string]$Tools,
    [string]$Pack,
    [string]$PackDirectory,
    [string]$HostExe,
    [string]$Preset,
    [ValidateSet('lighting','slopes','full')][string]$Layers,
    [switch]$Edition,
    [switch]$Integrated,
    [switch]$Installed
)
$ErrorActionPreference = 'Stop'
if ($Installed) { $Integrated = $true }
if ($Integrated) { $Edition = $true }
. (Join-Path $PSScriptRoot 'launcher-graphics.ps1')
. (Join-Path $PSScriptRoot 'daylight-zip.ps1')
. (Join-Path $PSScriptRoot 'daylight-store.ps1')
$Profile = [IO.Path]::GetFullPath($Profile)
$baseDir = [IO.DirectoryInfo]::new([IO.Path]::GetFullPath($Tools)).Parent.FullName
if ($Installed) {
    $managedInstall = [IO.File]::Exists((Join-Path $baseDir 'recomplauncher.json'))
    $runtimeRoot = if ($managedInstall) { Join-Path $baseDir 'runtime' } else { $baseDir }
    $HostExe = Join-Path $runtimeRoot 'Amped-Host/bin/amped_recomp.exe'
    $PackDirectory = Join-Path $Tools 'visual-packs'
}
if ($Integrated -and !$HostExe) { $HostExe = Join-Path $baseDir 'bin/edition3.exe' }
if ($Edition -and !$HostExe) { $HostExe = Join-Path $baseDir 'bin/edition2.exe' }
if (!$HostExe) { $HostExe = Join-Path $baseDir 'bin/daylight1.exe' }
if (!$PackDirectory) { $PackDirectory = Join-Path $baseDir 'Daylight-Packs' }
if ($Edition -and !$Pack) { $Pack = Join-Path $PackDirectory "Alpine-Edition-$dayLatest.zip" }
if (!$Pack) { $Pack = Join-Path $PackDirectory "Alpine-Daylight-$dayLatest.zip" }
$mods = Join-Path $Profile 'mods'
$store = Join-Path $mods 'alpine-daylight'
$target = Join-Path $mods 'alpine-daylight.ampmod'
$file = Join-Path $Profile 'settings.toml'
$initial = Join-Path $Tools 'initial-settings.toml'
$reader = Join-Path $Tools 'hud_settings_reader.exe'
$key = 'graphics.alpine_daylight'
$potato = 'graphics.amped_potato_mode'

function Assert-RegularPath($Path, [bool]$Directory) {
    $item = Get-Item -Force -LiteralPath $Path -ErrorAction SilentlyContinue
    if ($item -and (($item.Attributes -band [IO.FileAttributes]::ReparsePoint) -or $item.PSIsContainer -ne $Directory)) {
        throw "Unexpected file type or link at $Path"
    }
}

function Read-DaylightData($Path) {
    $text = $dayAscii.GetString((Read-DayFile $Path 63))
    if ($Edition -and $text -cmatch '\AAMPEDUP-ALPINE/2\r?\nlighting=00[1-9]\r?\ngroups=00[137]\r?\n\z') {
        return $text.Replace([string][char]13,'')
    }
    if ($text -cnotmatch '\AAMPEDUP-DAYLIGHT/1\r?\nstrength=([0-9]{3})\r?\nwarmth=([0-9]{3})\r?\n\z' -or
        [int]$Matches[1] -lt 1 -or [int]$Matches[1] -gt 100 -or [int]$Matches[2] -gt 100) {
        throw 'Invalid or unsupported daylight pack.'
    }
    return $text.Replace([string][char]13,'')
}

function Invoke-DaylightAction($Operation, $Archive=$Pack, $Choice=$Preset, $Detail=$Layers) {
    $mutex = [Threading.Mutex]::new($false,'Local\AmpedRecompUnified')
    $held = $false
    try {
        try { $held = $mutex.WaitOne(0) } catch [Threading.AbandonedMutexException] { $held = $true }
        if (!$held -and $Operation -ne 'Status') { throw 'Close AMPEDUP! first.' }
        Assert-RegularPath $Profile $true
        Assert-RegularPath $mods $true
        Assert-RegularPath $store $true
        Assert-RegularPath $target $false
        Assert-RegularPath $file $false
        $source = if ([IO.File]::Exists($file)) { $file } else { $initial }
        $keys = @($key,$potato)
        if ($Integrated) { $keys += @('graphics.alpine_weather','graphics.alpine_detail') }
        $state = Read-GraphicsProfile $reader $source $keys
        $enabled = $state[$key].value -ceq 'true'
        $automatic = $Operation -eq 'Ensure'
        if ($automatic) {
            # Play can receive an opt-in from RecompLauncher before the first
            # desktop launch. Never replace an existing snapshot or enable it
            # implicitly on a fresh install.
            if (!$Installed -or !$enabled -or [IO.File]::Exists($target) -or
                $state[$potato].value -ceq 'true') { return }
            $Operation = 'Install'
        }
        $current = $null
        if ($Operation -notin @('Remove','Disable')) {
            try {
                Assert-DayHost $HostExe
                if ([IO.File]::Exists($target)) { $current = Get-DaySelection (Read-DaylightData $target) }
            } catch {
                if ($Operation -eq 'Status') { return "Inactive. $($_.Exception.Message)" }
                throw
            }
        }
        # Version receipts identify installed content. Never rewrite a receipt
        # or its digest just because the user changes a graphics preference.
        $requested = $current.Preset
        if ($Integrated -and $current.Version -eq '2.0.0') {
            $sky,$layer = $current.Preset.Split('@')
            $a = $state['graphics.alpine_weather'].value.Trim('"')
            $b = $state['graphics.alpine_detail'].value.Trim('"')
            if ($dayWeather.Contains($a)) { $sky=$a }
            if ($dayLayers.Contains($b)) { $layer=$b }
            $requested = "$sky@$layer"
        }
        if ($Operation -eq 'Status') {
            if (!$current) { return 'Not installed' }
            $mode = if (!$enabled) { 'Disabled' } elseif ($state[$potato].value -ceq 'true') { 'Suspended by Potato Mode' } else { 'Enabled' }
            $values = ($current.Data.Trim() -split '\n')[1..2] -join '  '
            if ($Integrated -and $current.Version -eq '2.0.0') { $values = 'profile settings' }
            return "$mode  |  $($current.Version)/$requested  |  $values  |  previous=$($current.Previous)"
        }
        if ($Operation -in @('Enable','Rollback','Preset') -and !$current) { throw 'Install Alpine Daylight first.' }
        $explicit = !!($Choice -or $Detail)
        if ($Operation -eq 'Install') {
            $release = Read-DayRelease $Archive
            if (!$Choice) {
                $Choice = if ($current -and $release.Presets.ContainsKey($requested)) { $requested } else { 'high' }
            }
        } elseif ($Operation -eq 'Rollback') {
            if ($current.Previous -eq '-') { throw 'No previous Daylight version is available.' }
            $version,$Choice = $current.Previous.Split('/')
            $release = Read-DayRelease (Get-DayVersionPath $version) $version
        } elseif ($Operation -eq 'Preset') {
            if (!$Choice) { throw 'Choose a lighting preset.' }
            $release = Read-DayRelease (Get-DayVersionPath $current.Version) $current.Version
        }
        if ($Operation -in @('Install','Rollback','Preset')) {
            if ($release.Version -eq '2.0.0' -and $Operation -ne 'Rollback') {
                $parts = $Choice.Split('@')
                if ($parts.Length -gt 2) { throw 'Invalid Alpine preset.' }
                if (!$Detail) {
                    $Detail = if ($parts.Length -eq 2) { $parts[1] }
                        elseif ($current -and $current.Version -eq '2.0.0') { $requested.Split('@')[1] }
                        else { 'full' }
                }
                $Choice = "$($parts[0])@$Detail"
            }
            [void][IO.Directory]::CreateDirectory($store)
            if (!$automatic -and !$current -and $enabled) {
                Write-GraphicsProfile $reader $file $initial $state @{$key='false'}
            }
            $Choice = $Choice.ToLowerInvariant()
            $profileOnly = $Integrated -and $release.Version -eq '2.0.0'
            if (!$release.Presets.ContainsKey($Choice)) { throw "This pack does not include $Choice." }
            # A duplicate install is also a profile operation. Keep the
            # verified installation snapshot and its rollback reference intact.
            if (!$profileOnly -or $current.Version -ne $release.Version) {
                Set-DaySelection $release $Choice $current
            }
            if ($profileOnly -and $explicit -and $Operation -ne 'Rollback') {
                $sky,$layer = $Choice.Split('@')
                Write-GraphicsProfile $reader $file $initial $state @{
                    'graphics.alpine_weather'='"' + $sky + '"'
                    'graphics.alpine_detail'='"' + $layer + '"'
                }
            }
            return
        }
        $want = $Operation -eq 'Enable'
        if ($enabled -ne $want) {
            Write-GraphicsProfile $reader $file $initial $state @{$key=$want.ToString().ToLowerInvariant()}
        }
        if ($Operation -eq 'Remove') { Remove-DayInstallation }
    } finally {
        if ($held) { $mutex.ReleaseMutex() }
        $mutex.Dispose()
    }
}

if ($Action -ne 'Manage') {
    if ($Action -ne 'Status') { Invoke-DaylightAction $Action }
    if ($Action -eq 'Ensure') { return }
    Invoke-DaylightAction 'Status'
    return
}

if ($Edition) {
    . (Join-Path $PSScriptRoot 'alpine-edition-ui.ps1')
    Show-AlpineEdition
    return
}
Add-Type -AssemblyName System.Windows.Forms
[Windows.Forms.Application]::EnableVisualStyles()
$form = [Windows.Forms.Form]::new()
$form.Text = 'AMPEDUP!   /   Visual packs'
$form.ClientSize = [Drawing.Size]::new(552,318)
$form.StartPosition = 'CenterScreen'
$form.FormBorderStyle = 'FixedDialog'
$form.MaximizeBox = $false
$form.BackColor = [Drawing.Color]::FromArgb(13,25,55)
$form.ForeColor = [Drawing.Color]::White
$form.Font = [Drawing.Font]::new('Segoe UI',10)
function Add-PackLabel($Text,$Y,$Height=26) {
    $label = [Windows.Forms.Label]::new()
    $label.SetBounds(20,$Y,514,$Height)
    $label.Text = $Text
    $form.Controls.Add($label)
    return $label
}
$title = Add-PackLabel 'ALPINE DAYLIGHT' 14 35
$title.Font = [Drawing.Font]::new('Segoe UI',17,[Drawing.FontStyle]::Bold)
$title.ForeColor = [Drawing.Color]::FromArgb(173,248,84)
$status = Add-PackLabel '' 58 45
$details = Add-PackLabel '' 91 33
$details.ForeColor = [Drawing.Color]::FromArgb(172,211,255)
$hint = Add-PackLabel 'Close the game before making changes. New installs start disabled.' 272 40
$buttons = @{}
function Update-DayForm {
    $summary = Invoke-DaylightAction 'Status'
    $status.Text = $summary
    $details.Text = ''
    $mode = $version = $choice = ''
    $prior = '-'
    if ($summary -match '^(.*?)  \|  ([^/]+)/(\w+)  \|  strength=([0-9]+)  warmth=([0-9]+)  \|  previous=(.+)$') {
        $mode,$version,$choice,$prior = $Matches[1],$Matches[2],$Matches[3],$Matches[6]
        $status.Text = "$mode     /     $version     /     " + $choice.ToUpperInvariant()
        $details.Text = 'Strength {0}%      Warmth {1}%' -f [int]$Matches[4],[int]$Matches[5]
        if ($prior -ne '-') { $details.Text += "      Previous   $prior" }
    }
    $buttons.Install.Text = if (!$mode) { 'Install' } elseif ($version -eq $dayLatest) { 'Installed' } else { 'Update' }
    $buttons.Install.Enabled = $version -ne $dayLatest
    $buttons.Enable.Enabled = $mode -eq 'Disabled'
    $buttons.Disable.Enabled = $mode -in @('Enabled','Suspended by Potato Mode')
    $buttons.Remove.Enabled = $summary -ne 'Not installed'
    $buttons.Rollback.Enabled = $prior -ne '-'
    $buttons.high.Enabled = $mode -and $choice -eq 'soft'
    $buttons.soft.Enabled = $version -eq '1.1.0' -and $choice -ne 'soft'
    foreach ($id in $buttons.Keys) {
        $buttons[$id].BackColor = if ($choice -eq $id) { [Drawing.Color]::FromArgb(173,248,84) }
            elseif (!$buttons[$id].Enabled) { [Drawing.Color]::FromArgb(148,173,207) }
            else { [Drawing.Color]::FromArgb(37,71,143) }
    }
}
foreach ($id in 'Install','Import','Rollback','Remove','high','soft','Enable','Disable') {
    $i = $buttons.Count
    $button = [Windows.Forms.Button]::new()
    $button.SetBounds((20 + ($i % 4)*130), (135 + [math]::Floor($i / 4)*58), 120,40)
    $button.Tag = $id
    $button.Text = @{Install='Install';Import='Open ZIP...';Rollback='Roll back';Remove='Remove';high='High';soft='Soft';Enable='Enable';Disable='Disable'}[$id]
    $button.FlatStyle = 'Flat'
    $button.BackColor = [Drawing.Color]::FromArgb(37,71,143)
    $button.Add_Click({
        try {
            $op = $this.Tag
            if ($op -eq 'Import') {
                $picker = [Windows.Forms.OpenFileDialog]::new()
                try {
                    $picker.Title = 'Open an Alpine Daylight release'
                    $picker.Filter = 'Alpine Daylight (*.zip)|*.zip'
                    $picker.InitialDirectory = $PackDirectory
                    if ($picker.ShowDialog($form) -ne 'OK') { return }
                    Invoke-DaylightAction 'Install' $picker.FileName
                } finally { $picker.Dispose() }
            } elseif ($op -in @('high','soft')) {
                Invoke-DaylightAction 'Preset' $null $op
            } else { Invoke-DaylightAction $op }
            Update-DayForm
        } catch { [void][Windows.Forms.MessageBox]::Show($form,$_.Exception.Message,'Alpine Daylight') }
    })
    $buttons[$id] = $button
    $form.Controls.Add($button)
}
try { Update-DayForm; [void]$form.ShowDialog() } finally { $form.Dispose() }
