# build.ps1 - builds bin\amf.exe (all filters, benchmarks and tests in one executable).
#
#   powershell -ExecutionPolicy Bypass -File .\build.ps1
#   powershell -ExecutionPolicy Bypass -File .\build.ps1 -Test     # + run the correctness tests
#
# Uses the MSYS2 UCRT64 g++ by full path, so no MSYS2 shell is needed. -static makes the
# executable run without MSYS2's DLLs on PATH. -march=native targets this CPU (znver1).
# The compiler version and flags are written to bin\compiler.txt for the methodology section.
param([switch]$Test)
$ErrorActionPreference = "Stop"
Set-Location $PSScriptRoot

$gxx = "C:\msys64\ucrt64\bin\g++.exe"
if (-not (Test-Path $gxx)) { throw "g++ not found at $gxx" }
$flags = @("-std=c++17", "-O3", "-march=native", "-g", "-Wall", "-Wextra", "-static", "-pthread")

New-Item -ItemType Directory -Force bin | Out-Null
Write-Host "building bin\amf.exe"
& $gxx @flags src\bench.cpp src\tests.cpp -o bin\amf.exe
if ($LASTEXITCODE -ne 0) { throw "build failed" }

@((& $gxx --version)[0], "flags: $flags", "sources: src\bench.cpp src\tests.cpp (+ headers)") |
    Set-Content -Encoding ascii bin\compiler.txt
Write-Host "ok -> bin\amf.exe"

if ($Test) {
    & bin\amf.exe --test
    if ($LASTEXITCODE -ne 0) { throw "correctness tests FAILED" }
}
