# Project A4 Report: Concurrent Data Structures and Memory Coherence

ECSE 4320/6320 Advanced Computer Systems · Track A · Fall 2026

> **Draft status.** Everything that depends on the final measurement run is marked `TODO(final run):` and names the plot or `data/processed/summary.txt` section to read. Design, methodology, correctness and tool outcomes are final. Smoke-run numbers from development (`data/smoke/`) are deliberately not used.

## Summary

I built one concurrent hash table (separate chaining, 64-bit keys, 16-byte values) and synchronized it two ways: one global lock (coarse) and lock striping (S cache-line-padded locks, bucket `b` → lock `b % S`), plus a striped reader-writer variant. All three are the same C++ class template with different policy parameters, so any measured difference comes from synchronization alone. I measured five workloads at 1–24 threads on a 12-core / 24-thread Threadripper 2920X, whose cores sit in four 3-core CCXs on two dies, and connected the results to Amdahl's Law and to cache-coherence costs.

- **Coarse locking does not scale; striping does, until the memory system or a hot key limits it.** `TODO(final run): summary.txt "Scaling" — coarse vs striped Mops at T1/T12 for mixed uniform, speedup12 for both.`
- **Fitted serial fractions:** `TODO(final run): fits.csv amdahl_f for coarse / striped / rw, mixed uniform and zipf.`
- **Skew is the contention knob.** With Zipf(0.99) the hottest key receives ≈7% of operations, so its stripe becomes a serial section. `TODO(final run): 06_skew + summary "Skew".`
- **False sharing:** per-thread counters packed 8 to a cache line are `TODO(final run): fs pad64/packed at T12` × slower than padded counters at 12 threads. Packing the stripe locks inside the table costs `TODO(final run): fstable pad64/packed S64` at 64 stripes.
- **The bug that AI-generated code easily contains** is a check-then-act `insert` (check under the lock, unlock, then link). ThreadSanitizer cannot see it because every access is locked; my exactly-once race test catches it on the first attempt. A size counter updated outside the lock is caught by both.
- **Failure case found by the stress test:** `std::shared_mutex` from MinGW's winpthreads hangs when several threads use a fresh one at the same time. It is reproduced in a 60-line program and fixed by warming each lock once.

## Rubric map

| Rubric category (points) | Where |
|---|---|
| Correctness / implementation (25) | §3 design, §4 correctness |
| Synchronization comparison (25) | §5.1–5.5, §6 |
| Stress / race / false-sharing tests (20) | §4, §5.6–5.7 |
| Experimental rigor (20) | §2, §11 (thread scaling, pinning, counters, repetitions, scripts) |
| Analysis (25) | §6 (why fine-grained helps/hurts, hot spots, Amdahl/USL, coherence), §7 (bug) |
| Report / AI use (15) | §8 negative case, §10 AI-use note, figures throughout |

---

## 1. Pre-experiment hypotheses

Written before looking at any final-run results:

1. **Coarse locking flattens or regresses beyond 1–2 threads.** Every operation serializes on one lock. With N = 10⁶ keys, each critical section includes at least one DRAM miss (≈100 ns), so one lock caps throughput near 1/(critical section) ≈ 5–8 Mops/s at any thread count. Handing the lock's cache line across CCXs and dies adds to the critical path, so throughput should *fall* as threads spread over more CCXs.
2. **Striping (S = 1024) scales close to linearly for uniform keys,** with 8–10× at 12 threads. Twelve threads rarely meet on the same stripe out of 1024, so the limit is each core's memory latency and the shared DRAM bandwidth, not locking. At one thread, striped ≈ coarse (same code path, one uncontended lock per operation).
3. **Zipf skew helps single-thread speed but hurts scaling.** Hot keys stay in cache, but the stripe holding the hottest key serializes ≈7% of all operations, and its lock line ping-pongs. Striped speedup under skew should be clearly below the uniform case.
4. **Reader-writer striping only helps where reads meet on the same lock** (lookup-only or mixed under skew). Even a shared acquisition writes the lock word, so readers still move its line between cores. For uniform keys, rw ≈ striped.
5. **False sharing costs about an order of magnitude.** Packed per-thread counters should be ~10× slower than padded at ≥ 4 threads, and worse once threads span CCXs/dies. 128 B padding should add little over 64 B, because the adjacent-line prefetcher fetches pairs of lines but does not request ownership.
6. **A single global atomic counter caps write throughput** at roughly one cache-line transfer per operation (~100–200 ns across CCXs) → ~5–10 M updates/s, regardless of striping.
7. **Placement matters for contended data:** the same thread count is faster inside one CCX (transfers through the shared L3) than spread over both dies (transfers over Infinity Fabric).
8. **Small datasets (10⁴ keys, in L2) are more sensitive to coherence than large ones:** single-thread throughput is high, so lock and counter traffic is a larger fraction of each operation.

## 2. System and methodology

| Item | Value |
|---|---|
| CPU | AMD Ryzen Threadripper 2920X (Zen+), 12 cores / 24 threads, **SMT on** |
| Topology | 2 dies × 2 CCX × 3 cores; L3 8 MB per CCX; siblings (0,1), (2,3), …; CCX0 = CPUs 0–5, CCX1 = 6–11, CCX2 = 12–17, CCX3 = 18–23 (`data/raw/topology.txt`, from `GetLogicalProcessorInformationEx`) |
| Caches / memory | L1d 32 KB, L2 512 KB per core; 64 GB DDR4, UMA (one NUMA node) |
| OS | Windows 10 Home 22H2 (10.0.19045) |
| Compiler | g++ 13.1.0 (MSYS2 UCRT64, posix thread model = winpthreads), `-std=c++17 -O2 -g -Wall -Wextra -static` |
| Locks | Win32 SRWLOCK (main); `std::mutex` / `std::shared_mutex` compared in §5.5 |
| Power plan / hypervisor | `TODO(final run): env.txt` (Ultimate Performance; Hyper-V off was the state during development) |
| Clock | measured at start/end with a dependent-add loop: `TODO(final run): env.txt`; TSC 3.49 GHz (invariant) for timing |
| Pinning | one thread per logical CPU (`SetThreadAffinityMask`); default `compact` = CCX by CCX, one thread per physical core; 16 and 24 threads add SMT siblings and are labeled; process HIGH priority; workers and main thread HIGHEST (raised before pinning) |
| Timing | pre-generated per-thread op streams; start barrier; common TSC deadline checked every 64 ops; throughput = total ops / (last thread's end − start); 100 ms warm-up + 3 × 200 ms trials per process; the row reports the median trial |
| Repetitions | 3 fresh processes per configuration; runs are the outer loop, so drift hits all configurations equally; plots show the median, with min–max bars |
| Latency | every 64th operation is timed with `lfence; rdtsc` (≈10 ns overhead included); p50/p95/p99/p99.9 over all samples |
| Counters | AMDuProfPcm, all cores, two back-to-back 3 s windows (3 events each, since only 5 of the 6 core PMCs were free during the final run) inside one long trial: cycles, instructions, L1D fills from own CCX / **another CCX** / DRAM (`counters.ps1`) |

**Workloads** (`src/bench.cpp`). Keys are `mix64(rank)`, so key popularity is set by rank and the hash spreads hot ranks over random buckets. Uniform or Zipf(θ) over N keys; default N = 10⁶ and θ = 0.99.

| Workload | Mix | Initial table |
|---|---|---|
| lookup | 100% find (all hits) | N keys |
| insert | 100% insert of fresh keys; threads insert disjoint slices of N keys; fixed work, timed to the last thread | empty (cleared before each trial) |
| update | 100% overwrite of existing keys | N keys |
| erase (erase-heavy) | 50% erase / 50% insert | N/2 keys (steady state) |
| mixed | 70% find / 15% insert / 15% erase | N/2 keys |

**Methodology fix found during development.** The op streams are 2¹⁸ operations per thread, replayed cyclically. At first the stream stored "insert" or "erase" per entry. On replay, each insert met the key it had inserted itself one pass earlier and failed, so the mixed workload silently became read-mostly. Success rate dropped from 0.50 to 0.36. The stream now stores only "write", and insert vs erase is drawn at run time. Every CSV row reports `succ_rate`, and `check` fails if lookup, update or insert are not 100% successful.

**Sanity checks in every row:** the table's invariants are verified after the run (§3.3), along with the final size for lookup, update and insert, `succ_rate`, and that every thread was pinned. `make_plots.py` lists any row with a failed check in `summary.txt`. `TODO(final run): confirm summary.txt shows no failed-check lines.`

## 3. Design

### 3.1 Data structure: separate chaining, fixed bucket count

**Why chaining rather than open addressing.** With chaining, each operation touches exactly one chain, and one stripe lock covers that whole chain. The lock protects everything the operation reads or writes. Erase is a plain unlink, with no tombstones and no backward-shift deletion. With linear probing, a probe sequence crosses bucket boundaries and therefore stripe boundaries, so an operation would need several stripe locks (with ordering rules) or tombstones that need periodic cleanup. The cost of chaining is one more pointer dereference per operation (the node), which is a likely cache miss at N = 10⁶.

- **Buckets:** next power of two ≥ N, so the load factor is ≤ 1 (0.5 for the mixed and erase workloads). Bucket = `mix64(key) & (B−1)`, stripe = `bucket & (S−1)` = `bucket % S`.
- **No resize.** Every experiment knows its key count, so the bucket count is fixed and no operation ever needs all locks on the hot path. A resize would have to acquire all stripes in ascending order (the same path as `size()`, §3.3) and rehash while holding them, which stops the world.
- **Nodes** are 32 bytes (`key`, `Value{a, b}`, `next`) and come from **per-thread pools** (free list + 4096-node chunks). A node is allocated *before* taking the lock, and a spare node is returned *after* unlocking, so `malloc` and its heap lock never run inside a critical section. Pools are pre-reserved and pre-touched before timing, so page faults don't land in timed regions.

### 3.2 Synchronization strategies

| | coarse | striped | rw |
|---|---|---|---|
| Locks | 1 SRWLOCK | S SRWLOCKs (default 1024) | S SRWLOCKs |
| find | exclusive | exclusive | **shared** |
| insert / update / erase | exclusive | exclusive | exclusive |
| Stripe layout | `{lock, count}` in its own 64 B line (`--pad 0/64/128`) | same | same |
| Element count | per-stripe `count`, changed under the stripe lock; `size()` sums all of them under all locks | same | same |

Coarse **is** `Table<…>` with S = 1. The baseline therefore uses the same code, hash and memory layout as striping; only the lock granularity differs.

**Why SRWLOCK.** It is Windows' native slim lock: an 8-byte lock word stored in place, with an uncontended acquire/release of one atomic each. With MinGW, `std::mutex` and `std::shared_mutex` are 8-byte *handles* to winpthreads objects allocated lazily on the heap. Padding the stripe array would then not control where the real lock word lives, and the false-sharing experiment would be meaningless. `std::shared_mutex` also has a lazy-init bug (§8). Both std locks are still measured (§5.5).

### 3.3 Invariants, lock ordering, deadlock freedom, memory safety

**Invariants** (checked by `check_invariants()` under all stripe locks, at the end of every benchmark process and throughout the stress tests):

- I1: every node in chain `b` has `bucket_of(key) == b`.
- I2: a key occurs at most once.
- I3: `stripe[s].count` equals the number of nodes in the buckets of stripe `s`, and `size()` equals the total.
- I4: chains are acyclic and terminated.
- I5 (the locking protocol): `heads[b]`, every `next` reachable from it, and the node payloads are read or written only while holding stripe `b % S` (shared for reads in rw mode, exclusive otherwise).

**Lock ordering and deadlock freedom:**

- `find`, `insert`, `update` and `erase` hold exactly one stripe lock and never acquire another lock or call another public method while holding it.
- The multi-stripe operations (`size`, `clear`, `for_each`, `check_invariants`) acquire stripes in ascending index order 0…S−1 and release them in reverse.
- A deadlock needs a cycle in the wait-for graph, i.e. some thread holding stripe j while waiting for stripe i < j. No code path does that, so the table is deadlock-free.
- Locks are not recursive. Calling `find()` from inside `insert`'s critical section would self-deadlock, and that pressure is what produces the check-then-act bug (§7).

**Memory safety:**

- No pointer into the table escapes a critical section: `find` copies the value out.
- An erased node is unlinked under its stripe lock. After the unlock it is unreachable, and every traversal happens under that same lock, so no thread can still be reading it. It is then reused through the eraser's private free list. With no lock-free readers there is no use-after-free and no ABA problem.
- A pool is touched only by its owner thread, except during quiescent setup phases that are separated by barriers.
- All memory belongs to the table and is freed in its destructor; Dr. Memory reports 0 leaks (§4.2).

## 4. Correctness, stress and race detection

### 4.1 Stress tests (`src/stress.cpp`, `bin\stress.exe`)

Each correct variant runs five tests. The variants are coarse, striped (S = 16 and 1024), rw (S = 1 and 16), packed and 128 B stripes, the atomic size counter, and the std-lock versions: 11 variants in total.

| Test | What makes it checkable | Catches |
|---|---|---|
| `seq` | 1 thread vs `std::unordered_map`; every return value and value compared; invariants every 20k ops | logic errors |
| `disjoint` | thread t owns keys `r·T + t`, so its results are **deterministic**: each thread checks every return value against its own sequential reference; afterwards the table must equal the union of the references | lost updates, cross-thread corruption |
| `hot` | 12 threads on 16 shared keys; per key, Σ successful inserts − Σ successful erases must equal final presence (0/1); `size()` must equal the sum; every value read must satisfy `b == a ^ check(key)` | non-atomic operations, torn values, wrong counts |
| `race` | each round, all threads leave a barrier together and insert (then erase) the **same** 64 fresh keys; exactly one insert and one erase per key may succeed | check-then-act windows |
| `snapshot` | T−1 writers while one thread loops on `check_invariants()`, `size()`, `for_each()` (all-stripe, ascending-order path); a watchdog turns a hang into a failure | non-atomic multi-stripe views, lock-order deadlocks |

Development results: all 55 tests pass at 12 threads and 200k ops/thread. `TODO(final run): copy the summary line from data/raw/stress.txt.` The deliberate-bug variants are reported as CAUGHT/MISSED (§7).

### 4.2 Race and memory-error tools (`race_check.ps1` → `data/raw/race/`)

| Tool | Outcome |
|---|---|
| ThreadSanitizer, MinGW g++ 13.1 | **Not supported:** `ld.exe: cannot find -ltsan` (MinGW ships no TSan runtime). Recorded in `mingw_tsan.txt`. |
| ThreadSanitizer, WSL1 Ubuntu 22.04, g++ 11.4 (`tsan.sh`) | **Works.** All 55 correct-variant tests: **0 warnings**. `bug_racy_size`: **1 data race**, reported between the `++size_racy_` in `insert` and the `--size_racy_` in `erase` (`hashtable.h`). `bug_check_then_act`: **0 warnings** (see §7). On Linux "srw" maps to `std::shared_mutex`; the locking protocol is the same. |
| TSan limitation found | TSan's lock-order detector aborts (`CHECK failed … n_all_locks_ < 64`) when one thread holds > 64 locks, which the all-stripe path does at S = 1024. That variant runs with `detect_deadlocks=0` (race detection stays on); all others keep the deadlock detector on. |
| Dr. Memory 2.x on `stress.exe` (striped and rw, all tests) | Tests pass under instrumentation. 0 uninitialized reads, 0 invalid heap arguments, **0 leaks**. 9 unique "unaddressable access beyond top of stack" reports, all in MinGW CRT code (`__mingw_pformat` via `printf`, and `_pei386_runtime_relocator`) at a stack-probe instruction: the known MinGW stack-probe false positive, none in table code. Dr. Memory checks memory errors, not races. |

`TODO(final run): re-run race_check.ps1 and confirm race_summary.txt matches this table.`

## 5. Results

### 5.1 Throughput scaling across workloads

![Scaling](plots/01_scaling.png)

*Figure 1. Throughput vs threads for every workload and key distribution; N = 10⁶. The shaded area is SMT (two threads per core).*

`TODO(final run): 3-5 bullets from 01_scaling and summary.txt "Scaling":`
- coarse: peak and where it peaks; whether it falls as threads span more CCXs (hypothesis 1);
- striped: speedup at 12 threads for uniform vs zipf (hypotheses 2, 3); compare lookup vs update vs mixed;
- insert-only: scaling of fixed-work insertion;
- SMT (16/24): gain or loss compared with 12 threads, for memory-bound vs contended workloads;
- rw vs striped: only for lookup / zipf? (hypothesis 4).

### 5.2 Speedup and fitted serial fractions

![Speedup with Amdahl and USL fits](plots/02_speedup_amdahl.png)

*Figure 2. Speedup over the same strategy at 1 thread (physical cores only), with Amdahl fit S(T) = 1/(f + (1−f)/T) (dashed) and Universal Scalability Law S(T) = T / (1 + σ(T−1) + κT(T−1)) (dotted).*

| Strategy | mixed uniform: f / σ / κ | mixed zipf: f / σ / κ | update uniform: f | lookup uniform: f |
|---|---|---|---|---|
| coarse | `TODO` | `TODO` | `TODO` | `TODO` |
| striped | `TODO` | `TODO` | `TODO` | `TODO` |
| rw | `TODO` | `TODO` | `TODO` | `TODO` |

`TODO(final run): fill from data/processed/fits.csv (amdahl_f, usl_sigma, usl_kappa, R²).` Interpretation in §6.3.

### 5.3 Latency

![Latency](plots/03_latency.png)

*Figure 3. Sampled p50/p95/p99 latency per operation, mixed workload.*

`TODO(final run): summary.txt "p50 / p95 / p99 latency" — expect coarse p99 to grow by orders of magnitude (waiters sleep in the SRW wait path), and striped p50 to stay close to the 1-thread value. Also quote fairness min/max ops per thread (SRWLOCK is not fair).`

### 5.4 Design knobs: stripe count, dataset size, skew

![Stripe count](plots/04_stripes.png)

*Figure 4. Throughput vs number of stripes. S = 1 is the coarse lock.*

![Dataset size](plots/05_dataset_size.png)

*Figure 5. 10⁴ / 10⁵ / 10⁶ keys.*

![Skew](plots/06_skew.png)

*Figure 6. Throughput at 12 threads vs Zipf θ.*

`TODO(final run): (a) the stripe count where 12-thread throughput reaches 90% of its best (summary "Stripe-count sweep"); whether very large S (16384) costs throughput at 1 thread (lock array no longer cached). (b) Speedup by dataset size (summary "Dataset size"; hypothesis 8). (c) How fast striped throughput falls with θ, compared with coarse (hypothesis 3).`

### 5.5 Lock implementation

![Lock kind](plots/11_lockkind.png)

*Figure 11. SRWLOCK vs `std::mutex` / `std::shared_mutex` (winpthreads).*

`TODO(final run): summary "Lock implementation". During development, rw with std::shared_mutex collapsed at 12 threads (to below 1 Mops/s, far below SRW); confirm in the final data and quote the ratio.`

### 5.6 False sharing

![False sharing counters](plots/07_false_sharing.png)

*Figure 7. Each thread increments only its own counter. Packed = 8 counters per 64 B line. Right: same thread count placed in one CCX, spread over dies, or on SMT siblings.*

![False sharing in the table](plots/08_fs_table.png)

*Figure 8. The table's stripe array packed (16 B per `{SRWLOCK, count}`, 4 stripes per line) vs padded to 64/128 B; N = 10⁴ so the lock lines are not hidden behind DRAM misses.*

`TODO(final run): summary "False sharing": pad64/packed at T4 and T12 (hypothesis 5), pad128 vs pad64, the shared lock-xadd counter as the true-sharing reference; "False sharing inside the table": pad64/packed at S = 64 (update, lookup) and how the gap closes as S grows (more lines -> fewer collisions). Also check the placement panel: in the smoke run the packed counters were faster spread over dies than inside one CCX; explain or note it as an anomaly.`

Why the in-table effect is smaller than the counter effect: an operation spends most of its time hashing and walking the chain. Two threads only collide on a lock line when they hit *different* stripes that share a line at the same moment, and with S = 4096 and 12 threads that is rare. The packed layout matters at small S, which is exactly where a designer might choose "a few dozen locks".

### 5.7 Coherence hot spot and placement

![Hot spot](plots/09_hotspot.png)

*Figure 9. Per-stripe element counts vs an extra global `std::atomic<int64_t>` size counter (erase-heavy workload).*

![Placement](plots/10_placement.png)

*Figure 10. The same thread counts on one CCX (compact), alternating dies (spread), or SMT pairs.*

`TODO(final run): summary "Coherence hot spot": atomic/per-stripe at T12 for N = 1e4 and 1e6 (hypothesis 6). Summary "Placement": compact/spread ratios for the contended configurations (coarse update 1e4, striped zipf 1.2) vs the uncontended lookup (hypothesis 7). If counters were collected: 12_counters remote-CCX fills/op for coarse vs striped, compact vs spread, atomic vs per-stripe.`

## 6. Analysis

### 6.1 Why fine-grained locking helps, and when it doesn't

- **Helps:** with S = 1024 and uniform keys, two threads rarely need the same lock. The critical section, which with N = 10⁶ contains a DRAM miss on the bucket head and one on the node, overlaps across threads instead of serializing. Throughput then follows per-core memory latency and the number of outstanding misses the cores sustain. That is a memory-level-parallelism limit, not a locking limit.
- **Hurts or doesn't help:**
  - (a) At 1 thread, striping is pure overhead. It is small here because both strategies take exactly one uncontended lock per operation; the only difference is which lock word is touched (a 64 KB padded lock array at S = 1024 vs one line). `TODO(final run): striped/coarse at T1 from summary.`
  - (b) Under skew, the hottest key's stripe is a serial section that striping cannot split. Only finer granularity *within* a key (impossible) or replication would help.
  - (c) The per-operation lock acquire is still an atomic RMW on a shared line. Under contention, the line moves between cores even for reader-writer "shared" locks, so rw buys little unless critical sections are long relative to the line transfer.
  - (d) Very large S makes the lock array itself a cache footprint: 16384 × 64 B = 1 MB, larger than L2.
- `TODO(final run): tie each point to a number in summary.txt.`

### 6.2 Contention points and coherence hot spots

| Hot spot | Mechanism | Evidence |
|---|---|---|
| The single coarse lock | every operation moves the lock line to its core (RFO); across CCX/die this is an Infinity Fabric transfer of ~100+ ns on the critical path, while the lock holder runs | 01_scaling (coarse falls), 10_placement, 12_counters remote-CCX fills/op `TODO` |
| Hot key's stripe under Zipf | serial section + lock line ping-pong | 06_skew `TODO` |
| Global atomic size counter | one line written by every insert/erase; a `lock xadd` on it serializes all writers | 09_hotspot `TODO` |
| Packed stripe locks / counters | false sharing: different locks, same line | 07, 08 `TODO` |
| Bucket-head array (design limitation) | `stripe = bucket % S` puts 8 consecutive heads (one 64 B line) into 8 different stripes, so writers holding different locks still share head lines | not separately measured; see §9 |
| Allocator | avoided: per-thread pools, allocation outside locks | — |

### 6.3 Amdahl's Law and the coherence term

Amdahl's model assumes a fixed serial fraction f, so speedup grows monotonically towards 1/f. That fits striping, where f is the share of time spent in conflicting critical sections and shared-bandwidth stalls. It **cannot** describe coarse locking whose throughput *falls* with threads: a fitted f near 1 just says "nothing is parallel". The Universal Scalability Law adds a κ·T(T−1) term for pairwise coherence/crosstalk cost. That term is exactly the lock line that every new thread has to pull from every other thread's cache, and a positive κ predicts a peak at T* = √((1−σ)/κ) followed by retrograde scaling. `TODO(final run): fits.csv: report f for striped (uniform/zipf), σ/κ and the predicted peak for coarse, and whether the coarse peak coincides with the first CCX boundary (T = 3 compact) or the die boundary (T = 7).`

**Back-of-envelope coherence bound (to check against the data).** If every operation of the coarse table has to move the lock line between CCXs, at t_xfer ≈ 100–150 ns, plus a DRAM-missing critical section of ≈ 150 ns, the lock can pass at most 1/(t_xfer + t_cs) ≈ 3.5–4 M times per second, below the 1-thread rate. A global atomic counter alone caps writes at ≈ 1/t_xfer ≈ 7–10 M/s. `TODO(final run): compare with coarse T12 and atomic-counter T12 in summary.txt.`

## 7. The concurrency bug AI-generated code easily contains

**Check-then-act insert.** Because the locks are not recursive, calling `find()` inside `insert`'s critical section self-deadlocks. The "obvious" fix moves the check out:

```cpp
// BUG (Variant::BugCheckThenAct in hashtable.h)
if (find(key, nullptr)) { p.release(nn); return false; }   // lock, check, UNLOCK
ExclGuard<L> g(s.lock);                                     // lock again ...
nn->next = heads_[b]; heads_[b] = nn; ++s.count;           // ... link without re-checking
```

Two threads can both see "absent" and both link the key: duplicates, two successful inserts, and a wrong count. Every individual memory access is protected, so **there is no data race, and ThreadSanitizer reports nothing** (0 warnings in `tsan_bug_check_then_act.txt`). The hot-key conservation test also missed it in all 5 attempts, because a duplicate later erased by two successful erases still balances the books. The barrier-aligned exactly-once `race` test catches it on the first attempt: 3265 keys inserted more than once, at 12 threads, in development. The correct version searches and links inside **one** critical section.

**Second example: a size counter outside the lock.** `++size_` after the guarded block, as a plain `int64_t`, loses updates. TSan flags it, and the stress test reports `size() = 399 but table holds 11`. Making it `std::atomic` fixes correctness but creates the global hot spot of §5.7, so the scalable design keeps a count per stripe, inside the stripe's padded line, and sums the counts under all locks.

The table below lists every variant and which tool caught it:

| Variant | TSan | stress `hot` | stress `race` |
|---|---|---|---|
| correct (11 variants) | 0 warnings | pass | pass |
| `bug_racy_size` | data race | **caught** | **caught** |
| `bug_check_then_act` | **silent** | missed | **caught** |

`TODO(final run): confirm CAUGHT/MISSED lines in data/raw/stress.txt.`

## 8. Negative / failure case: winpthreads `std::shared_mutex` hangs

The first stress run of the `rw-std` variant hung in the `hot` test, and the watchdog reported `TIMEOUT … possible DEADLOCK`. My table code holds at most one lock per operation, so I reduced the failure to `tools/winpthreads_rwlock_repro.cpp`: 8 threads leave a barrier and immediately use 16 brand-new `std::shared_mutex` objects. Without pre-warming, the program hung in 4 of 5 tries; with each lock used once on a single thread first, it never hung in 4 tries. MinGW's `std::shared_mutex` is a winpthreads `pthread_rwlock_t` that is statically initialized and allocated on first use, and that lazy initialization is not safe when it happens concurrently. **Fix:** the lock wrappers lock and unlock once in their constructors, which run single-threaded in `Table`'s constructor. `race_check.ps1` re-runs the repro each time. Even when it works, `std::shared_mutex` is very slow here under contention (§5.5).

Two further negative results are part of the analysis: TSan's blindness to atomicity violations (§7), and the in-table false-sharing effect vanishing at large stripe counts (§5.6). `TODO(final run): add the rw-vs-striped result if rw does not beat striped outside skewed lookups (hypothesis 4).`

## 9. Limitations

- **Windows only for timing;** the stress test is portable. Pinning uses one processor group (≤ 64 CPUs).
- **The die of a CCX is inferred** (CCX i on die i/2), because Windows does not expose it in UMA mode. The cache topology itself is measured.
- **The latency samples include the timer** (≈10 ns), and a waiting thread's sleep inside SRWLOCK shows up as tail latency. That is intended, but it mixes lock wait with OS scheduling.
- **Bucket-head false sharing** (§6.2) is inherent to `stripe = bucket % S`. Mapping contiguous bucket ranges to a stripe (`stripe = bucket >> shift`) would remove it, but this was not measured.
- **No resize** (fixed, justified bucket count). Values are fixed at 16 bytes.
- **Counters are aggregated over all cores** (system-wide PCM), so background activity adds a little.
- **A pinned thread shares its CPU with any other busy thread there**, so measurements need a quiet machine.
- `TODO(final run): note any configuration with large min–max spread across runs.`

## 10. AI-use note

**Tool.** Claude Code (Anthropic's AI coding assistant, Claude model). It generated the code, the scripts, the README and this report draft. I directed the design choices from the assignment, ran the final measurements, and validated the results and claims.

**What it generated:** `src/` (table, benchmark, stress test), `build.ps1`, `run_all.ps1`, `race_check.ps1`, `counters.ps1`, `tsan.sh`, `plots/make_plots.py`, the winpthreads repro, README.md and this draft.

**What I did and decided:** `TODO(student): fill in (e.g. chose chaining + striping + SRW, ran build/stress/race_check/run_all/counters, read the plots, wrote the result paragraphs, checked numbers).`

**AI mistakes and wrong turns, and how they were caught:**

| # | What went wrong | How it was caught / fixed |
|---|---|---|
| 1 | The op stream replayed stored insert/erase decisions, so after the first pass most writes failed and "mixed 70/30" was really read-mostly | the `succ_rate` column showed 0.36 instead of 0.50; insert vs erase is now drawn at run time (§2) |
| 2 | The first hot-key test could not detect check-then-act (duplicates balance out in the conservation sum) | the deliberate bug was reported MISSED; added the barrier-aligned exactly-once `race` test (§7) |
| 3 | `std::shared_mutex` variant hung | stress-test watchdog; root-caused to winpthreads lazy init, repro + fix (§8) |
| 4 | The snapshot test starved writers (SRWLOCK is unfair; a sub-millisecond `sleep_for` does not sleep on Windows), so one test ran 70 s | noticed from test timings; the checker now yields for ~300 µs between snapshots |
| 5 | TSan aborted on the 1024-stripe variant (deadlock detector limit of 64 held locks) | the TSan log; that variant runs with `detect_deadlocks=0` |
| 6 | Python edits on Windows wrote CRLF into `tsan.sh`, which bash then refused to run | WSL error; files normalized to LF, `.gitattributes` pins `*.sh` to LF |
| 7 | Workers were pinned before raising their priority; one landed on a CPU occupied by another high-priority thread and could not run for ~4.7 s (Windows' starvation boost), making each process take ~5 s instead of 0.5 s | `--verbose` per-worker pin timestamps; priority is now raised before pinning, the main thread runs at the same level, and barrier spinners yield |

**What I validated independently:** `TODO(student): e.g. re-ran stress.exe and race_check.ps1 myself; checked a few summary.txt numbers against data/raw rows by hand; read hashtable.h's insert/erase and the lock-order argument; confirmed the topology mapping in topology.txt.`

## 11. Reproducibility

```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1          # bin\
bin\stress.exe --threads 12                                   # correctness (exit 0)
powershell -ExecutionPolicy Bypass -File .\race_check.ps1     # data\raw\race\
powershell -ExecutionPolicy Bypass -File .\run_all.ps1        # data\raw\  (~30-35 min)
powershell -ExecutionPolicy Bypass -File .\counters.ps1       # optional, data\raw\counters.csv
py -3.12 plots\make_plots.py                                  # data\processed\ + plots\
```

Raw data is in `data/raw/`, processed tables in `data/processed/` (`summary.txt` has every number quoted above, and `fits.csv` the scaling-law fits). `bash tsan.sh` reproduces the TSan results on any Linux machine.

## 12. Conclusions

`TODO(final run): 4-5 numbered conclusions mirroring the hypotheses (coarse vs striped scaling with numbers; skew/hot stripe; false sharing factor; coherence hot spot/placement; correctness tooling lesson: TSan + targeted stress tests are complementary).`
