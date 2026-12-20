# Save a running Mesosphere VM to a local migration file and resume it.
param(
    [string]$Path = (Join-Path $PSScriptRoot "logs\boot.snap"),
    [ValidateRange(1, 65535)][int]$QmpPort = 4444,
    [ValidateRange(1, 86400)][int]$TimeoutSec = 600
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "tools\qmp.ps1")

$full = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Path)
New-Item -ItemType Directory -Force (Split-Path $full) | Out-Null
$temp = "$full.$([guid]::NewGuid()).partial"
$uri = "file:" + $temp.Replace('\', '/')
$qmp = Connect-OunceQmp $QmpPort
$started = $false
$completed = $false
try {
    $running = (Invoke-OunceQmp $qmp "query-status").running
    $null = Invoke-OunceQmp $qmp "migrate" @{ uri = $uri }
    $started = $true
    $null = Wait-OunceMigration $qmp ((Get-Date).AddSeconds($TimeoutSec))
    $completed = $true

    if ([IO.File]::Exists($full)) {
        [IO.File]::Replace($temp, $full, [NullString]::Value)
    } else {
        [IO.File]::Move($temp, $full)
    }
    Write-Output ("Saved {0} ({1:N0} bytes)" -f $full, (Get-Item -LiteralPath $full).Length)
} finally {
    try {
        if ($completed -and $running) {
            $null = Invoke-OunceQmp $qmp "cont"
        } elseif ($started -and -not $completed) {
            try { $null = Invoke-OunceQmp $qmp "migrate_cancel" } catch { Write-Warning $_ }
        }
    } finally {
        $qmp.Client.Dispose()
        if ([IO.File]::Exists($temp)) {
            Remove-Item -LiteralPath $temp -ErrorAction SilentlyContinue
        }
    }
}
