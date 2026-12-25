param(
    [Parameter(Mandatory, Position = 0)]
    [string] $GameDirectory,
    [switch] $Update11,
    [string] $PortableData,
    [switch] $Fullscreen,
    [ValidateRange(0, 65535)]
    [int] $RefreshRate = 0,
    [switch] $VSync,
    [string] $GameResolution,
    [switch] $OpenGl = $true,
    [ValidateRange(1, 6)]
    [int] $GlWindowScale = 1,
    [ValidateSet(1,2,4,8)]
    [int] $Msaa = 1,
    [ValidateSet(1,2,4,8,16)]
    [int] $Anisotropy = 1,
    [switch] $FitWindow = $true,
    [switch] $ReferenceGraphics,
    [switch] $CameraSoundListener = $true,
    [switch] $Playtest,
    [ValidateRange(1,2147483647)]
    [int] $PlaytestMonitor = 2,
    [switch] $EnableDebugger = $true,
    [switch] $SkipIntro = $true,
    [switch] $WideMovies,
    [switch] $ExpandedHud,
    [switch] $AudioThread,
    [switch] $ShowFps = $true,
    [switch] $UnlimitedCommandPoints,
    [ValidateSet('auto','0','1','2','3','4')]
    [string] $VertexWorkers = 'auto',
    [ValidatePattern('^\d{8}-\d{6}-\d{3}-\d+$')]
    [string] $PlaytestRun = "$(Get-Date -Format yyyyMMdd-HHmmss-fff)-$PID",
    [switch] $CheckOnly
)

$ErrorActionPreference = 'Stop'
if ($GlWindowScale -gt 1 -and $Msaa -gt 1) { throw 'Bitte MSAA oder SSAA auswählen.' }
. (Join-Path $PSScriptRoot 'display.ps1')
. (Join-Path $PSScriptRoot 'version.ps1')
$recompVersion = if ($Update11) { Get-FocomVersion }
if ($GameResolution -and $GameResolution -notin $FocomDisplayModes) { throw 'Unbekannte Auflösung' }
if (!$OpenGl -and ($GameResolution -in $FocomWideModes -or $VSync -or
    $GlWindowScale -gt 1 -or $Msaa -gt 1 -or $Anisotropy -gt 1)) {
    throw 'Breitbild, VSync, Kantenglättung und anisotrope Filterung benötigen OpenGL.'
}
if ($RefreshRate) {
    if (!$GameResolution) { throw 'Für die Wiederholrate ist eine Spielauflösung erforderlich.' }
    $Fullscreen = $true
}
if ($Fullscreen) { $FitWindow = $true }
$scripts = Split-Path $PSScriptRoot -Parent
$root = Split-Path $scripts -Parent
$checkout = Join-Path $root 'local\forcecommander'
if ($Playtest) { $checkout = Join-Path $root 'local\spieltest-host' }
$gameDirectoryPath = (Resolve-Path -LiteralPath $GameDirectory).Path
$verifyArgs = @($gameDirectoryPath)
if ($Update11) {
    $checkout = if ($Playtest) { Join-Path $root 'local\spieltest-host-11' } else { Join-Path $root 'local\update11-lift' }
    $verifyArgs += '--update11'
}
$logs = Join-Path $root 'local\spieltest-logs'
$python = if ($PortableData -and $env:FOCOM_PORTABLE_PYTHON) { $env:FOCOM_PORTABLE_PYTHON } else { (Get-Command python.exe).Source }
if ($PortableData) {
    if (!$Playtest -or !$Update11) { throw 'Portable mode requires version 1.1.' }
    $checkout = (Resolve-Path -LiteralPath $PortableData).Path
    if ($gameDirectoryPath -ne (Join-Path $checkout 'game')) { throw 'Invalid portable game folder.' }
    $logs = Join-Path $checkout 'logs'
    $null = [IO.Directory]::CreateDirectory($logs)
} elseif ($Playtest -and !$CheckOnly -and $env:FOCOM_FULL_VERIFY -ne '1') {
    $verifyArgs += '--playtest-cache'
}
$verifyTimer = [Diagnostics.Stopwatch]::StartNew()
$verifiedVolume = if ($PortableData) {
    & $python -I -B (Join-Path $scripts 'portable\prepare.py') --launch-check --data $checkout
} else {
    & $python -B (Join-Path $scripts 'media\verify_install.py') @verifyArgs
}
$verifyTimer.Stop()
if ($LASTEXITCODE -ne 0 -or $verifiedVolume -cne 'FOCOM_2') {
    throw 'Die Installation konnte als vollständige lokale CD 2 nicht verifiziert werden.'
}

$hostExe = Join-Path $checkout 'build\focom.exe'
$debuggerExe = Join-Path $checkout 'build\playtest-debug.exe'
if ($Playtest -and $EnableDebugger -and !(Test-Path -LiteralPath $debuggerExe -PathType Leaf)) {
    throw 'Spieltest-Debugger fehlt. Bitte build-debugger.ps1 ausführen.'
}
$gameExe = Join-Path $gameDirectoryPath 'Focom.exe'
if (!(Test-Path -LiteralPath $hostExe -PathType Leaf)) {
    throw "Der Recomp-Host fehlt. Bitte zuerst den Windows-Build erstellen. $hostExe"
}
$monitorArgument = ''
if ($Playtest -and $PSBoundParameters.ContainsKey('PlaytestMonitor')) {
    $display = Get-FocomDisplay -Number $PlaytestMonitor -Manual
    $monitorArgument = " --manual-display$PlaytestMonitor"
} else {
    if ($PlaytestMonitor -ne 2) { throw 'Die Monitorwahl ist nur für den manuellen Spieltest verfügbar.' }
    $display = Get-FocomDisplay
}
$modeSession = $null
if ($RefreshRate) {
    $modeSession = Resolve-FocomRefreshMode $display $GameResolution $RefreshRate
}
if ($CheckOnly) {
    $rasterSize = 'Spielprofil'
    if ($GameResolution) {
        [int]$width, [int]$height = $GameResolution -split 'x'
        $rasterSize = '{0}x{1}' -f ($width * $GlWindowScale), ($height * $GlWindowScale)
    }
    [pscustomobject]@{
        Installation = $gameDirectoryPath
        RecompVersion = $recompVersion
        Volume = $verifiedVolume
        Display = $display.DeviceName
        DisplayBounds = $display.Bounds
        GameResolution = if ($GameResolution) { $GameResolution } else { 'Spielprofil' }
        Renderer = if ($OpenGl) { 'OpenGL' } else { 'Software' }
        RequestedRasterSize = $rasterSize
        GlWindowScale = $GlWindowScale
        Msaa = $Msaa
        Anisotropy = $Anisotropy
        FitWindow = [bool]$FitWindow
        Fullscreen = [bool]$Fullscreen
        RefreshRate = $RefreshRate
        VSync = [bool]$VSync
        ReferenceGraphics = [bool]$ReferenceGraphics
        CameraSoundListener = [bool]$CameraSoundListener
        EnableDebugger = [bool]($Playtest -and $EnableDebugger)
        SkipIntro = [bool]$SkipIntro
        WideMovies = [bool]$WideMovies
        ExpandedHud = $Update11 -and $ExpandedHud
        AudioThread = $Update11 -and $AudioThread
        ShowFps = [bool]$ShowFps
        UnlimitedCommandPoints = [bool]$UnlimitedCommandPoints
        VertexWorkers = if ($OpenGl) { $VertexWorkers } else { '0' }
    }
    return
}
$previousGlPresent = $env:FOCOM_GL_PRESENT_FROM
$previousSwapInterval = $env:FOCOM_SWAP_INTERVAL
$previousFullscreen = $env:FOCOM_FULLSCREEN
$previousGlScale = $env:FOCOM_GL_WINDOW_SCALE
$previousSsaa = $env:FOCOM_GL_SSAA_SCALE
$previousMsaa = $env:FOCOM_GL_MSAA
$previousAf = $env:FOCOM_GL_AF
$previousFitWindow = $env:FOCOM_FIT_WINDOW
$previousSoundListener = $env:FOCOM_CAMERA_SOUND_LISTENER
$previousGraphics = $env:FOCOM_REFERENCE_GRAPHICS
$previousResolution = $env:FOCOM_GAME_RESOLUTION
$previousFps = $env:FOCOM_SHOW_FPS
$previousPerf = $env:FOCOM_LOG_FPS
$previousLoad = $env:FOCOM_PROFILE_LOAD
$previousSkip = $env:FOCOM_SKIP_INTRO
$previousWideMovies = $env:FOCOM_WIDE_MOVIES
$previousHud = $env:FOCOM_UNIT_GRID
$previousAudioThread = $env:FOCOM_AUDIO_THREAD
$previousPoints = $env:FOCOM_UNLIMITED_CP
$previousWorkers = $env:FOCOM_VERTEX_WORKERS
$previousBridge = $env:FOCOM_MOVIE_BRIDGE
$previousPython = $env:FOCOM_MOVIE_PYTHON
$previousSettings = $env:FOCOM_PORTABLE_SETTINGS
$previousVersion = $env:FOCOM_RECOMP_VERSION
Push-Location -LiteralPath $checkout
try {
    $env:FOCOM_RECOMP_VERSION = $recompVersion
    if ($PortableData) {
        $env:FOCOM_PORTABLE_SETTINGS = Join-Path $checkout 'settings\game'
        $null = [IO.Directory]::CreateDirectory($env:FOCOM_PORTABLE_SETTINGS)
    }
    $env:FOCOM_FIT_WINDOW = if ($FitWindow) { '1' } else { $null }
    $env:FOCOM_VERTEX_WORKERS = if ($OpenGl) { $VertexWorkers.ToLowerInvariant() } else { '0' }
    $env:FOCOM_REFERENCE_GRAPHICS = if ($ReferenceGraphics) { '1' } else { $null }
    $env:FOCOM_CAMERA_SOUND_LISTENER = if ($CameraSoundListener) { '1' } else { $null }
    $env:FOCOM_GAME_RESOLUTION = if ($GameResolution) { $GameResolution } else { $null }
    $env:FOCOM_FULLSCREEN = if ($Fullscreen) { '1' } else { $null }
    if ($OpenGl) { $env:FOCOM_SWAP_INTERVAL = if ($VSync) { '1' } else { '0' } }
    $env:FOCOM_GL_PRESENT_FROM = if ($OpenGl) { '1' } else { $null }
    # Keep the display and saved guest surfaces at the selected resolution.
    $env:FOCOM_GL_WINDOW_SCALE = $null
    $env:FOCOM_GL_SSAA_SCALE = "$GlWindowScale"
    $env:FOCOM_GL_MSAA = "$Msaa"
    $env:FOCOM_GL_AF = "$Anisotropy"
    $env:FOCOM_SHOW_FPS = if ($ShowFps) { '1' } else { $null }
    if ($Playtest -and $EnableDebugger) {
        $env:FOCOM_LOG_FPS = '1'
        $env:FOCOM_PROFILE_LOAD = '1'
    }
    $env:FOCOM_SKIP_INTRO = if ($SkipIntro) { '1' } else { $null }
    $env:FOCOM_WIDE_MOVIES = if ($WideMovies) { '1' } else { $null }
    $env:FOCOM_UNIT_GRID = if ($Update11 -and $ExpandedHud) { '1' } else { $null }
    $env:FOCOM_AUDIO_THREAD = if ($Update11 -and $AudioThread) { '1' } else { $null }
    $env:FOCOM_UNLIMITED_CP = if ($UnlimitedCommandPoints) { '1' } else { $null }
    $env:FOCOM_MOVIE_BRIDGE = Join-Path $scripts 'media\stream_movie.py'
    $env:FOCOM_MOVIE_PYTHON = $python
    if ($modeSession) {
        Set-FocomSessionMode $modeSession
        if ($Playtest) {
            "Display $($modeSession.Device) $GameResolution $RefreshRate Hz confirmed" | Add-Content -LiteralPath (Join-Path $logs "$PlaytestRun.session.log")
        }
    }
    if ($Playtest) {
        $prefix = Join-Path $logs $PlaytestRun
        if ($recompVersion) { "RecompVersion $recompVersion" | Add-Content -LiteralPath "$prefix.session.log" }
        "Media verification ms=$($verifyTimer.ElapsedMilliseconds)" | Add-Content -LiteralPath "$prefix.session.log"
        if ($EnableDebugger) {
            $process = Start-Process -FilePath $debuggerExe -ArgumentList ('"{0}" "{1}"{2}' -f $prefix,$gameExe,$monitorArgument) -NoNewWindow -PassThru
        } else {
            $process = Start-Process -FilePath $hostExe -ArgumentList ('"{0}" --run --local-disc2{1}' -f $gameExe,$monitorArgument) -NoNewWindow -PassThru -RedirectStandardOutput "$prefix.stdout.log" -RedirectStandardError "$prefix.stderr.log"
        }
        $process.WaitForExit()
        exit $process.ExitCode
    } else {
        & $hostExe $gameExe --run --local-disc2
    }
    exit $LASTEXITCODE
} finally {
    $env:FOCOM_GL_PRESENT_FROM = $previousGlPresent
    $env:FOCOM_FULLSCREEN = $previousFullscreen
    $env:FOCOM_SWAP_INTERVAL = $previousSwapInterval
    $env:FOCOM_GL_WINDOW_SCALE = $previousGlScale
    $env:FOCOM_GL_SSAA_SCALE = $previousSsaa
    $env:FOCOM_GL_MSAA = $previousMsaa
    $env:FOCOM_GL_AF = $previousAf
    $env:FOCOM_FIT_WINDOW = $previousFitWindow
    $env:FOCOM_CAMERA_SOUND_LISTENER = $previousSoundListener
    $env:FOCOM_REFERENCE_GRAPHICS = $previousGraphics
    $env:FOCOM_GAME_RESOLUTION = $previousResolution
    $env:FOCOM_SHOW_FPS = $previousFps
    $env:FOCOM_LOG_FPS = $previousPerf
    $env:FOCOM_PROFILE_LOAD = $previousLoad
    $env:FOCOM_SKIP_INTRO = $previousSkip
    $env:FOCOM_WIDE_MOVIES = $previousWideMovies
    $env:FOCOM_UNIT_GRID = $previousHud
    $env:FOCOM_AUDIO_THREAD = $previousAudioThread
    $env:FOCOM_UNLIMITED_CP = $previousPoints
    $env:FOCOM_VERTEX_WORKERS = $previousWorkers
    $env:FOCOM_MOVIE_BRIDGE = $previousBridge
    $env:FOCOM_MOVIE_PYTHON = $previousPython
    $env:FOCOM_PORTABLE_SETTINGS = $previousSettings
    $env:FOCOM_RECOMP_VERSION = $previousVersion
    Pop-Location
    if ($modeSession -and $modeSession.Changed) {
        Set-FocomSessionMode $modeSession -Restore
        if ($Playtest) {
            "Restored $($modeSession.Device) $($modeSession.Desktop.Width)x$($modeSession.Desktop.Height) $($modeSession.Desktop.Hz) Hz" | Add-Content -LiteralPath (Join-Path $logs "$PlaytestRun.session.log")
        }
    }
}
