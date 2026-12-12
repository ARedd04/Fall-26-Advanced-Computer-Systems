# build.ps1 - two builds of the SAME sources; only the flags differ.
#   scalar : vectorizer off, no `omp simd`, no intrinsics (-DBUILD_SCALAR) -> scalar baseline
#   simd   : AVX2+FMA intrinsics in the hot kernels + `omp simd`, 256-bit vectors preferred
# Both use -march=native (so scalar code also gets scalar FMA) and -fopenmp (threads), so
# running each binary with 1..12 threads gives scalar/1T, SIMD-only, MT-only and SIMD+MT.
#
#   powershell -ExecutionPolicy Bypass -File .\build.ps1            # bin\spmm_scalar.exe, bin\spmm_simd.exe
#   powershell -ExecutionPolicy Bypass -File .\build.ps1 -Verify    # + vectorization evidence in reports\
#
# -Verify writes to reports\:
#   vec_<build>.txt / missed_<build>.txt   GCC -fopt-info: loops vectorized / not vectorized
#   kernels_<build>.s                      assembly of kernels.cpp (Intel syntax)
#   vector_summary.csv                     per-function count of packed-256 / packed-128 / scalar
#                                          FP arithmetic and FMA instructions (tools\vec_summary.py)
# and FAILS if the scalar build contains packed FP arithmetic in any kernel function, or the
# simd build lacks 256-bit FMAs in gemm_tiled / spmm_csr.
param([switch]$Verify)
$ErrorActionPreference = "Stop"
Set-Location $PSScriptRoot

$bin = "C:\msys64\ucrt64\bin"
$gxx = Join-Path $bin "g++.exe"
# -static: the .exe files run from any shell without MSYS2's DLLs on PATH
$common = @("-std=c++17", "-O3", "-g", "-Wall", "-Wextra", "-Wno-unknown-pragmas", "-march=native", "-fopenmp", "-static")
$flags = [ordered]@{
    scalar = @("-fno-tree-vectorize", "-fno-tree-slp-vectorize", "-DBUILD_SCALAR")
    # GCC's znver1 tuning prefers 128-bit auto-vectorization; the intrinsics are 256-bit
    # anyway, this makes the `omp simd` loops match.
    simd   = @("-mprefer-vector-width=256")
}

New-Item -ItemType Directory -Force bin | Out-Null
foreach ($name in $flags.Keys) {
    Write-Host "building bin\spmm_$name.exe"
    & $gxx @common @($flags[$name]) src\bench.cpp src\kernels.cpp -o "bin\spmm_$name.exe"
    if ($LASTEXITCODE -ne 0) { throw "build failed: $name" }
}

if ($Verify) {
    New-Item -ItemType Directory -Force reports | Out-Null
    foreach ($name in $flags.Keys) {
        $f = @($flags[$name])
        # GCC honors only one -fopt-info file per run, so optimized/missed are separate runs.
        & $gxx @common @f -c src\kernels.cpp -o reports\_discard.o "-fopt-info-vec-optimized=reports\vec_$name.txt"
        & $gxx @common @f -c src\kernels.cpp -o reports\_discard.o "-fopt-info-vec-missed=reports\missed_$name.txt"
        & $gxx @common @f -S -masm=intel src\kernels.cpp -o "reports\kernels_$name.s"
        if ($LASTEXITCODE -ne 0) { throw "report generation failed: $name" }
    }
    Remove-Item reports\_discard.o -ErrorAction SilentlyContinue
    $py = Get-Command py -ErrorAction SilentlyContinue
    if ($py) { & py -3.12 tools\vec_summary.py --objdump (Join-Path $bin "objdump.exe") --out reports\vector_summary.csv bin\spmm_scalar.exe bin\spmm_simd.exe }
    else { & python tools\vec_summary.py --objdump (Join-Path $bin "objdump.exe") --out reports\vector_summary.csv bin\spmm_scalar.exe bin\spmm_simd.exe }
    if ($LASTEXITCODE -ne 0) { throw "vectorization check FAILED (see reports\vector_summary.csv)" }
    Write-Host "wrote reports\ (vec_*, missed_*, kernels_*.s, vector_summary.csv)"
}

# Record compiler and flags for the methodology section
$lines = @((& $gxx --version)[0], "common: $common")
foreach ($name in $flags.Keys) { $lines += "${name}: $($flags[$name])" }
$lines | Set-Content -Encoding ascii bin\compiler.txt
