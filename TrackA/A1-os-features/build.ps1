# build.ps1 - compiles the A1 benchmark and the large-page helper into bin\
#
#   powershell -ExecutionPolicy Bypass -File .\build.ps1
#
# Uses the MSYS2 UCRT64 g++ by full path (no MSYS2 shell needed). -static so the .exe
# runs without MSYS2's DLLs on PATH. -O2 (not -O3): the timed loops are pointer chases
# and full-line reads whose shape should not change; the chase uses a noinline function
# and every result feeds a value the compiler must keep (see common.h). Do not add -flto.
# Writes bin\compiler.txt (compiler version + flags) for the methodology section.
$ErrorActionPreference = "Stop"
Set-Location $PSScriptRoot

$gxx = "C:\msys64\ucrt64\bin\g++.exe"
if (-not (Test-Path $gxx)) { $gxx = "g++" }
$flags = @("-std=c++20", "-O2", "-g", "-Wall", "-Wextra", "-static")
$libs  = @("-lpsapi", "-ladvapi32")

New-Item -ItemType Directory -Force bin | Out-Null
Write-Host "building bin\a1bench.exe"
& $gxx @flags -o bin\a1bench.exe src\a1bench.cpp @libs
if ($LASTEXITCODE -ne 0) { throw "build failed: a1bench" }
Write-Host "building bin\grant_lock_memory.exe"
& $gxx -O2 -static -o bin\grant_lock_memory.exe tools\grant_lock_memory.cpp -ladvapi32
if ($LASTEXITCODE -ne 0) { throw "build failed: grant_lock_memory" }

@((& $gxx --version)[0], "flags: $flags $libs") | Set-Content -Encoding ascii bin\compiler.txt
Get-Content bin\compiler.txt
