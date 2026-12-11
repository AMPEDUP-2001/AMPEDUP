param([Parameter(Mandatory)][string]$Reader)
$ErrorActionPreference='Stop'
. (Join-Path $PSScriptRoot 'launcher-graphics.ps1')
$dir=Join-Path ([IO.Path]::GetTempPath()) ('AMPEDUP-graphics-' + [guid]::NewGuid().ToString('N'))
[void][IO.Directory]::CreateDirectory($dir)
$file=Join-Path $dir 'settings.toml'
$initial=Join-Path $PSScriptRoot 'initial-settings.toml'
try {
    $change=@{'graphics.depth_of_field'='37'}
    $state=Read-GraphicsProfile $Reader $initial @($change.Keys)
    Write-GraphicsProfile $Reader $file $initial $state $change
    $v=Read-GraphicsProfile $Reader $file @('graphics.render_scale','display.amped_native_wide','graphics.depth_of_field')
    if ($v['graphics.render_scale'].value -ne '4' -or $v['display.amped_native_wide'].value -ne 'true' -or $v['graphics.depth_of_field'].value -ne '37') { throw 'First launch defaults lost' }

    $sample="graphics.aa = 'fxaa' # keep this`r`n[game]`r`nlanguage = 'german'`r`n[audio]`r`nlevels = [1,`r`n 2]`r`n"
    [IO.File]::WriteAllText($file,$sample)
    $change=@{'graphics.aa'='"smaa"';'graphics.depth_of_field'='17';'display.amped_ultrawide'='true'}
    $state=Read-GraphicsProfile $Reader $file @($change.Keys)
    [IO.File]::AppendAllText($file,"# edit made while the window was open`r`n")
    Write-GraphicsProfile $Reader $file $initial $state $change
    $text=[IO.File]::ReadAllText($file)
    if (!$text.Contains($sample.Replace("'fxaa'",'"smaa"')) -or !$text.Contains('# edit made while the window was open')) { throw 'Unrelated settings or comments changed' }
    $saved=(Get-FileHash $file).Hash
    $conflict=$false
    try { Write-GraphicsProfile $Reader $file $initial $state @{'graphics.aa'='"off"'} }
    catch { $conflict=$_.Exception.Message -like '*changed. Reopen Graphics*' }
    if (!$conflict -or (Get-FileHash $file).Hash -ne $saved) { throw 'Concurrent changes not protected' }
    'Launcher profile regression passed'
} finally {
    if ([IO.File]::Exists($file)) { [IO.File]::Delete($file) }
    [IO.Directory]::Delete($dir)
}
