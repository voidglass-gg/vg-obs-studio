# From a VS x64 developer prompt. No driver, GPU or capture device required.
param(
    [Parameter(Mandatory)][string]$Build,
    [Parameter(Mandatory)][string]$Dependencies,
    [Parameter(Mandatory)][string]$Output
)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path "$PSScriptRoot/../../..").Path
$lib = (Resolve-Path "$Build/libobs/RelWithDebInfo/obs.lib").Path
$config = (Resolve-Path "$Build/config").Path
$headers = (Resolve-Path "$Dependencies/include").Path
$runtime = (Resolve-Path "$Build/rundir/RelWithDebInfo/bin/64bit").Path
$work = (New-Item -ItemType Directory -Force -Path $Output).FullName
$oldPath = $env:PATH
Push-Location $work
try {
    $env:PATH = "$runtime;$oldPath"
    cl.exe /nologo /std:c17 /utf-8 /MD /O2 /DNOMINMAX /DENABLE_HEVC /D_CRT_SECURE_NO_WARNINGS `
        "/I$config" "/I$root/libobs" "/I$root/deps/w32-pthreads" "/I$root/shared/opts-parser" "/I$headers" `
        "$PSScriptRoot/cuda-lifetime.c" $lib
    if ($LASTEXITCODE) { throw "CUDA lifetime fixture compilation failed ($LASTEXITCODE)" }
    & ./cuda-lifetime.exe
    if ($LASTEXITCODE) { throw "CUDA lifetime fixture failed ($LASTEXITCODE)" }
} finally {
    $env:PATH = $oldPath
    Pop-Location
}
