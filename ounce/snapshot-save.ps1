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

    # A snapshot restores only on a machine with the same RAM size: record it.
    $bytes = (Invoke-OunceQmp $qmp "query-memory-size-summary")."base-memory"
    $record = @("[memory]", "ram_gib=$([int]($bytes / 1GB))")
    try {
        $record += "dram=" + (Invoke-OunceQmp $qmp "qom-get" @{ path = "/machine"; property = "t239-dram" })
        $record += "max_mhz=" + (Invoke-OunceQmp $qmp "qom-get" @{ path = "/machine"; property = "t239-dram-max-mhz" })
    } catch {
        Write-Verbose "No DRAM properties: $_"
    }

    if ([IO.File]::Exists($full)) {
        [IO.File]::Replace($temp, $full, [NullString]::Value)
    } else {
        [IO.File]::Move($temp, $full)
    }
    [IO.File]::WriteAllLines("$full.memory", [string[]]$record)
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
