# build.ps1 - builds the benchmark, the stress test and the winpthreads repro into bin\
#
#   powershell -ExecutionPolicy Bypass -File .\build.ps1
#
#   bin\bench.exe         throughput / latency / false-sharing benchmark (src\bench.cpp)
#   bin\stress.exe        correctness + stress + deliberate-bug tests  (src\stress.cpp)
#   bin\rwlock_repro.exe  minimal std::shared_mutex lazy-init hang     (tools\winpthreads_rwlock_repro.cpp)
#
# Uses the MSYS2 UCRT64 g++ by full path, so no MSYS2 shell is needed. -static makes the
# executables run from any shell without MSYS2's DLLs on PATH. Compiler version and flags
# are recorded in bin\compiler.txt (copied into data\raw\env.txt by run_all.ps1).
$ErrorActionPreference = "Stop"
Set-Location $PSScriptRoot

$gxx = "C:\msys64\ucrt64\bin\g++.exe"
if (-not (Test-Path $gxx)) { throw "g++ not found at $gxx (install MSYS2 UCRT64 gcc or edit build.ps1)" }
# -O2: optimized but no -march=native, so the lock/hash code is the same on any x86-64.
$common = @("-std=c++17", "-O2", "-g", "-Wall", "-Wextra", "-static")

New-Item -ItemType Directory -Force bin | Out-Null
$targets = [ordered]@{
    "bin\bench.exe"        = @("src\bench.cpp")
    "bin\stress.exe"       = @("src\stress.cpp")
    "bin\rwlock_repro.exe" = @("tools\winpthreads_rwlock_repro.cpp")
}
foreach ($out in $targets.Keys) {
    Write-Host "building $out"
    & $gxx @common @($targets[$out]) -o $out
    if ($LASTEXITCODE -ne 0) { throw "build failed: $out" }
}

# (g++ -v writes to stderr; go through cmd so PowerShell 5.1 doesn't treat it as an error)
$threadModel = (cmd /c "`"$gxx`" -v 2>&1" | Select-String "Thread model") -join ""
@((& $gxx --version)[0], "flags: $common", $threadModel) |
    Set-Content -Encoding ascii bin\compiler.txt
Write-Host "ok -> bin\ (compiler.txt records version and flags)"
