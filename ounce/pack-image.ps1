# Pack the Mesosphère qemu-virt kernel with the Ounce initial processes (KIPs) into one image.
# Expects Ozone checked out next to this repository (..\..\Ozone from this script).
#   -Boot fatal_log   use the diagnostic boot module (stratosphere\boot_ounce\out\fatal_log)
param(
    [string]$Ozone = (Join-Path $PSScriptRoot "..\..\Ozone"),
    [string]$Boot = "",
    [string]$Out = ""
)
$ErrorActionPreference = "Stop"
$meso = Join-Path $Ozone "mesosphere"
$b = "qemu_virt_arm64_armv8a/debug"
$modules = 'sm', 'pm', 'loader', 'spl', 'fs', 'ncm', 'dt_ounce', 'bpmpmr_ounce'
$kips = foreach ($k in $modules) {
    (Resolve-Path (Join-Path $Ozone "stratosphere/$k/out/nintendo_ounce_arm64_armv8a/debug/$k.kip")).Path
}
if ($Boot) {
    $kips += (Resolve-Path (Join-Path $Ozone "stratosphere/boot_ounce/out/$Boot/boot_ounce.kip")).Path
} else {
    $kips += (Resolve-Path (Join-Path $Ozone "stratosphere/boot_ounce/out/nintendo_ounce_arm64_armv8a/debug/boot_ounce.kip")).Path
}
if (-not $Out) { $Out = Join-Path $meso "out/$b/mesosphere-kips.bin" }
# Index the emulated SD card's folders for the host file system (semihosting cannot list them).
$sd = Join-Path $PSScriptRoot "sdcard"
if (Test-Path $sd) {
    python -I (Join-Path $PSScriptRoot "tools/mkdirlist.py") $sd | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "mkdirlist.py failed" }
}
Push-Location $meso
try {
    python -I build_mesosphere.py "kernel_ldr/out/$b/kernel_ldr.bin" "kernel/out/$b/kernel.bin" $Out @kips | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "build_mesosphere.py failed" }
} finally { Pop-Location }
(Resolve-Path $Out).Path
