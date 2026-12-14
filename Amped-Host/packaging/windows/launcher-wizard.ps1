param([switch]$Managed, [string]$AlpineRoot)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Windows.Forms
Add-Type -AssemblyName System.Drawing
[Windows.Forms.Application]::EnableVisualStyles()
$form = New-Object Windows.Forms.Form
$form.Text = 'AMPEDUP!'
$form.Icon = New-Object Drawing.Icon((Join-Path $PSScriptRoot 'ampedup.ico'))
$form.StartPosition = 'CenterScreen'
$form.ClientSize = New-Object Drawing.Size(570, 315)
$form.FormBorderStyle = 'FixedDialog'
$form.MaximizeBox = $false
$form.BackColor = [Drawing.Color]::FromArgb(10, 23, 39)
$form.ForeColor = [Drawing.Color]::FromArgb(226, 242, 252)
$form.Font = New-Object Drawing.Font('Segoe UI', 10)
$title = New-Object Windows.Forms.Label
$title.Text = 'AMPEDUP!'; $title.Font = New-Object Drawing.Font('Segoe UI', 26, [Drawing.FontStyle]::Bold)
$title.ForeColor = [Drawing.Color]::FromArgb(128, 216, 241)
$title.Location = New-Object Drawing.Point(28, 20); $title.Size = New-Object Drawing.Size(510, 56)
$form.Controls.Add($title)
$subtitle = New-Object Windows.Forms.Label
$releaseVersion = if ($AlpineRoot) { 'ALPINE PREVIEW' }
    else { [Reflection.AssemblyName]::GetAssemblyName((Join-Path $PSScriptRoot 'AMPEDUP!.exe')).Version.ToString(3) }
$subtitle.Text = "FREESTYLE SNOWBOARDING  |  VERSION $releaseVersion`n`nF1 or View + Menu opens the in-game settings."
$subtitle.Location = New-Object Drawing.Point(32, 91); $subtitle.Size = New-Object Drawing.Size(500, 65)
$form.Controls.Add($subtitle)
. (Join-Path $PSScriptRoot 'game-language.ps1')
$languages = [ordered]@{
    english = 'English'; german = 'Deutsch'; french = "Fran$([char]0xE7)ais"
    italian = 'Italiano'; spanish = "Espa$([char]0xF1)ol"
}
$label = New-Object Windows.Forms.Label
$label.Text = 'Game language'
$label.AutoSize = $true
$label.Location = New-Object Drawing.Point(32, 158)
$form.Controls.Add($label)
$language = New-Object Windows.Forms.ComboBox
$language.DropDownStyle = 'DropDownList'
$language.AccessibleName = $label.Text
$language.Location = New-Object Drawing.Point(158, 154)
$language.Size = New-Object Drawing.Size(180, 28)
$language.Items.AddRange([object[]]@($languages.Values))
$codes = @($languages.Keys)
$reader = Join-Path $PSScriptRoot 'tools\hud_settings_reader.exe'
$profileFile = Join-Path $PSScriptRoot 'profile\settings.toml'
$alpineContext = $null
if ($AlpineRoot) {
    $AlpineRoot=[IO.Path]::GetFullPath($AlpineRoot)
    $tools = Join-Path $AlpineRoot 'tools'
    $reader = Join-Path $tools 'hud_settings_reader.exe'
    $previewProfile = Join-Path $AlpineRoot 'integrated-profile'
    $profileFile = Join-Path $previewProfile 'settings.toml'
    $alpineContext = @{Manager=(Join-Path $PSScriptRoot 'daylight-pack.ps1')
        Arguments=@{Integrated=$true;Profile=$previewProfile;Tools=$tools}}
} elseif (Test-Path -LiteralPath (Join-Path $PSScriptRoot 'tools/daylight-pack.ps1') -PathType Leaf) {
    $alpineContext = @{Manager=(Join-Path $PSScriptRoot 'tools/daylight-pack.ps1')
        Arguments=@{Installed=$true;Profile=(Join-Path $PSScriptRoot 'profile');Tools=(Join-Path $PSScriptRoot 'tools')}}
}
$language.SelectedIndex = [array]::IndexOf($codes, (Get-AmpedGameLanguage $reader $profileFile).Language)
$initialLanguage = $language.SelectedIndex
$form.Controls.Add($language)
function New-LauncherButton([string]$text, [int]$x, [int]$w) {
    $button = New-Object Windows.Forms.Button
    $button.Text = $text; $button.Location = New-Object Drawing.Point($x, 195)
    $button.Size = New-Object Drawing.Size($w, 42); $button.FlatStyle = 'Flat'
    $button.FlatAppearance.BorderColor = [Drawing.Color]::FromArgb(80, 155, 195)
    $button.BackColor = [Drawing.Color]::FromArgb(26, 53, 78); $button.ForeColor = [Drawing.Color]::White
    return $button
}
$play = New-LauncherButton 'PLAY' 32 175
$play.BackColor = [Drawing.Color]::FromArgb(41, 100, 71)
$play.Add_Click({
    try {
        $ps = Join-Path $env:WINDIR 'System32\WindowsPowerShell\v1.0\powershell.exe'
        $script = Join-Path $PSScriptRoot 'launch.ps1'
        if ($AlpineRoot) { $script = Join-Path $AlpineRoot 'launch-preview.ps1' }
        $arguments = @('-NoProfile','-ExecutionPolicy','Bypass','-File',('"' + $script + '"'))
        if ($AlpineRoot) { $arguments += '-Integrated' }
        if ($Managed) { $arguments += '-Managed' }
        if ($language.SelectedIndex -ne $initialLanguage) { $arguments += @('-GameLanguage', $codes[$language.SelectedIndex]) }
        Start-Process -FilePath $ps -ArgumentList $arguments -WorkingDirectory $PSScriptRoot -WindowStyle Hidden | Out-Null
        $form.Close()
    } catch { [Windows.Forms.MessageBox]::Show($form, $_.Exception.Message, 'AMPEDUP!', 'OK', 'Error') | Out-Null }
})
$form.Controls.Add($play)
$updates = New-LauncherButton 'Updates' 229 165
$updates.Add_Click({
    try { Start-Process 'https://github.com/AMPEDUP-2001/AMPEDUP/releases/latest' | Out-Null }
    catch { [void][Windows.Forms.MessageBox]::Show($form, $_.Exception.Message, 'AMPEDUP!', 'OK', 'Error') }
})
if ($Managed -or $env:RECOMPLAUNCHER -eq '1' -or (Test-Path -LiteralPath (Join-Path $PSScriptRoot 'recomplauncher.json'))) {
    $updates.Text = 'Launcher updates'; $updates.Enabled = $false
}
$tip = New-Object Windows.Forms.ToolTip
$tip.SetToolTip($updates, 'Standalone: download Update-AMPEDUP.exe from the latest release. RecompLauncher manages its own updates.')
$form.Controls.Add($updates)
$close = New-LauncherButton 'Close' 420 115
$close.Add_Click({ $form.Close() }); $form.Controls.Add($close)
$shortcuts = New-LauncherButton 'Create TV play and settings shortcuts' 32 362
$shortcuts.Top = 251
$shortcuts.Add_Click({
    try {
        if ($AlpineRoot) {
            $argsPack=$alpineContext.Arguments
            & $alpineContext.Manager @argsPack -Action Manage
            return
        }
        . (Join-Path $PSScriptRoot 'tools/play-shortcuts.ps1')
        New-AmpedDesktopShortcuts -InstallRoot $PSScriptRoot
        $shortcuts.Text = 'Desktop shortcuts ready'
    } catch { [void][Windows.Forms.MessageBox]::Show($form, $_.Exception.Message, 'AMPEDUP!', 'OK', 'Error') }
})
$form.Controls.Add($shortcuts)
if ($AlpineRoot) { $shortcuts.Text = 'Visual packs...' }
elseif ($alpineContext) {
    $packsButton = New-LauncherButton 'Visual packs...' 362 173
    $packsButton.Top=156
    $packsButton.Height=31
    $packsButton.Add_Click({
        try {
            $argsPack=$alpineContext.Arguments
            & $alpineContext.Manager @argsPack -Action Manage
        } catch { [void][Windows.Forms.MessageBox]::Show($form,$_.Exception.Message,'Visual packs','OK','Error') }
    })
    $form.Controls.Add($packsButton)
}
$graphics = New-LauncherButton 'Graphics...' 420 115
$graphics.Top = 251
$graphics.Add_Click({
    try {
        if ($AlpineRoot) { . (Join-Path $PSScriptRoot 'launcher-graphics.ps1') }
        else { . (Join-Path $PSScriptRoot 'tools/launcher-graphics.ps1') }
        Show-AmpedLauncherGraphics $form $reader $profileFile $alpineContext
    } catch { [void][Windows.Forms.MessageBox]::Show($form, $_.Exception.Message, 'Graphics settings', 'OK', 'Error') }
})
$form.Controls.Add($graphics)
$form.AcceptButton = $play; $form.CancelButton = $close
[void]$form.ShowDialog()
$form.Dispose()
$tip.Dispose()
