# run_all.ps1 - collects the data for every Project A3 experiment.
#
#   powershell -ExecutionPolicy Bypass -File .\build.ps1
#   powershell -ExecutionPolicy Bypass -File .\run_all.ps1                    # full run (~25 min)
#   powershell -ExecutionPolicy Bypass -File .\run_all.ps1 -Only "space,lookup"
#   powershell -ExecutionPolicy Bypass -File .\run_all.ps1 -Quick             # smoke test (~2 min)
#
# Parameters:
#   -Cpu    logical CPU for the single-threaded experiments (default 2 = physical core 1;
#           its SMT sibling, CPU 3, stays idle - checked against the reported topology)
#   -Runs   repeats of every experiment, each a fresh process with its own key seed (default 3)
#   -Only   comma-separated subset of: test,space,lookup,dynamic,maxload,threads,xorbuild,pitfalls,counters
#   -Out    output folder (default data\raw)
#   -Quick  1 run, small sizes, few configurations: checks that everything runs end to end
#
# Output (one CSV per experiment; one row per configuration and run):
#   tests.txt     correctness test log (the run stops if any test fails)
#   space.csv     bits/entry and FPR on an independent negative set, n = 1M/5M/10M  (exp. 1)
#   lookup.csv    throughput + per-query latency percentiles vs negative share     (exp. 2)
#   dynamic.csv   cuckoo insert/delete/lookup vs load factor, kicks, occupancy      (exp. 3)
#   maxload.csv   cuckoo load at first insert failure vs fingerprint bits / kicks   (exp. 3)
#   threads.csv   read-only lookup scaling, 1..24 threads                           (exp. 4)
#   xorbuild.csv  XOR construction success / retries vs capacity factor             (static build)
#   pitfalls.csv  overlap, bogus deletes, duplicates, timer artifacts, hash quality (exp. 5)
#   counters.csv  optional AMD uProf per-lookup cache/TLB misses (run_counters.ps1; skipped if unavailable)
#   env.txt       machine, OS, compiler, power plan, clocks, topology, run settings
param([int]$Cpu = 2, [int]$Runs = 3, [string]$Only = "test,space,lookup,dynamic,maxload,threads,xorbuild,pitfalls,counters",
      [string]$Out = "data\raw", [switch]$Quick)
$ErrorActionPreference = "Stop"
Set-Location $PSScriptRoot
$exe = Join-Path $PSScriptRoot "bin\amf.exe"
if (-not (Test-Path $exe)) { throw "missing bin\amf.exe - run build.ps1 first" }
$want = $Only -split "," | ForEach-Object { $_.Trim() }

# ---- configuration -------------------------------------------------------------------
$cfg = @{
    spaceN   = @(1000000, 5000000, 10000000); spaceNeg = 10000000
    lookupN  = @(1000000, 5000000, 10000000); shares = "0,25,50,75,90,100"
    lookupF  = "bbloom-t1,sbloom-t1,xor8,xor12,xor16,cuckoo8,cuckoo12,cuckoo16"
    dynNb    = "262144,4194304"                       # 1M slots (~L2/L3) and 16M slots (DRAM)
    mlNb     = "65536,1048576,1048573,8388608"; mlKicks = "50,500,5000"
    thN      = @(1000000, 10000000); thF = "bbloom-t1,sbloom-t1,xor8,cuckoo12"
    thT      = "1,2,3,4,6,8,10,12,16,20,24"
    xbNs     = "10000,100000,1000000"; xbSeeds = 5
    ctrF     = "bbloom-t1,sbloom-t1,xor8,xor16,cuckoo12"; ctrNs = @(1000000, 10000000)
    minutes  = 28   # measured: ~25-30 min (lookup ~7, space ~5, maxload ~4, threads ~4, rest ~5)
}
if ($Quick) {
    $Runs = 1
    $cfg = @{
        spaceN = @(1000000); spaceNeg = 2000000
        lookupN = @(1000000); shares = "0,50,90"; lookupF = "bbloom-t1,sbloom-t1,xor8,cuckoo12"
        dynNb = "65536"; mlNb = "65536"; mlKicks = "50,500"
        thN = @(1000000); thF = "bbloom-t1,xor8"; thT = "1,2,4"
        xbNs = "10000,100000"; xbSeeds = 2
        ctrF = "xor8"; ctrNs = @(1000000)
        minutes = 1
    }
}
New-Item -ItemType Directory -Force $Out | Out-Null
$t0 = Get-Date
Write-Host ("A3 run: {0} run(s), experiments: {1}. Estimated duration ~{2} min on an idle machine." -f $Runs, ($want -join ","), $cfg.minutes)

# Runs the benchmark; returns stdout lines. Progress (stderr) goes straight to the console.
function Invoke-Amf([string[]]$a) {
    $old = $ErrorActionPreference; $ErrorActionPreference = "Continue"
    $lines = & $exe @a
    $code = $LASTEXITCODE
    $ErrorActionPreference = $old
    if ($code -ne 0) { Write-Warning "amf.exe $a exited with $code" }
    return $lines
}
# Appends one experiment invocation's CSV rows (header only if the file is new)
function Add-Rows([string]$file, [string[]]$a) {
    $hdr = @()
    if (-not (Test-Path $file) -or (Get-Item $file).Length -eq 0) { $hdr = @("--header") }
    $lines = Invoke-Amf (@("--cpu", $Cpu) + $hdr + $a)
    $lines = @($lines | Where-Object { $_ -and $_.Trim() -ne "" })
    if ($lines.Count -gt 0) { Add-Content -Path $file -Value $lines -Encoding ascii }
}
function Fresh([string]$name) {
    $p = Join-Path $Out $name
    Remove-Item $p -ErrorAction SilentlyContinue
    $el = ((Get-Date) - $t0).TotalMinutes
    Write-Host ("== {0}   (elapsed {1:N1} min)" -f $name, $el)
    return $p
}

# ---- environment (methodology requirement) -------------------------------------------
$ghz = (Invoke-Amf @("--calib", "--cpu", $Cpu) | Select-Object -Last 1).Trim()
$tsc = (Invoke-Amf @("--tsc", "--cpu", $Cpu) | Select-Object -Last 1).Trim()
$cpuInfo = Get-CimInstance Win32_Processor
$os = Get-CimInstance Win32_OperatingSystem
$envLines = @(
    "date: $(Get-Date -Format o)"
    "os: $($os.Caption) $($os.Version)"
    "cpu: $($cpuInfo.Name.Trim()), $($cpuInfo.NumberOfCores) cores / $($cpuInfo.NumberOfLogicalProcessors) threads"
    "memory: $([math]::Round((Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory / 1GB, 1)) GB"
    "power plan: $((powercfg /getactivescheme) -join ' ')"
    "hypervisor present: $((Get-CimInstance Win32_ComputerSystem).HypervisorPresent)"
    "measured core clock at start: $ghz GHz (dependent-add calibration on CPU $Cpu)"
    "TSC rate: $tsc ticks/ns (latency percentiles are converted with this value)"
    "single-thread experiments pinned to logical CPU $Cpu, HIGH priority class"
    "runs: $Runs fresh process(es) per experiment/size; quick mode: $([bool]$Quick)"
)
if (Test-Path bin\compiler.txt) { $envLines += Get-Content bin\compiler.txt }
$envLines += "topology (GetLogicalProcessorInformationEx):"
$envLines += Invoke-Amf @("--topo", "--cpu", -1)
$envLines | Set-Content -Encoding ascii (Join-Path $Out "env.txt")
Write-Host "core clock $ghz GHz, TSC $tsc ticks/ns"
if ([double]$ghz -lt 3.0) { Write-Warning "measured clock $ghz GHz is low: is something else running on CPU $Cpu? Results will be noisy." }

# ---- correctness tests -----------------------------------------------------------------
if ($want -contains "test") {
    $f = Fresh "tests.txt"
    $log = Invoke-Amf @("--test", "--cpu", $Cpu)
    $log | Set-Content -Encoding ascii $f
    $log | Select-Object -Last 1 | Write-Host
    if ($log -match "^FAIL") { throw "correctness tests failed - see $f" }
}

# ---- 1. space vs accuracy ----------------------------------------------------------------
if ($want -contains "space") {
    $f = Fresh "space.csv"
    foreach ($run in 1..$Runs) { foreach ($n in $cfg.spaceN) {
        Add-Rows $f @("--exp", "space", "--n", $n, "--neg", $cfg.spaceNeg, "--run", $run)
    } }
}
# ---- 2. lookup throughput + tail latency vs negative share ---------------------------
if ($want -contains "lookup") {
    $f = Fresh "lookup.csv"
    foreach ($run in 1..$Runs) { foreach ($n in $cfg.lookupN) {
        Add-Rows $f @("--exp", "lookup", "--n", $n, "--filters", $cfg.lookupF, "--shares", $cfg.shares, "--run", $run)
    } }
}
# ---- 3. dynamic filters: insert/delete vs load, evictions, max load ---------------------
if ($want -contains "dynamic") {
    $f = Fresh "dynamic.csv"
    foreach ($run in 1..$Runs) { Add-Rows $f @("--exp", "dynamic", "--nb", $cfg.dynNb, "--kicks", 500, "--run", $run) }
}
if ($want -contains "maxload") {
    $f = Fresh "maxload.csv"
    foreach ($run in 1..$Runs) { Add-Rows $f @("--exp", "maxload", "--nb", $cfg.mlNb, "--kicks", $cfg.mlKicks, "--run", $run) }
}
# ---- 4. read-only thread scaling ------------------------------------------------------------
if ($want -contains "threads") {
    $f = Fresh "threads.csv"
    foreach ($run in 1..$Runs) { foreach ($n in $cfg.thN) {
        Add-Rows $f @("--exp", "threads", "--n", $n, "--filters", $cfg.thF, "--threads", $cfg.thT, "--share", 50, "--run", $run)
    } }
}
# ---- XOR construction retries -----------------------------------------------------------------
if ($want -contains "xorbuild") {
    $f = Fresh "xorbuild.csv"
    foreach ($run in 1..$Runs) { Add-Rows $f @("--exp", "xorbuild", "--ns", $cfg.xbNs, "--seeds", $cfg.xbSeeds, "--run", $run) }
}
# ---- 5. pitfalls / artifacts -------------------------------------------------------------------
if ($want -contains "pitfalls") {
    $f = Fresh "pitfalls.csv"
    foreach ($run in 1..$Runs) { Add-Rows $f @("--exp", "pitfalls", "--run", $run) }
}

# ---- optional: hardware counters (AMD uProf) ------------------------------------------------
if ($want -contains "counters") {
    $null = Fresh "counters.csv"
    & (Join-Path $PSScriptRoot "run_counters.ps1") -Cpu $Cpu -Filters $cfg.ctrF -Ns $cfg.ctrNs -Out (Join-Path $Out "counters.csv")
}

$ghzEnd = (Invoke-Amf @("--calib", "--cpu", $Cpu) | Select-Object -Last 1).Trim()
Add-Content -Encoding ascii (Join-Path $Out "env.txt") "measured core clock at end: $ghzEnd GHz"
Add-Content -Encoding ascii (Join-Path $Out "env.txt") ("total duration: {0:N1} min" -f ((Get-Date) - $t0).TotalMinutes)
Write-Host ("done in {0:N1} min; clock start {1} GHz, end {2} GHz. Data in {3}\" -f ((Get-Date) - $t0).TotalMinutes, $ghz, $ghzEnd, $Out)
