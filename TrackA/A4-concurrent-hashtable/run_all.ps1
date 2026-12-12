# run_all.ps1 - collects the data for every Project A4 experiment.
#
#   powershell -ExecutionPolicy Bypass -File .\build.ps1
#   powershell -ExecutionPolicy Bypass -File .\run_all.ps1                     # ~30-35 min
#   powershell -ExecutionPolicy Bypass -File .\run_all.ps1 -Only "fs,hotspot" # subset
#   powershell -ExecutionPolicy Bypass -File .\run_all.ps1 -Quick             # smoke test, ~2 min
#
# Parameters:
#   -Runs    fresh processes per configuration (default 3); runs are the OUTER loop, so a
#            drift in machine state affects every configuration equally
#   -Trials  timed trials per process (default 3), -Ms trial length (default 200 ms)
#   -Only    comma-separated subset of: stress,scaling,stripes,size,skew,fs,fstable,
#            hotspot,placement,lockkind
#   -Out     output folder (default data\raw)
#   -Quick   1 run, 1 trial of 50 ms, fewer thread counts and sizes
#
# Output (one CSV per experiment, one row per configuration and run; columns are
# documented in src\bench.cpp):
#   stress.csv / stress.txt  correctness + stress tests and the deliberate bugs
#   scaling.csv    coarse / striped / rw x 5 workloads x uniform/zipf x threads 1..24
#   stripes.csv    stripe-count sweep 1..16384 (the design knob), T = 1, 4, 12
#   size.csv       dataset size 1e4 / 1e5 / 1e6, mixed, threads 1..12
#   skew.csv       Zipf theta 0..1.2 at 12 threads (contention knob)
#   fs.csv         false sharing: per-thread counters packed / 64 B / 128 B / shared
#   fstable.csv    false sharing inside the table: packed vs padded stripe locks
#   hotspot.csv    global std::atomic size counter vs per-stripe counts
#   placement.csv  threads packed in one CCX vs spread over dies vs SMT siblings
#   lockkind.csv   std::mutex / std::shared_mutex vs SRWLOCK
#   env.txt, topology.txt   machine, compiler, flags, clock, power plan, CPU mapping
param([int]$Runs = 3, [int]$Trials = 3, [int]$Ms = 200,
      [string]$Only = "stress,scaling,stripes,size,skew,fs,fstable,hotspot,placement,lockkind",
      [string]$Out = "data\raw", [switch]$Quick)
$ErrorActionPreference = "Stop"
Set-Location $PSScriptRoot

$bench = Join-Path $PSScriptRoot "bin\bench.exe"
$stress = Join-Path $PSScriptRoot "bin\stress.exe"
foreach ($e in $bench, $stress) { if (-not (Test-Path $e)) { throw "missing $e - run build.ps1 first" } }

$warm = 100
$threads = @(1, 2, 4, 8, 12, 16, 24)        # 16/24 use SMT siblings (labeled smt=1 in the CSV)
$physThreads = @(1, 2, 4, 8, 12)
$fsThreads = @(1, 2, 3, 4, 6, 8, 12, 16, 24)
$stripesSweep = @(1, 4, 16, 64, 256, 1024, 4096, 16384)
$sizes = @(10000, 100000, 1000000)
$thetas = @(0, 0.5, 0.8, 0.99, 1.2)
$placeThreads = @(2, 3, 6)
if ($Quick) {
    $Runs = 1; $Trials = 1; $Ms = 50; $warm = 20
    $threads = @(1, 4, 12, 24); $physThreads = @(1, 4, 12); $fsThreads = @(1, 4, 12)
    $stripesSweep = @(1, 16, 256, 4096); $sizes = @(10000, 1000000); $thetas = @(0, 0.99); $placeThreads = @(3)
}
$want = $Only -split "," | ForEach-Object { $_.Trim() }
New-Item -ItemType Directory -Force $Out | Out-Null

# ---- Environment (methodology) ---------------------------------------------------------
$ghz = (& $bench calib --cpu 2).Trim()
$cpuInfo = Get-CimInstance Win32_Processor
$load = try { [math]::Round((Get-Counter '\Processor(_Total)\% Processor Time' -SampleInterval 1 -MaxSamples 2).CounterSamples[-1].CookedValue, 1) } catch { "n/a" }
$envLines = @(
    "date: $(Get-Date -Format o)"
    "os: $((Get-CimInstance Win32_OperatingSystem).Caption) $((Get-CimInstance Win32_OperatingSystem).Version)"
    "cpu: $($cpuInfo.Name.Trim()), $($cpuInfo.NumberOfCores) cores / $($cpuInfo.NumberOfLogicalProcessors) threads (SMT on if threads > cores)"
    "memory: $([math]::Round((Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory / 1GB)) GB"
    "power plan: $((powercfg /getactivescheme) -join ' ')"
    "hypervisor present: $((Get-CimInstance Win32_ComputerSystem).HypervisorPresent)"
    "cpu load before start (%): $load"
    "measured core clock at start: $ghz GHz (dependent-add calibration on cpu 2)"
    "pinning: one thread per logical CPU via SetThreadAffinityMask; mapping from GetLogicalProcessorInformationEx (topology.txt); process HIGH priority, threads HIGHEST"
    "default placement: compact (CCX by CCX, one thread per physical core; threads > 12 add SMT siblings)"
    "repetitions: $Runs fresh processes x $Trials trials of $Ms ms (+ $warm ms warm-up); row = median trial"
    "latency: every 64th op timed with lfence+rdtsc (includes ~10 ns timer overhead)"
)
if (Test-Path bin\compiler.txt) { $envLines += Get-Content bin\compiler.txt }
$envLines | Set-Content -Encoding ascii (Join-Path $Out "env.txt")
& $bench topo | Set-Content -Encoding ascii (Join-Path $Out "topology.txt")
Write-Host "clock $ghz GHz, cpu load $load %; env.txt and topology.txt written"

# ---- Stress / correctness (not timed against the other jobs) ----------------------------
if ($want -contains "stress") {
    Write-Host "== stress tests (correctness, races, deliberate bugs)"
    $sargs = @("--threads", "12", "--csv", (Join-Path $Out "stress.csv"))
    if ($Quick) { $sargs += "--quick" }
    & $stress @sargs | Tee-Object -FilePath (Join-Path $Out "stress.txt")
    if ($LASTEXITCODE -ne 0) { Write-Warning "stress.exe reported failures (exit $LASTEXITCODE) - see stress.txt" }
}

# ---- Job list ------------------------------------------------------------------------------
$jobs = New-Object System.Collections.ArrayList
function Add-TableJob([string]$file, [string[]]$a) { [void]$jobs.Add(@{ f = $file; m = "table"; a = $a }) }
function Add-FsJob([string]$file, [string[]]$a) { [void]$jobs.Add(@{ f = $file; m = "fs"; a = $a }) }
$strategies = @("coarse", "striped", "rw")   # srw locks, 1024 stripes, 64 B padding

# 1. Scaling: every workload, uniform and Zipf(0.99), threads 1..24, N = 1e6
if ($want -contains "scaling") {
    foreach ($s in $strategies) {
        foreach ($w in "lookup", "insert", "update", "erase", "mixed") {
            $dists = if ($w -eq "insert") { @("uniform") } else { @("uniform", "zipf") }
            foreach ($d in $dists) { foreach ($t in $threads) {
                Add-TableJob "scaling.csv" @("--exp", "scaling", "--strategy", $s, "--workload", $w, "--dist", $d, "--threads", $t)
            } }
        }
    }
}
# 2. Stripe-count sweep (design knob)
if ($want -contains "stripes") {
    foreach ($nS in $stripesSweep) { foreach ($d in "uniform", "zipf") { foreach ($t in 1, 4, 12) {
        Add-TableJob "stripes.csv" @("--exp", "stripes", "--strategy", "striped", "--stripes", $nS, "--workload", "mixed", "--dist", $d, "--threads", $t)
    } } }
}
# 3. Dataset size 1e4 .. 1e6
if ($want -contains "size") {
    foreach ($n in $sizes) { foreach ($s in $strategies) { foreach ($t in $physThreads) {
        Add-TableJob "size.csv" @("--exp", "size", "--strategy", $s, "--workload", "mixed", "--keys", $n, "--threads", $t)
    } } }
}
# 4. Skew (contention knob) at 12 threads
if ($want -contains "skew") {
    foreach ($th in $thetas) { foreach ($s in $strategies) { foreach ($w in "mixed", "update") {
        $d = if ($th -eq 0) { "uniform" } else { "zipf" }
        Add-TableJob "skew.csv" @("--exp", "skew", "--strategy", $s, "--workload", $w, "--dist", $d, "--theta", $th, "--threads", 12)
    } } }
}
# 5. False sharing: per-thread counters
if ($want -contains "fs") {
    foreach ($t in $fsThreads) {
        foreach ($l in "packed", "pad64", "pad128") { Add-FsJob "fs.csv" @("--exp", "fs", "--layout", $l, "--op", "store", "--threads", $t) }
        foreach ($l in "pad64", "shared") { Add-FsJob "fs.csv" @("--exp", "fs", "--layout", $l, "--op", "rmw", "--threads", $t) }
    }
}
# 6. False sharing inside the table: stripe {SRWLOCK, count} packed (16 B) vs 64 / 128 B
#    N = 1e4 (cache resident, so lock-line traffic is not hidden behind DRAM misses)
if ($want -contains "fstable") {
    foreach ($p in 0, 64, 128) {
        foreach ($w in "update", "lookup") { foreach ($t in $physThreads) {
            Add-TableJob "fstable.csv" @("--exp", "fstable", "--strategy", "striped", "--stripes", 64, "--pad", $p, "--workload", $w, "--keys", 10000, "--threads", $t)
        } }
        foreach ($nS in 16, 256, 4096) {
            Add-TableJob "fstable.csv" @("--exp", "fstable", "--strategy", "striped", "--stripes", $nS, "--pad", $p, "--workload", "update", "--keys", 10000, "--threads", 12)
        }
    }
}
# 7. Coherence hot spot: global atomic size counter vs per-stripe counts
if ($want -contains "hotspot") {
    foreach ($c in "stripe", "atomic") { foreach ($n in 10000, 1000000) { foreach ($t in $physThreads) {
        Add-TableJob "hotspot.csv" @("--exp", "hotspot", "--strategy", "striped", "--sizectr", $c, "--workload", "erase", "--keys", $n, "--threads", $t)
    } } }
}
# 8. Placement: same thread count packed in one CCX / spread over dies / SMT siblings
if ($want -contains "placement") {
    foreach ($t in $placeThreads) { foreach ($p in "compact", "spread", "smtpack") {
        Add-TableJob "placement.csv" @("--exp", "placement", "--tag", "coarse_update_1e4", "--strategy", "coarse", "--workload", "update", "--keys", 10000, "--threads", $t, "--placement", $p)
        Add-TableJob "placement.csv" @("--exp", "placement", "--tag", "striped_update_zipf1.2_1e4", "--strategy", "striped", "--workload", "update", "--dist", "zipf", "--theta", 1.2, "--keys", 10000, "--threads", $t, "--placement", $p)
        Add-TableJob "placement.csv" @("--exp", "placement", "--tag", "striped_lookup_1e6", "--strategy", "striped", "--workload", "lookup", "--threads", $t, "--placement", $p)
        Add-FsJob "fs.csv" @("--exp", "fs_placement", "--layout", "packed", "--op", "store", "--threads", $t, "--placement", $p)
        Add-FsJob "fs.csv" @("--exp", "fs_placement", "--layout", "shared", "--op", "rmw", "--threads", $t, "--placement", $p)
    } }
}
# 9. Lock implementation: std::mutex / std::shared_mutex (winpthreads) vs SRWLOCK
if ($want -contains "lockkind") {
    foreach ($lk in "std", "srw") { foreach ($s in $strategies) { foreach ($t in $physThreads) {
        Add-TableJob "lockkind.csv" @("--exp", "lockkind", "--strategy", $s, "--lock", $lk, "--workload", "mixed", "--threads", $t)
    } } }
}

# ---- Execute: runs are the outer loop ---------------------------------------------------
$files = $jobs | ForEach-Object { $_.f } | Sort-Object -Unique
foreach ($f in $files) { Remove-Item (Join-Path $Out $f) -ErrorAction SilentlyContinue }
$total = $jobs.Count * $Runs
$estSec = [math]::Round($total * (0.45 + ($Trials * $Ms + $warm) / 1000.0))
Write-Host ("== {0} configurations x {1} runs = {2} processes; estimated {3:N0} min" -f $jobs.Count, $Runs, $total, ($estSec / 60))
$sw = [Diagnostics.Stopwatch]::StartNew()
$done = 0; $failed = 0
foreach ($run in 1..$Runs) {
    foreach ($j in $jobs) {
        $file = Join-Path $Out $j.f
        $hdr = @()
        if (-not (Test-Path $file)) { $hdr = @("--header") }
        $a = @($j.m) + $j.a + @("--run", $run, "--trials", $Trials, "--ms", $Ms, "--warm-ms", $warm) + $hdr
        $lines = & $bench @a
        $code = $LASTEXITCODE
        if ($lines) { Add-Content -Path $file -Value $lines -Encoding ascii }
        if ($code -ne 0) { $failed++; Write-Warning "exit $code : bench $($a -join ' ')" }
        $done++
        if ($done % 10 -eq 0 -or $done -eq $total) {
            $el = $sw.Elapsed.TotalSeconds
            $eta = $el / $done * ($total - $done)
            Write-Host ("  [{0}/{1}] run {2}  elapsed {3:N1} min  ETA {4:N1} min" -f $done, $total, $run, ($el / 60), ($eta / 60))
        }
    }
}

$ghzEnd = (& $bench calib --cpu 2).Trim()
Add-Content -Encoding ascii (Join-Path $Out "env.txt") "measured core clock at end: $ghzEnd GHz"
Add-Content -Encoding ascii (Join-Path $Out "env.txt") ("wall time: {0:N1} min, failed processes: {1}" -f $sw.Elapsed.TotalMinutes, $failed)
Write-Host ("done in {0:N1} min; clock start {1} GHz, end {2} GHz; {3} failed processes. Data in {4}\" -f $sw.Elapsed.TotalMinutes, $ghz, $ghzEnd, $failed, $Out)
Write-Host "next: py -3.12 plots\make_plots.py"
