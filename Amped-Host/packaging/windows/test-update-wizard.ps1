param([string]$Source = $PSScriptRoot, [string]$Output = (Join-Path ([IO.Path]::GetTempPath()) ('AMPEDUP-WizardTests-' + [Guid]::NewGuid().ToString('N'))))
$ErrorActionPreference = 'Stop'
if (Test-Path -LiteralPath $Output) { throw 'Use a new fixture folder.' }
[void][IO.Directory]::CreateDirectory($Output)
$install = Join-Path $Output 'installed'
[void][IO.Directory]::CreateDirectory($install)
[IO.File]::WriteAllText((Join-Path $install 'AMPEDUP!.exe'), 'fixture: not executed')
Copy-Item -LiteralPath (Join-Path $Source 'ampedup.ico') -Destination $Output
[IO.File]::WriteAllText((Join-Path $Output 'update-release.json'), '{"version":"0.9.0.0","preview":true}')
# Only simulate the worker status: this UI test installs no software and changes
# no game/player data. The real worker is covered by separate integration tests.
@'
param([string]$InstallRoot,[string]$StatusFile)
[IO.File]::WriteAllText($StatusFile,'{"message":"Fixture update complete","percent":100}')
Start-Sleep -Milliseconds 700
exit 0
'@ | Set-Content -LiteralPath (Join-Path $Output 'update.ps1') -Encoding UTF8
$text = Get-Content -LiteralPath (Join-Path $Source 'update-wizard.ps1') -Raw
$needle = 'try { [void]$form.ShowDialog() }'
if (($text.Split([string[]]@($needle), [StringSplitOptions]::None)).Count -ne 2) { throw 'Wizard test injection anchor changed.' }
$injection = @'
$probe = New-Object Windows.Forms.Timer; $probe.Interval = 200
$script:layoutStarted = [DateTime]::UtcNow
$script:layoutClicked = $false
$script:layoutFailed = $false
$probe.Add_Tick({
    try {
        if ([DateTime]::UtcNow -gt $script:layoutStarted.AddSeconds(15)) { throw 'Wizard did not finish in time.' }
        if (-not $script:layoutClicked) {
            $bitmap = New-Object Drawing.Bitmap($form.Width,$form.Height)
            try { $form.DrawToBitmap($bitmap, [Drawing.Rectangle]::new(0,0,$form.Width,$form.Height)); $bitmap.Save((Join-Path $PSScriptRoot 'wizard-ready.png')) } finally { $bitmap.Dispose() }
            $script:layoutClicked = $true
            $update.PerformClick()
        } elseif ($script:finished) {
            if ($bar.Value -ne 100 -or -not $close.Enabled -or $close.Text -ne 'Finish' -or $status.Text -ne 'Update complete. Your game is ready.') { throw 'Wizard completion state is incorrect.' }
            $bitmap = New-Object Drawing.Bitmap($form.Width,$form.Height)
            try { $form.DrawToBitmap($bitmap, [Drawing.Rectangle]::new(0,0,$form.Width,$form.Height)); $bitmap.Save((Join-Path $PSScriptRoot 'wizard-complete.png')) } finally { $bitmap.Dispose() }
            @{percent=$bar.Value; closeEnabled=$close.Enabled; closeText=$close.Text; status=$status.Text; workerExit=$script:worker.ExitCode} | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $PSScriptRoot 'results.json') -Encoding UTF8
            $probe.Stop(); $close.PerformClick()
        }
    } catch { $script:layoutFailed=$true; $probe.Stop(); $script:finished=$true; $form.Close(); [IO.File]::WriteAllText((Join-Path $PSScriptRoot 'failure.txt'),($_|Out-String)) }
})
$probe.Start()
try { [void]$form.ShowDialog() }
'@
$text = $text.Replace($needle, $injection)
[IO.File]::WriteAllText((Join-Path $Output 'update-wizard.ps1'), $text)
$ps = Join-Path $env:WINDIR 'System32/WindowsPowerShell/v1.0/powershell.exe'
$p = Start-Process -FilePath $ps -ArgumentList @('-NoProfile','-ExecutionPolicy','Bypass','-STA','-File',('"'+(Join-Path $Output 'update-wizard.ps1')+'"'),'-InstallRoot',('"'+$install+'"')) `
    -PassThru -WindowStyle Hidden -RedirectStandardOutput (Join-Path $Output 'stdout.log') -RedirectStandardError (Join-Path $Output 'stderr.log')
$null = $p.Handle
if (-not $p.WaitForExit(20000)) { $p.Kill(); throw 'UI fixture timed out.' }
if ($p.ExitCode -ne 0 -or -not (Test-Path -LiteralPath (Join-Path $Output 'results.json'))) {
    throw "Wizard UI fixture failed. See $Output"
}
Get-Content -LiteralPath (Join-Path $Output 'results.json')
