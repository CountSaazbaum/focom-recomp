# Called only by the standalone launcher. Keep the form responsive during
# network requests, copying, verification and an optional local rebuild.
function Get-UpdateText([string] $Language) {
    $labels = @{}
    foreach ($row in (Import-Csv -LiteralPath "$PSScriptRoot\update_ui.csv" -Delimiter '|' -Encoding utf8)) {
        $labels[$row.Key] = $row.$Language
    }
    return $labels
}

function Show-FocomUpdates($Owner, [string] $Root, [int] $Monitor, [string] $Language,
                           [switch] $Backups, [scriptblock] $Inspect) {
    $text = Get-UpdateText $Language
    $dialog = [Windows.Forms.Form]::new()
    $timer = [Windows.Forms.Timer]::new()
    $tips = [Windows.Forms.ToolTip]::new()
    $state = @{ process=$null; action=''; account=$false; version=''; restart=$false }
    try {
        $dialog.Text = if ($Backups) { $text.Backups } else { $text.Title }
        $dialog.FormBorderStyle = 'FixedDialog'
        $dialog.MinimizeBox = $dialog.MaximizeBox = $dialog.ShowInTaskbar = $false
        $dialog.StartPosition = 'CenterParent'
        $dialog.AutoScaleMode = 'None'
        $dialog.BackColor = $Owner.BackColor
        $dialog.ForeColor = $Owner.ForeColor
        $dialog.Font = $Owner.Font
        $ratio = $dialog.Font.SizeInPoints / 11.25
        $dialog.ClientSize = [Drawing.Size]::new(575*$ratio,305*$ratio)
        function Add-UpdateControl($type,$name,$x,$y,$w,$h) {
            $c = New-Object "System.Windows.Forms.$type"
            $c.Name = $name
            $c.SetBounds($x*$ratio,$y*$ratio,$w*$ratio,$h*$ratio)
            if ($type -eq 'Button') {
                $c.FlatStyle = 'Flat'
                $c.BackColor = [Drawing.Color]::FromArgb(42,47,53)
                $c.Text = $text[$name]
            }
            $dialog.Controls.Add($c)
            return $c
        }
        $message = Add-UpdateControl Label Message 20 18 535 128
        $message.UseMnemonic = $false
        $bar = Add-UpdateControl ProgressBar Progress 20 162 535 16
        $bar.Visible = $false
        $list = Add-UpdateControl ComboBox List 20 156 535 34
        $list.DropDownStyle = 'DropDownList'
        $list.Visible = $false
        $primary = Add-UpdateControl Button Action 20 231 345 48
        $close = Add-UpdateControl Button Close 375 231 180 48
        $close.DialogResult = 'Cancel'
        $dialog.CancelButton = $close
        function Set-UpdateHelp($control, $key) {
            $control.AccessibleDescription = $text[$key]
            $tips.SetToolTip($control, $text[$key])
        }
        Set-UpdateHelp $close CloseHelp
        Set-UpdateHelp $list ListHelp
        function Set-UpdateAction([string] $key) {
            $state.action = $key
            $primary.Visible = [bool]$key
            $primary.Text = $text[$key]
            if ($key) { Set-UpdateHelp $primary ($key+'Help') }
        }
        function Set-UpdateBusy($busy) {
            $bar.Visible = $busy
            $close.Enabled = !$busy
            $primary.Enabled = !$busy
            $list.Visible = $false
            $bar.Value = 0
            $bar.Style = 'Marquee'
        }
        $showResult = {
            param($reply)
            Set-UpdateBusy $false
            Set-UpdateAction ''
            if ($reply.error) {
                if ($reply.error -eq 'SignIn' -and !$state.account) {
                    $message.Text = $text.SignIn
                    Set-UpdateAction 'Account'
                } elseif ($reply.error -eq 'SignIn') {
                    $message.Text = $text.NoAccess
                } elseif ($text.ContainsKey($reply.error)) {
                    $message.Text = $text[$reply.error]
                } else { $message.Text = $text.UpdateFailed }
            } elseif ($reply.restart) {
                $state.restart = $true
                $dialog.DialogResult = 'OK'
            } elseif ($null -ne $reply.backups) {
                $list.Items.Clear()
                $message.Text = $text.NoBackups
                if ($reply.backups.Count) {
                    $list.Items.AddRange([object[]]$reply.backups)
                    $list.SelectedIndex = 0
                    $list.Visible = $true
                    $message.Text = $text.Saved
                    Set-UpdateAction 'Remove'
                }
            } elseif ($reply.current) {
                $commits = if ($null -eq $reply.ahead) { $text.Unknown } else { $text.Commits -f $reply.ahead }
                $message.Text = ($text.Current -f $reply.current,$reply.head) + [Environment]::NewLine + $commits +
                                [Environment]::NewLine + [Environment]::NewLine
                if ($reply.update) {
                    $state.version = $reply.update
                    $message.Text += $text.Available -f $reply.update
                    Set-UpdateAction 'Install'
                } elseif ($reply.incomplete) { $message.Text += $text.Incomplete }
                else { $message.Text += $text.NoRelease }
            } else { $message.Text = $text.Removed }
        }
        $begin = {
            param([string[]] $tokens)
            Set-UpdateBusy $true
            Set-UpdateAction ''
            $message.Text = if ($tokens[0] -eq '--stage') { $text.Downloading } else { $text.Checking }
            try {
                $psi = [Diagnostics.ProcessStartInfo]::new($env:FOCOM_PORTABLE_PYTHON)
                $psi.UseShellExecute = $false
                $psi.CreateNoWindow = $true
                $psi.RedirectStandardOutput = $psi.RedirectStandardError = $true
                $psi.WorkingDirectory = $Root
                foreach ($token in @('-I','-B',"$Root\scripts\portable\update_install.py") + $tokens) {
                    $psi.ArgumentList.Add($token)
                }
                if ($state.account) { $psi.ArgumentList.Add('--account') }
                $state.reply = $null
                $state.process = [Diagnostics.Process]::Start($psi)
                $state.line = $state.process.StandardOutput.ReadLineAsync()
                $state.errors = $state.process.StandardError.ReadToEndAsync()
                $timer.Start()
            } catch {
                $state.process = $null
                & $showResult @{error='UpdateFailed'}
            }
        }
        $timer.Interval = 150
        $timer.Add_Tick({
            $job = $state.process
            while ($state.line -and $state.line.IsCompleted) {
                $line = $state.line.Result
                if ($null -eq $line) { $state.line = $null; break }
                if ($line -match '^progress (\w+) (\d+)$') {
                    $bar.Style = 'Continuous'
                    $bar.Value = [int]$Matches[2]
                    $message.Text = "$($text[$Matches[1]])  $($bar.Value)%"
                } elseif ($line.StartsWith('{')) {
                    $state.reply = $line | ConvertFrom-Json -ErrorAction SilentlyContinue
                }
                $state.line = $job.StandardOutput.ReadLineAsync()
            }
            if (!$job.HasExited -or $state.line -or !$state.errors.IsCompleted) { return }
            $timer.Stop()
            $state.process = $null
            if ($job.ExitCode -or !$state.reply) { $state.reply = @{error='UpdateFailed'} }
            $job.Dispose()
            & $showResult $state.reply
        })
        $primary.Add_Click({
            switch ($state.action) {
                'Account' {
                    $state.account = $true
                    & $begin @('--check')
                }
                'Install' {
                    & $begin @('--stage',$state.version,'--monitor',[string]$Monitor)
                }
                'Remove' {
                    $id = [string]$list.SelectedItem
                    $question = $text.Confirm -f $id
                    if ([Windows.Forms.MessageBox]::Show($dialog,$question,$text.Backups,'YesNo','Warning','Button2') -eq 'Yes') {
                        & $begin @('--discard',$id,'--confirm',$id)
                    }
                }
            }
        })
        $dialog.Add_FormClosing({ param($sender,$eventArgs) $eventArgs.Cancel = $null -ne $state.process })
        if ($Inspect) {
            & $Inspect $dialog $showResult $begin $tips $timer
            return $false
        }
        $dialog.Add_Shown({
            if ($Backups) { & $begin @('--backups') }
            else { & $begin @('--check') }
        })
        $null = $dialog.ShowDialog($Owner)
        return $state.restart
    } finally {
        $timer.Dispose()
        $tips.Dispose()
        $dialog.Dispose()
    }
}
