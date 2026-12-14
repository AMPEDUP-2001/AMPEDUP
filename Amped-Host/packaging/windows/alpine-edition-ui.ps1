# The private Edition profile may also install and roll back to Daylight ZIPs.
function Show-AlpineEdition {
    Add-Type -AssemblyName System.Windows.Forms
    [Windows.Forms.Application]::EnableVisualStyles()
    $form = [Windows.Forms.Form]::new()
    $form.Text = 'AMPEDUP!   /   Visual packs'
    $form.ClientSize = [Drawing.Size]::new(572,405)
    $form.StartPosition = 'CenterScreen'
    $form.FormBorderStyle = 'FixedDialog'
    $form.MaximizeBox = $false
    $form.BackColor = [Drawing.Color]::FromArgb(13,25,55)
    $form.ForeColor = [Drawing.Color]::White
    $form.Font = [Drawing.Font]::new('Segoe UI',10)
    $lime = [Drawing.Color]::FromArgb(173,248,84)
    $ice = [Drawing.Color]::FromArgb(181,216,255)
    function Add-EditionLabel($text,$x,$y,$width,$height) {
        $c = [Windows.Forms.Label]::new()
        $c.SetBounds($x,$y,$width,$height)
        $c.Text = $text
        $form.Controls.Add($c)
        return $c
    }
    function Add-EditionList($label,$x,$choices) {
        $tag = Add-EditionLabel $label $x 111 235 24
        $tag.ForeColor = $ice
        $list = [Windows.Forms.ComboBox]::new()
        $list.AccessibleName = $label
        $list.DropDownStyle = 'DropDownList'
        $list.SetBounds($x,138,248,32)
        $list.BackColor = [Drawing.Color]::FromArgb(29,55,96)
        $list.ForeColor = [Drawing.Color]::White
        foreach ($choice in $choices) { [void]$list.Items.Add($choice) }
        $form.Controls.Add($list)
        return $list
    }
    $title = Add-EditionLabel 'ALPINE EDITION' 23 14 370 39
    $title.Font = [Drawing.Font]::new('Segoe UI',19,[Drawing.FontStyle]::Bold)
    $title.ForeColor = $lime
    $status = Add-EditionLabel '' 24 61 529 46
    $weather = Add-EditionList 'Weather' 24 @($dayWeather.Values)
    $detail = Add-EditionList 'Detail' 299 @('Lighting','Lighting + slopes','Full')
    $description = Add-EditionLabel '' 24 181 528 59
    $description.ForeColor = $ice
    $hint = Add-EditionLabel 'Close the game before applying changes. Your base graphics settings stay saved.' 24 350 526 50
    $hint.ForeColor = $ice
    $actions = @{}
    function Update-EditionSummary {
        $description.Text = switch ($detail.SelectedIndex) {
            0 { 'Sky, weather, clouds and sun halo. Keep your own texture and slope settings.' }
            1 { 'Adds frost, detailed snow and contact shadows. Uses local HD textures and slope detail while enabled.' }
            2 { 'Adds blowing powder, reflected light and adaptive blur to Slopes. Uses your own motion blur and depth of field settings.' }
        }
        if ($weather.SelectedIndex -in @(0,1)) {
            $description.Text = if ($detail.SelectedIndex -gt 0) {
                'Uses a lighter sky with HD textures and slope detail. Choose High or a weather preset for branch frost and detailed snow.'
            } else {
                'Lighter sky and lighting. Keep your own texture and slope settings.'
            }
        }
        if ($detail.SelectedIndex -gt 0 -and !$materials) {
            $description.Text = 'HD materials are missing. Only lighting and weather will be available.'
        }
    }
    function Update-EditionForm {
        $state = Invoke-DaylightAction 'Status'
        $status.Text = $state
        $version = $mode = ''
        $previous = '-'
        $weather.SelectedIndex = 2
        $detail.SelectedIndex = 2
        if ($state -match '^(.+?)  \|  ([^/]+)/([^ ]+)  \|  .*previous=(.+)$') {
            $mode,$version,$id,$previous = $Matches[1],$Matches[2],$Matches[3],$Matches[4]
            $previewName = 'Daylight'
            if ($version -eq '2.0.0') {
                $name,$group = $id.Split('@')
                $weather.SelectedItem = $dayWeather[$name]
                $detail.SelectedIndex = [array]::IndexOf(@($dayLayers.Keys),$group)
                $previewName = "$($weather.Text)   /   $($detail.Text)"
            }
            $status.Text = "$mode    /    $version    /    $previewName"
            if ($previous -ne '-') { $status.Text += '    /    Previous ' + $previous.Split('/')[0] }
        }
        $actions.Apply.Text = if (!$mode) { 'Install' } elseif ($version -eq '2.0.0') { 'Apply' } else { 'Update' }
        $actions.Enable.Enabled = $mode -eq 'Disabled'
        $actions.Disable.Enabled = $mode -in @('Enabled','Suspended by Potato Mode')
        $actions.Rollback.Enabled = $previous -ne '-'
        $actions.Remove.Enabled = $state -ne 'Not installed'
        foreach ($btn in $actions.Values) {
            $btn.BackColor = if (!$btn.Enabled) { [Drawing.Color]::FromArgb(148,173,207) }
                elseif ($btn.Tag -eq 'Apply') { $lime } else { [Drawing.Color]::FromArgb(37,71,143) }
        }
        Update-EditionSummary
    }
    $hd = Join-Path (Split-Path -Parent $HostExe) 'snow-summit-visible.ahd'
    $materials = [IO.File]::Exists($hd) -and [IO.FileInfo]::new($hd).Length -ge 12
    $weather.Add_SelectedIndexChanged({ Update-EditionSummary })
    $detail.Add_SelectedIndexChanged({ Update-EditionSummary })
    foreach ($id in 'Apply','Enable','Disable','Import','Rollback','Remove') {
        $btn = [Windows.Forms.Button]::new()
        $i = $actions.Count
        $btn.SetBounds((24+180*($i%3)),(247+49*[math]::Floor($i/3)),164,38)
        $btn.Tag = $id
        $btn.Text = @{Apply='Apply';Enable='Enable';Disable='Disable';Import='Open ZIP...';Rollback='Roll back';Remove='Remove'}[$id]
        if ($id -eq 'Apply') { $btn.ForeColor=$form.BackColor }
        $btn.FlatStyle = 'Flat'
        $btn.Add_Click({
            try {
                $actionId = $this.Tag
                if ($actionId -eq 'Import') {
                    $picker = [Windows.Forms.OpenFileDialog]::new()
                    try {
                        $picker.Filter = 'Alpine release (*.zip)|*.zip'
                        $picker.InitialDirectory = $PackDirectory
                        if ($picker.ShowDialog($form) -ne 'OK') { return }
                        Invoke-DaylightAction 'Install' $picker.FileName
                    } finally { $picker.Dispose() }
                } elseif ($actionId -eq 'Apply' -or ($actionId -eq 'Enable' -and $actions.Apply.Text -eq 'Apply')) {
                    $choice = @($dayWeather.Keys)[$weather.SelectedIndex]
                    $layer = @($dayLayers.Keys)[$detail.SelectedIndex]
                    if ($actions.Apply.Text -eq 'Apply') { Invoke-DaylightAction 'Preset' $null $choice $layer }
                    else { Invoke-DaylightAction 'Install' $Pack $choice $layer }
                    if ($actionId -eq 'Enable') { Invoke-DaylightAction 'Enable' }
                } else { Invoke-DaylightAction $actionId }
                Update-EditionForm
            } catch { [void][Windows.Forms.MessageBox]::Show($form,$_.Exception.Message,'Alpine Edition') }
        })
        $actions[$id] = $btn
        $form.Controls.Add($btn)
    }
    try { Update-EditionForm; [void]$form.ShowDialog() } finally { $form.Dispose() }
}
