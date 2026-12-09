param([string]$InstallRoot, [switch]$NonInteractive)
$ErrorActionPreference = 'Stop'
if ($NonInteractive) {
    & (Join-Path $PSScriptRoot 'update.ps1') -InstallRoot $InstallRoot
    exit $LASTEXITCODE
}
Add-Type -AssemblyName System.Windows.Forms
Add-Type -AssemblyName System.Drawing
[Windows.Forms.Application]::EnableVisualStyles()
$form = New-Object Windows.Forms.Form
$release = Get-Content -LiteralPath (Join-Path $PSScriptRoot 'update-release.json') -Raw | ConvertFrom-Json
$form.Text = "AMPEDUP! $(([version]$release.version).ToString(3)) Update"
if ($release.preview) { $form.Text += ' (local preview)' }
$form.Icon = New-Object Drawing.Icon((Join-Path $PSScriptRoot 'ampedup.ico'))
$form.ClientSize = New-Object Drawing.Size(700, 380)
$form.StartPosition = 'CenterScreen'; $form.FormBorderStyle = 'FixedDialog'; $form.MaximizeBox = $false
$form.Font = New-Object Drawing.Font('Segoe UI', 10)
$form.BackColor = [Drawing.Color]::FromArgb(10,23,39); $form.ForeColor = [Drawing.Color]::FromArgb(226,242,252)
function Label([string]$text, [int]$y, [int]$height) {
    $v = New-Object Windows.Forms.Label
    $v.Text = $text; $v.Location = New-Object Drawing.Point(28,$y); $v.Size = New-Object Drawing.Size(644,$height)
    $form.Controls.Add($v); return $v
}
function Button([string]$text, [int]$x, [int]$y, [int]$width) {
    $v = New-Object Windows.Forms.Button
    $v.Text = $text; $v.Location = New-Object Drawing.Point($x,$y); $v.Size = New-Object Drawing.Size($width,34)
    $v.FlatStyle = 'Flat'; $v.BackColor = [Drawing.Color]::FromArgb(26,53,78); $v.ForeColor = [Drawing.Color]::White
    $v.FlatAppearance.BorderColor = [Drawing.Color]::FromArgb(80,155,195)
    $form.Controls.Add($v); return $v
}
$title = Label "Update AMPEDUP! to $(([version]$release.version).ToString(3))" 20 44
$title.Font = New-Object Drawing.Font('Segoe UI',20,[Drawing.FontStyle]::Bold)
$title.ForeColor = [Drawing.Color]::FromArgb(128,216,241)
$null = Label "Choose your existing installation. No ISO is needed.`nYour saves, settings and custom music stay in place." 76 52
$null = Label 'Existing AMPEDUP! installation folder' 145 24
$path = New-Object Windows.Forms.TextBox
$path.Location = New-Object Drawing.Point(28,174); $path.Size = New-Object Drawing.Size(520,28)
$path.BackColor = [Drawing.Color]::FromArgb(26,42,59); $path.ForeColor = [Drawing.Color]::White
$path.Text = if ($InstallRoot) { $InstallRoot } else { Join-Path ([Environment]::GetFolderPath('LocalApplicationData')) 'Programs/AMPEDUP' }
$form.Controls.Add($path)
$browse = Button 'Browse...' 560 170 110
$browse.Add_Click({
    $dialog = New-Object Windows.Forms.FolderBrowserDialog
    $dialog.Description = 'Select the folder containing AMPEDUP!.exe'; $dialog.ShowNewFolderButton = $false
    if (Test-Path -LiteralPath $path.Text -PathType Container) { $dialog.SelectedPath = $path.Text }
    if ($dialog.ShowDialog($form) -eq 'OK') { $path.Text = $dialog.SelectedPath }
    $dialog.Dispose()
})
$status = Label 'Close the game before updating. Internet may be needed for build tools.' 220 54
$bar = New-Object Windows.Forms.ProgressBar
$bar.Location = New-Object Drawing.Point(28,280); $bar.Size = New-Object Drawing.Size(642,16); $bar.Maximum = 100
$form.Controls.Add($bar)
$update = Button 'Update' 440 321 110
$close = Button 'Cancel' 560 321 110
$form.AcceptButton = $update; $form.CancelButton = $close
$script:worker = $null; $script:finished = $false
$script:statusPath = Join-Path $PSScriptRoot 'update-status.json'
$script:errorPath = Join-Path $PSScriptRoot 'update-error.log'
$timer = New-Object Windows.Forms.Timer; $timer.Interval = 300
$update.Add_Click({
    try {
        if (-not (Test-Path -LiteralPath (Join-Path $path.Text 'AMPEDUP!.exe') -PathType Leaf)) { throw 'Select the installed game folder containing AMPEDUP!.exe.' }
        $root = [IO.Path]::GetFullPath($path.Text).TrimEnd('\')
        if ($env:RECOMPLAUNCHER -eq '1' -or (Test-Path -LiteralPath (Join-Path $root 'recomplauncher.json'))) { throw 'Use RecompLauncher to update this installation.' }
        $ps = Join-Path $env:WINDIR 'System32/WindowsPowerShell/v1.0/powershell.exe'
        $workerScript = Join-Path $PSScriptRoot 'update.ps1'
        $script:worker = Start-Process -FilePath $ps -ArgumentList @('-NoProfile','-ExecutionPolicy','Bypass','-File',('"'+$workerScript+'"'),
            '-InstallRoot',('"'+$root+'"'),'-StatusFile',('"'+$script:statusPath+'"')) -WindowStyle Hidden -PassThru `
            -RedirectStandardError $script:errorPath -RedirectStandardOutput (Join-Path $PSScriptRoot 'update-output.log')
        $null = $script:worker.Handle
        $path.ReadOnly = $true; $browse.Enabled = $false; $update.Enabled = $false; $close.Enabled = $false
        $status.Text = 'Starting update...'; $timer.Start()
    } catch { [void][Windows.Forms.MessageBox]::Show($form,$_.Exception.Message,'AMPEDUP! Update','OK','Error') }
})
$timer.Add_Tick({
    if (Test-Path -LiteralPath $script:statusPath -PathType Leaf) {
        try {
            $progress = Get-Content -LiteralPath $script:statusPath -Raw | ConvertFrom-Json
            $status.Text = $progress.message; $bar.Value = [Math]::Max(0,[Math]::Min(100,[int]$progress.percent))
        } catch { }
    }
    if ($script:worker -and $script:worker.HasExited) {
        $timer.Stop(); $script:worker.WaitForExit()
        $script:finished = $true; $close.Enabled = $true; $close.Text = 'Finish'
        if ($script:worker.ExitCode -eq 0) { $bar.Value = 100; $status.Text = 'Update complete. Your game is ready.' }
        else {
            $detail = if ($progress.failed) { $progress.message } elseif (Test-Path -LiteralPath $script:errorPath) { Get-Content -LiteralPath $script:errorPath -Raw } else { 'Update stopped unexpectedly. Run the updater again; keep any update backup in your installation folder.' }
            $status.Text = 'Update failed. Your files were kept. See the error details before closing.'
            [void][Windows.Forms.MessageBox]::Show($form, $detail, 'AMPEDUP! update failed','OK','Error')
        }
    }
})
$close.Add_Click({ $form.Close() })
$form.Add_FormClosing({ param($sender,$eventArgs) if ($script:worker -and -not $script:finished) { $eventArgs.Cancel = $true } })
try { [void]$form.ShowDialog() } finally { $timer.Dispose(); $form.Dispose(); if ($script:worker) { $script:worker.Dispose() } }
