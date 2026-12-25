# Run the two launcher forms without displaying a top-level window or playing audio.
param([string] $Root = (Split-Path $PSScriptRoot -Parent))
$ErrorActionPreference = 'Stop'
. (Join-Path $Root 'scripts\windows\launcher.ps1')
. (Join-Path $Root 'scripts\portable\setup.ps1')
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
    param($f, $save, $tips)
    $f.TopLevel = $false
    $f.Visible = $true
    if ($f.Controls['LegacySaves']) { throw 'Unexpected legacy installation' }
    if (!$f.Controls['Resolution'].Items.Contains('1366x768') -or (Get-FocomAspect '1366x768') -ne '16:9') {
        throw 'Missing laptop display mode'
    }
    $f.Controls['Resolution'].SelectedItem = '1366x768'
    if (!$tips.GetToolTip($f.Controls['Start'])) { throw 'Missing start tooltip' }
    $f.Controls['Monitor'].SelectedIndex = $f.Controls['Monitor'].FindString('Monitor 2 ')
    $f.Controls['Start'].PerformClick()
}
if (!$selected -or $selected.PlaytestMonitor -ne 2 -or $selected.GameResolution -ne '1366x768') {
    throw 'Wrong game monitor or resolution'
}
$saved = Read-FocomOptions "$data\settings\launcher.json"
if ($saved.PlaytestMonitor -ne 2 -or $saved.ContainsKey('LegacySaves')) { throw 'Wrong portable options' }
'Setup, five languages, help, resume, launcher and isolated settings passed.'
