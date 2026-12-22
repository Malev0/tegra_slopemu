# Start Mesosphere on the T239 virt board and log its semihosting output.
param(
    [string]$Image = (Join-Path (Split-Path -Parent (Split-Path -Parent $PSScriptRoot)) "Ozone\mesosphere\out\qemu_virt_arm64_armv8a\debug\mesosphere-kips.bin"),
    [string]$Log = (Join-Path $PSScriptRoot "logs\mesosphere-virt.log"),
    # QEMU binary, to compare builds.
    [string]$Qemu = (Join-Path (Split-Path -Parent $PSScriptRoot) "build\qemu-system-aarch64.exe"),
    [string]$Msys = "C:\msys64\ucrt64\bin",
    [int]$Cpus = 4,
    # Guest RAM, 4 to 24 GiB (e.g. 8G). Default: the choice stored by the window's
    # Hardware > DRAM menu, else 8G. A snapshot restores with the size it was saved with.
    [string]$Memory,
    [string]$Cpu = "max",
    # The firmware converts time using a 31.25 MHz generic timer.
    [long]$CntFrq = 31250000,
    [string]$Debug = "guest_errors,unimp",
    [switch]$Hidden,
    # Open the display window. Without it the guest's sound is off too, unless -Sound is given.
    [switch]$ShowDisplay,
    [switch]$Sound,
    # Extra QEMU arguments, e.g. "-dfilter 0xd06c0000+0x200000".
    [string]$Extra = "",
    [int]$AsidSlots = 32,
    [string]$Incoming,
    [switch]$ColdBoot,
    [ValidateRange(1, 65535)][int]$QmpPort = 4444,
    [ValidateRange(1, 86400)][int]$TimeoutSec = 180,
    # Regex for a guest milestone. Pass an empty string when booting paused.
    [AllowEmptyString()][string]$WaitFor
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "tools\qmp.ps1")

if ($ColdBoot -and $Incoming) {
    throw "Choose either -ColdBoot or -Incoming"
}
$checkpoint = Join-Path $PSScriptRoot "logs\boot.snap"
if (-not $Incoming -and -not $ColdBoot -and (Test-Path -LiteralPath $checkpoint -PathType Leaf)) {
    $Incoming = $checkpoint
}
if ($Incoming) {
    $Incoming = (Resolve-Path -LiteralPath $Incoming).Path
} elseif (-not $PSBoundParameters.ContainsKey("WaitFor")) {
    $WaitFor = 'Horizon Kernel \(Mesosphere\)'
}

$repo = Split-Path -Parent $PSScriptRoot
$qemu = (Resolve-Path -LiteralPath $Qemu).Path
$Image = (Resolve-Path -LiteralPath $Image).Path
$Log = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Log)
$logDir = Split-Path $Log
New-Item -ItemType Directory -Force $logDir | Out-Null
$env:PATH = "$Msys;$env:PATH"

# The DRAM menu's settings file and a snapshot's record have the same key=value lines.
function Read-MemoryFile([string]$Path) {
    $values = @{}
    if (Test-Path -LiteralPath $Path -PathType Leaf) {
        foreach ($line in Get-Content -LiteralPath $Path) {
            if ($line -match '^\s*(\w+)\s*=\s*(.*?)\s*$') { $values[$Matches[1]] = $Matches[2] }
        }
    }
    $values
}

$requested = 0
if ($Memory) {
    if ($Memory -match '^(\d+)\s*(G|GB|GiB)?$') {
        $requested = [int]$Matches[1]
    } elseif ($Memory -match '^(\d+)M$' -and ([int]$Matches[1] % 1024) -eq 0) {
        $requested = [int]$Matches[1] / 1024
    }
    if ($requested -lt 4 -or $requested -gt 24) {
        throw "-Memory '$Memory': the RAM size must be 4 to 24 GiB in steps of 1 GiB, e.g. 8G"
    }
}
if ($Incoming) {
    # Snapshots saved without a record are from the 4 GiB machine.
    $dram = Read-MemoryFile "$Incoming.memory"
    $ramGib = if ($dram.ram_gib) { [int]$dram.ram_gib } else { 4 }
    if ($requested -and $requested -ne $ramGib) {
        throw "$Incoming was saved with $ramGib GiB of RAM; drop -Memory, or use -ColdBoot"
    }
} else {
    # g_get_user_config_dir(), where the menu writes.
    $configDir = if ($env:XDG_CONFIG_HOME) { $env:XDG_CONFIG_HOME } else { $env:LOCALAPPDATA }
    $dram = Read-MemoryFile (Join-Path $configDir "slopemu\memory.ini")
    $ramGib = if ($requested) { $requested } elseif ($dram.ram_gib) { [int]$dram.ram_gib } else { 8 }
}
# The retail modules are 12 GiB; any other size is a custom DRAM.
$machine = "virt,virtualization=on,gic-version=2,num-spis=672,t239-memmap=on"
$dramName = "custom"
if ($dram.dram -and $dram.dram -ne "custom" -and $ramGib -eq 12) {
    $dramName = $dram.dram
    $machine += ",t239-dram=$dramName"
} elseif ($dram.max_mhz -and $dram.max_mhz -ne "3750") {
    $machine += ",t239-dram-max-mhz=$($dram.max_mhz)"
}

$instance = "mesosphere-" + [guid]::NewGuid().ToString("N")
$qemuArgs = @(
    "-name", $instance,
    "-machine", $machine,
    # Keep the TLBs of the processes that ran last, instead of flushing at each switch.
    "-accel", "tcg,thread=multi,asid-tlb-slots=$AsidSlots",
    "-cpu", "$Cpu,cntfrq=$CntFrq",
    "-smp", "$Cpus",
    "-m", "${ramGib}G",
    "-kernel", $Image,
    "-semihosting-config", "enable=on,target=native,userspace=on",
    "-nic", "none",
    "-L", (Join-Path $repo "pc-bios"),
    "-qmp", "tcp:127.0.0.1:$QmpPort,server,wait=off"
)
if ($Debug) {
    $qemuArgs += @("-d", $Debug)
    if ($Debug -match '\b(int|in_asm|exec|cpu)\b') {
        $qemuArgs += @("-D", (Join-Path $logDir "qemu-debug.log"))
    }
}
if ($ShowDisplay) {
    $qemuArgs += @("-display", "sdl3", "-serial", "mon:stdio")
} else {
    $qemuArgs += "-nographic"
}
if (-not $ShowDisplay -and -not $Sound) {
    # The guest keeps playing at its usual rate, into nothing.
    $qemuArgs += @("-audiodev", "none,id=silent", "-global", "t239-ape-audio.audiodev=silent")
}
if ($Incoming) {
    $qemuArgs += @("-incoming", "defer")
}

# Pass each fixed argument as a PowerShell literal, including paths with spaces.
function Quote-Argument([string]$Value) {
    "'" + $Value.Replace("'", "''") + "'"
}
$quotedArgs = ($qemuArgs | ForEach-Object { Quote-Argument $_ }) -join " "
$inner = '$host.UI.RawUI.WindowTitle = ''Mesosphere on QEMU virt''; & ' +
         (Quote-Argument $qemu) + " $quotedArgs $Extra 2>&1 | Tee-Object -FilePath " +
         (Quote-Argument $Log) + '; exit $LASTEXITCODE'
$encoded = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($inner))

# FS resolves its semihosting configuration against the guest's host directory.
$cfg = Join-Path $PSScriptRoot "ounce-hostfs.cfg"
if (-not (Test-Path -LiteralPath $cfg)) {
    Write-Warning "Missing $cfg. Copy ounce-hostfs.cfg.example and fill in the local paths."
}

$pidFile = Join-Path $logDir "qemu-window.pid"
if (Test-Path -LiteralPath $pidFile) {
    $oldId = 0
    if ([int]::TryParse((Get-Content -LiteralPath $pidFile -TotalCount 1), [ref]$oldId)) {
        $old = Get-Process -Id $oldId -ErrorAction SilentlyContinue
        if ($old -and $old.ProcessName -eq "powershell") {
            & taskkill.exe /T /F /PID $oldId | Out-Null
            if (-not $old.WaitForExit(5000)) {
                throw "Previous launcher PID $oldId is still running"
            }
        }
    }
}

Write-Output "RAM $ramGib GiB, DRAM $dramName"
$os = Get-CimInstance Win32_OperatingSystem -ErrorAction SilentlyContinue
if ($os -and $ramGib * 1MB -gt $os.FreePhysicalMemory) {
    Write-Warning ("The host has {0:N1} GiB of physical memory free; a $ramGib GiB guest may swap" -f ($os.FreePhysicalMemory / 1MB))
}

# The guest reads romfs-override before romfs. Give the launch blacklist its override before
# the boot, so that the guest holds the file the Machine menu edits.
$list = "0400000000000828.romfs"
$override = Join-Path $PSScriptRoot "romfs-override\$list"
$original = Join-Path $PSScriptRoot "romfs\$list"
if (-not (Test-Path -LiteralPath $override) -and (Test-Path -LiteralPath $original)) {
    New-Item -ItemType Directory -Force (Split-Path $override) | Out-Null
    Copy-Item -LiteralPath $original -Destination "$override.tmp" -Force
    Move-Item -LiteralPath "$override.tmp" -Destination $override
}

# Remove the previous log's boot markers before polling the new process.
[IO.File]::WriteAllText($Log, "")
$windowStyle = if ($Hidden) { "Hidden" } else { "Normal" }
$p = Start-Process powershell -ArgumentList @("-NoProfile", "-EncodedCommand", $encoded) -PassThru -WindowStyle $windowStyle -WorkingDirectory $PSScriptRoot
Set-Content -LiteralPath $pidFile -Value $p.Id
Write-Output "Started QEMU launcher PID $($p.Id). Log $Log"

$deadline = (Get-Date).AddSeconds($TimeoutSec)
try {
    if ($Incoming) {
        $qmp = $null
        while (-not $qmp -and -not $p.HasExited -and (Get-Date) -lt $deadline) {
            try {
                $qmp = Connect-OunceQmp $QmpPort
            } catch {
                if ($_.Exception.InnerException -isnot [System.Net.Sockets.SocketException]) { throw }
                Start-Sleep -Milliseconds 200
            }
        }
        if (-not $qmp) {
            throw "QEMU did not start its QMP listener on port $QmpPort"
        }
        try {
            if ((Invoke-OunceQmp $qmp "query-name").name -ne $instance) {
                throw "QMP port $QmpPort is already owned by another VM"
            }
            $uri = "file:" + $Incoming.Replace('\', '/')
            $null = Invoke-OunceQmp $qmp "migrate-incoming" @{ uri = $uri }
            $null = Wait-OunceMigration $qmp $deadline
            $status = Invoke-OunceQmp $qmp "query-status"
            Write-Output "Restored $Incoming. VM status $($status.status)"
        } finally {
            $qmp.Client.Dispose()
        }
    }
    if ($WaitFor) {
        while (-not $p.HasExited -and (Get-Date) -lt $deadline) {
            if (Select-String -LiteralPath $Log -Pattern $WaitFor -Quiet) {
                Write-Output "Guest reached $WaitFor"
                return
            }
            Start-Sleep -Milliseconds 250
        }
        if ($p.HasExited) {
            throw "QEMU exited before the guest reached $WaitFor"
        }
        throw "Timed out waiting for the guest to reach $WaitFor"
    }
} catch {
    throw "$($_.Exception.Message). See $Log"
}
