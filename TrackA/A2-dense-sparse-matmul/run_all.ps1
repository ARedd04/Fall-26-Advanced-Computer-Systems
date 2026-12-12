# run_all.ps1 - collects the data for every required Project A2 experiment.
#
#   powershell -ExecutionPolicy Bypass -File .\build.ps1
#   powershell -ExecutionPolicy Bypass -File .\run_all.ps1                    # full run, ~35-50 min
#   powershell -ExecutionPolicy Bypass -File .\run_all.ps1 -Only "roof,density"
#   powershell -ExecutionPolicy Bypass -File .\run_all.ps1 -Quick             # smoke test, ~5 min
#
# Parameters:
#   -Runs       fresh processes per configuration (default 3); plots use the median of runs
#   -Trials     timed trials per process (default 5; calls longer than 1 s use 3)
#   -Only       comma-separated subset of:
#               verify,test,roof,baseline,threads,density,size,shape,layout,convert,gpu
#   -Out        output folder (default data\raw)
#   -Placement  spread (default: interleave the 4 CCXs) | close (fill one CCX first)
#   -Quick      1 run, 3 trials, smaller problem (1024 x 1024 x 128) and shorter sweeps
#   -WaitPolicy OMP_WAIT_POLICY for the benchmark processes: default (unset = libgomp's
#               spin-then-sleep; this machine has PASSIVE set at user level, which adds
#               wake-up latency to every parallel region) | active | passive
#
# Output (one CSV per experiment; one row per configuration and run; columns in src\bench.cpp):
#   test_<build>.txt  correctness suite output (the script stops if a build fails)
#   roof.csv          STREAM-like read/triad bandwidth (DRAM-sized and L2-sized), peak FLOP/s
#   baseline.csv      1 thread, scalar vs SIMD build, every kernel at the base problem
#   threads.csv       1..12 threads (+24 = SMT), both builds; CSR schedules on power-law rows
#   density.csv       density sweep 0.1%..100%, 5 structures, builds x {1, 12} threads + dense
#   size.csv          working-set sweep (M = K = 256..32768 for CSR, ..8192 for dense)
#   shape.csv         N sweep (1..1024) and tall/wide rectangular shapes
#   layout.csv        CSR tile width, B column-major, CSC, dense blocking variants
#   convert.csv       generation, dense->CSR (1 and 12 threads), CSR->dense, CSR->CSC
#   env.txt           machine, OS, compiler, flags, topology, pinning, clock, power plan
param([int]$Runs = 3, [int]$Trials = 5,
      [string]$Only = "verify,test,roof,baseline,threads,density,size,shape,layout,convert,gpu",
      [string]$Out = "data\raw", [string]$Placement = "spread", [string]$WaitPolicy = "default", [switch]$Quick)
$ErrorActionPreference = "Stop"
Set-Location $PSScriptRoot

# ---- Problem sizes and sweeps ----------------------------------------------------------
# Base problem P0: A 4096 x 4096 (dense fp32 = 64 MiB, beyond every cache), B 4096 x 256
# (4 MiB: fits one CCX's 8 MiB L3, not L2), C 4096 x 256.
$PM = 4096; $PK = 4096; $PN = 256     # (PowerShell names are case-insensitive: not $M/$K/$N)
$dens = "0.001,0.002,0.005,0.01,0.02,0.05,0.1,0.2,0.3,0.5,0.7,1.0"
$structs = "uniform,banded,block,powerlaw,powerlaw_sorted"
$thr = "1,2,3,4,6,8,10,12,24"
$csrSizes = @(256, 512, 1024, 2048, 4096, 8192, 16384, 32768)
$denseSizes = @(256, 512, 1024, 2048, 4096, 8192)
$Ns = @(1, 4, 16, 64, 256, 1024)
$minMs = 30
$streamKiB = 262144                    # 256 MiB per array: 8x the 32 MiB total L3
# rough minutes per experiment for 3 runs (printed as an estimate; machine was idle)
$est = [ordered]@{ verify = 1; test = 4; roof = 1; baseline = 4; threads = 4; density = 14; size = 3;
                   shape = 2; layout = 4; convert = 1; gpu = 0 }
if ($Quick) {
    $Runs = 1; $Trials = 3; $minMs = 10
    $PM = 1024; $PK = 1024; $PN = 128
    $dens = "0.001,0.01,0.05,0.2,0.5,1.0"; $structs = "uniform,powerlaw_sorted"; $thr = "1,4,12"
    $csrSizes = @(256, 2048, 8192); $denseSizes = @(256, 1024); $Ns = @(1, 64, 256)
    $streamKiB = 65536
    $est = [ordered]@{ verify = 0.5; test = 1; roof = 0.3; baseline = 0.3; threads = 0.3; density = 0.6;
                       size = 0.3; shape = 0.2; layout = 0.4; convert = 0.2; gpu = 0 }
}
# OpenMP wait policy for the child processes only (the user-level setting is not changed)
$inheritedWait = $env:OMP_WAIT_POLICY
if ($WaitPolicy -eq "default") { Remove-Item Env:\OMP_WAIT_POLICY -ErrorAction SilentlyContinue }
else { $env:OMP_WAIT_POLICY = $WaitPolicy.ToUpper() }
$want = $Only -split "," | ForEach-Object { $_.Trim() }
$P = @("--M", $PM, "--K", $PK, "--N", $PN)

function Exe($b) { Join-Path $PSScriptRoot "bin\spmm_$b.exe" }
foreach ($b in "scalar", "simd") {
    if (-not (Test-Path (Exe $b))) { throw "missing bin\spmm_$b.exe - run build.ps1 first" }
}
New-Item -ItemType Directory -Force $Out | Out-Null

$total = 0; foreach ($e in $est.Keys) { if ($want -contains $e) { $total += $est[$e] } }
Write-Host ("estimated duration: ~{0:N0} min ({1}; other load on the machine makes it longer)" -f $total, $(if ($Quick) { "quick" } else { "$Runs runs" }))
$clock = [Diagnostics.Stopwatch]::StartNew()

$ghz = (& (Exe simd) --mode calib).Trim()
Write-Host "measured clock: $ghz GHz"

# ---- Environment (methodology requirement) ---------------------------------------------
$cpuInfo = Get-CimInstance Win32_Processor
$nvcc = Get-Command nvcc -ErrorAction SilentlyContinue
$uprof = Test-Path "C:\Program Files\AMD\AMDuProf\bin\AMDuProfPcm.exe"
$envLines = @(
    "date: $(Get-Date -Format o)"
    "os: $((Get-CimInstance Win32_OperatingSystem).Caption) $((Get-CimInstance Win32_OperatingSystem).Version)"
    "cpu: $($cpuInfo.Name.Trim()), $($cpuInfo.NumberOfCores) cores / $($cpuInfo.NumberOfLogicalProcessors) threads"
    "memory: $([math]::Round((Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory / 1GB, 1)) GB; DIMMs: $((Get-CimInstance Win32_PhysicalMemory | ForEach-Object { "$($_.Capacity / 1GB)GB@$($_.ConfiguredClockSpeed)" }) -join ' ')"
    "native target: $((& C:\msys64\ucrt64\bin\g++.exe -march=native -Q --help=target | Select-String '^\s+-march=') -replace '\s+', ' ')"
    "placement: $Placement (one thread per physical core via SetThreadAffinityMask; 24 = SMT siblings); HIGH priority"
    "OMP_WAIT_POLICY used: $(if ($env:OMP_WAIT_POLICY) { $env:OMP_WAIT_POLICY } else { 'unset (libgomp default: spin, then sleep)' }) (inherited: $(if ($inheritedWait) { $inheritedWait } else { 'unset' })); OMP_PLACES/OMP_PROC_BIND are ignored by libgomp on Windows (pinning done in bench.cpp)"
    "problem P0: M=$PM K=$PK N=$PN fp32"
    "runs: $Runs fresh processes x $Trials trials, batches >= $minMs ms; quick=$Quick"
    "power plan: $((powercfg /getactivescheme) -join ' ')"
    "hypervisor present: $((Get-CimInstance Win32_ComputerSystem).HypervisorPresent)"
    "nvcc: $(if ($nvcc) { $nvcc.Source } else { 'not found (GPU part skipped)' })"
    "AMDuProfPcm present: $uprof (not used by run_all)"
    "measured clock at start: $ghz GHz"
)
$envLines += (& (Exe simd) --mode topo --placement $Placement)
if (Test-Path bin\compiler.txt) { $envLines += Get-Content bin\compiler.txt }
$envLines | Set-Content -Encoding ascii (Join-Path $Out "env.txt")

# Runs one process and appends its CSV rows (header only if the file is new).
function Bench([string]$file, [string]$build, [int]$run, [string[]]$a) {
    $hdr = @()
    if (-not (Test-Path $file) -or (Get-Item $file).Length -eq 0) { $hdr = @("--header") }
    $lines = & (Exe $build) --tag $build --run $run --trials $Trials --min-ms $minMs --placement $Placement @hdr @a
    if ($LASTEXITCODE -ne 0) { Write-Warning "failed (exit $LASTEXITCODE): $build $a" }
    if ($lines) { Add-Content -Path $file -Value $lines -Encoding ascii }
}
function Fresh([string]$name) {
    $p = Join-Path $Out $name
    Remove-Item $p -ErrorAction SilentlyContinue
    Write-Host ("== {0}  (est. {1} min, elapsed so far {2:N1} min)" -f $name, $est[[IO.Path]::GetFileNameWithoutExtension($name)], $clock.Elapsed.TotalMinutes)
    return $p
}

# ---- Vectorization verification --------------------------------------------------------
if ($want -contains "verify") {
    Write-Host "== verify (reports\)"
    & (Join-Path $PSScriptRoot "build.ps1") -Verify
}

# ---- Correctness suite (fails loudly) ---------------------------------------------------
if ($want -contains "test") {
    Write-Host "== test"
    foreach ($b in "scalar", "simd") {
        $tf = Join-Path $Out "test_$b.txt"
        $qa = @(); if ($Quick) { $qa = @("--quick") }
        Write-Host "   build $b"
        $testLines = & (Exe $b) --mode test @qa
        $code = $LASTEXITCODE
        $testLines | Set-Content -Encoding ascii $tf
        $testLines | Select-Object -Last 2 | ForEach-Object { Write-Host "   $_" }
        if ($code -ne 0) { throw "CORRECTNESS TESTS FAILED for build '$b' - see $tf" }
    }
}

# ---- Roofline ceilings: bandwidth and peak FLOP/s, measured in this run ----------------
if ($want -contains "roof") {
    $f = Fresh "roof.csv"
    foreach ($run in 1..$Runs) {
        Bench $f simd $run @("--mode", "stream", "--threads", "1,2,4,6,8,12", "--kib", $streamKiB)
        Bench $f simd $run @("--mode", "stream", "--threads", "1,2,4,6,8,12", "--kib-per-thread", "64")
        foreach ($b in "scalar", "simd") { Bench $f $b $run @("--mode", "peak", "--threads", "1,2,4,6,8,12,24") }
    }
}

# ---- 1. Single-thread baselines: scalar vs SIMD build, every kernel -------------------
if ($want -contains "baseline") {
    $f = Fresh "baseline.csv"
    foreach ($run in 1..$Runs) {
        foreach ($b in "scalar", "simd") {
            Bench $f $b $run ($P + @("--kernels", "dense_naive,dense_ikj,dense_tiled", "--density", "0.01", "--threads", "1"))
            Bench $f $b $run ($P + @("--kernels", "csr,csr_bcol,csc", "--tile", "0,64", "--density", "0.01,0.1", "--threads", "1"))
        }
        Write-Host "   run $run done"
    }
}

# ---- 2. SIMD-only / MT-only / combined: thread sweep for both builds -------------------
if ($want -contains "threads") {
    $f = Fresh "threads.csv"
    foreach ($run in 1..$Runs) {
        foreach ($b in "scalar", "simd") {
            Bench $f $b $run ($P + @("--kernels", "dense_tiled", "--density", "0.01", "--threads", $thr))
            Bench $f $b $run ($P + @("--kernels", "csr", "--density", "0.01,0.1", "--threads", $thr))
            Bench $f $b $run ($P + @("--kernels", "csr", "--structure", "powerlaw,powerlaw_sorted", "--density", "0.01",
                                     "--sched", "static,dynamic,nnzbal", "--threads", $thr))
        }
        Write-Host "   run $run done"
    }
}

# ---- 3. Density break-even, 5 structures, builds x {1, 12} threads ---------------------
if ($want -contains "density") {
    $f = Fresh "density.csv"
    foreach ($run in 1..$Runs) {
        foreach ($b in "simd", "scalar") {
            Bench $f $b $run ($P + @("--kernels", "dense_tiled", "--density", "0.01", "--threads", "1,12"))
            Bench $f $b $run ($P + @("--kernels", "csr", "--structure", $structs, "--density", $dens, "--threads", "1,12"))
            Write-Host "   run $run build $b done"
        }
    }
}

# ---- 4. Working-set sweep: across L2 / L3 / DRAM ----------------------------------------
if ($want -contains "size") {
    $f = Fresh "size.csv"
    foreach ($run in 1..$Runs) {
        foreach ($n in $csrSizes) {
            Bench $f simd $run @("--M", $n, "--K", $n, "--N", $PN, "--kernels", "csr", "--structure", "uniform,banded",
                                 "--density", "0.01", "--threads", "1,12")
        }
        foreach ($n in $denseSizes) {
            Bench $f simd $run @("--M", $n, "--K", $n, "--N", $PN, "--kernels", "dense_tiled", "--density", "0.01", "--threads", "1,12")
        }
        Write-Host "   run $run done"
    }
}

# ---- Shapes: N sweep (arithmetic intensity) and rectangular A --------------------------
if ($want -contains "shape") {
    $f = Fresh "shape.csv"
    foreach ($run in 1..$Runs) {
        foreach ($n in $Ns) {
            $s = @("--M", $PM, "--K", $PK, "--N", $n, "--density", "0.01", "--threads", "1,12")
            Bench $f simd $run ($s + @("--kernels", "csr,dense_tiled"))
        }
        foreach ($mk in @(@((4 * $PM), ($PK / 4)), @(($PM / 4), (4 * $PK)))) {
            Bench $f simd $run @("--M", $mk[0], "--K", $mk[1], "--N", $PN, "--kernels", "csr,dense_tiled",
                                 "--density", "0.01,0.1", "--threads", "1,12")
        }
        Write-Host "   run $run done"
    }
}

# ---- Layout and tiling knobs -----------------------------------------------------------
if ($want -contains "layout") {
    $f = Fresh "layout.csv"
    foreach ($run in 1..$Runs) {
        Bench $f simd $run ($P + @("--kernels", "csr", "--tile", "0,8,16,32,64,128", "--density", "0.01,0.1", "--threads", "1,12"))
        Bench $f scalar $run ($P + @("--kernels", "csr", "--tile", "0,8,64", "--density", "0.01,0.1", "--threads", "1"))
        Bench $f simd $run ($P + @("--kernels", "csr_bcol,csc", "--density", "0.01,0.1", "--threads", "1,12"))
        Bench $f simd $run ($P + @("--kernels", "dense_ikj,dense_tiled", "--density", "0.01", "--threads", "1,12",
                                   "--blk", "48:256:4096,96:256:4096,6:16:16,48:64:4096,48:2048:4096,480:256:4096"))
        Write-Host "   run $run done"
    }
}

# ---- Conversion cost (amortization is computed in make_plots.py) -----------------------
if ($want -contains "convert") {
    $f = Fresh "convert.csv"
    foreach ($run in 1..$Runs) {
        Bench $f simd $run ($P + @("--mode", "convert", "--structure", "uniform", "--density", $dens, "--threads", "1,12"))
    }
}

# ---- Optional GPU part -------------------------------------------------------------------
if ($want -contains "gpu") {
    # The GPU part lives in gpu\ and uses CuPy/NVRTC (no nvcc needed); it has its own runner.
    if (Test-Path ".venv-gpu\Scripts\python.exe") {
        $ga = @("-ExecutionPolicy", "Bypass", "-File", "gpu\run_gpu.ps1", "-Runs", $Runs)
        if ($Quick) { $ga += "-Quick" }
        powershell @ga
    } else { Write-Host "== gpu: .venv-gpu missing -> optional GPU part skipped (setup: gpu\setup_gpu.ps1)" }
}

$ghzEnd = (& (Exe simd) --mode calib).Trim()
Add-Content -Encoding ascii (Join-Path $Out "env.txt") "measured clock at end: $ghzEnd GHz"
Add-Content -Encoding ascii (Join-Path $Out "env.txt") ("wall time: {0:N1} min" -f $clock.Elapsed.TotalMinutes)
Write-Host ("done in {0:N1} min; clock start $ghz GHz, end $ghzEnd GHz. Data in $Out\" -f $clock.Elapsed.TotalMinutes)
