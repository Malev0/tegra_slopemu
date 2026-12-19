# Boots Ozone's Mesosphere (qemu-virt board) in this fork's QEMU, in a visible console window.
# The kernel's debug log arrives over semihosting on QEMU's stdout; it is also copied to a log file.
param(
    [string]$Image = (Join-Path (Split-Path -Parent (Split-Path -Parent $PSScriptRoot)) "Ozone\mesosphere\out\qemu_virt_arm64_armv8a\debug\mesosphere.bin"),
    [string]$Log = (Join-Path $PSScriptRoot "logs\mesosphere-virt.log"),
    [string]$Msys = "C:\msys64\ucrt64\bin",
    [int]$Cpus = 4
)
$repo = Split-Path -Parent $PSScriptRoot

$qemu = Join-Path $repo "build\qemu-system-aarch64.exe"
New-Item -ItemType Directory -Force (Split-Path $Log) | Out-Null

# QEMU was built in MSYS2 UCRT64, so its DLLs live there.
$env:PATH = "$Msys;$env:PATH"

$qemuArgs = @(
    "-machine", "virt,virtualization=on,gic-version=2",
    "-cpu", "cortex-a57",
    "-smp", "$Cpus",
    "-m", "4G",
    "-kernel", $Image,
    "-semihosting-config", "enable=on,target=native",
    "-nographic",
    "-nic", "none",
    "-L", (Join-Path $repo "pc-bios"),
    "-qmp", "tcp:127.0.0.1:4444,server,wait=off",
    "-d", "guest_errors,unimp"
) -join ' '

$inner = "`$env:PATH='$Msys;' + `$env:PATH; " +
         "`$host.UI.RawUI.WindowTitle = 'Mesosphere on QEMU virt (Ctrl+A then X to quit)'; " +
         "& '$qemu' $qemuArgs 2>&1 | Tee-Object -FilePath '$Log'"

$p = Start-Process powershell -ArgumentList @("-NoExit", "-NoProfile", "-Command", $inner) -PassThru -WindowStyle Normal
Write-Output "Started window PID $($p.Id); log: $Log"
