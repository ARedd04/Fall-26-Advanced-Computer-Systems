# Project A4: Concurrent Data Structures and Memory Coherence

A concurrent hash table (separate chaining, integer keys, 16-byte values) with **coarse-grained locking** (one global lock) and **lock striping** (bucket `b` is guarded by stripe `b % S`; stripes padded to cache lines), plus a **striped reader-writer** variant. It runs on an AMD Ryzen Threadripper 2920X (Zen+, 12 cores / 24 threads, 4 CCX on 2 dies) under Windows 10. The same class template implements every strategy, so the strategies differ only in their synchronization policy.

| Strategy (`--strategy`) | Synchronization | Notes |
|---|---|---|
| `coarse` | one SRWLOCK (exclusive) around every operation | mandatory baseline; identical code to `striped` with S = 1 |
| `striped` | S SRWLOCKs, each `{lock, count}` padded to 64 B, `stripe = bucket % S` | main second strategy; S swept 1..16384 |
| `rw` | S SRWLOCKs, `find` shared, writes exclusive | optional third strategy |
| `--lock std` | `std::mutex` / `std::shared_mutex` instead of SRWLOCK | lock-implementation comparison |
| `--pad 0/64/128` | stripe array packed (16 B) or padded | false-sharing experiment inside the table |
| `--sizectr atomic` | adds a global `std::atomic` size counter | coherence hot-spot experiment |

Invariants, lock ordering, deadlock freedom and memory-safety assumptions are documented at the top of `src/hashtable.h` and in REPORT.md §3.

## Required experiment → output → figure

| Required experiment | Output (`data/raw/`) | Figure (`plots/`) |
|---|---|---|
| Correctness, stress, deliberate bugs | `stress.csv`, `stress.txt` | — (REPORT §4) |
| Race detection (TSan in WSL, Dr. Memory; MinGW TSan unsupported) | `race/` (`race_check.ps1`) | — (REPORT §4) |
| Workloads × strategies × threads 1..24 (lookup, insert, update, erase-heavy, mixed 70/30; uniform + Zipf) | `scaling.csv` | `01_scaling`, `03_latency` |
| Speedup, Amdahl serial fraction, USL fit | `scaling.csv` → `data/processed/fits.csv` | `02_speedup_amdahl` |
| Stripe count (design knob) | `stripes.csv` | `04_stripes` |
| Dataset size 1e4 / 1e5 / 1e6 | `size.csv` | `05_dataset_size` |
| Skew (contention knob) | `skew.csv` | `06_skew` |
| False sharing: padded vs unpadded counters (8 / 64 / 128 B) | `fs.csv` | `07_false_sharing` |
| False sharing: packed vs padded stripe locks in the table | `fstable.csv` | `08_fs_table` |
| Coherence hot spot: global atomic size counter | `hotspot.csv` | `09_hotspot` |
| Thread placement: one CCX vs across dies vs SMT | `placement.csv`, `fs.csv` | `10_placement`, `07_false_sharing` |
| std::mutex / std::shared_mutex vs SRWLOCK | `lockkind.csv` | `11_lockkind` |
| Hardware counters (cycles, fills from own CCX / other CCX / DRAM) | `counters.csv`, `pcm/` (`counters.ps1`) | `12_counters` |
| Environment (CPU, OS, compiler, flags, clock, power plan, topology) | `env.txt`, `topology.txt` | — |

## Build and run

```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1          # ~1 min  -> bin\bench.exe, bin\stress.exe, bin\rwlock_repro.exe
bin\stress.exe --threads 12                                   # ~1 min  correctness + stress (exit code 0 = all pass)
powershell -ExecutionPolicy Bypass -File .\race_check.ps1     # ~1.5 min TSan (WSL), Dr. Memory -> data\raw\race\
powershell -ExecutionPolicy Bypass -File .\run_all.ps1        # ~30-35 min, every experiment -> data\raw\
powershell -ExecutionPolicy Bypass -File .\counters.ps1       # ~3.5 min, optional hardware counters -> data\raw\counters.csv
py -3.12 plots\make_plots.py                                  # data\processed\ (summary.txt, fits.csv) + plots\
```

Useful variants: `run_all.ps1 -Quick` (smoke test, ~2 min), `run_all.ps1 -Only "fs,hotspot"`, `run_all.ps1 -Runs 5`. `run_all.ps1` prints progress and an ETA. It runs the stress test first, and its output is in `data\raw\stress.txt`. `bash tsan.sh` runs the ThreadSanitizer part on any Linux machine.

One benchmark configuration by hand:

```powershell
bin\bench.exe topo
bin\bench.exe table --strategy striped --stripes 1024 --workload mixed --dist zipf --threads 12 --header
bin\bench.exe fs --layout packed --op store --threads 12 --header
```

All options are listed at the top of `src/bench.cpp`.

## Files

| Path | Content |
|---|---|
| `src/hashtable.h` | the table: lock wrappers, stripes, per-thread node pools, invariant checker, deliberate-bug variants |
| `src/bench.cpp` | benchmark (topology-aware pinning, pre-generated op streams, TSC timing, sampled latency, false-sharing microbenchmark) |
| `src/stress.cpp` | correctness/stress tests: sequential reference, disjoint-key determinism, hot-key conservation, exactly-once race, concurrent snapshots, watchdog |
| `src/common.h`, `src/topology.h` | RNG, Zipf, TSC, barrier; `GetLogicalProcessorInformationEx` topology and placements |
| `tools/winpthreads_rwlock_repro.cpp` | minimal repro of a `std::shared_mutex` hang found by the stress test (REPORT §8) |
| `tools/pcm_events_a.conf`, `tools/pcm_events_b.conf` | AMDuProfPcm event lists, 3 events each (PMCx043 fills by source); `counters.ps1` counts them in two back-to-back windows. `tools/pcm_events.conf` is the original 6-event list, kept for reference |
| `data/raw/`, `data/processed/` | measurements and derived tables (from the final run) |
| `data/smoke/` | short smoke-test data from development (noisy, other jobs running; not used in REPORT) |

## Setup notes

- **Compiler:** MSYS2 UCRT64 g++ 13.1.0 (`posix` thread model, i.e. winpthreads), `-std=c++17 -O2 -g -static`, called by full path. Exact flags are in `bin\compiler.txt` and `data\raw\env.txt`.
- **Pinning:** one thread per logical CPU through `SetThreadAffinityMask`, with the CPU chosen from the topology reported by `GetLogicalProcessorInformationEx` (`data\raw\topology.txt`). On this machine SMT siblings are adjacent (0/1, 2/3, ...) and the CCXs are {0-5}, {6-11}, {12-17}, {18-23}. The default `compact` placement uses one thread per physical core, CCX by CCX, so threads 1-12 are physical cores and 16/24 add SMT siblings (`smt=1` in the CSV).
- **Timing:** TSC (invariant on Zen+) is calibrated against `steady_clock`. Every trial starts all threads from one barrier and stops at a common deadline. Each process runs a 100 ms warm-up and then 3 trials of 200 ms and reports the median trial. There are 3 fresh processes per configuration, with runs as the outer loop.
- **Machine state:** use the Ultimate/High Performance power plan, close other programs (especially anything pinned or high-priority: a pinned thread shares its CPU with any other busy thread there), and keep the machine plugged in. `bench.exe table ... --verbose` prints phase and per-worker start/pin times to stderr if a run is unexpectedly slow. `env.txt` records the plan, the hypervisor state, the CPU load before the start and the measured clock before and after.
- **Counters:** `counters.ps1` needs AMD uProf's AMDuProfPcm. As in Project 2, the core counters are unavailable while the Hyper-V hypervisor runs. It worked without administrator rights on this machine.
