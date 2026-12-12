# A1: Advanced OS and CPU Feature Exploration

Two mechanisms and one interaction between them, measured on an AMD Ryzen Threadripper 2920X (Zen+, 12 cores / 24 threads) under Windows 10:

| | Mechanism | Question in one line |
|---|---|---|
| **M1** | **Thread placement (CPU affinity) vs the topology:** same logical CPU, SMT sibling, same CCX, other CCX, other die, or left to the Windows scheduler | How much does a co-running thread slow a victim, depending on which resources (core, L2, L3, fabric) the two share? |
| **M2** | **Large pages:** 2 MB (`VirtualAlloc(MEM_LARGE_PAGES)`) vs 4 KB pages | Where does TLB reach run out, and what do large pages buy once it does? |
| **M1 x M2** | **Large pages x SMT sibling** | Does a TLB-hungry thread on the SMT sibling (which shares the core's TLBs and page walkers) change what large pages are worth to the victim? |

Plus a **topology check** (core-to-core latency matrix) and an **AI-resilience checkpoint** (two plausible but flawed benchmark designs, measured next to the corrected ones). Everything is one program, `src/a1bench.cpp` (+ `src/common.h`), with one mode per experiment.

| Experiment | Mode / script | Output (`data/raw/`) | Figure |
|---|---|---|---|
| Environment + topology | `run_all.ps1`, `a1bench topo` | `env.txt`, `topo.txt` | - |
| Topology check: core-to-core latency | `a1bench c2c` | `c2c.csv` | `01_topology_c2c` |
| M1: victim x aggressor x placement | `a1bench place` | `place.csv` | `02_place_latency`, `03_place_bandwidth` |
| M2: 4K vs 2M span sweep (1 MB to 4 GB) | `a1bench pages` | `pages.csv` | `04_pages_tlb_reach` |
| Interaction: page size x SMT aggressor | `a1bench inter` | `inter.csv` | `05_interaction` |
| AI-resilience checkpoint (flawed vs corrected) | `a1bench pitfall` (+ `same` placement in `place`) | `pitfall.csv` | `06_pitfalls` |
| Hardware counters (optional) | `run_counters.ps1` (AMDuProfPcm) | `counters.csv` | `07_counters` |

## Run it (what to do, in order)

**0. One-time: allow large pages** (needs an Administrator PowerShell, then a sign-out/sign-in):

```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1
powershell -ExecutionPolicy Bypass -File .\grant_large_pages.ps1     # as Administrator
# sign out of Windows and back in, then from a normal shell:
.\bin\a1bench.exe topo        # must print "large pages usable: yes (ok)"
```

On this PC the right was already granted for project 2, so `topo` already prints `yes`. Without it everything still runs: the program records why large pages are unavailable (`topo.txt`, stderr) and writes 4K rows only. It never silently substitutes small pages, and every 2 MB buffer is checked with `QueryWorkingSetEx`.

**1. Prepare the machine.** Close games, browsers, Discord, VS Code, etc. Check that nothing else is pinned to the victim's CCX (by default CPUs 0-5, victim = CPU 2). Use the Ultimate/High Performance power plan, and keep the Hyper-V hypervisor off (needed for counters; `env.txt` records it).

**2. Build and run** (~35-40 min; prints an estimate and progress):

```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1
powershell -ExecutionPolicy Bypass -File .\run_all.ps1
py -3.12 plots\make_plots.py           # plots\*.png, data\processed\*.csv, data\processed\summary.txt
```

Then read `data\processed\summary.txt`. It ends with a **Sanity checks** list; every line should be `PASS` (`INFO` lines are informational). Fill in the `TODO(final run)` markers in `REPORT.md` from that file and the figures.

Options for `run_all.ps1`: `-Runs 10` (fresh processes per experiment), `-Trials 11`, `-TargetMs 40`, `-Only "place,inter"`, `-Quick` (smoke test, ~1 min), and `-VictimCpu N` (move the victim off a busy CPU; aggressor CPUs are re-derived from the topology). `run_counters.ps1` runs at the end of `run_all.ps1` and can also run alone. If AMDuProfPcm is missing, the hypervisor is on, or PCM fails, it prints a warning and skips (on this PC it worked from a normal shell; if it reports an MSR/driver access error, run it from an Administrator shell).

## How the benchmark controls for noise

- **Pinning:** `SetThreadGroupAffinity` for the victim (main thread) and the aggressor, at `HIGH_PRIORITY_CLASS`. Topology comes from `GetLogicalProcessorInformationEx`, never hardcoded (`topo.txt`). The aggressor's CPU is sampled after every ~1 ms chunk, and `same_core_frac` shows whether the placement really held.
- **Contamination guard:** every row stores the victim's and the aggressor's **CPU share** (`QueryThreadCycleTime` / wall time). If either is below 0.9, some other process ran on that CPU. The program then re-measures up to twice, and `make_plots.py` drops rows that stay contaminated and reports how many it dropped. The smoke run (with other jobs and a game running) triggered this many times, so it is not hypothetical.
- **Clock:** the core clock is measured in every process with a dependent-add chain. Only calibration trials where the thread had its CPU to itself count. The value is stored in every row; cycles = ns x measured GHz.
- **Repetitions:** 10 fresh processes per experiment, with new buffers and new random chains (seed = run). 11 trials of ~40 ms per configuration, median per process. Configuration order is shuffled per run, and runs of different experiments are interleaved. Plots show the **median over runs with min-max bars**.
- **Correctness:** every pointer chain is walked once and must return to its start after exactly N hops. Page size is verified with `QueryWorkingSetEx`. The page-fault count inside each timed window is recorded and must be 0. The 16 KB chase must come out at ~4 cycles (Zen's L1 load-to-use latency).
- **Anti-optimization:** the chase is `p = *(void**)p` in a `noinline` function, and every result feeds a value the compiler must keep. `-O2`, no LTO.

## Layout

```
src/common.h            topology, pinning, clocks, OS stats, buffers/large pages, chains, aggressors, CSV
src/a1bench.cpp         modes: topo calib c2c place pages inter pitfall one (header comment = design notes)
tools/grant_lock_memory.cpp   grants SeLockMemoryPrivilege via the LSA API (Windows 10 Home has no secpol.msc)
tools/pcm_events.conf   AMDuProfPcm events (DTLB misses, page walks, L2 misses, DRAM refills)
build.ps1  run_all.ps1  run_counters.ps1  grant_large_pages.ps1
plots/make_plots.py     figures + processed CSVs + summary.txt with sanity checks (numpy + matplotlib only)
data/raw/               final-run data (empty until you run run_all.ps1)
data/processed/         written by make_plots.py
data/smoke/             SMOKE-TEST data from development (1 run, 3 trials, busy machine) - NOT for the report
```

`py -3.12 plots\make_plots.py data\smoke\raw` re-plots the smoke data (it overwrites `plots\` and `data\processed\`, so re-run it on `data\raw` afterwards).
