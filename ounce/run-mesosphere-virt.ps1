# Boots Ozone's Mesosphere (qemu-virt board) in this fork's QEMU, in a visible console window.
# The kernel's debug log arrives over semihosting on QEMU's stdout; it is also copied to a log file.
param(
    [string]$Image = (Join-Path (Split-Path -Parent (Split-Path -Parent $PSScriptRoot)) "Ozone\mesosphere\out\qemu_virt_arm64_armv8a\debug\mesosphere-kips.bin"),
    [string]$Log = (Join-Path $PSScriptRoot "logs\mesosphere-virt.log"),
    [string]$Msys = "C:\msys64\ucrt64\bin",
    [int]$Cpus = 4,
    [string]$Cpu = "max",
    # Generic timer frequency. The Switch 2 counter runs at 31.25 MHz and the
    # firmware converts time with that rate.
    [long]$CntFrq = 31250000,
    # QEMU -d log items. "int" adds every exception; its output goes to logs\qemu-debug.log.
    [string]$Debug = "guest_errors,unimp",
    # Run the console window hidden (log-only runs). Show it for display tests.
    [switch]$Hidden,
    # Open the SDL display while retaining serial and semihosting logs.
    [switch]$ShowDisplay,
    # Extra QEMU arguments, e.g. "-dfilter 0xd06c0000+0x200000".
    [string]$Extra = ""
)
$repo = Split-Path -Parent $PSScriptRoot

$qemu = Join-Path $repo "build\qemu-system-aarch64.exe"
New-Item -ItemType Directory -Force (Split-Path $Log) | Out-Null

# QEMU was built in MSYS2 UCRT64, so its DLLs live there.
$env:PATH = "$Msys;$env:PATH"

$qemuArgs = @(
    "-machine", "virt,virtualization=on,gic-version=2,num-spis=672,t239-memmap=on",
    "-cpu", "$Cpu,cntfrq=$CntFrq",
    "-smp", "$Cpus",
    "-m", "4G",
    "-kernel", $Image,
    "-semihosting-config", "enable=on,target=native,userspace=on",
    "-nic", "none",
    "-L", (Join-Path $repo "pc-bios"),
    "-qmp", "tcp:127.0.0.1:4444,server,wait=off",
    "-d", $Debug
)
if ($ShowDisplay) {
    $qemuArgs += @("-display", "sdl3", "-serial", "mon:stdio")
} else {
    $qemuArgs += "-nographic"
}
if ($Debug -match '\b(int|in_asm|exec|cpu)\b') {
    # Exception logs are large: keep them out of the console log.
    $qemuArgs += @("-D", (Join-Path (Split-Path $Log) "qemu-debug.log"))
}
if ($Extra) {
    $qemuArgs += $Extra
}
$qemuArgs = $qemuArgs -join ' '

$inner = "`$env:PATH='$Msys;' + `$env:PATH; " +
         "`$host.UI.RawUI.WindowTitle = 'Mesosphere on QEMU virt (Ctrl+A then X to quit)'; " +
         "& '$qemu' $qemuArgs 2>&1 | Tee-Object -FilePath '$Log'"

# FS reads ounce-hostfs.cfg (content roots) through semihosting, relative to QEMU's working directory.
$cfg = Join-Path $PSScriptRoot "ounce-hostfs.cfg"
if (-not (Test-Path $cfg)) {
    Write-Warning "No ${cfg}: FS will abort. Copy ounce-hostfs.cfg.example and fill in your firmware dump path."
}

# Close the window (and its QEMU) from the previous launch, so only one session is open.
$pidFile = Join-Path (Split-Path $Log) "qemu-window.pid"
if (Test-Path $pidFile) {
    $old = Get-Content $pidFile -ErrorAction SilentlyContinue
    if ($old -and (Get-Process -Id $old -ErrorAction SilentlyContinue)) {
        & taskkill.exe /T /F /PID $old | Out-Null
    }
    Remove-Item $pidFile -ErrorAction SilentlyContinue
}

$p = Start-Process powershell -ArgumentList @("-NoExit", "-NoProfile", "-Command", $inner) -PassThru -WindowStyle $(if ($Hidden) { "Hidden" } else { "Normal" }) -WorkingDirectory $PSScriptRoot
Set-Content -Path $pidFile -Value $p.Id
Write-Output "Started window PID $($p.Id); log: $Log"
