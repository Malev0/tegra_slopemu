# Open QEMU's window with no console running: it offers a cold boot and the saved images
# (see ui/sdl3-launcher.h). Set OUNCE_KIPS to the mesosphere-kips.bin to boot.
param(
    [string]$Qemu = (Join-Path (Split-Path -Parent $PSScriptRoot) "build\qemu-system-aarch64.exe"),
    [string]$Msys = "C:\msys64\ucrt64\bin"
)

$ErrorActionPreference = "Stop"
try {
    $log = Join-Path $PSScriptRoot "logs\launcher.log"
    New-Item -ItemType Directory -Force (Split-Path $log) | Out-Null
    $start = New-Object Diagnostics.ProcessStartInfo
    $start.FileName = (Resolve-Path -LiteralPath $Qemu).Path
    # The serial and monitor consoles would only be noise here.
    $start.Arguments = "-name Switch2SlopEmu -machine none -display sdl3 -L `"$(Join-Path (Split-Path -Parent $PSScriptRoot) 'pc-bios')`" -D `"$log`""
    $start.WorkingDirectory = $PSScriptRoot
    $start.UseShellExecute = $false
    $start.CreateNoWindow = $true
    $start.EnvironmentVariables["PATH"] = "$Msys;$env:PATH"
    $start.EnvironmentVariables["OUNCE_LAUNCHER"] = $PSScriptRoot
    $process = [Diagnostics.Process]::Start($start)
    if ($process.WaitForExit(1500) -and $process.ExitCode) {
        throw "QEMU stopped at once, with code $($process.ExitCode)"
    }
} catch {
    Add-Type -AssemblyName System.Windows.Forms
    $null = [Windows.Forms.MessageBox]::Show("$($_.Exception.Message)", "Switch2SlopEmu could not start")
    exit 1
}
