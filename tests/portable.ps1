# Run the two launcher forms without displaying a top-level window or playing audio.
param([string] $Root = (Split-Path $PSScriptRoot -Parent))
$ErrorActionPreference = 'Stop'
. (Join-Path $Root 'scripts\windows\launcher.ps1')
. (Join-Path $Root 'scripts\portable\setup.ps1')
& {
    # No actual display mode change. Reproduce issue #1 even on a dual-monitor PC.
    function Get-FocomGameDisplays { $devices }
    function Get-FocomRefreshModes { [pscustomobject]@{Modes=@([pscustomobject]@{Hz=60})} }
    $one = [pscustomobject]@{DeviceName='\\.\DISPLAY1'; Primary=$true}
    $two = [pscustomobject]@{DeviceName='\\.\DISPLAY2'; Primary=$false}
    $other = [pscustomobject]@{DeviceName='\\.\DISPLAY12'; Primary=$true}
    function Test-PlayerChoice($devices, $saved, $rate, $expected, $expectedRate) {
        $options = Get-FocomDefaults
        $options.PlaytestMonitor = $saved
        $options.RefreshRate = $rate
        $options.Fullscreen = $rate -gt 0
        Resolve-FocomPlayerDisplay $options
        if ($options.PlaytestMonitor -ne $expected -or $options.RefreshRate -ne $expectedRate) {
            throw "Unexpected display or refresh rate for preference $saved / $rate"
        }
        $null = Get-FocomDisplay -Number $options.PlaytestMonitor -Manual
    }
    Test-PlayerChoice @($one) 0 0 1 0
    Test-PlayerChoice @($two,$one) 0 0 1 0
    Test-PlayerChoice @($one,$two) 2 60 2 60
    Test-PlayerChoice @($one,$two) 2 144 2 0
    Test-PlayerChoice @($one) 2 60 1 0
    Test-PlayerChoice @($two,$other) 1 144 12 0
    $devices = @([pscustomobject]@{DeviceName='\\.\DISPLAY2'; Primary=$true})
    Test-PlayerChoice $devices 0 0 2 0
    try { Get-FocomDisplay; throw 'Internal monitor protection bypassed' }
    catch { if ($_.Exception.Message -notlike 'DISPLAY2 is missing*') { throw } }
    $devices = @()
    try { Resolve-FocomPlayerDisplay (Get-FocomDefaults); throw 'Accepted missing display' }
    catch { if ($_.Exception.Message -notlike 'Windows could not identify*') { throw } }
    'Player display selection, fallback and internal display protection passed.'
}
& {
    $rows = Import-Csv "$Root/scripts/portable/setup.csv" -Delimiter '|'
    foreach ($lang in 'de','en','es','fr','it') {
        $ui = @{}
        foreach ($row in $rows) {
            if (!$row.$lang) { throw "Missing $lang setup text for $($row.Key)" }
            $ui[$row.Key] = $row.$lang
        }
        foreach ($row in $rows | Where-Object Key -like 'Failure*') {
            $result = Get-FocomSetupError "Setup failed: $($row.en)" $rows $ui
            if ($result -cne $row.$lang) { throw "Wrong $lang setup message" }
        }
        if ((Get-FocomSetupError 'wrong-input disc2 Bad disc' $rows $ui) -cne $ui.Disc2Help -or
            (Get-FocomSetupError 'Setup failed: Unknown error' $rows $ui) -cne 'Unknown error') {
            throw "Wrong $lang setup fallback"
        }
    }
}
if (Test-Path -LiteralPath "$Root\FoCom-Recomp.exe") {
    $info = (Get-Item -LiteralPath "$Root\FoCom-Recomp.exe").VersionInfo
    $number = (Get-FocomVersion).Substring(1)
    if ($info.FileVersion -ne $number -or $info.ProductVersion -ne $number) {
        throw 'Portable launcher version mismatch'
    }
}
$null = Get-FocomDisplay -Number 2
$base = Join-Path (Split-Path $PSScriptRoot -Parent) ('local\reports\portable ui ' + [guid]::NewGuid().ToString('N'))
$data = Join-Path $base 'recompdata'
$null = [IO.Directory]::CreateDirectory($base)
$disc1 = Join-Path $base 'Game [DE] (Disc 1) (Rerelease).cue'
$disc2 = Join-Path $base 'Game [DE] (Disc 2).cue'
$patch = Join-Path $base 'FocomUpdate1_1.exe'
foreach ($testFile in $disc1,$disc2,$patch,"$base\Other (Disc 2).iso") {
    [IO.File]::WriteAllText($testFile,'placeholder')
}
$found = Find-FocomCompanionMedia $disc1
if ($found.Disc2 -ne $disc2 -or $found.Update -ne $patch) { throw 'Incorrect disc or patch suggestion' }
$mixed = [IO.Directory]::CreateDirectory("$base\Mixed")
[IO.File]::WriteAllText("$mixed\Disc 1.cue",'placeholder')
[IO.File]::WriteAllText("$mixed\Disc 2.iso",'placeholder')
if ((Find-FocomCompanionMedia "$mixed\Disc 1.cue").Disc2 -ne "$mixed\Disc 2.iso") {
    throw 'Missing mixed-format suggestion'
}
[IO.File]::WriteAllText("$base\Other CD2.cue",'placeholder')
if ((Find-FocomCompanionMedia $disc1).Disc2) { throw 'Ambiguous second disc selected' }
$env:FOCOM_PORTABLE_PYTHON = if (Test-Path -LiteralPath "$Root\tools\python\python.exe") {
    "$Root\tools\python\python.exe"
} else { (Get-Command python.exe).Source }
function Invoke-FocomLauncherSound($Directory, $Cue) {
    if ($Directory -ne "$data\game\launcher\launcher-sounds") { throw 'Unexpected sound path' }
    return $false
}

Show-PortableSetup -Data $data -LauncherMonitor 2 -Inspect {
    param($f, $tips)
    $f.TopLevel = $false
    $f.Visible = $true
    $language = $f.Controls['Language']
    if ($language.Items.Count -ne 5) { throw 'Missing setup language' }
    $titles = @()
    foreach ($index in 0..4) {
        $language.SelectedIndex = $index
        $titles += $f.Text
        if (!$f.Text.EndsWith((Get-FocomVersion))) { throw 'Missing setup version' }
        foreach ($control in $f.Controls) {
            if ($control.Name -in 'Notice','Title','Status','Progress') { continue }
            $description = $tips.GetToolTip($control)
            if (!$description -or $control.AccessibleDescription -cne $description) { throw "Missing help for $($control.Name)" }
        }
        $f.Controls['Prepare'].PerformClick()
        if ($f.Controls['Status'].Text -ne $tips.GetToolTip($f.Controls['Disc1'])) { throw 'Missing disc prompt' }
    }
    if (($titles | Sort-Object -Unique).Count -ne 5) { throw 'Setup language did not change' }
}
if (Test-Path -LiteralPath "$data\game") { throw 'Unexpected installation during setup test' }
$null = [IO.Directory]::CreateDirectory("$data\game")
[IO.File]::WriteAllText("$data\game\media-manifest.json", '{}')
Show-PortableSetup -Data $data -LauncherMonitor 2 -Inspect {
    param($f)
    if ($f.Controls['Disc1'].Enabled -or $f.Controls['UpdatePick'].Enabled) { throw 'Resume requests discs' }
}
[IO.File]::WriteAllText("$data\settings\language.txt", 'en')
$selected = Show-FocomLauncher -Root $Root -PortableData $data -Update11 -LauncherMonitor 2 -Inspect {
    param($f, $save, $launcherTips)
    $f.TopLevel = $false
    $f.Visible = $true
    if ($f.Controls['LegacySaves']) { throw 'Unexpected legacy installation' }
    if (!$f.Controls['Resolution'].Items.Contains('1366x768') -or (Get-FocomAspect '1366x768') -ne '16:9') {
        throw 'Missing laptop display mode'
    }
    $f.Controls['Resolution'].SelectedItem = '1366x768'
    if (!$launcherTips.GetToolTip($f.Controls['Start'])) { throw 'Missing start tooltip' }
    foreach ($index in 0..4) {
        $f.Controls['Language'].SelectedIndex = $index
        foreach ($name in 'CheckUpdates','Backups') {
            $control = $f.Controls[$name]
            if (!$control.Visible -or !$control.Text -or !$launcherTips.GetToolTip($control)) { throw "Missing $name" }
            if ($control.PreferredSize.Width -gt $control.Width) { throw "Button too narrow for $($control.Text)" }
        }
        $lang = @('de','en','es','fr','it')[$index]
        $null = Show-FocomUpdates $f $Root 2 $lang -Inspect {
            param($dialog, $reply, $begin, $help, $timer)
            $dialog.TopLevel = $false
            $dialog.Visible = $true
            $a = $dialog.Controls['Action']
            & $reply @{error='SignIn'}
            if (!$a.Visible -or !$help.GetToolTip($a)) { throw 'Missing GitHub opt-in' }
            & $reply @{current='v1.1.1.0';head='abcdef0000';ahead=3;update=$null}
            if ($a.Visible -or $dialog.Controls['Message'].Text -notmatch '3') { throw 'Commit-only update' }
            & $reply @{current='v1.1.1.0';head='abcdef0000';ahead=4;update='v1.1.2.0'}
            if (!$a.Visible -or !$help.GetToolTip($a) -or $dialog.Controls['Message'].Text -notmatch 'v1.1.2.0') {
                throw 'Missing update offer'
            }
            & $reply @{backups=@('example')}
            if (!$dialog.Controls['List'].Visible -or !$help.GetToolTip($dialog.Controls['List']) -or
                !$help.GetToolTip($a) -or !$help.GetToolTip($dialog.Controls['Close'])) { throw 'Missing backup controls' }
            & $reply @{backups=@()}
            if ($a.Visible -or $dialog.Controls['List'].Visible) { throw 'Unexpected delete action' }
            if ($lang -eq 'en' -and [IO.File]::Exists("$Root\tools\python\python.exe")) {
                & $begin @('--backups')
                $deadline = [DateTime]::UtcNow.AddSeconds(15)
                while ($timer.Enabled -and [DateTime]::UtcNow -lt $deadline) {
                    [Windows.Forms.Application]::DoEvents()
                    Start-Sleep -Milliseconds 25
                }
                if ($timer.Enabled -or $dialog.Controls['Message'].Text -ne (Get-UpdateText 'en').NoBackups) {
                    throw "Background backup query failed: $($dialog.Controls['Message'].Text)"
                }
            }
        }
    }
    $f.Controls['Language'].SelectedIndex = 1
    $f.Controls['Monitor'].SelectedIndex = $f.Controls['Monitor'].FindString('Monitor 2 ')
    $f.Controls['Start'].PerformClick()
}
if (!$selected -or $selected.PlaytestMonitor -ne 2 -or $selected.GameResolution -ne '1366x768') {
    throw 'Wrong game monitor or resolution'
}
$saved = Read-FocomOptions "$data\settings\launcher.json"
if ($saved.PlaytestMonitor -ne 2 -or $saved.ContainsKey('LegacySaves')) { throw 'Wrong portable options' }
'Setup, five languages, help, resume, launcher and isolated settings passed.'
