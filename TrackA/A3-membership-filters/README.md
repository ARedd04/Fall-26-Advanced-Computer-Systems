# Project A3: Approximate Membership Filters

A blocked Bloom filter baseline, a static **XOR filter** and a dynamic **cuckoo filter**, plus a standard Bloom filter as a reference. All are implemented from scratch in C++17 and measured on an AMD Ryzen Threadripper 2920X (Zen+, 12 cores / 24 threads) running Windows 10. One executable (`bin\amf.exe`) contains every filter, the correctness tests and all experiments. `run_all.ps1` runs everything, and `plots\make_plots.py` turns the raw CSVs into figures and a summary.

| Filter | Source | Type | Operations | Memory accesses per lookup |
|---|---|---|---|---|
| Blocked Bloom (`bbloom-*`) | `src/bloom.h` | dynamic (insert only) | insert, contains | 1 cache line (512-bit block) |
| Standard Bloom (`sbloom-*`) | `src/bloom.h` | dynamic (insert only) | insert, contains (early exit) | up to k lines |
| XOR filter (`xor8/12/16`) | `src/xor_filter.h` | static (build once) | build, contains | 3 lines |
| Cuckoo filter (`cuckoo8/12/16`) | `src/cuckoo.h` | dynamic | insert, contains, remove | 2 lines |

Shared code: `src/common.h` (hash, key generation, timers, topology/pinning), `src/filters.h` (filter specs and dispatcher), `src/bench.cpp` (experiments), `src/tests.cpp` (correctness tests). Each header's top comment documents the layout, the bits-per-entry formula and the theoretical FPR.

## Required experiment → output → figure

| Experiment | Output (`data/raw/`) | Figure |
|---|---|---|
| Correctness tests (no false negatives, FPR vs theory, delete, interleaved ops vs reference, XOR determinism/retries) | `tests.txt` | — |
| 1. Space vs accuracy: bits/entry and FPR on an independent negative set, n = 1M/5M/10M, vs theory | `space.csv` | `01_space_vs_fpr`, `02_space_at_target` |
| 2. Lookup throughput and p50/p95/p99/p99.9 latency vs negative share 0–100% | `lookup.csv` | `03_lookup_throughput`, `04_lookup_tail_latency` |
| 3. Cuckoo insert/delete/lookup vs load factor, evictions, bucket occupancy, failures | `dynamic.csv`, `maxload.csv` | `05_cuckoo_vs_load`, `06_cuckoo_max_load` |
| 3b. XOR static construction: peeling success/retries vs capacity factor | `xorbuild.csv` | `08_xor_build` |
| 4. Read-only thread scaling, 1–24 threads (physical cores first, then SMT) | `threads.csv` | `07_thread_scaling` |
| 5. Pitfalls: overlapping negatives, bogus deletes, duplicates, timer artifacts, hash quality | `pitfalls.csv` | `09_pitfalls` |
| Optional: per-lookup cache/TLB misses (AMD uProf PCM) | `counters.csv` | `10_counters` |
| Environment (CPU, OS, compiler, flags, clocks, power plan, topology) | `env.txt` | — |

## Build and run

```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1 -Test        # build bin\amf.exe + run the correctness tests (~2 s)
powershell -ExecutionPolicy Bypass -File .\run_all.ps1 -Quick     # smoke test of the whole pipeline (~1 min)
powershell -ExecutionPolicy Bypass -File .\run_all.ps1            # full run, 3 runs per configuration (~30 min)
powershell -ExecutionPolicy Bypass -File .\run_all.ps1 -Only "lookup,threads" -Runs 5
python plots\make_plots.py                                        # data\processed\ + plots\ + data\processed\summary.txt
```

`run_all.ps1` overwrites `data\raw\`. A full run finishes with "done in N min" and records that duration in `env.txt`. The optional counter step (`run_counters.ps1`) uses AMD uProf's `AMDuProfPcm`. It worked here without elevation, but if uProf is missing or produces no report, the step prints a message and is skipped.

`data/smoke/` holds the output of the development smoke run (`-Quick`, taken while other heavy programs were running). It only shows that the pipeline works. **Don't use those numbers in the report.**

## Methodology notes

- **Keys:** 64-bit keys `mix64(i * golden + seed)`. This is a bijection of the index `i`. Inserted keys use indices `[0, n)` and negative keys start at index 2^40, so **the negative set is disjoint from the inserted set by construction**.
- **Hash:** `h = mix64(key ^ mix64(seed + c))`, where `mix64` is the SplitMix64 / Stafford variant-13 finalizer. The seed is per filter (and per retry for XOR). Each filter derives its block, slots, buckets and fingerprints from `h` as described in its header.
- **Throughput:** queries are pre-generated outside the timed region. Positives are drawn uniformly from the inserted keys and negatives from the independent set, in the requested share, then shuffled. Each measurement is one warm-up pass, then 5 timed trials of at least 100 ms each; the median is reported with min/max. The number of hits is returned as a checksum. The timed function is compiled with `noipa` so that GCC cannot fold repeated calls (see REPORT §8).
- **Latency:** each lookup is timed with `lfence; rdtsc; lfence … rdtscp; lfence` over 512k queries, and the ticks are converted with the measured TSC rate. The empty-timer overhead is reported in every row, and on Zen+ the TSC advances in steps of about 10 ns. Batches of 16 queries per timer pair are also recorded.
- **Pinning:** single-thread experiments run on logical CPU 2 (physical core 1) at HIGH priority. The thread experiment reads the topology with `GetLogicalProcessorInformationEx`. It places threads one per physical core first, filling one CCX after another, and then uses the SMT siblings.
- **Repetitions:** 3 runs. Each run is a fresh process with a different key seed. Plots show the median with min–max error bars.
- **Before a full run:** close other programs (games, browsers, other benchmarks), stay plugged in, and keep the Ultimate Performance power plan. `run_all.ps1` warns if the measured clock at start is low.
