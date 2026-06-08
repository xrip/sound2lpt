param(
    [string]$Target = 'sound2lpt',
    [int]$Jobs = 14
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$RepoRoot = Split-Path -Parent $MyInvocation.MyCommand.Path
$BuildDir = Join-Path $RepoRoot 'cmake-build-rp2040'

$CMakeExe = 'C:\Users\xr1p\AppData\Local\Programs\CLion\bin\cmake\win\x64\bin\cmake.exe'
$ClionMingwBin = 'C:\Users\xr1p\AppData\Local\Programs\CLion\bin\mingw\bin'

$env:PICO_SDK_PATH = 'F:/pico-sdk'
$env:PICOTOOL_FETCH_FROM_GIT_PATH = 'c:\temp\'

if (($env:PATH -split ';') -notcontains $ClionMingwBin) {
    $env:PATH = "$ClionMingwBin;$env:PATH"
}

& $CMakeExe --build $BuildDir --target $Target -j $Jobs
