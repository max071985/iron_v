#Requires -Version 5.1
<#
.SYNOPSIS
    Checks (and with -Install, installs) the tools needed to build Iron V on Windows.
.DESCRIPTION
    Without -Install nothing is changed: each tool is checked and the install command for every
    missing one is printed. With -Install the missing tools are installed: winget packages, pip
    packages for the current user, and the xPack RISC-V GCC (SHA-256 verified) into
    %LOCALAPPDATA%\Programs. PATH is never edited by this script; it prints what to add.
.EXAMPLE
    powershell -ExecutionPolicy Bypass -File scripts\setup_windows.ps1
    powershell -ExecutionPolicy Bypass -File scripts\setup_windows.ps1 -Install
#>
[CmdletBinding()]
param([switch]$Install)

$ErrorActionPreference = 'Stop'

$XpackVersion = '15.2.0-1'
$XpackZip     = "xpack-riscv-none-elf-gcc-$XpackVersion-win32-x64.zip"
$XpackUrl     = "https://github.com/xpack-dev-tools/riscv-none-elf-gcc-xpack/releases/download/v$XpackVersion/$XpackZip"
$XpackSha256  = '85ef714dacd273b1dadf4af4892774520ac01915bfa6da816a56e7e41591e09e'
$XpackParent  = Join-Path $env:LOCALAPPDATA 'Programs'
$XpackBin     = Join-Path $XpackParent "xpack-riscv-none-elf-gcc-$XpackVersion\bin"

# Runs a program and reports whether it exited with 0. Existence is not enough: the Microsoft
# Store puts a python3 stub on PATH that only fails.
function Test-Run([string]$Exe, [string[]]$Arguments) {
    if (-not (Get-Command $Exe -CommandType Application -ErrorAction SilentlyContinue)) { return $false }
    $old = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try { & $Exe @Arguments > $null 2> $null; return ($LASTEXITCODE -eq 0) }
    catch { return $false }
    finally { $ErrorActionPreference = $old }
}

# Same order as the Makefile: python3, then python
function Get-Python {
    foreach ($name in 'python3', 'python') {
        if (Test-Run $name @('-c', 'import sys; sys.exit(sys.version_info < (3, 8))')) { return $name }
    }
    return $null
}

function Test-Sh {
    if (Get-Command sh -CommandType Application -ErrorAction SilentlyContinue) { return $true }
    # The Makefile also finds the sh of a Git for Windows that is not on PATH
    $candidates = @("$env:ProgramFiles\Git\usr\bin\sh.exe", "$env:LOCALAPPDATA\Programs\Git\usr\bin\sh.exe")
    $git = Get-Command git -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($git) { $candidates += Join-Path (Split-Path (Split-Path $git.Source)) 'usr\bin\sh.exe' }
    return [bool]($candidates | Where-Object { Test-Path $_ })
}

# The Makefile needs GNU Make 4.3 or newer (grouped targets)
function Test-Make {
    foreach ($name in 'make', 'mingw32-make') {
        if (Get-Command $name -CommandType Application -ErrorAction SilentlyContinue) {
            $first = & $name --version | Select-Object -First 1
            if ($first -match 'GNU Make (\d+\.\d+)' -and [version]$Matches[1] -ge [version]'4.3') { return $name }
        }
    }
    return $null
}

function Get-RiscvGcc {
    foreach ($prefix in 'riscv64-unknown-elf-', 'riscv64-elf-', 'riscv-none-elf-') {
        if (Test-Run "${prefix}gcc" @('--version')) { return "${prefix}gcc" }
    }
    return $null
}

function Test-Esptool {
    if ((Test-Run 'esptool' @('version')) -or (Test-Run 'esptool.py' @('version'))) { return $true }
    $py = Get-Python
    return [bool]($py -and (Test-Run $py @('-m', 'esptool', 'version')))
}

function Test-PyModule([string]$Module) {
    $py = Get-Python
    return [bool]($py -and (Test-Run $py @('-c', "import $Module")))
}

function Install-Winget([string]$Id) {
    if (-not (Get-Command winget -ErrorAction SilentlyContinue)) {
        throw "winget not found: install 'App Installer' from the Microsoft Store, or install $Id by hand"
    }
    & winget install --id $Id -e --source winget --accept-source-agreements --accept-package-agreements
    if ($LASTEXITCODE -ne 0) { throw "winget install $Id failed (exit $LASTEXITCODE)" }
    # Make what winget added to PATH visible to the checks that follow (this process only)
    $env:PATH = $env:PATH + ';' + [Environment]::GetEnvironmentVariable('Path', 'Machine') +
                ';' + [Environment]::GetEnvironmentVariable('Path', 'User')
}

function Install-Pip([string]$Package) {
    $py = Get-Python
    if (-not $py) { throw "Python is needed to install $Package" }
    & $py -m pip install --user $Package
    if ($LASTEXITCODE -ne 0) { throw "pip install $Package failed (exit $LASTEXITCODE)" }
}

# Extracts next to the destination and renames at the end, so an interrupted extraction never
# looks installed. The staging name is short: the toolchain's paths are long.
function Expand-Toolchain([string]$Zip, [string]$Parent, [string]$Name) {
    $staging = Join-Path $Parent ('x' + [guid]::NewGuid().ToString('N').Substring(0, 6))
    try {
        Expand-Archive -Path $Zip -DestinationPath $staging
        $target = Join-Path $Parent $Name
        if (Test-Path $target) { Remove-Item -Recurse -Force $target }   # left over, incomplete
        Move-Item -Path (Join-Path $staging $Name) -Destination $target
    }
    finally { Remove-Item -Recurse -Force $staging -ErrorAction SilentlyContinue }
}

function Install-RiscvGcc {
    $work = Join-Path ([IO.Path]::GetTempPath()) ('iron-v-setup-' + [guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Path $work | Out-Null
    try {
        $zip = Join-Path $work $XpackZip
        Write-Host "Downloading $XpackUrl (about 450 MB)..."
        [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
        $ProgressPreference = 'SilentlyContinue'     # the progress bar makes 5.1 downloads very slow
        Invoke-WebRequest -Uri $XpackUrl -OutFile $zip -UseBasicParsing
        $hash = (Get-FileHash -Algorithm SHA256 -Path $zip).Hash
        if ($hash -ne $XpackSha256) { throw "SHA-256 mismatch for ${XpackZip}: got $hash, expected $XpackSha256" }
        New-Item -ItemType Directory -Force -Path $XpackParent | Out-Null
        Write-Host "Extracting to $XpackParent ..."
        Expand-Toolchain $zip $XpackParent "xpack-riscv-none-elf-gcc-$XpackVersion"
    }
    finally { Remove-Item -Recurse -Force $work -ErrorAction SilentlyContinue }
}

$tools = @(
    @{ Name = 'sh (Git for Windows)'; Test = { Test-Sh }
       Command = 'winget install --id Git.Git -e'; Run = { Install-Winget 'Git.Git' } }
    @{ Name = 'GNU Make 4.3+'; Test = { [bool](Test-Make) }
       Command = 'winget install --id ezwinports.make -e'; Run = { Install-Winget 'ezwinports.make' } }
    @{ Name = 'host gcc (make host-test)'; Test = { Test-Run 'gcc' @('--version') }
       Command = 'winget install --id BrechtSanders.WinLibs.POSIX.UCRT -e'
       Run = { Install-Winget 'BrechtSanders.WinLibs.POSIX.UCRT' } }
    @{ Name = 'Python 3.8+'; Test = { [bool](Get-Python) }
       Command = 'winget install --id Python.Python.3.12 -e'; Run = { Install-Winget 'Python.Python.3.12' } }
    @{ Name = 'esptool'; Test = { Test-Esptool }
       Command = 'python -m pip install --user esptool'; Run = { Install-Pip 'esptool' } }
    @{ Name = 'pyserial (flash port detection, monitor)'; Test = { Test-PyModule 'serial' }
       Command = 'python -m pip install --user pyserial'; Run = { Install-Pip 'pyserial' } }
    @{ Name = 'RISC-V GCC'; Test = { [bool](Get-RiscvGcc) -or (Test-Path (Join-Path $XpackBin 'riscv-none-elf-gcc.exe')) }
       Command = "powershell -ExecutionPolicy Bypass -File scripts\setup_windows.ps1 -Install   (xPack $XpackVersion)"
       Run = { Install-RiscvGcc } }
)

$missing = 0
foreach ($tool in $tools) {
    if (& $tool.Test) { Write-Host ("[ ok      ] {0}" -f $tool.Name); continue }
    if ($Install) {
        Write-Host ("[ install ] {0}" -f $tool.Name)
        try { & $tool.Run } catch { Write-Host "            $_" }
        if (& $tool.Test) { Write-Host ("[ ok      ] {0}" -f $tool.Name); continue }
        Write-Host ("[ failed  ] {0}: not usable yet (a new terminal may be needed)" -f $tool.Name)
    }
    else {
        Write-Host ("[ MISSING ] {0}" -f $tool.Name)
        Write-Host ("            {0}" -f $tool.Command)
    }
    $missing++
}

if ((Test-Path (Join-Path $XpackBin 'riscv-none-elf-gcc.exe')) -and -not (Get-RiscvGcc)) {
    Write-Host ''
    Write-Host 'The RISC-V GCC is installed but not on PATH. For this terminal:'
    Write-Host ("    `$env:PATH = `"$XpackBin;`$env:PATH`"")
    Write-Host 'To keep it, add that directory to your user PATH (Settings > Environment Variables).'
    $missing++
}

Write-Host ''
if ($missing) { Write-Host "$missing item(s) need attention."; exit 1 }
Write-Host 'All tools found. Build and test with: make test'
exit 0
