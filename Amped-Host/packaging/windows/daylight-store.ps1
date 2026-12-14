# Storage operations run under the launcher's single-instance mutex.
# Only the small compiled .ampmod snapshot is read by the native host.
function Write-DayAtomic($Path,[byte[]]$Bytes,[switch]$Immutable) {
    $tmp = "$Path.stage"
    Assert-RegularPath $Path $false
    Assert-RegularPath $tmp $false
    # A previous interruption can only leave this reserved staging name.
    if ([IO.File]::Exists($tmp)) { [IO.File]::Delete($tmp) }
    try {
        $out = [IO.File]::Open($tmp,'CreateNew','Write','None')
        try { $out.Write($Bytes,0,$Bytes.Length); $out.Flush($true) }
        finally { $out.Dispose() }
        if ((Get-DayHash (Read-DayFile $tmp $Bytes.Length)) -cne (Get-DayHash $Bytes)) {
            throw 'The staged pack failed verification.'
        }
        if (!$Immutable -and [IO.File]::Exists($Path)) {
            [IO.File]::Replace($tmp,$Path,[NullString]::Value)
        } else { [IO.File]::Move($tmp,$Path) }
    } finally {
        if ([IO.File]::Exists($tmp)) { [IO.File]::Delete($tmp) }
    }
}

function Get-DayVersionPath($Version) {
    if (!$dayReleases.ContainsKey($Version)) { throw 'Unknown Daylight version.' }
    $dir = Join-Path $store "v$Version"
    Assert-RegularPath $dir $true
    return (Join-Path $dir 'package.zip')
}

function Save-DayVersion($Release) {
    $path = Get-DayVersionPath $Release.Version
    if (![IO.File]::Exists($path)) {
        [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($path))
        Write-DayAtomic $path $Release.Bytes -Immutable
    }
    # Reuse an existing version only after checking it against the catalog.
    return Read-DayRelease $path $Release.Version
}

function Get-DayReceipt($Data) {
    $hash = Get-DayHash ($dayAscii.GetBytes($Data))
    return Join-Path $store "active-$hash.txt"
}

function Get-DaySelection($Data) {
    $path = Get-DayReceipt $Data
    Assert-RegularPath $path $false
    if (![IO.File]::Exists($path)) {
        return [pscustomobject]@{Version='legacy'; Preset='custom'; Previous='-'; Data=$Data}
    }
    $record = $dayAscii.GetString((Read-DayFile $path 128))
    if ($record -cnotmatch '\A([0-9]+\.[0-9]+\.[0-9]+)/([a-z_]{1,16}(?:@(?:lighting|slopes|full))?)\|(-|[0-9]+\.[0-9]+\.[0-9]+/(?:[a-z_]{1,16}(?:@(?:lighting|slopes|full))?))\z') {
        throw 'Invalid Daylight selection. Reinstall the pack.'
    }
    $version,$preset,$previous = $Matches[1],$Matches[2],$Matches[3]
    $installed = Read-DayRelease (Get-DayVersionPath $version) $version
    if ($installed.Presets[$preset] -cne $Data) { throw 'Installed preset verification failed.' }
    return [pscustomobject]@{Version=$version; Preset=$preset; Previous=$previous; Data=$Data}
}

function Set-DaySelection($Release,$Choice,$Current) {
    if (!$Release.Presets.ContainsKey($Choice)) { throw "This pack does not include $Choice." }
    $previous = '-'
    if ($Current) {
        if ($Current.Version -eq $Release.Version) {
            $previous = $Current.Previous
            if ($Current.Preset -eq $Choice) { return }
        } elseif ($Current.Version -eq 'legacy') {
            # Adopt the stock phase 1 sample. Never silently replace hand edits.
            $base = Read-DayRelease (Join-Path $PackDirectory 'Alpine-Daylight-1.0.0.zip') '1.0.0'
            if ($Current.Data -cne $base.Presets.high) {
                throw 'Custom legacy preset detected. Back it up and remove it before installing a ZIP.'
            }
            if ($Release.Version -ne $base.Version) {
                $null = Save-DayVersion $base
                $previous = '1.0.0/high'
            }
        } else { $previous = "$($Current.Version)/$($Current.Preset)" }
    }
    $next = Save-DayVersion $Release
    $data = $next.Presets[$Choice]
    $receipt = Get-DayReceipt $data
    $record = "$($next.Version)/$Choice|$previous"
    # If old and new data differ, this receipt is unreachable until the last
    # atomic rename. For identical data the receipt rename is itself the commit.
    Write-DayAtomic $receipt ($dayAscii.GetBytes($record))
    if (!$Current -or $Current.Data -cne $data) {
        Write-DayAtomic $target ($dayAscii.GetBytes($data))
    }
}

function Remove-DayInstallation {
    # Never recursively remove a mod directory. Leave unrecognized files in place.
    $files = @($target,"$target.stage")
    $dirs = @()
    if ([IO.Directory]::Exists($store)) {
        foreach ($version in $dayReleases.Keys) {
            $path = Get-DayVersionPath $version
            $files += @($path,"$path.stage")
            $dirs += [IO.Path]::GetDirectoryName($path)
        }
        foreach ($path in [IO.Directory]::EnumerateFiles($store)) {
            if ([IO.Path]::GetFileName($path) -cmatch '^active-[0-9a-f]{64}\.txt(?:\.stage)?$') { $files += $path }
        }
        $dirs += $store
    }
    foreach ($path in $files) { Assert-RegularPath $path $false }
    foreach ($path in $files) { if ([IO.File]::Exists($path)) { [IO.File]::Delete($path) } }
    foreach ($dir in $dirs) {
        if ([IO.Directory]::Exists($dir) -and ![IO.Directory]::GetFileSystemEntries($dir).Length) { [IO.Directory]::Delete($dir) }
    }
}
