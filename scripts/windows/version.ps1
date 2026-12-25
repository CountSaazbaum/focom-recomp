function Get-FocomVersion {
    $value = [IO.File]::ReadAllText((Join-Path $PSScriptRoot '..\..\VERSION')).Trim()
    if ($value -cnotmatch '^v1\.1\.(0|[1-9][0-9]{0,4})\.(0|[1-9][0-9]{0,4})$' -or
        [int]$Matches[1] -gt 65535 -or [int]$Matches[2] -gt 65535) {
        throw 'Invalid FoCom Recomp VERSION'
    }
    return $value
}
