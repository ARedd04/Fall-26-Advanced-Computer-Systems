# counters.ps1 - OPTIONAL hardware counters (cycles, instructions, L1D fills by source:
# local L2 / own-CCX L3 / ANOTHER CCX's cache / DRAM) with AMD uProf's AMDuProfPcm.
# Skips gracefully when uProf is missing or the counters are unavailable (Hyper-V on).
#
#   powershell -ExecutionPolicy Bypass -File .\counters.ps1            # ~4 min
#   powershell -ExecutionPolicy Bypass -File .\counters.ps1 -Quick     # 3 configs
#
# Method (same as Project 2's tools\pcm_common.ps1): each configuration is one bench
# process with a single long trial; it prints READY after setup + warm-up, then PCM counts
# for -Window seconds on ALL cores (-a) while only the timed loop runs. Counts are divided
# by the operations performed in the window (rate from the program x window), so the
# values are per table operation (or per counter increment for fs) summed over threads.
# Output: data\raw\counters.csv + raw PCM folders in data\raw\pcm\
param([int]$Window = 3, [int]$R = 1, [string]$Out = "data\raw", [switch]$Quick)
$ErrorActionPreference = "Continue"
Set-Location $PSScriptRoot

$pcm = "C:\Program Files\AMD\AMDuProf\bin\AMDuProfPcm.exe"
# Two 3-event groups, counted in back-to-back windows of the same process, so the run
# survives one core PMC being reserved by Windows/another driver (6 needed all at once).
$confs = @((Join-Path $PSScriptRoot "tools\pcm_events_a.conf"), (Join-Path $PSScriptRoot "tools\pcm_events_b.conf"))
$bench = Join-Path $PSScriptRoot "bin\bench.exe"
if (-not (Test-Path $pcm)) { Write-Warning "AMDuProfPcm not found at $pcm - skipping hardware counters"; exit 0 }
if (-not (Test-Path $bench)) { throw "missing bin\bench.exe - run build.ps1 first" }
if ((Get-CimInstance Win32_ComputerSystem).HypervisorPresent) {
    Write-Warning "Hyper-V hypervisor is running: core counters are usually unavailable (see Project 2). Trying anyway."
}
New-Item -ItemType Directory -Force $Out | Out-Null
$pcmRoot = Join-Path (Resolve-Path $Out).Path "pcm"
New-Item -ItemType Directory -Force $pcmRoot | Out-Null

$cfgs = @(
    @{ tag = "mixed_coarse_T1";   m = "table"; a = "--strategy coarse --workload mixed --threads 1" }
    @{ tag = "mixed_coarse_T4";   m = "table"; a = "--strategy coarse --workload mixed --threads 4" }
    @{ tag = "mixed_coarse_T12";  m = "table"; a = "--strategy coarse --workload mixed --threads 12" }
    @{ tag = "mixed_striped_T1";  m = "table"; a = "--strategy striped --workload mixed --threads 1" }
    @{ tag = "mixed_striped_T4";  m = "table"; a = "--strategy striped --workload mixed --threads 4" }
    @{ tag = "mixed_striped_T12"; m = "table"; a = "--strategy striped --workload mixed --threads 12" }
    @{ tag = "mixed_rw_T12";      m = "table"; a = "--strategy rw --workload mixed --threads 12" }
    @{ tag = "update1e4_coarse_T1";  m = "table"; a = "--strategy coarse --workload update --keys 10000 --threads 1" }
    @{ tag = "update1e4_coarse_T12"; m = "table"; a = "--strategy coarse --workload update --keys 10000 --threads 12" }
    @{ tag = "update1e4_striped_T12"; m = "table"; a = "--strategy striped --workload update --keys 10000 --threads 12" }
    @{ tag = "update1e4_coarse_T3_compact"; m = "table"; a = "--strategy coarse --workload update --keys 10000 --threads 3 --placement compact" }
    @{ tag = "update1e4_coarse_T3_spread";  m = "table"; a = "--strategy coarse --workload update --keys 10000 --threads 3 --placement spread" }
    @{ tag = "hotspot_stripe_T12"; m = "table"; a = "--strategy striped --sizectr stripe --workload erase --threads 12" }
    @{ tag = "hotspot_atomic_T12"; m = "table"; a = "--strategy striped --sizectr atomic --workload erase --threads 12" }
    @{ tag = "fstable_packed_S64_T12"; m = "table"; a = "--strategy striped --stripes 64 --pad 0 --workload update --keys 10000 --threads 12" }
    @{ tag = "fstable_pad64_S64_T12";  m = "table"; a = "--strategy striped --stripes 64 --pad 64 --workload update --keys 10000 --threads 12" }
    @{ tag = "fs_packed_T12";  m = "fs"; a = "--layout packed --op store --threads 12" }
    @{ tag = "fs_pad64_T12";   m = "fs"; a = "--layout pad64 --op store --threads 12" }
    @{ tag = "fs_shared_T12";  m = "fs"; a = "--layout shared --op rmw --threads 12" }
)
if ($Quick) { $cfgs = $cfgs | Where-Object { $_.tag -in "mixed_coarse_T12", "mixed_striped_T12", "fs_packed_T12" } }
Write-Host ("{0} configurations x {1} runs, ~{2} s each" -f $cfgs.Count, $R, (2 * $Window + 6))

$rows = @()
foreach ($run in 1..$R) {
    foreach ($c in $cfgs) {
        $tag = "$($c.tag)_r$run"
        $appOut = Join-Path $pcmRoot "$tag.app.txt"
        $argLine = "$($c.m) $($c.a) --ready --header --trials 1 --warm-ms 300 --ms $(((2 * $Window + 3) * 1000)) --exp counters --tag $($c.tag) --run $run"
        $p = Start-Process -FilePath $bench -ArgumentList $argLine -NoNewWindow -PassThru `
                           -RedirectStandardOutput $appOut -RedirectStandardError "$appOut.err"
        while (-not ((Test-Path $appOut) -and (Select-String -Path $appOut -Pattern READY -Quiet))) {
            if ($p.HasExited) { break }
            Start-Sleep -Milliseconds 100
        }
        if ($p.HasExited) { Write-Warning "$tag exited before READY"; continue }
        $m = @{}
        $gi = 0
        foreach ($conf in $confs) {
            $gi++
            $dir = Join-Path $pcmRoot "${tag}_g$gi"
            foreach ($attempt in 1, 2) {
                if (Test-Path $dir) { Remove-Item -Recurse -Force $dir }
                & $pcm -i $conf -a -d $Window -C -q -O $dir 2>&1 | Out-Null
                if (Get-ChildItem $dir -Recurse -Filter "report-cumulative.csv" -ErrorAction SilentlyContinue) { break }
                Start-Sleep -Milliseconds 300
            }
            $csv = Get-ChildItem $dir -Recurse -Filter "report-cumulative.csv" -ErrorAction SilentlyContinue | Select-Object -First 1
            if (-not $csv) { Write-Warning "$tag : PCM group $gi produced no report (counters unavailable?)"; continue }
            foreach ($l in Get-Content $csv.FullName) {
                $f = $l -split ","
                $v = 0.0
                if ($f.Count -ge 2 -and $f[0] -match "^[a-z0-9_]+$" -and [double]::TryParse($f[1], [ref]$v)) { $m[$f[0]] = $v }
            }
        }
        $p.WaitForExit()

        $lines = @(Get-Content $appOut | Where-Object { $_ -and $_ -ne "READY" })
        if ($lines.Count -lt 2) { Write-Warning "$tag printed no result row"; continue }
        $res = @($lines[0], $lines[-1]) | ConvertFrom-Csv
        $need = "cycles", "instructions", "fills_local_l2", "fills_local_ccx", "fills_remote_ccx", "fills_dram"
        $miss = @($need | Where-Object { -not $m.ContainsKey($_) })
        if ($miss.Count) { Write-Warning "$tag : counters missing in PCM report: $($miss -join ', ')"; continue }
        $rate = if ($c.m -eq "fs") { [double]$res.minc_s } else { [double]$res.mops }   # millions / s
        $ops = $rate * 1e6 * $Window
        $row = [ordered]@{
            tag = $c.tag; run = $run; mode = $c.m; threads = $res.threads; placement = $res.placement
            strategy = $res.strategy; workload = $res.workload; keys = $res.keys; layout = $res.layout
            rate_m_per_s = $rate
        }
        foreach ($k in "cycles", "instructions", "fills_local_l2", "fills_local_ccx", "fills_remote_ccx", "fills_dram") {
            $row["${k}_per_op"] = $m[$k] / $ops
        }
        $row["ipc"] = $m["instructions"] / $m["cycles"]
        $row["llc_miss_per_op"] = ($m["fills_remote_ccx"] + $m["fills_dram"]) / $ops
        $rows += [pscustomobject]$row
        Write-Host ("{0,-30} {1,9:N2} M/s  cycles/op {2,8:N1}  remote-CCX fills/op {3,7:N3}  DRAM fills/op {4,7:N3}" -f `
            $tag, $rate, $row.cycles_per_op, $row.fills_remote_ccx_per_op, $row.fills_dram_per_op)
    }
}
if ($rows.Count -eq 0) { Write-Warning "no counter data collected (uProf driver unavailable?)"; exit 0 }
$rows | Export-Csv -NoTypeInformation -Encoding ascii (Join-Path $Out "counters.csv")
Write-Host "wrote $(Join-Path $Out 'counters.csv')"
