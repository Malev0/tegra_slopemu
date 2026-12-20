# Saves the running VM (started by run-mesosphere-virt.ps1) to a file through QMP
# (tcp 127.0.0.1:4444): `migrate file:<path>`, polled with `query-migrate`. The VM is
# resumed afterwards. Restore with: run-mesosphere-virt.ps1 -Image <img> -Incoming <file>
#
# The saved file is only valid for the same QEMU binary, image and command line.
# Host env vars (T239_* trace switches) may differ between save and load.
# The file contains guest RAM (possibly firmware-derived): never commit it.
param(
    [Parameter(Mandatory = $true)][string]$Path,
    [int]$TimeoutSec = 600
)

if ([System.IO.Path]::IsPathRooted($Path)) { $full = [System.IO.Path]::GetFullPath($Path) } else { $full = [System.IO.Path]::GetFullPath((Join-Path (Get-Location).Path $Path)) }
New-Item -ItemType Directory -Force (Split-Path $full) | Out-Null

$client = New-Object System.Net.Sockets.TcpClient
$client.Connect("127.0.0.1", 4444)
$stream = $client.GetStream()
$stream.ReadTimeout = 30000
$reader = New-Object System.IO.StreamReader($stream)
$writer = New-Object System.IO.StreamWriter($stream)
$writer.AutoFlush = $true
$null = $reader.ReadLine()   # greeting

# Send one command; read lines until the reply (events may interleave).
function Invoke-Qmp($cmd) {
    $writer.WriteLine($cmd)
    while ($true) {
        $line = $reader.ReadLine()
        if ($null -eq $line) { throw "QMP connection closed" }
        if ($line -match '^\{"(return|error)"') { return $line }
    }
}

$null = Invoke-Qmp '{"execute":"qmp_capabilities"}'

$uri = "file:" + ($full -replace '\\', '/')
$reply = Invoke-Qmp ('{"execute":"migrate","arguments":{"uri":"' + $uri + '"}}')
if ($reply -match '"error"') {
    $client.Close()
    throw "migrate failed: $reply"
}

$deadline = (Get-Date).AddSeconds($TimeoutSec)
$status = ""
while ((Get-Date) -lt $deadline) {
    $r = Invoke-Qmp '{"execute":"query-migrate"}'
    if ($r -match '"status":\s*"([a-z-]+)"') { $status = $Matches[1] }
    if ($status -eq "completed" -or $status -eq "failed" -or $status -eq "cancelled") { break }
    Start-Sleep -Milliseconds 500
}

if ($status -eq "failed") {
    Write-Output $r
}

# After a completed migrate the source VM stays paused; resume it.
$null = Invoke-Qmp '{"execute":"cont"}'
$client.Close()

Write-Output "migrate status: $status"
if (Test-Path $full) {
    Write-Output ("snapshot: {0} ({1:N0} bytes)" -f $full, (Get-Item $full).Length)
}
if ($status -ne "completed") { exit 1 }
