# ECSE 4320/6320 Track A Projects (Fall 2026)

| Project | Folder | Topic |
|---|---|---|
| A1 | [`A1-os-features/`](A1-os-features/) | OS/CPU features: two mechanisms plus their interaction, and an AI-resilience benchmark pitfall |
| A2 | [`A2-dense-sparse-matmul/`](A2-dense-sparse-matmul/) | Dense GEMM vs. CSR SpMM: SIMD/threading speedups, density break-even, roofline, conversion cost |
| A3 | [`A3-membership-filters/`](A3-membership-filters/) | Blocked Bloom, XOR and Cuckoo filters: bits per entry vs. FPR, throughput, tail latency, load factor |
| A4 | [`A4-concurrent-hashtable/`](A4-concurrent-hashtable/) | Concurrent hash table: coarse lock vs. lock striping, stress tests, false sharing, Amdahl/coherence |

All four projects are measured on the same machine as projects 1–3: an AMD Ryzen Threadripper 2920X (Zen+, 12 cores / 24 threads) running Windows 10, with g++ 13.1 (MSYS2 UCRT64) and Python 3.12 (numpy, matplotlib). Each folder uses the same layout:

```
src/             source code
build.ps1        builds bin\ (executables are not committed; rebuild them with this script)
run_all.ps1      runs the experiments and writes data\raw\ (use -Quick for a smoke test)
data/raw/        raw measurements and the environment record (env.txt)
data/processed/  summaries written by plots/make_plots.py
plots/           figures and the plotting script
REPORT.md        the report
```

To reproduce a project, run these from inside its folder:

```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1
powershell -ExecutionPolicy Bypass -File .\run_all.ps1
python plots\make_plots.py
```

Run the projects one at a time on an otherwise idle machine, plugged in, using the same power plan as before. Running two at once would make each disturb the other's timings.
