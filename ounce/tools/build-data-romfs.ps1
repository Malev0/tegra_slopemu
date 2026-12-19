# Package extracted system data directories for the read-only FS data service.
param(
    [string[]]$DataId = @('0400000000000818'),
    [string]$Builder = 'C:\devkitPro\tools\bin\build_romfs.exe',
    [switch]$Force
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$firmware = Get-Content -LiteralPath (Join-Path $root 'ounce-hostfs.cfg') -TotalCount 1
$images = Join-Path $root 'romfs'
New-Item -ItemType Directory -Path $images -Force | Out-Null
foreach ($id in $DataId) {
    if ($id -notmatch '^[0-9a-f]{16}$') { throw "Invalid data ID $id" }
    $source = Join-Path $firmware "$id/romfs"
    if (!(Test-Path -LiteralPath $source -PathType Container)) { throw "Missing $source" }
    $image = Join-Path $images "$($id.ToLowerInvariant()).romfs"
    if ((Test-Path -LiteralPath $image) -and !$Force) { continue }
    $temp = "$image.$PID.tmp"
    try {
        & $Builder $source $temp
        if ($LASTEXITCODE -ne 0 -or !(Test-Path -LiteralPath $temp)) { throw "Failed to pack $id" }
        Move-Item -LiteralPath $temp -Destination $image -Force
    } finally {
        if (Test-Path -LiteralPath $temp) { Remove-Item -LiteralPath $temp }
    }
}
