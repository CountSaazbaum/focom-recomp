function Find-FocomCompanionMedia([string] $FirstDisc) {
    # Only inspect the chosen folder. Suggestions still pass the full media checks.
    $result = @{}
    if (![IO.File]::Exists($FirstDisc)) { return $result }
    $first = [IO.Path]::GetFullPath($FirstDisc)
    $folder = [IO.Path]::GetDirectoryName($first)
    $extension = [IO.Path]::GetExtension($first)
    if ($extension -notin '.iso','.cue') { return $result }
    $patch = [IO.Path]::Combine($folder,'FocomUpdate1_1.exe')
    if ([IO.File]::Exists($patch)) { $result.Update = $patch }
    try {
        $candidates = @([IO.Directory]::EnumerateFiles($folder) | Where-Object {
            $stem = [IO.Path]::GetFileNameWithoutExtension($_)
            $_ -ine $first -and [IO.Path]::GetExtension($_) -in '.iso','.cue' -and
                $stem -match '(?:^|[\s(\[_.-])(?:cd|dis[ck])[\s_.-]*0?2(?:$|[\s)\]_.-])'
        })
        $same = @($candidates | Where-Object { [IO.Path]::GetExtension($_) -eq $extension })
        if ($same.Count) { $candidates = $same }
        if ($candidates.Count -eq 1) { $result.Disc2 = $candidates[0] }
    } catch [IO.IOException], [UnauthorizedAccessException] {
        # Manual input remains available if the drive cannot be listed.
    }
    return $result
}

function Get-FocomSetupError([string] $Detail, $Translations, $Ui) {
    # Keep the SDK error protocol in English. Translate known messages only in the UI.
    if ($Detail -match '(?m)^wrong-input (disc1|disc2|update) ') {
        return $Ui[$Matches[1]+'Help']
    }
    $reason = $Detail -replace '^Setup failed: ', ''
    foreach ($row in $Translations) {
        if ($row.Key -like 'Failure*' -and $row.en -ceq $reason) { return $Ui[$row.Key] }
    }
    return $reason
}

function Show-PortableSetup([string] $Data, [int] $LauncherMonitor, [scriptblock] $Inspect) {
    $screen = Get-FocomLauncherDisplay $LauncherMonitor
    $version = Get-FocomVersion
    $area = $screen.WorkingArea
    $dir = Join-Path $Data 'settings'
    $null = [IO.Directory]::CreateDirectory($dir)
    $languageFile = Join-Path $dir 'language.txt'
    $languages = [ordered]@{ de='Deutsch'; en='English'; es='Español'; fr='Français'; it='Italiano' }
    $code = [Globalization.CultureInfo]::CurrentUICulture.TwoLetterISOLanguageName
    if ([IO.File]::Exists($languageFile)) { $code = [IO.File]::ReadAllText($languageFile).Trim() }
    if (!$languages.Contains($code)) { $code = 'en' }
    $translations = Import-Csv -LiteralPath "$PSScriptRoot\setup.csv" -Delimiter '|' -Encoding utf8
    $ui = @{}
    $form = [Windows.Forms.Form]::new()
    $help = [Windows.Forms.ToolTip]::new()
    $timer = [Windows.Forms.Timer]::new()
    $state = @{ process=$null; suggestions=@{} }
    try {
        $form.StartPosition = 'Manual'
        $form.AutoScaleMode = 'None'
        $form.FormBorderStyle = 'FixedDialog'
        $form.MaximizeBox = $false
        $form.ClientSize = [Drawing.Size]::new(700,438)
        $form.Font = [Drawing.Font]::new('Segoe UI',14,[Drawing.GraphicsUnit]::Pixel)
        $form.BackColor = [Drawing.Color]::FromArgb(22,25,29)
        $form.ForeColor = [Drawing.Color]::Gainsboro
        $gold = [Drawing.Color]::FromArgb(255,208,76)
        $form.Location = [Drawing.Point]::new(($area.Left+($area.Width-$form.Width)/2),($area.Top+($area.Height-$form.Height)/2))
        if (!$area.Contains($form.Bounds)) { throw 'Setup window does not fit on the selected monitor.' }
        function Add-SetupControl($type,$name,$x,$y,$width,$height) {
            $c = New-Object "System.Windows.Forms.$type"
            $c.Name = $name
            $c.SetBounds($x,$y,$width,$height)
            if ($type -eq 'Button') { $c.FlatStyle = 'Flat' }
            if ($type -eq 'Label') { $c.TextAlign = 'MiddleLeft' }
            $form.Controls.Add($c)
            return $c
        }
        $title = Add-SetupControl Label Title 22 14 356 44
        $title.ForeColor = $gold
        $title.Font = [Drawing.Font]::new('Segoe UI Semibold',21,[Drawing.GraphicsUnit]::Pixel)
        $null = Add-SetupControl Label LanguageCaption 398 22 88 28
        $lang = Add-SetupControl ComboBox Language 492 24 182 30
        $lang.DropDownStyle = 'DropDownList'
        $lang.Items.AddRange([object[]]$languages.Values)
        $lang.SelectedItem = $languages[$code]
        $notice = Add-SetupControl Label Notice 24 61 650 44
        $resume = [IO.File]::Exists("$Data\game\media-manifest.json")
        $names = 'Disc1','Disc2','Update'
        $browse = {
            param($sender)
            $key = $sender.Tag
            $picker = [Windows.Forms.OpenFileDialog]::new()
            try {
                $picker.Title = $ui[$key]
                $picker.Filter = if ($key -eq 'Update') { 'FocomUpdate1_1.exe|*.exe' } else { 'ISO / CUE|*.iso;*.cue' }
                $picker.RestoreDirectory = $true
                if ($picker.ShowDialog($form) -eq 'OK') {
                    $form.Controls[$key].Text = $picker.FileName
                    if ($key -eq 'Disc1') {
                        $suggested = Find-FocomCompanionMedia $picker.FileName
                        foreach ($other in 'Disc2','Update') {
                            $inputField = $form.Controls[$other]
                            if (!$inputField.Text -or $inputField.Text -eq $state.suggestions[$other]) {
                                $inputField.Text = [string]$suggested[$other]
                                $state.suggestions[$other] = $inputField.Text
                            }
                        }
                    } else { $state.suggestions.Remove($key) }
                }
            } finally { $picker.Dispose() }
        }
        for ($i=0; $i -lt 3; $i++) {
            $k = $names[$i]
            $y = 120 + 46*$i
            $null = Add-SetupControl Label ($k+'Caption') 24 $y 95 27
            $field = Add-SetupControl TextBox $k 122 $y 414 27
            $pick = Add-SetupControl Button ($k+'Pick') 546 ($y-3) 128 32
            $pick.Tag = $k
            $pick.Add_Click($browse)
            $pick.Enabled = $field.Enabled = !$resume
        }
        $bar = Add-SetupControl ProgressBar Progress 24 264 650 16
        $status = Add-SetupControl Label Status 24 287 650 68
        $cancel = Add-SetupControl Button Cancel 334 372 140 42
        $cancel.DialogResult = 'Cancel'
        $form.CancelButton = $cancel
        $go = Add-SetupControl Button Prepare 484 372 190 42
        $go.ForeColor = $form.BackColor
        $go.BackColor = $gold
        $form.AcceptButton = $go
        $localize = {
            $langKey = @($languages.Keys)[$lang.SelectedIndex]
            foreach ($row in $translations) { $ui[$row.Key] = $row.$langKey }
            $title.Text = $ui.Title
            $form.Text = "$($ui.Title)  /  $version"
            $notice.Text = $ui.Notice
            $status.Text = if ($resume) { $ui.Retry } else { $ui.Wait }
            foreach ($k in $names) { $form.Controls[$k+'Pick'].Text = $ui.Browse }
            foreach ($k in @($names)+@('Language','Cancel','Prepare')) {
                $caption = $form.Controls[$k+'Caption']
                if ($caption) { $caption.Text = $ui[$k] } else { $form.Controls[$k].Text = $ui[$k] }
                foreach ($c in $form.Controls[$k],$form.Controls[$k+'Pick'],$caption) {
                    if ($c) {
                        $c.AccessibleDescription = $ui[$k+'Help']
                        $help.SetToolTip($c, $c.AccessibleDescription)
                    }
                }
            }
        }
        & $localize
        $lang.Add_SelectedIndexChanged($localize)
        $busy = {
            param($running)
            foreach ($k in $names) {
                $form.Controls[$k].Enabled = $form.Controls[$k+'Pick'].Enabled = !$running -and !$resume
            }
            $go.Enabled = $lang.Enabled = $cancel.Enabled = !$running
        }
        $go.Add_Click({
            try {
                $psi = [Diagnostics.ProcessStartInfo]::new($env:FOCOM_PORTABLE_PYTHON)
                $psi.UseShellExecute = $false
                $psi.CreateNoWindow = $true
                $psi.RedirectStandardOutput = $psi.RedirectStandardError = $true
                $psi.StandardOutputEncoding = $psi.StandardErrorEncoding = [Text.Encoding]::UTF8
                foreach ($token in '-I','-B',"$PSScriptRoot\prepare.py",'--prepare','--data',$Data) {
                    $psi.ArgumentList.Add($token)
                }
                if (!$resume) {
                    foreach ($key in $names) {
                        $value = $form.Controls[$key].Text.Trim().Trim('"')
                        if (![IO.File]::Exists($value)) { $status.Text = $ui[$key+'Help']; return }
                        $psi.ArgumentList.Add('--'+$key.ToLowerInvariant()+'='+$value)
                    }
                }
                [IO.File]::WriteAllText($languageFile, @($languages.Keys)[$lang.SelectedIndex])
                $state.process = [Diagnostics.Process]::Start($psi)
                $state.started = [Diagnostics.Stopwatch]::StartNew()
                $state.message = ''
                $bar.Value = 0
                $state.line = $state.process.StandardOutput.ReadLineAsync()
                $state.errors = $state.process.StandardError.ReadToEndAsync()
                & $busy $true
                $status.Text = $ui.Wait
                $timer.Start()
            } catch {
                $status.Text = $ui.StartError
                Write-Warning $_.Exception.Message
            }
        })
        $timer.Interval = 200
        $timer.Add_Tick({
            $job = $state.process
            while ($state.line -and $state.line.IsCompleted) {
                $line = $state.line.Result
                if ($null -eq $line) { $state.line = $null; break }
                if ($line -match '^progress ([0-9.]+) (.*)$') {
                    $bar.Value = [int](100 * [double]$Matches[1])
                    $state.message = $Matches[2]
                }
                $state.line = $job.StandardOutput.ReadLineAsync()
            }
            $elapsed = $state.started.Elapsed.ToString('hh\:mm\:ss')
            $status.Text = $ui.Wait + [Environment]::NewLine + "$elapsed    $($bar.Value)%    $($state.message)"
            if (!$job.HasExited -or $state.line -or !$state.errors.IsCompleted) { return }
            $timer.Stop()
            $exitCode = $job.ExitCode
            $job.Dispose()
            $state.process = $null
            if (!$exitCode) { $form.DialogResult = 'OK'; return }
            & $busy $false
            $detail = Get-FocomSetupError $state.errors.Result.Trim() $translations $ui
            $status.Text = $ui.Error + [Environment]::NewLine + $detail
        })
        $form.Add_FormClosing({ param($sender,$eventArgs) $eventArgs.Cancel = $null -ne $state.process })
        if ($Inspect) { & $Inspect $form $help; return }
        return $form.ShowDialog() -eq 'OK'
    } finally {
        $timer.Dispose()
        $help.Dispose()
        $form.Dispose()
    }
}
