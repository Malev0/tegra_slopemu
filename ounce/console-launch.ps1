# Start a console for the window's launcher (ui/sdl3-launcher.cc), which shows the last
# line of the output while it waits. Errors are printed as "Error: ...".
param(
    # Boot from nand\nand.img.
    [switch]$ColdBoot,
    # Restore logs\<name>.snap on a copy of nand\<name>.img, the storage it was saved with.
    [string]$Snapshot,
    # mesosphere-kips.bin. Default: OUNCE_KIPS, else that of run-mesosphere-virt.ps1.
    [string]$Image = $env:OUNCE_KIPS,
    [int]$QmpPort = 4444
)

$ErrorActionPreference = "Stop"
$ProgressPreference = "SilentlyContinue"
try {
    if ([bool]$Snapshot -eq [bool]$ColdBoot) {
        throw "choose either -ColdBoot or -Snapshot"
    }
    # Two consoles must not use one storage image.
    $listener = [Net.NetworkInformation.IPGlobalProperties]::GetIPGlobalProperties().GetActiveTcpListeners() |
        Where-Object { $_.Port -eq $QmpPort }
    if ($listener) {
        throw "another emulated console is running already"
    }
    $nand = Join-Path $PSScriptRoot "nand"
    # A line of the settings, counted from 0.
    function Set-ConfigLine([int]$Index, [string]$Value, [switch]$IfEmpty) {
        $cfg = Join-Path $PSScriptRoot "ounce-hostfs.cfg"
        $lines = @([IO.File]::ReadAllLines($cfg))
        while ($lines.Count -le $Index) { $lines += "" }
        if ($IfEmpty -and $lines[$Index]) { return }
        $lines[$Index] = $Value
        [IO.File]::WriteAllText($cfg, ($lines -join "`n") + "`n")
    }
    $run = @{ ShowDisplay = $true; Hidden = $true; QmpPort = $QmpPort }
    if ($Image) { $run.Image = $Image }
    $env:T239_GPU_GL = "1"
    if ($ColdBoot) {
        $storage = Join-Path $nand "nand.img"
        if (-not (Test-Path -LiteralPath $storage -PathType Leaf)) { throw "there is no $storage" }
        # The third line is the storage. The fifth is the game card slot, which the guest only
        # has with a name there; the window's Game card menu says what is behind that name.
        Set-ConfigLine 2 $storage.Replace('\', '/')
        Set-ConfigLine 4 "gamecard.xci" -IfEmpty
        $env:OUNCE_RESTORE_NAND = $null
        $run.ColdBoot = $true
        # Games need more than run-mesosphere-virt.ps1's default.
        $config = if ($env:XDG_CONFIG_HOME) { $env:XDG_CONFIG_HOME } else { $env:LOCALAPPDATA }
        if (-not (Test-Path -LiteralPath (Join-Path $config "slopemu\memory.ini"))) { $run.Memory = "10G" }
        Write-Output "Booting the console"
    } else {
        $file = Join-Path $PSScriptRoot "logs\$Snapshot.snap"
        $source = Join-Path $nand "$Snapshot.img"
        foreach ($path in $file, $source) {
            if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { throw "there is no $path" }
        }
        # The storage has to match the guest's memory, so never run on the original.
        $storage = Join-Path $nand "session.img"
        Write-Output "Copying the image's storage"
        [IO.File]::Copy($source, $storage, $true)
        $env:OUNCE_RESTORE_NAND = $storage.Replace('\', '/')
        $run.Incoming = $file
        $run.TimeoutSec = 600
        Write-Output "Restoring the saved image"
    }
    & (Join-Path $PSScriptRoot "run-mesosphere-virt.ps1") @run
    if ($Snapshot) {
        . (Join-Path $PSScriptRoot "tools\qmp.ps1")
        $qmp = Connect-OunceQmp $QmpPort
        try { $null = Invoke-OunceQmp $qmp "cont" } finally { $qmp.Client.Dispose() }
    }
    Write-Output "Running"
} catch {
    Write-Output "Error: $($_.Exception.Message)"
    exit 1
}
