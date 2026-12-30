param(
    [Parameter(Mandatory)][string] $Data,
    [int] $LauncherMonitor = 0,
    [switch] $Play,
    [switch] $CheckOnly,
    [switch] $NeedsSetup,
    [ValidateSet('skip','show')][string] $Intro,
    [ValidateSet('on','off')][string] $Fps,
    [ValidateSet('on','off')][string] $AudioThread
)

$ErrorActionPreference = 'Stop'
[Console]::OutputEncoding = [Text.UTF8Encoding]::new($false)
# Avoid PowerShell's source excerpt and local script path in client reports.
trap {
    [Console]::Error.WriteLine("FoCom Recomp launcher: " + $_.Exception.Message)
    exit 1
}
$root = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
. (Join-Path $PSScriptRoot '..\windows\launcher.ps1')
. (Join-Path $PSScriptRoot 'setup.ps1')

if ($NeedsSetup -or ![IO.File]::Exists("$Data\ready")) {
    if ($Play -or $CheckOnly) { throw 'Run setup first.' }
    if (!(Show-PortableSetup -Data $Data -LauncherMonitor $LauncherMonitor)) { exit 0 }
}

if ($Play -or $CheckOnly) {
    $settings = Join-Path $Data 'settings\launcher.json'
    $options = if ([IO.File]::Exists($settings)) {
        try { Read-FocomOptions $settings }
        catch { throw 'Cannot read launcher settings. Open FoCom-Recomp.exe and save the game settings again.' }
    } else { Get-FocomDefaults }
    Resolve-FocomPlayerDisplay $options
    if ($Intro) { $options.SkipIntro = $Intro -eq 'skip' }
    if ($Fps) { $options.ShowFps = $Fps -eq 'on' }
    if ($AudioThread) { $options.AudioThread = $AudioThread -eq 'on' }
} else {
    $manifest = Get-Content -LiteralPath "$Data\game\media-manifest.json" -Raw | ConvertFrom-Json
    $options = Show-FocomLauncher -Root $root -PortableData $Data -Update11 -English:($manifest.edition -eq 'en') -LauncherMonitor $LauncherMonitor
    if (!$options) { exit 0 }
}
& "$PSScriptRoot\..\windows\start.ps1" -GameDirectory "$Data\game" -PortableData $Data -Update11 -Playtest -CheckOnly:$CheckOnly @options
if (!$CheckOnly) { exit $LASTEXITCODE }
