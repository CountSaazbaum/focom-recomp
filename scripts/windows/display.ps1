$FocomLegacyModes = @('640x480','800x600','1024x768','1280x1024')
$FocomWideModes = @(
    '1280x720','1360x768','1366x768','1600x900','1920x1080','2560x1440','3200x1800','3840x2160',
    '1680x720','1720x720','2520x1080','2560x1080','3360x1440','3440x1440','3840x1600','5040x2160','5120x2160',
    '2560x720','3840x1080','5120x1440','7680x2160',
    '1280x800','1440x900','1680x1050','1920x1200','2304x1440','2560x1600','2880x1800','3072x1920','3840x2400',
    '1080x720','1440x960','1620x1080','1800x1200','1920x1280','2160x1440','2256x1504','2400x1600','2496x1664','2736x1824','2880x1920','3000x2000','3240x2160','3840x2560'
)
$FocomDisplayModes = $FocomLegacyModes + $FocomWideModes

function Get-FocomAspect([string] $Mode) {
    [int]$w,[int]$h = $Mode -split 'x'
    if ($w*9 -eq $h*32) { return '32:9' }
    if ($w -gt 2*$h) { return '21:9' }
    if ($w*10 -eq $h*16) { return '16:10' }
    if ($w*2 -eq $h*3) { return '3:2' }
    if ($w*9 -eq $h*16 -or $Mode -in '1360x768','1366x768') { return '16:9' }
    if ($w*4 -eq $h*5) { return '5:4' }
    return '4:3'
}

function Get-FocomGameDisplays {
    Add-Type -AssemblyName System.Windows.Forms
    [Windows.Forms.Screen]::AllScreens | Where-Object {
        $_.DeviceName -match '^\\\\\.\\DISPLAY[1-9]\d*$' -and $_.Bounds.Width -gt 0 -and $_.Bounds.Height -gt 0
    } | Sort-Object -Property @{Expression='Primary';Descending=$true}, DeviceName
}

function Get-FocomDisplay {
    param([ValidateRange(1,2147483647)][int] $Number = 2, [switch] $Manual)
    $matchesDisplay = @(Get-FocomGameDisplays | Where-Object DeviceName -eq "\\.\DISPLAY$Number")
    if ($matchesDisplay.Count -ne 1 -or (!$Manual -and $Number -eq 2 -and $matchesDisplay[0].Primary)) {
        throw "DISPLAY$Number is missing, ambiguous or unavailable for this launch."
    }
    return $matchesDisplay[0]
}

# Portable --play and its preflight use the player's display policy. Only
# change this launch's copy of the options, never the saved desktop profile.
function Resolve-FocomPlayerDisplay([hashtable] $Options) {
    $screens = @(Get-FocomGameDisplays)
    $number = [int]$Options.PlaytestMonitor
    $chosen = @($screens | Where-Object DeviceName -eq "\\.\DISPLAY$number")
    if (!$number -or $chosen.Count -ne 1) {
        $chosen = @($screens | Where-Object Primary)
        if ($chosen.Count -ne 1) {
            throw 'Windows could not identify a primary display. Connect a display and try again.'
        }
        if ($number) {
            [Console]::Error.WriteLine("Saved DISPLAY$number unavailable. Using the primary display and desktop refresh rate.")
            $Options.RefreshRate = 0
        }
    }
    $Options.PlaytestMonitor = [int]($chosen[0].DeviceName -replace '^.*DISPLAY','')
    if ($Options.RefreshRate) {
        # A display ID can survive a cable change even if its modes change.
        try {
            $rates = Get-FocomRefreshModes $chosen[0].DeviceName $Options.GameResolution
            $supported = $rates.Modes.Hz -contains $Options.RefreshRate
        } catch { $supported = $false }
        if (!$supported) {
            [Console]::Error.WriteLine('Saved refresh rate unavailable. Using the desktop refresh rate.')
            $Options.RefreshRate = 0
        }
    }
}

function Get-FocomRefreshModes([string] $Device, [string] $Resolution) {
    if (!('Focom.DisplayModes' -as [type])) {
        Add-Type -Path (Join-Path $PSScriptRoot 'DisplayModes.cs') -ErrorAction Stop
    }
    $current = [Focom.DisplayModes]::Current($Device)
    [int]$width, [int]$height = $Resolution -split 'x'
    $modes = @()
    if ($current.Hz -gt 1 -and $width -and $height) {
        $modes = [Focom.DisplayModes]::Supported($Device, $width, $height, $current)
    }
    [pscustomobject]@{ Device=$Device; Desktop=$current; Modes=$modes }
}

function Resolve-FocomRefreshMode($Display, [string] $Resolution, [int] $RefreshRate) {
    $available = Get-FocomRefreshModes $Display.DeviceName $Resolution
    $mode = $available.Modes | Where-Object Hz -eq $RefreshRate
    if (!$mode) {
        throw "$Resolution at $RefreshRate Hz is unavailable on $($Display.DeviceName)."
    }
    [pscustomobject]@{
        Device=$Display.DeviceName; Desktop=$available.Desktop; Target=$mode; Changed=$false
    }
}

function Test-FocomSameMode($First, $Second) {
    return $First.Width -eq $Second.Width -and $First.Height -eq $Second.Height -and
        $First.Hz -eq $Second.Hz -and $First.BitsPerPixel -eq $Second.BitsPerPixel -and
        $First.Orientation -eq $Second.Orientation -and $First.Flags -eq $Second.Flags
}

# The parent process owns the temporary switch so a game crash also runs the
# restore path. Remember a successful change before attempting readback.
function Set-FocomSessionMode($Session, [switch] $Restore) {
    if ($Restore -and !$Session.Changed) { return }
    $device = $Session.Device
    $mode = if ($Restore) { $Session.Desktop } else { $Session.Target }
    $current = [Focom.DisplayModes]::Current($device)
    if (Test-FocomSameMode $current $mode) { return }
    if (!$Restore -and !(Test-FocomSameMode $current $Session.Desktop)) {
        throw 'Display mode changed after validation. Reopen the launcher.'
    }
    $result = [Focom.DisplayModes]::Change($device, $mode, $false)
    if ($result -ne 0) { throw "Windows rejected $($mode.Width)x$($mode.Height) at $($mode.Hz) Hz on $device (code $result)." }
    $Session.Changed = !$Restore
    if (!(Test-FocomSameMode ([Focom.DisplayModes]::Current($device)) $mode)) {
        throw "Windows did not confirm $($mode.Width)x$($mode.Height) at $($mode.Hz) Hz on $device."
    }
}
