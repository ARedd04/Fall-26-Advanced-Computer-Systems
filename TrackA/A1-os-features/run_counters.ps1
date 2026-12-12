# run_counters.ps1 - OPTIONAL hardware counters for the interaction experiment
#
#   powershell -ExecutionPolicy Bypass -File .\run_counters.ps1          # ~6-7 min
#   powershell -ExecutionPolicy Bypass -File .\run_counters.ps1 -Quick
#
# For each (victim span, victim page size, sibling state) it starts one
# "a1bench one" process (victim chase + aggressor already running), waits for READY,
# counts events on the VICTIM's logical CPU with AMDuProfPcm for -Window seconds while
# only the timed loop runs, then reads the RESULT line. Counts are divided by the hops
# the victim made in the window (ns_per_hop x window), giving per-hop TLB misses and
# page walks. Events: tools\pcm_events.conf.
#
# Skips gracefully (warning, exit 0) when AMDuProfPcm is missing, the Hyper-V
# hypervisor is running (core counters are then unavailable), or a measurement fails.
# AMDuProfPcm loads its MSR driver; if it reports an access error, run this script from
# an Administrator PowerShell.
param([int]$Window = 3, [int]$R = 2, [string]$Out = "data\raw\counters.csv", [switch]$Quick, [int]$VictimCpu = -1)
Set-Location $PSScriptRoot
$pcm = "C:\Program Files\AMD\AMDuProf\bin\AMDuProfPcm.exe"
$conf = Join-Path $PSScriptRoot "tools\pcm_events.conf"
$exe = Join-Path $PSScriptRoot "bin\a1bench.exe"
$spans = @(16, 128, 1024); $states = @(@("none", "-"), @("cache", "smt"), @("tlb4k", "smt"), @("tlb2m", "smt"), @("tlb4k", "ccx"))
if ($Quick) { $R = 1; $Window = 2; $spans = @(16); $states = @(@("none", "-"), @("tlb4k", "smt")) }

if (-not (Test-Path $pcm)) { Write-Warning "AMDuProfPcm not found at $pcm - skipping counters"; return }
if ((Get-CimInstance Win32_ComputerSystem).HypervisorPresent) {
    Write-Warning "Hyper-V hypervisor is running; core counters unavailable - skipping counters"; return
}
$vc = @()
if ($VictimCpu -ge 0) { $vc = @("--victim-cpu", $VictimCpu) }
$vcpu = ((& $exe topo @vc | Select-String "^victim CPU: (\d+)").Matches[0].Groups[1].Value)
$pages = @("4k")
if ((& $exe topo | Select-String "large pages usable: yes")) { $pages += "2m" } else { Write-Warning "large pages unavailable; 4K rows only" }
$tmp = Join-Path $PSScriptRoot "data\pcm"
New-Item -ItemType Directory -Force $tmp | Out-Null
Write-Host "== counters (AMDuProfPcm on victim CPU $vcpu, window $Window s)"

$rows = @()
foreach ($run in 1..$R) { foreach ($span in $spans) { foreach ($pg in $pages) { foreach ($st in $states) {
    $tag = "c_${span}MB_${pg}_$($st[0])_$($st[1])_r$run" -replace "-", "none"
    $appOut = Join-Path $tmp "$tag.app.txt"
    $argLine = "one --span-mb $span --page $pg --aggr $($st[0]) --place $($st[1]) --seconds $($Window + 3) --run $run $($vc -join ' ')"
    $p = Start-Process -FilePath $exe -ArgumentList $argLine -NoNewWindow -PassThru `
                       -RedirectStandardOutput $appOut -RedirectStandardError "$appOut.err"
    while (-not ((Test-Path $appOut) -and (Select-String -Path $appOut -Pattern READY -Quiet))) {
        if ($p.HasExited) { break }
        Start-Sleep -Milliseconds 100
    }
    if ($p.HasExited) { Write-Warning "$tag exited before READY (see $appOut.err)"; continue }
    $pcmDir = Join-Path $tmp $tag
    if (Test-Path $pcmDir) { Remove-Item -Recurse -Force $pcmDir }
    $old = $ErrorActionPreference; $ErrorActionPreference = "Continue"
    & $pcm -i $conf -c "core=$vcpu" -d $Window -C -q -O $pcmDir *> $null
    $ErrorActionPreference = $old
    $p.WaitForExit()
    $line = Get-Content $appOut | Where-Object { $_ -like "RESULT,*" } | Select-Object -First 1
    $csv = Get-ChildItem $pcmDir -Recurse -Filter "report-cumulative.csv" -ErrorAction SilentlyContinue | Select-Object -First 1
    if (-not $line -or -not $csv) { Write-Warning "$tag : no RESULT or no PCM report - skipped"; continue }
    $row = [ordered]@{ run = $run }
    $f = $line -split ","
    for ($i = 1; $i + 1 -lt $f.Count; $i += 2) { $row[$f[$i]] = $f[$i + 1] }
    $hops = $Window * 1e9 / [double]$row["ns_per_hop"]
    foreach ($l in Get-Content $csv.FullName) {
        $c = $l -split ","; $v = 0.0
        if ($c.Count -ge 2 -and $c[0] -match "^[a-z0-9_]+$" -and [double]::TryParse($c[1], [ref]$v)) {
            $row[$c[0]] = $v
            $row["$($c[0])_per_hop"] = $v / $hops
        }
    }
    $rows += [pscustomobject]$row
    Write-Host ("  {0,-34} ns/hop {1,8:N2}  L1TLBmiss/hop {2,6:N3}  L2TLBmiss/hop {3,6:N3}  walks/hop {4,6:N3}  DRAM/hop {5,6:N3}  cpu_share {6}" -f `
        $tag, [double]$row["ns_per_hop"], $row["l1_dtlb_misses_per_hop"], $row["l2_dtlb_misses_per_hop"], $row["dc_page_walks_per_hop"],
        $row["l1d_refills_from_dram_per_hop"], $row["cpu_share"])
}}}}
if ($rows.Count -eq 0) { Write-Warning "no counter rows collected"; return }
$rows | Export-Csv -NoTypeInformation -Encoding ascii (Join-Path $PSScriptRoot $Out)
Write-Host "wrote $Out"
