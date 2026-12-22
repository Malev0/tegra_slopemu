# Install and remove titles on nand\nand.img for the window's launcher (ui/sdl3-launcher.cc),
# with tools\nand_install.py. Errors are printed as "Error: ...". What is on the storage
# afterwards goes to logs\titles.tsv.
param(
    [ValidateSet("titles", "add", "remove", "keep")][string]$Action = "titles",
    # For remove and keep: the application's ID.
    [string]$Application,
    # For add: a text file with the path of one NSP per line.
    [string]$List = (Join-Path $PSScriptRoot "logs\titles-add.txt"),
    [string]$Storage = (Join-Path $PSScriptRoot "nand\nand.img"),
    # Default: the first Python on the PATH that has the packages. The launcher puts MSYS2's first.
    [string]$Python,
    [int]$QmpPort = 4444
)

$ErrorActionPreference = "Stop"
$tool = Join-Path $PSScriptRoot "tools\nand_install.py"
$env:PYTHONUTF8 = "1"
[Console]::OutputEncoding = New-Object Text.UTF8Encoding $false

function Find-Python {
    $ErrorActionPreference = "Continue"
    $found = if ($Python) { @($Python) } else {
        @(Get-Command python, py -All -CommandType Application -ErrorAction SilentlyContinue | ForEach-Object { $_.Source })
    }
    foreach ($candidate in $found) {
        $null = & $candidate -c "import numpy, Crypto, cryptography" 2>&1
        if ($LASTEXITCODE -eq 0) { return $candidate }
    }
    if (-not $found) { throw "Python 3 is not installed, or not on the PATH" }
    throw "Python needs some packages. Run: python -m pip install numpy pycryptodome cryptography"
}

function Invoke-Tool([string[]]$Arguments) {
    # Its errors come as output, so that they reach the window.
    $ErrorActionPreference = "Continue"
    & $Python -W ignore $tool @Arguments 2>&1 | ForEach-Object {
        $line = "$_"
        if ($line -match '^error: (.*)') { $script:problem = $Matches[1] }
        elseif ($line -match '^(\w*Error: .*)' -and -not $script:problem) { $script:problem = $Matches[1] }
        $line
    }
    if ($LASTEXITCODE -and -not $script:problem) { $script:problem = "nand_install.py failed" }
}

try {
    $problem = $null
    if (-not (Test-Path -LiteralPath $Storage -PathType Leaf)) { throw "there is no $Storage" }
    # The image must not change under a running console.
    $listener = [Net.NetworkInformation.IPGlobalProperties]::GetIPGlobalProperties().GetActiveTcpListeners() |
        Where-Object { $_.Port -eq $QmpPort }
    if ($listener) { throw "an emulated console is running; shut it down first" }
    $Python = Find-Python

    if ($Action -eq "add") {
        $cfg = @([IO.File]::ReadAllLines((Join-Path $PSScriptRoot "ounce-hostfs.cfg")))
        $keys = if ($cfg.Count -ge 4) { $cfg[3].Trim() }
        if (-not $keys -or -not (Test-Path -LiteralPath $keys -PathType Leaf)) {
            throw "installing needs your Switch's prod.keys: put its path on line 4 of ounce-hostfs.cfg"
        }
        Write-Output "Reading the files"
        Invoke-Tool "add", $Storage, "--from", $List, "--keys", $keys, "--title-keys", (Join-Path (Split-Path $keys) "title.keys")
    } elseif ($Action -ne "titles") {
        Invoke-Tool $Action, $Storage, $Application
    }
    if ($problem) { throw $problem }

    $titles = @(Invoke-Tool "titles", $Storage)
    if ($problem) { throw $problem }
    [IO.File]::WriteAllLines((Join-Path $PSScriptRoot "logs\titles.tsv"), [string[]]$titles)
    Write-Output "Done"
} catch {
    Write-Output "Error: $($_.Exception.Message)"
    exit 1
}
