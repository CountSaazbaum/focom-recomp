# Windows launcher. The game and its OpenGL context are created only after OK.
. (Join-Path $PSScriptRoot 'display.ps1')
. (Join-Path $PSScriptRoot 'version.ps1')

function Invoke-FocomLauncherSound([string] $Directory, [string] $Cue) {
    # Optional CD assets. Never substitute a Windows alert or fail a launch.
    try {
        $path = [IO.Path]::Combine($Directory, "$Cue.WAV")
        if (![IO.File]::Exists($path)) { return $false }
        if (!('Focom.LauncherAudio' -as [type])) {
            Add-Type -Namespace Focom -Name LauncherAudio -ErrorAction Stop -MemberDefinition @'
[System.Runtime.InteropServices.DllImport("winmm.dll", CharSet = System.Runtime.InteropServices.CharSet.Unicode)]
public static extern bool PlaySound(string file, System.IntPtr module, uint flags);
'@
        }
        $flags = 0x20002 # SND_FILENAME | SND_NODEFAULT
        # The host stays alive during play. Only the short exit cue needs
        # synchronous playback before PowerShell terminates.
        if ($Cue -ne 'BACK') { $flags = $flags -bor 1 }
        if ($Cue -eq 'HOVER') { $flags = $flags -bor 0x10 } # SND_NOSTOP
        return [Focom.LauncherAudio]::PlaySound($path, [IntPtr]::Zero, $flags)
    } catch { return $false }
}

function Read-FocomOptions([string] $Path) {
    $values = Get-Content -LiteralPath $Path -Raw -ErrorAction Stop | ConvertFrom-Json -AsHashtable -ErrorAction Stop
    if ($values -is [hashtable] -and $values.Count -eq 6) {
        foreach ($name in 'EnableDebugger','SkipIntro','ShowFps') { $values[$name] = $true }
    }
    if ($values -is [hashtable] -and !$values.ContainsKey('VertexWorkers')) { $values.VertexWorkers = 'auto' }
    if ($values -is [hashtable]) {
        foreach ($name in 'Fullscreen','VSync') {
            if (!$values.ContainsKey($name)) { $values[$name] = $false }
        }
    }
    if ($values -is [hashtable] -and $values.Count -eq 12 -and
        !$values.ContainsKey('Msaa') -and !$values.ContainsKey('Anisotropy')) {
        $values.Msaa = [long]1
        $values.Anisotropy = [long]1
    }
    # Older files have no display preference. Resolve zero to the current primary.
    if ($values -is [hashtable] -and $values.Count -eq 14 -and
        !$values.ContainsKey('PlaytestMonitor') -and !$values.ContainsKey('RefreshRate') -and
        !$values.ContainsKey('UnlimitedCommandPoints')) {
        $values.PlaytestMonitor = [long]0
        $values.RefreshRate = [long]0
        $values.UnlimitedCommandPoints = $false
    }
    if ($values -is [hashtable] -and !$values.ContainsKey('WideMovies')) { $values.WideMovies = $false }
    if ($values -is [hashtable] -and !$values.ContainsKey('ExpandedHud')) { $values.ExpandedHud = $false }
    if ($values -is [hashtable] -and !$values.ContainsKey('AudioThread')) { $values.AudioThread = $false }
    if ($values -isnot [hashtable] -or $values.Count -ne 20 -or $values.WideMovies -isnot [bool] -or
        $values.AudioThread -isnot [bool] -or
        $values.ExpandedHud -isnot [bool] -or
        $values.PlaytestMonitor -isnot [long] -or $values.PlaytestMonitor -lt 0 -or
        $values.PlaytestMonitor -gt [int]::MaxValue -or
        $values.RefreshRate -isnot [long] -or $values.RefreshRate -lt 0 -or $values.RefreshRate -gt 65535 -or
        ($values.RefreshRate -and !$values.Fullscreen) -or $values.UnlimitedCommandPoints -isnot [bool] -or
        $values.Fullscreen -isnot [bool] -or $values.VSync -isnot [bool] -or
        ($values.Fullscreen -and !$values.FitWindow) -or
        $values.VertexWorkers -isnot [string] -or $values.VertexWorkers -cnotin 'auto','0','1','2','3','4' -or
        $values.EnableDebugger -isnot [bool] -or $values.SkipIntro -isnot [bool] -or
        $values.ShowFps -isnot [bool] -or
        $values.GameResolution -isnot [string] -or
        $values.GameResolution -notin $FocomDisplayModes -or
        $values.Msaa -isnot [long] -or $values.Msaa -notin 1,2,4,8 -or
        $values.Anisotropy -isnot [long] -or $values.Anisotropy -notin 1,2,4,8,16 -or
        ($values.Msaa -gt 1 -and $values.GlWindowScale -gt 1) -or
        $values.GlWindowScale -isnot [long] -or $values.GlWindowScale -notin 1,2,3 -or
        $values.OpenGl -isnot [bool] -or (!$values.OpenGl -and ($values.GlWindowScale -ne 1 -or
            $values.GameResolution -in $FocomWideModes -or $values.VSync -or
            $values.Msaa -ne 1 -or $values.Anisotropy -ne 1)) -or
        $values.FitWindow -isnot [bool] -or $values.ReferenceGraphics -isnot [bool] -or
        $values.CameraSoundListener -isnot [bool]) { throw 'Invalid launch settings.' }
    return $values
}

function Get-FocomLauncherDisplay([int] $Number) {
    Add-Type -AssemblyName System.Windows.Forms
    if (!$Number) {
        $primary = [Windows.Forms.Screen]::PrimaryScreen
        if (!$primary) { throw 'Windows did not report a primary display.' }
        return $primary
    }
    $targets = @([Windows.Forms.Screen]::AllScreens | Where-Object DeviceName -eq "\\.\DISPLAY$Number")
    if ($targets.Count -ne 1) { throw "Launcher display DISPLAY$Number is missing or ambiguous." }
    return $targets[0]
}

function Get-FocomDefaults {
    return @{GameResolution='1024x768'; OpenGl=$true; GlWindowScale=1; Msaa=1; Anisotropy=1
                  PlaytestMonitor=0; RefreshRate=0; UnlimitedCommandPoints=$false
                  FitWindow=$true; Fullscreen=$false; VSync=$false; ReferenceGraphics=$true; CameraSoundListener=$true
                  EnableDebugger=$true; SkipIntro=$true; WideMovies=$false; ExpandedHud=$false; AudioThread=$false
                  ShowFps=$true; VertexWorkers='auto'}
}

function Show-FocomLauncher([string] $Root, [string] $Notice, [scriptblock] $Inspect, [int] $LauncherMonitor,
                           [switch] $English, [switch] $Update11, [string] $PortableData) {
    $launcherDisplay = Get-FocomLauncherDisplay $LauncherMonitor
    $area = $launcherDisplay.WorkingArea
    $dir = Join-Path $Root 'local\spieltest-host'
    $prefs = $dir
    $suffix = if ($English) { '-en' } else { '' }
    if ($PortableData) {
        $dir = Join-Path $PortableData 'game\launcher'
        $prefs = Join-Path $PortableData 'settings'
        $null = [IO.Directory]::CreateDirectory($prefs)
        $suffix = ''
    }
    $sounds = Join-Path $dir 'launcher-sounds'
    $settings = Join-Path $prefs "launcher$suffix.json"
    $previous = Join-Path $prefs "previous$suffix.json"
    $languageFile = Join-Path $prefs "language$suffix.txt"
    $languages = [ordered]@{ de='Deutsch'; en='English'; es='Español'; fr='Français'; it='Italiano' }
    $code = if ($English) { 'en' } else { 'de' }
    if (Test-Path -LiteralPath $languageFile) {
        $saved = ([string](Get-Content -LiteralPath $languageFile -Raw -ErrorAction SilentlyContinue)).Trim()
        if ($languages.Contains($saved)) { $code = $saved }
    }
    $translations = Import-Csv -LiteralPath (Join-Path $PSScriptRoot 'launcher-languages.csv') -Delimiter '|' -Encoding utf8
    $ui = @{}
    foreach ($row in $translations) { $ui[$row.Key] = $row.$code }
    $defaults = Get-FocomDefaults
    $current = $defaults
    if (Test-Path -LiteralPath $settings) {
        try { $current = Read-FocomOptions $settings }
        catch { $Notice = $ui.Invalid }
    }
    $tips = Import-Csv -LiteralPath (Join-Path $PSScriptRoot 'launcher-tips.csv') -Delimiter '|' -Encoding utf8
    $help = [Windows.Forms.ToolTip]::new()
    $help.ShowAlways = $true
    $help.InitialDelay = 350
    $help.ReshowDelay = 100
    $help.AutoPopDelay = 12000
    $form = [Windows.Forms.Form]::new()
    $guard = [Windows.Forms.Timer]::new()
    $art = $null
    $gameIcon = $null
    try {
        $version = if ($Update11) { Get-FocomVersion }
        $form.Text = if ($Update11) { "Force Commander  /  Recomp $version" } else { 'Force Commander  /  Recomp' }
        $form.FormBorderStyle = 'None'
        $form.MaximizeBox = $false
        $form.MinimizeBox = $false
        if ($PortableData) {
            $original = Join-Path $PortableData 'game\Focom.exe'
            if ([IO.File]::Exists($original)) {
                try { $gameIcon = [Drawing.Icon]::ExtractAssociatedIcon($original) }
                catch { Write-Verbose 'Game icon unavailable' }
            }
        }
        $form.ShowIcon = $null -ne $gameIcon
        if ($gameIcon) { $form.Icon = $gameIcon }
        $form.StartPosition = 'Manual'
        $form.AutoScaleMode = 'None'
        $form.BackColor = [Drawing.Color]::FromArgb(22,25,29)
        $form.ForeColor = [Drawing.Color]::FromArgb(242,236,219)
        $gold = [Drawing.Color]::FromArgb(244,190,103)
        $muted = [Drawing.Color]::FromArgb(187,196,202)
        $scale = [Math]::Min(1.35,[Math]::Min(($area.Width-32)/920,($area.Height-70)/640))
        if ($scale -lt 0.72) { throw "The working area on $($launcherDisplay.DeviceName) is too small." }
        $form.ClientSize = [Drawing.Size]::new(920*$scale,640*$scale)
        $form.Font = [Drawing.Font]::new('Segoe UI',[single](15*$scale),[Drawing.GraphicsUnit]::Pixel)
        function Add-Entry($type,$name,$text,$x,$y,$w,$h) {
            $c = New-Object "System.Windows.Forms.$type"
            $c.Name = $name
            $c.Text = $text
            $c.SetBounds(($x*$scale),($y*$scale),($w*$scale),($h*$scale))
            if ($type -eq 'Label') { $c.TextAlign = 'MiddleLeft' }
            if ($type -eq 'Button') {
                $c.FlatStyle = 'Flat'
                $c.FlatAppearance.BorderColor = [Drawing.Color]::FromArgb(92,99,106)
                $c.BackColor = [Drawing.Color]::FromArgb(42,47,53)
                $c.Cursor = 'Hand'
            }
            if ($type -eq 'ComboBox') {
                $c.DropDownStyle = 'DropDownList'
                $c.FlatStyle = 'Flat'
                $c.BackColor = [Drawing.Color]::FromArgb(47,54,62)
                $c.ForeColor = $form.ForeColor
            }
            $form.Controls.Add($c)
            return $c
        }
        $banner = Add-Entry Label Banner 'FORCE COMMANDER' 24 24 508 426
        $banner.TextAlign = 'MiddleCenter'
        $banner.ForeColor = $gold
        $path = Join-Path $dir 'FOCOMG.BMP'
        if ((Test-Path -LiteralPath $path) -and (Get-FileHash -LiteralPath $path).Hash -eq '259BAECDE233FE1D82CD5ED7B2D34F7B9D8CDDB64A9EDB825DF14AD84F23B999') {
            $source = [Drawing.Bitmap]::new($path)
            try {
                # The bottom of the CD bitmap contains button sprites.
                $art = $source.Clone([Drawing.Rectangle]::new(0,0,508,426),$source.PixelFormat)
                $banner.Text = ''
                $banner.BackgroundImage = $art
                $banner.BackgroundImageLayout = 'Stretch'
            } finally { $source.Dispose() }
        }
        $debugCheck = Add-Entry CheckBox EnableDebugger '' 24 459 119 35
        $introCheck = Add-Entry CheckBox SkipIntro '' 148 459 185 35
        $fpsCheck = Add-Entry CheckBox ShowFps '' 348 459 174 35
        # Keep the existing renderer and settings keys behind one exclusive choice.
        $aaModes = [ordered]@{
            'Off'     = @{ Msaa=1; GlWindowScale=1 }
            'MSAA 2×' = @{ Msaa=2; GlWindowScale=1 }
            'MSAA 4×' = @{ Msaa=4; GlWindowScale=1 }
            'MSAA 8×' = @{ Msaa=8; GlWindowScale=1 }
            'SSAA 4×' = @{ Msaa=1; GlWindowScale=2 }
            'SSAA 9×' = @{ Msaa=1; GlWindowScale=3 }
        }
        $null = Add-Entry Label AntiAliasingCaption '' 24 501 120 30
        $aa = Add-Entry ComboBox AntiAliasing '' 144 501 108 30
        $aa.Items.AddRange([object[]]$aaModes.Keys)
        $afValues = @(1,2,4,8,16)
        $null = Add-Entry Label AfCaption '' 271 501 161 30
        $af = Add-Entry ComboBox Anisotropy '' 432 501 90 30
        $af.Items.AddRange(@($ui.Off,'2 ×','4 ×','8 ×','16 ×'))
        $null = Add-Entry Label LanguageCaption '' 24 541 219 30
        $languageBox = Add-Entry ComboBox Language '' 250 541 272 30
        $languageBox.Items.AddRange([object[]]$languages.Values)
        $languageBox.SelectedItem = $languages[$code]
        $status = Add-Entry Label Status '' 24 575 508 55
        $status.ForeColor = $muted
        $gameKey = if ($English) { 'GameEN' } else { 'GameDE' }
        $title = Add-Entry Label Heading '' 564 18 332 44
        $title.Font = [Drawing.Font]::new('Segoe UI Semibold',[single](27*$scale),[Drawing.GraphicsUnit]::Pixel)
        $title.ForeColor = $gold
        function Add-Choice($name,$y,$items) {
            $null = Add-Entry Label ($name+'Caption') '' 565 $y 133 30
            $box = Add-Entry ComboBox $name '' 698 $y 198 30
            $box.Items.AddRange([object[]]$items)
            return $box
        }
        # Primary first, independent of the window location and display numbering.
        $screens = @(Get-FocomGameDisplays)
        $displayIds = @(foreach ($target in $screens) { [int]($target.DeviceName -replace '^.*DISPLAY','') })
        $monitor = Add-Choice Monitor 63 @($ui.NoMonitor)
        $monitor.Enabled = $screens.Count -gt 1
        $renderer = Add-Choice Renderer 101 @('OpenGL 4.0',$ui.Software)
        $resolution = Add-Choice Resolution 139 $FocomDisplayModes
        $resolution.MaxDropDownItems = 12
        $resolution.FormattingEnabled = $true
        $resolution.Add_Format({
            param($sender, $item)
            if ($item.ListItem -in $FocomWideModes) {
                $item.Value = "$($item.ListItem -replace 'x',' × ')   ·   $(Get-FocomAspect $item.ListItem)"
            }
        })
        $frequency = Add-Choice RefreshRate 177 @($ui.Desktop)
        $window = Add-Choice WindowMode 215 @($ui.Fit,$ui.Original,$ui.Borderless)
        $raster = Add-Entry Label Raster '' 565 253 234 31
        $sync = Add-Entry CheckBox VSync '&VSync' 801 253 96 31
        $raster.ForeColor = $gold
        $wideMovies = Add-Entry CheckBox WideMovies '' 565 286 332 22
        $graphics = Add-Entry CheckBox Graphics '' 565 309 332 24
        $audio = Add-Entry CheckBox Audio '' 565 334 332 24
        $audioThread = Add-Entry CheckBox AudioThread '' 565 359 332 24
        $audioThread.Visible = [bool]$Update11
        $pointsCheck = Add-Entry CheckBox UnlimitedCommandPoints '' 565 384 332 24
        $hudCheck = Add-Entry CheckBox ExpandedHud '' 565 409 332 24
        $hudCheck.Visible = [bool]$Update11
        $workerValues = @('auto','0','1','2','3','4')
        $workers = Add-Choice VertexWorkers 437 $workerValues
        $reset = Add-Entry Button Reset '' 565 474 157 39
        $restore = Add-Entry Button Restore '' 730 474 166 39
        $restore.Enabled = Test-Path -LiteralPath $previous
        $cancel = Add-Entry Button Cancel '' 565 523 119 50
        $cancel.DialogResult = 'Cancel'
        $start = Add-Entry Button Start '' 694 523 202 50
        $start.Enabled = $screens.Count -gt 0
        $start.BackColor = $gold
        $start.ForeColor = $form.BackColor
        $standalone = $PortableData -and !$env:RECOMPLAUNCHER_DATA -and $env:RECOMPLAUNCHER -ne '1' -and
                      ([IO.Path]::GetFullPath($PortableData) -eq [IO.Path]::Combine($Root, 'recompdata'))
        if ($standalone -or ($Inspect -and $PortableData -and !$env:RECOMPLAUNCHER_DATA -and $env:RECOMPLAUNCHER -ne '1')) {
            . (Join-Path $PSScriptRoot '..\portable\update_ui.ps1')
            $update = Add-Entry Button CheckUpdates '' 565 580 212 39
            $backups = Add-Entry Button Backups '' 785 580 111 39
            $update.Add_Click({
                if (Show-FocomUpdates $form $Root $LauncherMonitor (@($languages.Keys)[$languageBox.SelectedIndex])) {
                    $form.DialogResult = 'Cancel'
                }
            })
            $backups.Add_Click({
                $null = Show-FocomUpdates $form $Root $LauncherMonitor (@($languages.Keys)[$languageBox.SelectedIndex]) -Backups
            })
            if ($env:FOCOM_UPDATE_RESULT -in 'UpdateDone','UpdateFailed') {
                $Notice = (Get-UpdateText $code)[$env:FOCOM_UPDATE_RESULT]
                $env:FOCOM_UPDATE_RESULT = $null
            }
        }
        if ($Update11 -and !$PortableData) {
            $legacy = Add-Entry CheckBox LegacySaves '' 565 580 332 39
            $legacy.Add_CheckedChanged({
                $hudCheck.Enabled = !$legacy.Checked
                $audioThread.Enabled = !$legacy.Checked
            })
        }
        $form.AcceptButton = $start
        $form.CancelButton = $cancel
        $loadRates = {
            if (!$screens.Count) { $frequency.Enabled = $false; return }
            $device = $screens[$monitor.SelectedIndex].DeviceName
            $size = $resolution.SelectedItem
            if (!$size) { return }
            $frequency.Items.Clear()
            $frequency.Tag = @(0)
            try {
                $info = Get-FocomRefreshModes $device $size
                $desktop = if ($info.Desktop.Hz -gt 1) { "$($ui.Desktop) · $($info.Desktop.Hz) Hz" } else { $ui.Desktop }
                $null = $frequency.Items.Add($desktop)
                foreach ($mode in $info.Modes) {
                    $frequency.Tag += $mode.Hz
                    $null = $frequency.Items.Add("$($mode.Hz) Hz · $($ui.Full)")
                }
            } catch {
                $null = $frequency.Items.Add($ui.Desktop)
                $status.Text = $ui.Rates
            }
            $frequency.SelectedIndex = 0
            $frequency.Enabled = $frequency.Items.Count -gt 1
        }
        $refresh = {
            $targetArea = if ($screens.Count) { $screens[$monitor.SelectedIndex].WorkingArea } else { $area }
            $gl = $renderer.SelectedIndex -eq 0
            $wide = $resolution.SelectedItem -in $FocomWideModes
            $workers.Enabled = $gl
            $sync.Enabled = $gl
            if (!$gl) {
                $sync.Checked = $false
                if ($wide) { $resolution.SelectedItem = '1024x768'; return }
            }
            $aa.Enabled = $gl
            $af.Enabled = $gl
            if (!$gl) { $aa.SelectedIndex = 0; $af.SelectedIndex = 0 }
            if ($resolution.SelectedItem -and $aa.SelectedIndex -ge 0) {
                [int]$w,[int]$h = $resolution.SelectedItem -split 'x'
                $n = $aaModes[$aa.SelectedIndex].GlWindowScale
                $raster.Text = "$($ui.RasterLabel)  $($w*$n) × $($h*$n) px"
                if ($window.SelectedIndex -eq 1 -and ($w -gt $targetArea.Width-18 -or $h -gt $targetArea.Height-45)) {
                    $window.SelectedIndex=0
                }
            }
        }
        $apply = {
            param($opt)
            $savedIndex = $displayIds.IndexOf([int]$opt.PlaytestMonitor)
            $monitor.SelectedIndex = [Math]::Max(0, $savedIndex)
            $renderer.SelectedIndex = [int](!$opt.OpenGl)
            $sync.Checked = $opt.VSync
            $resolution.SelectedItem = $opt.GameResolution
            $window.SelectedIndex = if ($opt.Fullscreen) { 2 } else { [int](!$opt.FitWindow) }
            for ($i=0; $i -lt $aaModes.Count; $i++) {
                if ($aaModes[$i].Msaa -eq $opt.Msaa -and $aaModes[$i].GlWindowScale -eq $opt.GlWindowScale) {
                    $aa.SelectedIndex = $i
                    break
                }
            }
            $af.SelectedIndex = $afValues.IndexOf([int]$opt.Anisotropy)
            $graphics.Checked = $opt.ReferenceGraphics
            $audio.Checked = $opt.CameraSoundListener
            $debugCheck.Checked = $opt.EnableDebugger
            $introCheck.Checked = $opt.SkipIntro
            $wideMovies.Checked = $opt.WideMovies
            $hudCheck.Checked = $opt.ExpandedHud
            $audioThread.Checked = $opt.AudioThread
            $fpsCheck.Checked = $opt.ShowFps
            $workers.SelectedIndex = $workerValues.IndexOf($opt.VertexWorkers)
            $pointsCheck.Checked = $opt.UnlimitedCommandPoints
            & $loadRates
            if ($opt.PlaytestMonitor -and $savedIndex -lt 0) {
                $status.Text = $ui.Missing
            } elseif ($opt.RefreshRate -and $screens.Count) {
                $rateIndex = [array]::IndexOf([int[]]$frequency.Tag, [int]$opt.RefreshRate)
                if ($rateIndex -gt 0) { $frequency.SelectedIndex = $rateIndex }
                else { $status.Text = $ui.RateMissing }
            }
            & $refresh
        }
        $localize = {
            $selectedCode = @($languages.Keys)[$languageBox.SelectedIndex]
            foreach ($tip in $tips) {
                $caption = if ($tip.Key -eq 'Anisotropy') { 'AfCaption' } else { $tip.Key+'Caption' }
                foreach ($name in $tip.Key,$caption) {
                    $control = $form.Controls[$name]
                    if ($control) {
                        $control.AccessibleDescription = $tip.$selectedCode
                        $help.SetToolTip($control, $tip.$selectedCode)
                    }
                }
            }
            foreach ($row in $translations) {
                $ui[$row.Key] = $row.$selectedCode
                $control = $form.Controls[$row.Key]
                if ($control) { $control.Text = $ui[$row.Key] }
            }
            foreach ($box in $languageBox,$monitor,$renderer,$resolution,$frequency,$window,$workers,$aa) {
                $box.AccessibleName = $ui[$box.Name+'Caption']
            }
            $af.AccessibleName = $ui.AfCaption
            $aa.Items[0] = $ui.Off
            $af.Items[0] = $ui.Off
            $renderer.Items[1] = $ui.Software
            $window.Items[0] = $ui.Fit
            $window.Items[1] = $ui.Original
            $window.Items[2] = $ui.Borderless
            $workers.Items[0] = $ui.Auto
            $workers.Items[1] = $ui.Main
            $workers.Items[2] = "1 $($ui.Worker)"
            foreach ($i in 2..4) { $workers.Items[$i+1] = "$i $($ui.Workers)" }
            $rate = $frequency.SelectedIndex
            for ($i=0; $i -lt $screens.Count; $i++) {
                $bounds = $screens[$i].Bounds
                if ($monitor.Items.Count -le $i) { $null = $monitor.Items.Add('') }
                $monitor.Items[$i] = "$($ui.MonitorName) $($displayIds[$i]) · $($bounds.Width) × $($bounds.Height)"
            }
            if (!$screens.Count) { $monitor.Items[0] = $ui.NoMonitor }
            # A DropDownList can retain the old caption after replacing an item.
            foreach ($box in $monitor,$renderer,$window,$workers,$aa,$af) {
                if ($box.SelectedIndex -ge 0) { $box.Text = $box.SelectedItem }
            }
            $status.Text = "$($ui[$gameKey])  ·  Windows Recomp"
            if ($Update11) { $status.Text += " $version" }
            if ($resolution.SelectedItem) {
                & $loadRates
                if ($rate -ge 0 -and $rate -lt $frequency.Items.Count) { $frequency.SelectedIndex = $rate }
                & $refresh
            }
        }
        & $localize
        $monitor.SelectedIndex = 0
        if ($Notice) { $status.Text = $Notice }
        $languageBox.Add_SelectedIndexChanged($localize)
        & $apply $current
        # User actions only. Applying a preset or populating a list must
        # not play a click for each control changed by the launcher.
        $hoverCue = { $null = Invoke-FocomLauncherSound $sounds 'HOVER' }
        $clickCue = { $null = Invoke-FocomLauncherSound $sounds 'CLICK' }
        foreach ($control in $form.Controls) {
            if ($control -is [Windows.Forms.ComboBox]) {
                $control.Add_MouseEnter($hoverCue)
                $control.Add_SelectionChangeCommitted($clickCue)
            } elseif ($control -is [Windows.Forms.ButtonBase]) {
                $control.Add_MouseEnter($hoverCue)
                if ($control -ne $start -and $control -ne $cancel) { $control.Add_Click($clickCue) }
            }
        }
        $cancel.Add_Click({ $null = Invoke-FocomLauncherSound $sounds 'BACK' })
        foreach ($box in $monitor,$renderer,$aa,$window) { $box.Add_SelectedIndexChanged($refresh) }
        $sync.Add_CheckedChanged($refresh)
        $monitor.Add_SelectedIndexChanged($loadRates)
        $frequency.Add_SelectedIndexChanged({
            if ($frequency.SelectedIndex -gt 0) { $window.SelectedIndex = 2 }
        })
        $window.Add_SelectedIndexChanged({
            if ($window.SelectedIndex -ne 2) { $frequency.SelectedIndex = 0 }
        })
        $resolution.Add_SelectedIndexChanged({
            & $loadRates
            if ($resolution.SelectedItem -in $FocomWideModes) { $renderer.SelectedIndex = 0 }
            & $refresh
        })
        $reset.Add_Click({ & $apply $defaults })
        $restore.Add_Click({
            try { & $apply (Read-FocomOptions $previous) }
            catch { $status.Text = $ui.PreviousError }
        })
        $saveOptions = {
            $failure = $ui.DisplayChanged
            try {
                $number = $displayIds[$monitor.SelectedIndex]
                $target = Get-FocomDisplay -Number $number -Manual
                if (!$target.Bounds.Equals($screens[$monitor.SelectedIndex].Bounds)) {
                    throw 'Display layout changed. Reopen the launcher.'
                }
                $hz = [int]$frequency.Tag[$frequency.SelectedIndex]
                if ($hz) {
                    $failure = $ui.Rates
                    $null = Resolve-FocomRefreshMode $target $resolution.SelectedItem $hz
                }
                $failure = $ui.SaveError
                $quality = $aaModes[$aa.SelectedIndex]
                $options = @{ GameResolution=$resolution.SelectedItem; GlWindowScale=$quality.GlWindowScale
                    PlaytestMonitor=$number; RefreshRate=$hz; UnlimitedCommandPoints=$pointsCheck.Checked
                    Msaa=$quality.Msaa; Anisotropy=$afValues[$af.SelectedIndex]
                    VertexWorkers=$workerValues[$workers.SelectedIndex]
                    EnableDebugger=$debugCheck.Checked; SkipIntro=$introCheck.Checked; ShowFps=$fpsCheck.Checked
                    WideMovies=$wideMovies.Checked; ExpandedHud=$hudCheck.Checked
                    AudioThread=$audioThread.Checked
                    OpenGl=($renderer.SelectedIndex -eq 0); FitWindow=($window.SelectedIndex -ne 1)
                    Fullscreen=($window.SelectedIndex -eq 2); VSync=$sync.Checked
                    ReferenceGraphics=$graphics.Checked; CameraSoundListener=$audio.Checked }
                $tmp = "$settings.$PID.tmp"
                $options | ConvertTo-Json | Set-Content -LiteralPath $tmp -Encoding utf8 -ErrorAction Stop
                $form.Tag = Read-FocomOptions $tmp
                $form.Tag.PlaytestMonitor = $number
                if ($Update11 -and !$PortableData) { $form.Tag.LegacySaves = $legacy.Checked }
                if (Test-Path -LiteralPath $settings) {
                    if ($current -ne $defaults -and (Compare-Object (Get-Content -LiteralPath $settings) (Get-Content -LiteralPath $tmp))) {
                        Copy-Item -LiteralPath $settings -Destination $previous -Force -ErrorAction Stop
                    }
                }
                [IO.File]::Move($tmp,$settings,$true)
                [IO.File]::WriteAllText($languageFile, @($languages.Keys)[$languageBox.SelectedIndex])
                $null = Invoke-FocomLauncherSound $sounds 'START'
                $form.DialogResult = 'OK'
            } catch { $status.Text = $failure; Write-Warning $_.Exception.Message }
        }
        $start.Add_Click($saveOptions)
        $form.Location = [Drawing.Point]::new(($area.Left+($area.Width-$form.Width)/2),($area.Top+($area.Height-$form.Height)/2))
        if (!$area.Contains($form.Bounds)) { throw "The launcher does not fit on $($launcherDisplay.DeviceName)." }
        $checkLocation = {
            try {
                $display = Get-FocomLauncherDisplay $LauncherMonitor
                if ($display.DeviceName -ne $launcherDisplay.DeviceName -or
                    !$display.Bounds.Contains($form.Bounds)) { $form.Close() }
            } catch { $form.Close() }
        }
        $guard.Interval = 500
        $guard.Add_Tick($checkLocation)
        $form.Add_Shown($checkLocation)
        $form.Add_Shown({ $null = Invoke-FocomLauncherSound $sounds 'OPEN' })
        if ($Inspect) {
            & $Inspect $form $saveOptions $help
            if ($form.DialogResult -eq 'OK') { return $form.Tag }
            return
        }
        $guard.Start()
        if ($form.ShowDialog() -eq 'OK') { return $form.Tag }
    } finally {
        $guard.Dispose()
        $help.Dispose()
        $form.Dispose()
        if ($gameIcon) { $gameIcon.Dispose() }
        if ($art) { $art.Dispose() }
    }
}
