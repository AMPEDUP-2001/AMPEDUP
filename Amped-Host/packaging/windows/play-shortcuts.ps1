function New-AmpedDesktopShortcuts {
    param([Parameter(Mandatory)][string]$InstallRoot,
          [string]$Desktop = [Environment]::GetFolderPath('DesktopDirectory'))
    $exe = (Get-Item -LiteralPath (Join-Path $InstallRoot 'AMPEDUP!.exe') -ErrorAction Stop).FullName
    $folder = [IO.Path]::GetDirectoryName($exe)
    $shell = New-Object -ComObject WScript.Shell
    foreach ($entry in @(@('Play AMPEDUP!', '--play'), @('AMPEDUP! Settings', ''))) {
        $leaf = $entry[0]
        for ($i = 1; ; $i++) {
            $name = if ($i -eq 1) { "$leaf.lnk" } else { "$leaf ($i).lnk" }
            $path = Join-Path $Desktop $name
            $link = $shell.CreateShortcut($path)
            if (Test-Path -LiteralPath $path) {
                if ($link.TargetPath -eq $exe -and $link.Arguments -ceq $entry[1] -and
                    $link.WorkingDirectory -eq $folder) { break }
                continue
            }
            $link.TargetPath = $exe
            $link.Arguments = $entry[1]
            $link.WorkingDirectory = $folder
            $link.IconLocation = "$exe,0"
            $link.Save()
            break
        }
    }
}
