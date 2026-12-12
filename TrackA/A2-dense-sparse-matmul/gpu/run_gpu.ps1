# run_gpu.ps1 - optional GPU (CUDA) experiments for A2. ~7 min for 3 runs.
#
#   powershell -ExecutionPolicy Bypass -File .\gpu\run_gpu.ps1              # 3 fresh-process runs + plots
#   powershell -ExecutionPolicy Bypass -File .\gpu\run_gpu.ps1 -Quick       # smoke test (~1.5 min)
#
# Close games / video / anything GPU-heavy first: the GPU also drives the display, and a running
# game (even idle in a menu) takes a large share of the SMs and memory bandwidth.
# Output: data\raw\gpu.csv, data\raw\gpu_env.txt, then plots\10..13_gpu_*.png and
# data\processed\gpu_summary.txt via plots\make_gpu_plots.py (CPU results are read for comparison).
param([int]$Runs = 3, [int]$Trials = 5, [switch]$Quick, [string]$Out = "data\raw", [switch]$NoPlots)
$ErrorActionPreference = "Continue"
Set-Location (Split-Path $PSScriptRoot)
$py = ".venv-gpu\Scripts\python.exe"
if (-not (Test-Path $py)) { throw "missing .venv-gpu - run: powershell -ExecutionPolicy Bypass -File .\gpu\setup_gpu.ps1" }
if ($Quick) { $Runs = [Math]::Min($Runs, 1); $Trials = 3 }
New-Item -ItemType Directory -Force $Out | Out-Null
$csv = Join-Path $Out "gpu.csv"
$envf = Join-Path $Out "gpu_env.txt"
if (Test-Path $csv) { Remove-Item $csv }

function Get-GpuState {
    $q = "utilization.gpu,temperature.gpu,power.draw,clocks.sm,clocks.mem,pstate,pcie.link.gen.current,pcie.link.width.current"
    (& nvidia-smi --query-gpu=$q --format=csv,noheader) -join " "
}
$busy = @(Get-Process -ErrorAction SilentlyContinue | Where-Object {
        $_.ProcessName -match "destiny|steamwebhelper|obs64|vlc|blender|unity|unreal|epicgames|battle\.net" })
$util = [int]((& nvidia-smi --query-gpu=utilization.gpu --format=csv,noheader,nounits) -replace "\D", "")
if ($util -gt 10 -or ($busy | Where-Object { $_.ProcessName -match "destiny|obs64|blender|unity|unreal" })) {
    Write-Warning ("GPU is {0}% busy before starting; GPU-heavy processes: {1}. Close them for clean numbers." -f `
            $util, (($busy | Select-Object -ExpandProperty ProcessName -Unique) -join ", "))
}

$t0 = Get-Date
@(
    "date: $(Get-Date -Format o)"
    (& $py gpu\gpu_bench.py --env)
    "driver (nvidia-smi): $((& nvidia-smi --query-gpu=driver_version --format=csv,noheader))"
    "state before (util %, temp C, power W, SM MHz, mem MHz, pstate, PCIe gen, width): $(Get-GpuState)"
    "gpu utilization before start (%): $util"
    "other GPU-heavy processes: $((($busy | Select-Object -ExpandProperty ProcessName -Unique) -join ', '))"
    "runs: $Runs fresh processes x $Trials trials; trial >= 30 ms of back-to-back launches (300 ms for peaks); CUDA-event timing; ~2 s GPU warm-up per process"
    "note: consumer GeForce cards run CUDA work in P2 (memory clock below the P0 gaming clock); the GPU also drives the display (WDDM)"
    "quick: $Quick"
) | Set-Content -Encoding utf8 $envf

$failed = 0
foreach ($r in 1..$Runs) {
    $exp = if ($r -eq 1) { "peak,verify,density,size,shape,transfer" } else { "peak,density,size,shape,transfer" }
    $a = @("gpu\gpu_bench.py", "--run", $r, "--trials", $Trials, "--out", $csv, "--exp", $exp)
    if ($Quick) { $a += "--quick" }
    Write-Host "== GPU run $r / $Runs ($exp)"
    & $py @a
    if ($LASTEXITCODE -ne 0) { $failed++; Write-Warning "GPU run $r failed (exit $LASTEXITCODE)" }
}
$wall = ((Get-Date) - $t0).TotalMinutes
@(
    "state after: $(Get-GpuState)"
    ("wall time: {0:N1} min, failed processes: {1}" -f $wall, $failed)
) | Add-Content -Encoding utf8 $envf
Write-Host ("done in {0:N1} min; failed processes: {1}. Data in {2}" -f $wall, $failed, $csv)

if (-not $NoPlots) {
    py -3.12 plots\make_gpu_plots.py --data $Out
}
