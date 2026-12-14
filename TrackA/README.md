# ECSE 4320/6320 Track A Projects (Fall 2026)

All four projects are complete. Each folder has its own README (how to build and run) and a REPORT.md (hypotheses, methodology, results, analysis, failure cases and AI-use note).

| Project | Folder | Report | Topic |
|---|---|---|---|
| A1 | [`A1-os-features/`](A1-os-features/) | [REPORT](A1-os-features/REPORT.md) | OS/CPU features: thread placement (SMT/CCX/die) and large pages, plus their interaction, and an AI-resilience benchmark pitfall |
| A2 | [`A2-dense-sparse-mtxmul/`](A2-dense-sparse-mtxmul/) | [REPORT](A2-dense-sparse-mtxmul/REPORT.md) | Dense GEMM vs. CSR SpMM: SIMD/threading speedups, density break-even, roofline, conversion cost, optional CUDA comparison |
| A3 | [`A3-membership-filters/`](A3-membership-filters/) | [REPORT](A3-membership-filters/REPORT.md) | Blocked Bloom, XOR and cuckoo filters: bits per entry vs. FPR, throughput, tail latency, load factor |
| A4 | [`A4-concurrent-hashtable/`](A4-concurrent-hashtable/) | [REPORT](A4-concurrent-hashtable/REPORT.md) | Concurrent hash table: coarse lock vs. lock striping, stress and race tests, false sharing, Amdahl/USL and coherence |

## Headline results

- **A1:** The worst interference comes from sharing the L3, not the core. A same-CCX aggressor slows a 4 MB pointer chase 10.8–15×, while an SMT sibling slows it ≤ 1.10×. 2 MB pages peak at 2.85× at 128 MB, the reach of the 2M L1 DTLB. A TLB-thrashing SMT sibling raises the large-page benefit at 16 MB by +1.77 ns, while the same aggressor on another core changes it by only +0.02 ns. Timing first touches reports a 123× "large-page speedup"; pre-touching gives the real 2.8×.
- **A2:** Uniform CSR beats tiled GEMM up to 37.4% density on 12 threads, and banded/block structure pushes the crossover to 71–75%. SIMD × threads gives 46.9× for dense GEMM. CSR is bound by L3 re-fetches of B, not DRAM. On an RTX 3060 Ti the crossover drops to 11.9% (our kernels) or 6.2% (cuBLAS/cuSPARSE). At 1% density the GPU kernel is 2.6× faster than the CPU, but 4.4× slower once PCIe transfers are counted.
- **A3:** Every filter configuration is within 3.2% of its theoretical FPR. Whether a filter fits in L3 matters more than its type. From DRAM, XOR8 (3 lines per lookup) beats blocked Bloom (1 line) by 1.5×, because it runs fewer instructions per lookup and keeps more misses in flight. Cuckoo inserts collapse near 95% load, and the first insert fails at ~0.96.
- **A4:** With 12 threads on mixed 70/30, striping reaches 69.4 Mops/s (7.9×), while the coarse lock falls from 8.8 to 2.9 Mops/s. One contended cache line caps throughput at ~2–3 Mops/s, whether it is the global lock or a skewed hot stripe. Packed counters cost 16× from false sharing. ThreadSanitizer misses a check-then-act bug that a targeted stress test catches.

## Environment and layout

All four projects are measured on the same machine as projects 1–3: an AMD Ryzen Threadripper 2920X (Zen+, 12 cores / 24 threads, 4 CCXs on 2 dies) running Windows 10, with g++ 13.1 (MSYS2 UCRT64) and Python 3.12 (numpy, matplotlib). Each folder uses the same layout:

```
src/             source code
build.ps1        builds bin\ (executables are not committed; rebuild them with this script)
run_all.ps1      runs the experiments and writes data\raw\ (use -Quick for a smoke test)
data/raw/        raw measurements and the environment record (env.txt)
data/processed/  summaries written by plots/make_plots.py (including summary.txt)
plots/           figures and the plotting script
REPORT.md        the report
```

Extra scripts:

| Project | Script | Purpose |
|---|---|---|
| A1 | `grant_large_pages.ps1` | grants the "Lock pages in memory" privilege needed for 2 MB pages (run once as admin, then log out and in) |
| A1, A3 | `run_counters.ps1` | AMD uProf PCM hardware-counter runs |
| A2 | `gpu/` | optional CUDA kernels and benchmark (see the A2 README) |
| A4 | `race_check.ps1`, `tsan.sh` | ThreadSanitizer (via WSL), Dr. Memory and the winpthreads repro |
| A4 | `counters.ps1` | AMD uProf PCM hardware-counter runs |

## Reproducing a project

Run these from inside the project's folder:

```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1
powershell -ExecutionPolicy Bypass -File .\run_all.ps1
py -3.12 plots\make_plots.py
```

Run the projects one at a time on an otherwise idle machine, plugged in, using the Ultimate Performance power plan. Running two at once would make each disturb the other's timings.
