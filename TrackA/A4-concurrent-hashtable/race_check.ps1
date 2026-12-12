# race_check.ps1 - race / memory-safety tooling, everything that is available on this
# machine. Writes data\raw\race\ (summary in data\raw\race\race_summary.txt).
#
#   powershell -ExecutionPolicy Bypass -File .\race_check.ps1          # ~1-2 min
#
# 1. ThreadSanitizer with MinGW g++   -> not supported (no libtsan); the linker error is
#                                         recorded as evidence
# 2. ThreadSanitizer in WSL (Ubuntu)  -> tsan.sh: correct variants (expect 0 reports) and
#                                         the two deliberate bugs. Skipped if WSL or a
#                                         Linux g++ is missing. tsan.sh runs on any Linux box.
# 3. Dr. Memory on bin\stress.exe     -> memory errors (unaddressable / uninitialized
#                                         accesses, heap misuse, leaks), NOT races
# 4. winpthreads std::shared_mutex lazy-init hang repro (bin\rwlock_repro.exe)
param([string]$Out = "data\raw\race")
$ErrorActionPreference = "Continue"
Set-Location $PSScriptRoot
New-Item -ItemType Directory -Force $Out | Out-Null
$outAbs = (Resolve-Path $Out).Path
$summary = Join-Path $outAbs "race_summary.txt"
"race_check $(Get-Date -Format o)" | Set-Content -Encoding ascii $summary
function Note([string]$s) { Write-Host $s; Add-Content -Encoding ascii $summary $s }

# ---- 1. MinGW TSan ----------------------------------------------------------------------
$gxx = "C:\msys64\ucrt64\bin\g++.exe"
$mingwLog = Join-Path $outAbs "mingw_tsan.txt"
cmd /c "`"$gxx`" -std=c++17 -O1 -g -fsanitize=thread src\stress.cpp -o bin\stress_tsan_mingw.exe > `"$mingwLog`" 2>&1"
if ($LASTEXITCODE -eq 0) { Note "1. MinGW TSan: build SUCCEEDED (unexpected) - run bin\stress_tsan_mingw.exe --quick" }
else { Note "1. MinGW TSan: not supported - $((Get-Content $mingwLog | Select-String 'tsan' | Select-Object -First 1).ToString().Trim())" }

# ---- 2. TSan in WSL ---------------------------------------------------------------------------
$wsl = Get-Command wsl.exe -ErrorAction SilentlyContinue
if (-not $wsl) { Note "2. WSL TSan: skipped (wsl.exe not found); run 'bash tsan.sh' on a Linux machine" }
else {
    $wp = (wsl.exe -e wslpath -a "$PSScriptRoot" | Out-String).Trim()
    $wo = (wsl.exe -e wslpath -a "$outAbs" | Out-String).Trim()
    $hasGxx = (wsl.exe -e bash -c "command -v g++ >/dev/null && echo yes" | Out-String).Trim()
    if ($hasGxx -ne "yes") { Note "2. WSL TSan: skipped (no g++ in the WSL distribution: sudo apt install g++)" }
    else {
        Write-Host "2. running tsan.sh in WSL (about 30 s)..."
        wsl.exe -e bash -c "cd '$wp' && bash tsan.sh '$wo'" | Out-Null
        Note "2. WSL TSan (tsan_summary.txt):"
        Get-Content (Join-Path $outAbs "tsan_summary.txt") | ForEach-Object { Note "     $_" }
    }
}

# ---- 3. Dr. Memory ------------------------------------------------------------------------------
$drm = "C:\Program Files (x86)\Dr. Memory\bin64\drmemory.exe"
if (-not (Test-Path $drm)) { Note "3. Dr. Memory: skipped (not installed at $drm)" }
else {
    $drmDir = Join-Path $outAbs "drmemory"
    if (Test-Path $drmDir) { Remove-Item -Recurse -Force $drmDir }
    New-Item -ItemType Directory -Force $drmDir | Out-Null
    $drmLog = Join-Path $outAbs "drmemory.txt"
    Write-Host "3. running stress.exe under Dr. Memory (about 30 s)..."
    # All four concurrent tests on one striped and one reader-writer variant, small op counts
    # (Dr. Memory slows execution ~20-50x).
    foreach ($v in "striped-srw-S16", "rw-srw-S16") {
        cmd /c "`"$drm`" -batch -logdir `"$drmDir`" -- bin\stress.exe --threads 4 --ops 5000 --no-bugs --only $v >> `"$drmLog`" 2>&1"
    }
    Note "3. Dr. Memory (drmemory.txt; per-process results in drmemory\*\results.txt):"
    Get-Content $drmLog | Select-String "unique,|^PASS|^FAIL|^summary" | ForEach-Object { Note "     $($_.ToString().Trim())" }
    $frames = Get-ChildItem $drmDir -Recurse -Filter results.txt | Get-Content | Select-String "^# 1 " |
        ForEach-Object { ($_.ToString() -replace '^# 1\s+', '').Trim() } | Sort-Object -Unique
    Note "     reporting frames (caller of the flagged instruction): $($frames -join ', ')"
    # keep only results.txt per process (the symbol cache alone is ~14 MB)
    Get-ChildItem $drmDir -Directory | Where-Object { $_.Name -notlike "DrMemory-*" } | Remove-Item -Recurse -Force
    Get-ChildItem $drmDir -Recurse -File | Where-Object { $_.Name -ne "results.txt" } | Remove-Item -Force
}

# ---- 4. winpthreads rwlock repro --------------------------------------------------------
if (Test-Path bin\rwlock_repro.exe) {
    $r0 = (& bin\rwlock_repro.exe 8 16 0 | Out-String).Trim()
    $r1 = (& bin\rwlock_repro.exe 8 16 1 | Out-String).Trim()
    Note "4. std::shared_mutex lazy-init repro: no prewarm -> '$r0'; prewarm -> '$r1'"
}
Write-Host "summary: $summary"
