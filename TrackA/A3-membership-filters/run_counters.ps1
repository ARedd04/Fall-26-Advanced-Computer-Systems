# run_counters.ps1 - OPTIONAL hardware counters (AMD uProf PCM) for filter lookups.
#
#   powershell -ExecutionPolicy Bypass -File .\run_counters.ps1
#   powershell -ExecutionPolicy Bypass -File .\run_counters.ps1 -Window 4 -Filters "bbloom-t1,xor8"
#
# For each filter and set size, starts "amf.exe --exp pcm" pinned to logical CPU $Cpu,
# waits for READY (filter built, query array generated, one warm-up pass), then counts
# events on that core with AMDuProfPcm for $Window seconds while only the lookup loop runs
# (same method as project 2's tools\pcm_common.ps1; events in tools\pcm_events.conf).
# Counts are divided by the lookups executed in the window -> per-lookup L1D refills,
# L2 misses, DRAM refills and DTLB misses; data\raw\counters.csv.
#
# Skips gracefully (exit 0, with a message) if uProf is not installed or produces no
# report - it needs the MSR driver, typically an elevated shell and the hypervisor off.
param([int]$Cpu = 2, [int]$Window = 4, [string]$Filters = "bbloom-t1,sbloom-t1,xor8,cuckoo12",
      [int[]]$Ns = @(1000000, 10000000), [string]$Out = "data\raw\counters.csv")
$ErrorActionPreference = "Stop"
Set-Location $PSScriptRoot
$PcmExe = "C:\Program Files\AMD\AMDuProf\bin\AMDuProfPcm.exe"
$PcmConf = Join-Path $PSScriptRoot "tools\pcm_events.conf"
$exe = Join-Path $PSScriptRoot "bin\amf.exe"
if (-not (Test-Path $PcmExe)) { Write-Host "AMDuProfPcm not found at $PcmExe - skipping counters."; exit 0 }
if (-not (Test-Path $exe)) { throw "missing bin\amf.exe - run build.ps1 first" }
$work = Join-Path $PSScriptRoot "data\pcm"
New-Item -ItemType Directory -Force $work | Out-Null

$rows = @()
foreach ($n in $Ns) {
    foreach ($f in ($Filters -split ",")) {
        $tag = "${f}_n$n"
        $appOut = Join-Path $work "$tag.app.txt"
        Remove-Item $appOut, "$appOut.err" -ErrorAction SilentlyContinue
        $argLine = "--exp pcm --filter $f --n $n --share 50 --seconds $($Window + 3) --cpu $Cpu"
        $p = Start-Process -FilePath $exe -ArgumentList $argLine -NoNewWindow -PassThru `
                           -RedirectStandardOutput $appOut -RedirectStandardError "$appOut.err"
        while (-not ((Test-Path $appOut) -and (Select-String -Path $appOut -Pattern READY -Quiet))) {
            if ($p.HasExited) { break }
            Start-Sleep -Milliseconds 100
        }
        $pcmDir = Join-Path $work $tag
        if (Test-Path $pcmDir) { Remove-Item -Recurse -Force $pcmDir }
        $old = $ErrorActionPreference; $ErrorActionPreference = "Continue"
        & $PcmExe -i $PcmConf -c "core=$Cpu" -d $Window -C -q -O $pcmDir 2>&1 | Out-Null
        $ErrorActionPreference = $old
        $p.WaitForExit()
        $res = [ordered]@{ filter = $f; n = $n }
        $line = Get-Content $appOut | Where-Object { $_ -like "RESULT,*" } | Select-Object -First 1
        if (-not $line) { Write-Warning "$tag printed no RESULT line"; continue }
        $parts = $line -split ","
        for ($i = 1; $i + 1 -lt $parts.Count; $i += 2) { $res[$parts[$i]] = $parts[$i + 1] }
        $csv = $null
        if (Test-Path $pcmDir) { $csv = Get-ChildItem $pcmDir -Recurse -Filter "report-cumulative.csv" | Select-Object -First 1 }
        if (-not $csv) {
            Write-Host "uProf produced no report (driver/admin/hypervisor?) - skipping counters."
            exit 0
        }
        $m = @{}
        foreach ($l in Get-Content $csv.FullName) {
            $c = $l -split ","; $v = 0.0
            if ($c.Count -ge 2 -and $c[0] -match "^[a-z0-9_]+$" -and [double]::TryParse($c[1], [ref]$v)) { $m[$c[0]] = $v }
        }
        $lookups = $Window * 1e9 / [double]$res["ns_per_query"]
        foreach ($k in ($m.Keys | Sort-Object)) { $res["${k}_per_lookup"] = $m[$k] / $lookups }
        if ($m["cycles_g1"]) { $res["ipc"] = $m["instructions_g1"] / $m["cycles_g1"] }
        $rows += [pscustomobject]$res
        Write-Host ("{0,-22} ns/lookup {1,6:N2}  L2miss/lookup {2,6:N3}  L2TLBmiss/lookup {3,6:N3}" -f `
            $tag, [double]$res["ns_per_query"], $res["l2_misses_from_l1d_per_lookup"], $res["l2_dtlb_misses_per_lookup"])
    }
}
if ($rows.Count -gt 0) { $rows | Export-Csv -NoTypeInformation -Encoding ascii (Join-Path $PSScriptRoot $Out); Write-Host "wrote $Out" }
