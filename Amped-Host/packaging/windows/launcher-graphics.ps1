function Get-GraphicsCatalog($Tools) {
    $manifest = Get-Content -Raw -Encoding UTF8 -LiteralPath (Join-Path $Tools 'graphics-options.json') | ConvertFrom-Json
    $catalog = @{}
    foreach ($item in $manifest.settings) { $catalog[$item.id] = $item }
    # The in-game menu also has these three controls.
    foreach ($item in @(
        @{id='filter'; label='Display filter'; key='display/filter'; names=@('Nearest','Linear','Integer'); values=@('"nearest"','"linear"','"integer"'); help='How the picture scales to the window.'}
        @{id='overscan'; label='Overscan'; key='display/overscan'; names=@('Show all','Crop edges','Fill height'); values=@('"off"','"crop"','"fill"'); help='Crop or fill may hide parts of the picture.'}
        @{id='performance'; label='Performance overlay'; key='advanced/perf_overlay'; names=@('Off','On'); values=@('false','true'); help='Show the frame-time graph while playing.'}
    )) {
        $choices = for ($i=0; $i -lt $item.values.Count; $i++) {
            [pscustomobject]@{label=$item.names[$i]; set=[pscustomobject]@{$item.key=$item.values[$i]}}
        }
        $catalog[$item.id] = [pscustomobject]@{label=$item.label; help=$item.help; choices=$choices; defaults=[pscustomobject]@{$item.key=$item.values[0]}}
    }
    return $catalog
}

function Read-GraphicsProfile($Reader, $File, [string[]]$Keys) {
    $state = @{}
    $rows = & $Reader --graphics-info @Keys $File
    if ($LASTEXITCODE -ne 0) { throw 'Could not read the graphics profile. Check profile/settings.toml.' }
    foreach ($row in $rows) {
        $name, $line, $value = $row -split "`t", 3
        $state[$name] = @{line=[int]$line; value=$value}
    }
    if ($state.Count -ne $Keys.Count) { throw 'The settings reader returned an incomplete graphics profile.' }
    return $state
}

function Write-GraphicsProfile($Reader, $File, $Initial, $Original, $Changes) {
    if (!$Changes.Count) { return }
    $mutex = [Threading.Mutex]::new($false, 'Local\AmpedRecompUnified')
    $held = $false
    $tmp = $null
    try {
        try { $held=$mutex.WaitOne(0) } catch [Threading.AbandonedMutexException] { $held=$true }
        if (!$held) { throw 'Close AMPEDUP! before saving graphics settings.' }
        $exists = [IO.File]::Exists($File)
        $source = if ($exists) { $File } else { $Initial }
        $latest = Read-GraphicsProfile $Reader $source @($Changes.Keys)
        $text = [IO.File]::ReadAllText($source)
        $newline = if ($text.Contains("`r`n")) { "`r`n" } else { "`n" }
        $lines = [regex]::Split($text, '(?<=\n)')
        $missing = [ordered]@{}
        foreach ($key in $Changes.Keys) {
            $entry = $latest[$key]
            $value = $Changes[$key]
            if ($entry.value -ceq $value) { continue }
            if ($entry.value -cne $Original[$key].value) { throw "The setting $key changed. Reopen Graphics to load its new value." }
            if ($entry.line) {
                $idx = $entry.line - 1
                $m = [regex]::Match($lines[$idx], '^([^=]+=[ \t]*)(?:"(?:\\.|[^"\\])*"|''[^'']*''|[^\s#\[\]]+)([ \t]*(?:#[^\r\n]*)?(?:\r?\n)?\z)')
                if (!$m.Success) { throw "Could not safely update $key on line $($entry.line)." }
                $lines[$idx] = $m.Groups[1].Value + $value + $m.Groups[2].Value
            } else {
                $section,$name = $key.Split('.')
                $missing[$section] += "$name = $value$newline"
            }
        }
        $text = $lines -join ''
        foreach ($section in $missing.Keys) {
            $pat = '(?m)^[ \t]*\[[ \t]*(?:{0}|"{0}"|''{0}'')[ \t]*\][ \t]*(?:#[^\r\n]*)?(?:\r?\n|\z)' -f [regex]::Escape($section)
            $m = [regex]::Match($text,$pat)
            if ($m.Success) {
                $gap = if ($m.Value.EndsWith("`n")) { '' } else { $newline }
                $text = $text.Insert($m.Index+$m.Length, $gap + $missing[$section])
            } elseif ($text -match ('(?m)^[ \t]*(?:{0}|"{0}"|''{0}'')[ \t]*\.' -f [regex]::Escape($section))) {
                # A root dotted key already declared this table. Reopening it
                # with a header would make the profile invalid TOML.
                $dotted = [regex]::Replace($missing[$section], '(?m)^(?=\w)', "$section.")
                $text = $dotted + $text
            } else {
                if ($text.Length -and !$text.EndsWith("`n")) { $text += $newline }
                $text += "[$section]$newline" + $missing[$section]
            }
        }
        $dir = [IO.Path]::GetDirectoryName($File)
        [void][IO.Directory]::CreateDirectory($dir)
        $tmp = Join-Path $dir ('.graphics-' + [guid]::NewGuid().ToString('N') + '.tmp')
        [IO.File]::WriteAllText($tmp,$text,[Text.UTF8Encoding]::new($false))
        $check = Read-GraphicsProfile $Reader $tmp @($Changes.Keys)
        foreach ($key in $Changes.Keys) {
            if ($check[$key].value -cne $Changes[$key]) { throw "Validation failed for $key." }
        }
        if ($exists) { [IO.File]::Replace($tmp,$File,[NullString]::Value) }
        else { [IO.File]::Move($tmp,$File) }
    } finally {
        if ($tmp -and [IO.File]::Exists($tmp)) { [IO.File]::Delete($tmp) }
        if ($held) { $mutex.ReleaseMutex() }
        $mutex.Dispose()
    }
}

function Show-AmpedLauncherGraphics($Owner, $Reader, $File, $AlpineContext=$null) {
    $tools = Split-Path -Parent $Reader
    $initial = Join-Path $tools 'initial-settings.toml'
    $source = if ([IO.File]::Exists($File)) { $File } else { $initial }
    $catalog = Get-GraphicsCatalog $tools
    $pages = [ordered]@{
        Display=@('window','aspect','vsync','match-fullscreen-refresh','fps','filter','overscan','performance')
        Quality=@('potato-mode','scale','hd-textures','aniso','aa','temporal-rendering','motion-blur','depth-of-field','crt')
    }
    $hasEdition = $false
    if ($AlpineContext) {
        $manager = $AlpineContext.Manager
        $packArgs = $AlpineContext.Arguments
        $packStatus = & $manager @packArgs -Action Status
        $pages['Alpine'] = @()
        $bundled = $packArgs.Installed -and $packStatus -eq 'Not installed' -and
            [IO.File]::Exists((Join-Path $packArgs.Tools 'visual-packs/Alpine-Edition-2.0.0.zip'))
        if ($bundled -or $packStatus -match '^(.+?)  \|  2\.0\.0/([a-z_]+)@([a-z]+)  \|') {
            $hasEdition = $true
            if ($bundled) { $activeSky,$activeDetail = 'high','full' }
            else { $activeSky,$activeDetail = $Matches[2],$Matches[3] }
            . (Join-Path (Split-Path -Parent $manager) 'daylight-zip.ps1')
            $pages['Alpine'] = @('alpine_daylight','alpine_weather','alpine_detail')
            foreach ($option in @(
                @{id='alpine_daylight';label='Alpine Edition';values=@('false','true');labels=@('Off','On');default='false';help='Enable the visual pack for the next launch.'}
                @{id='alpine_weather';label='Weather';values=@($dayWeather.Keys);labels=@($dayWeather.Values);default=$activeSky;help='Twilight cycles between sunset and northern lights in two minutes.'}
                @{id='alpine_detail';label='Detail';values=@($dayLayers.Keys);labels=@('Lighting','Lighting + slopes','Full');default=$activeDetail;help='Slopes adds HD snow and trees. Full adds powder, reflections and adaptive blur.'}
            )) {
                $setting = 'graphics/'+$option.id
                $quote = if ($option.id -eq 'alpine_daylight') { '' } else { '"' }
                $choices = for ($i=0;$i -lt $option.values.Count;$i++) {
                    $v = $quote+$option.values[$i]+$quote
                    [pscustomobject]@{label=$option.labels[$i]; set=[pscustomobject]@{$setting=$v}}
                }
                $catalog[$option.id] = [pscustomobject]@{label=$option.label;help=$option.help;choices=$choices;
                    defaults=[pscustomobject]@{$setting=($quote+$option.default+$quote)}}
            }
        }
    }
    $keys = foreach ($ids in $pages.Values) {
        foreach ($id in $ids) { foreach ($p in $catalog[$id].defaults.PSObject.Properties) { $p.Name.Replace('/','.') } }
    }
    $state = Read-GraphicsProfile $Reader $source $keys
    # Unlike a first launch, a sparse existing profile uses engine defaults for absent keys.
    $engine = @{'graphics.render_scale'='1'; 'graphics.amped_crt'='false'; 'graphics.aniso'='"off"'; 'display.amped_native_wide'='false'}
    $editors = @{}
    $before = @{}
    $dialog = New-Object Windows.Forms.Form
    $dialog.Text='AMPEDUP! Graphics'; $dialog.Icon=$Owner.Icon
    $dialog.Font=$Owner.Font; $dialog.ForeColor=$Owner.ForeColor; $dialog.BackColor=$Owner.BackColor
    $dialog.FormBorderStyle='FixedDialog'; $dialog.MaximizeBox=$false; $dialog.MinimizeBox=$false
    $dialog.StartPosition='CenterParent'; $dialog.ClientSize=[Drawing.Size]::new(490,476)
    $tabs=New-Object Windows.Forms.TabControl
    $tabs.SetBounds(14,14,462,395)
    $dialog.Controls.Add($tabs)
    $tips=New-Object Windows.Forms.ToolTip
    try {
        foreach ($pageName in $pages.Keys) {
            $page=New-Object Windows.Forms.TabPage
            $page.Text=$pageName; $page.BackColor=$Owner.BackColor; $page.ForeColor=$Owner.ForeColor
            [void]$tabs.TabPages.Add($page)
            $y=12
            foreach ($id in $pages[$pageName]) {
                $def=$catalog[$id]
                $label=New-Object Windows.Forms.Label
                $label.Text=$def.label; $label.SetBounds(12,$y+4,188,28)
                $page.Controls.Add($label)
                $current=@{}
                foreach ($p in $def.defaults.PSObject.Properties) {
                    $key=$p.Name.Replace('/','.')
                    $current[$p.Name]=if ($state[$key].line) { $state[$key].value } elseif ($engine.ContainsKey($key)) { $engine[$key] } else { $p.Value }
                }
                if ($id -eq 'depth-of-field') {
                    $control=New-Object Windows.Forms.NumericUpDown
                    $control.Maximum=100
                    $v=$current['graphics/depth_of_field']
                    $legacy=@{'"off"'=0; '"low"'=30; '"medium"'=60; '"high"'=100}
                    if ($legacy.ContainsKey($v)) { $v=$legacy[$v] }
                    $n=0; [void][int]::TryParse([string]$v,[ref]$n)
                    $control.Value=[Math]::Max(0,[Math]::Min(100,$n))
                    $before[$id]=$control.Value
                    $label.Text='Depth of field (%)'
                } else {
                    $control=New-Object Windows.Forms.ComboBox
                    $control.DropDownStyle='DropDownList'
                    if ($id -eq 'aspect' -and $current['display/amped_ultrawide'] -eq 'true') { $current['display/amped_native_wide']='true' }
                    foreach ($choice in $def.choices) {
                        $index=$control.Items.Add($choice.label)
                        $match=$true
                        foreach ($p in $choice.set.PSObject.Properties) {
                            if ($current[$p.Name] -ine $p.Value) { $match=$false }
                        }
                        if ($match) { $control.SelectedIndex=$index }
                    }
                    if ($control.SelectedIndex -lt 0) { $control.SelectedIndex=$control.Items.Add('Keep current value') }
                    $before[$id]=$control.SelectedIndex
                }
                $control.SetBounds(200,$y,235,26); $control.AccessibleName=$def.label
                $control.BackColor=[Drawing.Color]::FromArgb(26,53,78); $control.ForeColor=$Owner.ForeColor
                $tips.SetToolTip($control,$def.help); $tips.SetToolTip($label,$def.help)
                $page.Controls.Add($control); $editors[$id]=$control
                $y+=38
            }
            if ($pageName -eq 'Alpine') {
                $packNote = New-Object Windows.Forms.Label
                $packNote.SetBounds(14,145,421,140)
                $packNote.ForeColor=[Drawing.Color]::FromArgb(180,219,248)
                $page.Controls.Add($packNote)
                if ($hasEdition) {
                    $restore = New-LauncherButton 'Restore Alpine defaults' 14 255
                    $restore.Top=294
                    $restore.Add_Click({
                        $editors['alpine_daylight'].SelectedIndex=0
                        $editors['alpine_weather'].SelectedIndex=2
                        $editors['alpine_detail'].SelectedIndex=2
                    })
                    $page.Controls.Add($restore)
                } else {
                    $packNote.Top=20
                    $packNote.Text = if ($packStatus -like '*|  1.*') {
                        'Alpine Daylight is installed. Open Visual packs in the launcher to update to Alpine Edition.'
                    } else { 'Alpine Edition unavailable. Open Visual packs in the launcher to install or repair it.' }
                }
            }
        }
        $updateEnabled = {
            $potato=$editors['potato-mode'].Text -eq 'On'
            foreach ($id in @('scale','hd-textures','aniso','aa','temporal-rendering','motion-blur','depth-of-field','crt','fps')) {
                $editors[$id].Enabled=!$potato
            }
            $editors['match-fullscreen-refresh'].Enabled=$editors['window'].Text -eq 'Fullscreen'
            if ($hasEdition) {
                $on = $editors['alpine_daylight'].SelectedIndex -eq 1
                $layer = $editors['alpine_detail'].SelectedIndex
                $packNote.Text = if ($potato) { 'Suspended by Potato Mode. Your choices stay saved.' }
                    elseif ($bundled) { 'Turning Alpine on installs the included pack when you next play. Choose weather and detail here before starting.' }
                    elseif (!$on) { 'Installed and off. You can choose weather and detail now for the next time you enable Alpine.' }
                    else {
                        $note='Enabled for the next launch. Dynamic resolution pauses while Alpine is active.'
                        if ($layer -gt 0) { $note += ' HD textures and slope detail are temporary. Missing materials reduce the pack to lighting.' }
                        if ($editors['alpine_weather'].SelectedIndex -lt 2) { $note += ' Choose High or a weather preset for frosted branches.' }
                        $note
                    }
            }
        }
        if ($hasEdition) { foreach ($id in $pages['Alpine']) { $editors[$id].Add_SelectedIndexChanged($updateEnabled) } }
        $editors['potato-mode'].Add_SelectedIndexChanged($updateEnabled)
        $editors['window'].Add_SelectedIndexChanged($updateEnabled)
        & $updateEnabled
        $save=New-LauncherButton 'Save' 238 110
        $cancel=New-LauncherButton 'Cancel' 360 110
        $save.Top=422; $cancel.Top=422
        $cancel.DialogResult='Cancel'
        $dialog.Controls.AddRange(@($save,$cancel))
        $dialog.AcceptButton=$save; $dialog.CancelButton=$cancel
        $save.Add_Click({
            try {
                $changes=@{}
                foreach ($id in $editors.Keys) {
                    $control=$editors[$id]
                    if ($id -eq 'depth-of-field') {
                        if ($control.Value -ne $before[$id]) { $changes['graphics.depth_of_field']=[string]$control.Value }
                    } elseif ($control.SelectedIndex -ne $before[$id] -and $control.SelectedIndex -lt $catalog[$id].choices.Count) {
                        foreach ($p in $catalog[$id].choices[$control.SelectedIndex].set.PSObject.Properties) {
                            $changes[$p.Name.Replace('/','.')]=$p.Value
                        }
                    }
                }
                if ($hasEdition -and ($changes.Keys -like 'graphics.alpine_*') -and
                    (& $manager @packArgs -Action Status) -cne $packStatus) {
                    throw 'The visual pack changed. Reopen Graphics to reload its settings.'
                }
                Write-GraphicsProfile $Reader $File $initial $state $changes
                $dialog.DialogResult='OK'
            } catch { [void][Windows.Forms.MessageBox]::Show($dialog,$_.Exception.Message,'Graphics settings','OK','Error') }
        })
        [void]$dialog.ShowDialog($Owner)
    } finally { $tips.Dispose(); $dialog.Dispose() }
}
