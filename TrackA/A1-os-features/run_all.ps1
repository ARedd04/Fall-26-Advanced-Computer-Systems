# run_all.ps1 - collects every A1 experiment into data\raw\
#
#   powershell -ExecutionPolicy Bypass -File .\build.ps1
#   powershell -ExecutionPolicy Bypass -File .\run_all.ps1                      # full run (~35-40 min)
#   powershell -ExecutionPolicy Bypass -File .\run_all.ps1 -Quick               # smoke test (~1-2 min)
#   powershell -ExecutionPolicy Bypass -File .\run_all.ps1 -Only "pages,inter"  # subset
#
# Parameters:
#   -Runs      fresh processes per experiment (default 10; c2c always uses 3)
#   -Trials    timed trials per configuration inside a process (default 11)
#   -TargetMs  length of one trial in ms (default 40)
#   -Only      comma-separated subset of: c2c,place,pages,inter,pitfall,counters
#   -Out       output folder (default data\raw)
#   -Quick     1 run, 3 short trials, reduced sizes/configurations
#   -VictimCpu logical CPU for the victim thread (default: first CPU of core 1 = CPU 2);
#              aggressor CPUs are chosen relative to it from the detected topology
#
# Runs are interleaved (run 1 of every experiment, then run 2, ...) so slow drifts
# (temperature, background activity) are spread over all experiments instead of
# landing on one. Every process re-measures the core clock; the value is in each row.
#
# Output (data\raw\):
#   env.txt       machine, OS, power plan, hypervisor, compiler, clock, background load
#   topo.txt      topology as the benchmark sees it + chosen placements + large-page status
#   c2c.csv       core-to-core one-way latency for every CPU pair (topology check)
#   place.csv     Mechanism 1: victim (chase / bw) x aggressor x placement
#   pages.csv     Mechanism 2: 4K vs 2M pages, span sweep, line and page layouts
#   inter.csv     Interaction: victim page size x SMT-sibling aggressor
#   pitfall.csv   AI-resilience checkpoint: first-touch timing (flawed vs corrected)
#   counters.csv  (optional) DTLB / page-walk counters via AMDuProfPcm (run_counters.ps1)
param([int]$Runs = 10, [int]$Trials = 11, [int]$TargetMs = 40,
      [string]$Only = "c2c,place,pages,inter,pitfall,counters",
      [string]$Out = "data\raw", [switch]$Quick, [int]$VictimCpu = -1)
$ErrorActionPreference = "Stop"
Set-Location $PSScriptRoot

$exe = Join-Path $PSScriptRoot "bin\a1bench.exe"
if (-not (Test-Path $exe)) { throw "missing bin\a1bench.exe - run build.ps1 first" }
$want = $Only -split "," | ForEach-Object { $_.Trim() } | Where-Object { $_ }
$c2cRuns = 3
$extra = @()
if ($Quick) { $Runs = 1; $Trials = 3; $TargetMs = 20; $c2cRuns = 1; $extra = @("--quick") }
$vc = @()
if ($VictimCpu -ge 0) { $vc = @("--victim-cpu", $VictimCpu); $extra += $vc }

# Rough durations per process (measured on the TR 2920X; seconds)
$perRun = @{ place = 105; pages = 32; inter = 33; pitfall = 3 }
$est = 0
foreach ($k in $perRun.Keys) { if ($want -contains $k) { $est += $perRun[$k] * $Runs } }
if ($want -contains "c2c") { $est += 20 * $c2cRuns }
if ($want -contains "counters") { $est += 400 }
if ($Quick) { $est = [math]::Max(60, $est / 8) }
Write-Host ("A1 run: {0} runs x {1} trials x {2} ms. Estimated duration: ~{3:N0} min. Close other programs; do not use the PC meanwhile." -f `
    $Runs, $Trials, $TargetMs, ($est / 60))
$t0 = Get-Date

New-Item -ItemType Directory -Force $Out | Out-Null

# Runs a1bench; progress (stderr) goes to the console. Never throws on stderr text.
function Invoke-Bench([string[]]$a) {
    $old = $ErrorActionPreference; $ErrorActionPreference = "Continue"
    & $exe @a
    $code = $LASTEXITCODE
    $ErrorActionPreference = $old
    if ($code -ne 0) { Write-Warning "a1bench $($a -join ' ') exited with $code" }
}

# ---- Environment (methodology requirement) ------------------------------------------
& $exe topo @vc | Set-Content -Encoding ascii (Join-Path $Out "topo.txt")
$ghz = (& $exe calib @vc).Trim()
$cpuInfo = Get-CimInstance Win32_Processor
$os = Get-CimInstance Win32_OperatingSystem
$load = "n/a"
try { $load = "{0:N1} %" -f ((Get-Counter '\Processor(_Total)\% Processor Time' -SampleInterval 1 -MaxSamples 3).CounterSamples |
        Measure-Object CookedValue -Average).Average } catch { }
$envLines = @(
    "date: $(Get-Date -Format o)"
    "os: $($os.Caption) $($os.Version) build $($os.BuildNumber)"
    "cpu: $($cpuInfo.Name.Trim()), $($cpuInfo.NumberOfCores) cores / $($cpuInfo.NumberOfLogicalProcessors) threads, max clock $($cpuInfo.MaxClockSpeed) MHz"
    "memory: $([math]::Round($os.TotalVisibleMemorySize / 1MB, 1)) GB visible; $((Get-CimInstance Win32_PhysicalMemory | ForEach-Object { "$($_.Capacity / 1GB)GB@$($_.ConfiguredClockSpeed)" }) -join ', ')"
    "power plan: $((powercfg /getactivescheme) -join ' ')"
    "hypervisor present: $((Get-CimInstance Win32_ComputerSystem).HypervisorPresent)"
    "background CPU load before start (3 s average, all CPUs): $load"
    "runs: $Runs fresh processes per experiment (c2c: $c2cRuns), $Trials trials x $TargetMs ms per configuration, quick=$Quick"
    "priority: HIGH_PRIORITY_CLASS; victim pinned with SetThreadGroupAffinity (see topo.txt)"
    "measured clock at start: $ghz GHz"
)
if (Test-Path bin\compiler.txt) { $envLines += Get-Content bin\compiler.txt }
$envLines | Set-Content -Encoding ascii (Join-Path $Out "env.txt")
Get-Content (Join-Path $Out "topo.txt") | Select-String "large pages usable" | ForEach-Object { Write-Host $_ }
Write-Host "measured clock: $ghz GHz"

foreach ($name in "c2c", "place", "pages", "inter", "pitfall") {
    if ($want -contains $name) { Remove-Item (Join-Path $Out "$name.csv") -ErrorAction SilentlyContinue }
}

# ---- Topology check: core-to-core latency matrix --------------------------------------
if ($want -contains "c2c") {
    foreach ($run in 1..$c2cRuns) {
        Write-Host "== c2c run $run/$c2cRuns"
        Invoke-Bench (@("c2c", "--out", (Join-Path $Out "c2c.csv"), "--run", $run) + $extra)
    }
}

# ---- Mechanisms, interaction, pitfall (interleaved runs) ------------------------------
foreach ($run in 1..$Runs) {
    foreach ($name in "place", "pages", "inter", "pitfall") {
        if (-not ($want -contains $name)) { continue }
        $el = ((Get-Date) - $t0).TotalMinutes
        Write-Host ("== {0} run {1}/{2}  (elapsed {3:N1} min)" -f $name, $run, $Runs, $el)
        Invoke-Bench (@($name, "--out", (Join-Path $Out "$name.csv"), "--run", $run,
                        "--trials", $Trials, "--target-ms", $TargetMs) + $extra)
    }
}

# ---- Optional hardware counters --------------------------------------------------------
if ($want -contains "counters") {
    $cargs = @{ Out = (Join-Path $Out "counters.csv") }
    if ($Quick) { $cargs["Quick"] = $true }
    if ($VictimCpu -ge 0) { $cargs["VictimCpu"] = $VictimCpu }
    & (Join-Path $PSScriptRoot "run_counters.ps1") @cargs
}

$ghzEnd = (& $exe calib @vc).Trim()
Add-Content -Encoding ascii (Join-Path $Out "env.txt") "measured clock at end: $ghzEnd GHz"
Add-Content -Encoding ascii (Join-Path $Out "env.txt") ("total duration: {0:N1} min" -f ((Get-Date) - $t0).TotalMinutes)
Write-Host ("done in {0:N1} min; clock start {1} GHz, end {2} GHz. Data in {3}\  Next: py -3.12 plots\make_plots.py" -f `
    ((Get-Date) - $t0).TotalMinutes, $ghz, $ghzEnd, $Out)
