# Project A3 Report: Approximate Membership Filters

ECSE 4320/6320 Advanced Computer Systems, Track A · Fall 2026

> **Draft status:** Everything except the measured results is written in full. Each statement that depends on the final run is marked `TODO(final run):`, and the marker names the plot or the `data/processed/summary.txt` line to use. Space figures that follow directly from the design (bits per entry of a given configuration) are exact and already filled in.

## Summary

I implemented a blocked Bloom filter (the baseline), a static 3-wise XOR filter and a dynamic 4-way cuckoo filter with 8/12/16-bit fingerprints, plus a standard Bloom filter as a reference. I measured them with 1M, 5M and 10M 64-bit keys on an AMD Threadripper 2920X (Zen+).

- **Space vs accuracy -** At a 1% target, the XOR filter (8-bit, 9.84 bits/entry, FPR 0.39%) and the blocked Bloom filter (9.90 bits/entry) need about the same space. The cuckoo filter needs 12-bit fingerprints (12.63 bits/entry at 95% load), because a lookup compares against up to 8 slots. TODO(final run): confirm measured FPRs from `summary.txt [space]`.
- **Blocked Bloom costs space -** Restricting each key to one 512-bit block costs +0.12 / +0.31 / +1.12 bits per entry at 5% / 1% / 0.1% FPR compared with a standard Bloom filter (theory). In exchange, a lookup touches one cache line instead of up to k.
- **Lookup throughput -** TODO(final run): `summary.txt [lookup]`. Name the fastest filter in cache (n = 1M) and in DRAM (n = 10M), and the ratio of batched ns/query to p50 latency (memory-level parallelism).
- **Dynamic behavior -** The cuckoo filter's evictions per insert grow by orders of magnitude between 50% and 95% load. With 500 max kicks, the first insert failure comes at about 96% load. TODO(final run): exact loads and insert/delete throughput from `summary.txt [dynamic]`, `[maxload]`.
- **Pitfalls -** Five bugs and one environment problem were found while building this (§8), and five correctness pitfalls are demonstrated with data (§7).

## Rubric map

| Rubric category (points) | Where |
|---|---|
| Implementation: blocked Bloom + two advanced filters, API, validation (60) | §3, §4 |
| Experiment design (35) | §2, §1 (hypotheses), each §5.x "Setup" |
| Performance results: throughput, tail latency, insert/delete, statistics (40) | §5.1–§5.5 |
| Analysis: BPE/FPR/throughput vs internals and caches (30) | §5.x "Analysis", §6 |
| Reproducibility + AI use (15) | §11, §12, README |

---

## 1. Pre-experiment hypotheses

Written before looking at the results:

1. **Space -** For a fixed FPR ε, XOR ≈ 1.23·log2(1/ε) bits/entry, standard Bloom ≈ 1.44·log2(1/ε), and blocked Bloom somewhat more than standard Bloom (the penalty grows as ε shrinks). Cuckoo ≈ (log2(1/ε) + 3)/α, so it beats Bloom only at low ε.
2. **Lookups in cache (n = 1M, filter ≈ 1.2–2.5 MB, in L3) -** Throughput is set by instruction count. The XOR filter (hash, three loads, two XORs) should be fastest. Blocked Bloom pays for generating k bit positions.
3. **Lookups from DRAM (n = 10M, 12–25 MB > 8 MB L3 per CCX) -** Throughput is set by cache lines per lookup and by how many misses can overlap. Expected ranking: blocked Bloom (1 line) ≥ cuckoo (2) ≥ XOR (3) ≫ standard Bloom (up to k).
4. **Negative share -** Branch-free filters (blocked Bloom, XOR, cuckoo as implemented) should be insensitive to the negative share. Standard Bloom exits on the first zero bit, so negatives do less work but add branch mispredictions.
5. **Tail latency -** p99 is set by DRAM and TLB misses, not by the filter type. Per-query timing serializes lookups, so p50 latency will be several times 1/throughput.
6. **Cuckoo load -** Evictions per insert stay near zero below ~50% load and blow up approaching ~95%. Insert throughput collapses accordingly, while delete and lookup throughput barely depend on load.
7. **Threads -** Read-only lookups share no writable data, so they should scale almost linearly over physical cores. In DRAM, scaling should flatten as the 4 memory channels saturate, and SMT should help DRAM-bound lookups more than cache-bound ones, because it adds outstanding misses.

## 2. System and methodology

| Item | Value |
|---|---|
| CPU | AMD Ryzen Threadripper 2920X (Zen+, `-march=znver1`), 12 cores / 24 threads, SMT on, 2 dies × 2 CCX × 3 cores |
| Caches | L1d 32 KB / core, L2 512 KB / core, L3 8 MB per CCX (32 MB total) |
| Memory | 64 GB, 4 × DDR4-2133, UMA |
| OS | Windows 10 Home 22H2 (10.0.19045) |
| Compiler | g++ 13.1.0 (MSYS2 UCRT64), `-std=c++17 -O3 -march=native -static -pthread` (`bin/compiler.txt`) |
| Power plan / hypervisor | TODO(final run): copy from `data/raw/env.txt` (expected: Ultimate Performance, hypervisor off) |
| Measured clock | TODO(final run): `env.txt` "measured core clock at start/end" |
| TSC | TODO(final run): `env.txt` "TSC rate" (≈ 3.49 ticks/ns = P0 3.5 GHz; it advances in steps of 35 ticks ≈ 10 ns) |
| Pinning | single-thread: logical CPU 2 (core 1, CCX 0), HIGH priority, SMT sibling CPU 3 idle. Threads: topology from `GetLogicalProcessorInformationEx` (verified: siblings are 2k/2k+1, 3 cores per L3), one thread per physical core in CCX order, then SMT siblings |
| Repetitions | 3 runs, each a fresh process with a different key seed; within a run, 5 trials of ≥ 100 ms (throughput) or 512k timed lookups (latency). Plots: median of runs, min–max bars |

**Keys and negatives -** Keys are `mix64(i·φ + seed)`, a bijection of the index i. Inserted keys use indices [0, n) and negatives start at index 2^40, so every negative is guaranteed not to be in the set without any membership check. Positive queries are drawn uniformly (with replacement) from the inserted keys.

**Hash -** `h = mix64(key ^ mix64(seed + c))`, where `mix64` is the SplitMix64 (Stafford variant 13) finalizer: full avalanche, and a bijection. Each filter has its own seed, and the XOR filter gets a new seed on each retry.

**Throughput -** The query array (2M keys = 16 MB, shuffled positives and negatives) is generated before timing. The loop `for q: hits += f.contains(q)` runs in a `noipa` function, and the hit count is a checksum. The plots also report the fraction of hits, and rows with a missed positive are flagged (`fn_ok`).

**Latency -** Each lookup is wrapped in `lfence; rdtsc; lfence` … `rdtscp; lfence`. Empty asm statements tie the key and the result to the timed region, so the compiler cannot move the hash outside it. The same timer pair around no lookup ("empty timer") is measured in every process and reported next to the percentiles. Batches of 16 lookups per timer pair are also recorded (`b16_*`).

## 3. Filter design and internals

| | Blocked Bloom | Standard Bloom | XOR filter | Cuckoo filter |
|---|---|---|---|---|
| Layout | m/512 blocks of 512 bits (one cache line each) | one m-bit array | 1.23n + 32 slots of F bits in 3 segments, bit-packed | m buckets × 4 slots × F bits, bit-packed (bucket = F/2 bytes) |
| Position(s) | block = fastrange(h); k 9-bit in-block indices from mix64(h ^ c) | h1 + i·h2 (Kirsch–Mitzenmacher), i < k | one slot per segment from three rotations of h | i1 = fastrange(h_hi), i2 = alt(i1, fp) |
| Lookup | test all k bits, no early exit | early exit at first 0 bit | fp(h) == B[s0] ^ B[s1] ^ B[s2] | SWAR compare of fp with 4 lanes in both buckets |
| Lines touched | 1 | up to k (avg ≈ 1/(1−fill) for negatives) | 3 | 2 |
| Bits per entry | c (sized from the formula below) | c = −ln ε / ln² 2 | 1.23F + 32F/n | F/α |
| Theory FPR | Σᵢ Pois(i; 512/c) · (1 − (1 − 1/512)^{ik})^k | (1 − e^{−k/c})^k | 2^−F | 1 − (1 − 1/(2^F − 1))^{8α} ≈ 8α/2^F |
| Updates | insert | insert | none (static rebuild) | insert, delete |

**Blocked Bloom sizing -** `blocked_params(ε)` searches c in steps of 0.05 bits, with the best k for each c, until the formula meets ε. Keys per block are Poisson-distributed, so crowded blocks dominate the FPR, and the blocked filter needs more bits than a standard one:

| Target ε | Standard Bloom c (k) | Blocked Bloom c (k) | Penalty | XOR (F) | Cuckoo (F, α = 0.95) | Lower bound log2(1/ε) |
|---|---|---|---|---|---|---|
| 5% | 6.24 (4) | 6.35 (4) | +0.11 (+1.8%) | 9.84 (8) | 8.42 (8) | 4.32 |
| 1% | 9.59 (7) | 9.90 (6) | +0.31 (+3.3%) | 9.84 (8) | 12.63 (12) | 6.64 |
| 0.1% | 14.38 (10) | 15.50 (9) | +1.12 (+7.8%) | 14.76 (12) | 16.84 (16) | 9.97 |

(Exact sizes as configured, n = 1M. XOR and cuckoo only offer F = 8/12/16, so each target uses the smallest F that meets it. At 5%, XOR is stuck at F = 8, which "wastes" bits; F = 5 would suffice.)

**XOR filter construction -** Peeling with a queue of slots that hold exactly one key, followed by assignment in reverse order. A stall leaves a 2-core, which is likely below ~1.22n slots and certain with duplicate keys. The build then retries with a new seed and counts the retry. The build is deterministic for a given seed (tested: identical fingerprint-array digest).

**Cuckoo filter -** Fingerprints are drawn from [1, 2^F − 1], with 0 meaning empty. The alternate bucket is `i ^ (hash(fp) & (m − 1))` for power-of-two tables. For other table sizes (used so that the space experiment can size the table to exactly 95% load), it is `(hash(fp) − i) mod m`, which is also an involution. Inserts evict a random lane for up to 500 kicks. If the chain fails, the homeless fingerprint goes to a one-entry **stash**, so no inserted key is ever lost, and the filter then refuses inserts until a delete frees space. A delete removes one copy of the fingerprint. The 12-bit width is real bit packing: 6-byte buckets read with one unaligned 8-byte load.

**Concurrency -** Read-only lookups only, on an immutable filter. Threads share nothing writable, and each thread's checksum sits in its own 64-byte slot.

## 4. Correctness validation

`bin\amf.exe --test` (log in `data/raw/tests.txt`) runs 46 checks. Any failure makes `build.ps1 -Test` and `run_all.ps1` stop:

- **No false negatives** for every inserted key: all 12 filter configurations, both cuckoo alternate-bucket forms. All experiment rows re-check this (`false_neg`, `fn_ok`, `pos_missing`).
- **FPR within a statistical bound of theory:** 2M independent negatives, |measured − theory| ≤ 5σ_binomial + 10% of theory (15% for cuckoo, whose formula uses average occupancy). The 10% slack covers filter-to-filter variance (the realized block loads), which the binomial σ doesn't include.
- **Blocked vs standard:** blocked Bloom FPR > standard Bloom FPR at 10 bits/key, and the sizing search needs more bits for 1%.
- **Cuckoo delete:** delete half the keys, then the other half are all present and the size is exact. The deleted keys are reported present only at about the FPR.
- **Cuckoo vs reference:** 300k random insert/delete/query operations on a small universe with many duplicates, against `std::unordered_multiset`. Every 1000 ops, every key in the reference must be found and the sizes must match (pow2 and non-pow2 tables, F = 8/12/16).
- **Cuckoo duplicates:** the same key is accepted exactly 9 times (2 buckets × 4 slots + stash), and all 9 copies can be deleted.
- **XOR:** same seed gives an identical filter and a different seed a different one. Capacity 1.0n fails after the retry limit with the retries counted. One duplicate key makes the build fail; dedup fixes it.
- **12-bit packed array:** random write/read round trip.

TODO(final run): quote the last line of `tests.txt` ("46 passed, 0 failed") and the summary.txt line "false negatives over all space rows: 0".

---

## 5. Results

### 5.1 Space vs accuracy (experiment 1)

**Setup -** n ∈ {1M, 5M, 10M}. Each configuration is built, all n keys are queried (false-negative check), and the FPR is measured on 10M independent negatives. Blocked and standard Bloom are swept over c = 6…20 bits/key, plus the three target-sized configurations. XOR and cuckoo use F = 8/12/16.

![Space vs FPR](plots/01_space_vs_fpr.png)

*Figure 1. Measured FPR vs measured bits per entry. Dashed: Bloom theory (best k); dotted: information-theoretic bound 2^−bpe. Hollow markers: XOR/cuckoo theory.*

![Space at target](plots/02_space_at_target.png)

*Figure 2. Bits per entry needed to meet each target FPR (n = 10M). Bar labels: the configuration used.*

- TODO(final run): For each filter, give measured vs theory FPR at n = 10M (`summary.txt [space]`), and state the largest relative deviation. Expected: all within a few percent, and blocked Bloom slightly above its formula (filter-to-filter variance).
- TODO(final run): Is the FPR independent of n (1M vs 10M)? Compare `space_summary.csv` across n.
- **Overhead over the lower bound -** At 1%, the bound is 6.64 bits. XOR uses 9.84 (1.48×, but its FPR is 0.39%, not 1%), blocked Bloom 9.90 (1.49×), standard Bloom 9.59 (1.44×), and cuckoo 12.63 (1.90×).
- **Analysis -** The cuckoo filter pays log2(2b) = 3 extra fingerprint bits because a negative is compared against 8 slots. That only pays off when ε is small enough that Bloom's 1.44 factor costs more than 3/α bits, i.e. below roughly 0.1%. With only 8/12/16-bit widths, XOR overshoots most targets. A 10-bit XOR would hit 0.1% at 12.3 bits, but costs another packing variant.
- TODO(final run): Build throughput (`build_mops`): XOR construction should be several times slower than Bloom inserts, since peeling makes two passes over random memory plus the stack. Quote both, and the XOR retries at 1M–10M (expected 0).

### 5.2 Lookup throughput and tail latency vs negative share (experiment 2)

**Setup -** n ∈ {1M, 5M, 10M}. Filters: bbloom-t1, sbloom-t1, xor8, xor12, xor16, cuckoo8, cuckoo12, cuckoo16. Negative share ∈ {0, 25, 50, 75, 90, 100}%. Throughput is batched (median of 5 trials). Latency is 512k individually timed lookups from the same shuffled stream.

![Lookup throughput](plots/03_lookup_throughput.png)

*Figure 3. Single-thread lookup throughput vs negative share.*

![Tail latency](plots/04_lookup_tail_latency.png)

*Figure 4. Top: p99 per-lookup latency vs negative share (dotted: empty timer). Bottom: p50/p95/p99/p99.9 at 50% negatives; black tick: 1/throughput.*

- TODO(final run): Rank the filters at n = 1M and n = 10M (`summary.txt [lookup]`). Check hypotheses 2 and 3, in particular whether XOR (3 lines) stays ahead of blocked Bloom (1 line) from DRAM.
- TODO(final run): Negative-share sensitivity. Expected: flat for bbloom/xor/cuckoo (branch-free), and a change for sbloom only. In the smoke run, sbloom got *slower* with more negatives in cache, because the early-exit position varies from key to key and is mispredicted. Confirm with Figure 3.
- TODO(final run): p50 vs 1/throughput at n = 10M. Per-query timing serializes lookups (no memory-level parallelism), so p50 ≈ one DRAM miss plus a TLB miss (~120–180 ns in the smoke run). Batched throughput overlaps several lookups in the 192-entry reorder buffer.
- TODO(final run): p99/p99.9 drivers. Expected to be similar for all filters at the same n (DRAM + page walk + interrupts), which would support hypothesis 5.
- **Analysis -** In cache, cost ≈ instructions. XOR is a hash, three independent loads and two XORs. Blocked Bloom generates k 9-bit indices (re-mixing every 7). Cuckoo computes a second hash for the alternate bucket. From DRAM, the number of lookups in flight is limited by the instruction window: a lookup of ~40 instructions lets only ~4–5 lookups overlap in the ROB. **Fewer instructions per lookup therefore means more misses in flight**, which can let XOR's three lines beat blocked Bloom's one. TODO(final run): confirm or refute with the 10M numbers and `10_counters` (L2 misses per lookup ≈ lines touched).

### 5.3 Dynamic filter: insert/delete vs load factor (experiment 3)

**Setup -** Power-of-two cuckoo tables with 2^18 buckets (1M slots, 4–8 MB) and 2^22 buckets (16M slots, 16–33 MB), F = 8/12/16, 500 max kicks. Keys are inserted in 5% load steps up to 90%, then 1% steps until the first failure. At every step the experiment measures insert throughput, evictions per insert (mean, p99, max), positive and negative lookup throughput, FPR, and the bucket occupancy histogram. Then it deletes a 1% sample of present keys (timed) and re-inserts them (timed). The max-load experiment fills tables of 256k / 4M / 32M slots until the first eviction failure, for 50 / 500 / 5000 max kicks, with power-of-two and non-power-of-two tables.

![Cuckoo vs load](plots/05_cuckoo_vs_load.png)

*Figure 5. Cuckoo filter vs load factor: insert and delete throughput, evictions per insert, negative-lookup throughput, fraction of full buckets, measured vs theoretical FPR.*

![Max load](plots/06_cuckoo_max_load.png)

*Figure 6. Load at the first insert failure vs the eviction limit.*

- TODO(final run): Insert throughput at 50% / 90% / 95% load and evictions per insert (`summary.txt [dynamic]`). Smoke values (noisy): ~45 → ~18 → ~4 M inserts/s, and 0.02 → 3 → 20 kicks per insert.
- TODO(final run): Delete throughput vs load. Expected flat: a delete is a lookup plus a store, with no evictions.
- TODO(final run): First failure load with 500 kicks (smoke: ≈ 0.96 at all widths), and gains from 5000 kicks (smoke: ≈ 0.976) at the price of more kicks per insert (`summary.txt [maxload]`).
- TODO(final run): Does the 8-bit fingerprint lower the maximum load in the largest (32M-slot) table? With F = 8 there are only 255 distinct alternate-bucket offsets. Compare f = 8 vs 16 at 8388608 buckets.
- **Analysis -** The fraction of full buckets (Figure 5) explains the evictions. A new key needs a kick only if both of its buckets are full, which happens with probability ≈ (fraction full)². That stays small until ~60% load and approaches 0.8 near 95%. Eviction chains are random walks through full buckets, and each step is a dependent cache miss in the large table. The measured FPR tracks 8α/2^F (Figure 5, bottom right), so **a lightly loaded cuckoo filter is more accurate than its nominal FPR**. A Bloom filter's FPR also grows with the number of keys, but its size can't adapt either.
- **Static vs dynamic -** The XOR filter has no load factor: it is built once at 1.23n slots, and below ~1.22n peeling fails (Figure 8, §5.5). It supports no inserts or deletes, and any change means a full rebuild at the build rate from §5.1. The cuckoo filter trades ~3 extra fingerprint bits, plus slack to stay below ~95% load, for O(1) inserts and deletes.

### 5.4 Thread scaling of read-only lookups (experiment 4)

**Setup -** n ∈ {1M, 10M}. Filters bbloom-t1, sbloom-t1, xor8 and cuckoo12, 50% negatives. Threads 1–12 use one per physical core (CCX0 first, then CCX1 and so on); 13–24 add the SMT siblings. Each thread has its own 1M-query slice (8 MB). Aggregate throughput = total lookups / (last finish − first start), median of 3 trials.

![Thread scaling](plots/07_thread_scaling.png)

*Figure 7. Aggregate lookups/s and speedup vs threads; the dashed line marks the start of SMT.*

- TODO(final run): Speedup at 12 threads and at 24 (`summary.txt [threads]`) for n = 1M vs 10M.
- TODO(final run): Does n = 1M scale near-linearly (filter replicated in each CCX's L3), and does n = 10M flatten? Compute the DRAM traffic: aggregate lookups/s × lines per lookup × 64 B. Compare it with the ~34 GB/s theoretical peak of quad-channel DDR4-2133; random 64 B lines achieve far less.
- TODO(final run): SMT gain (24 vs 12 threads) for DRAM-bound vs cache-bound filters (hypothesis 7).
- **Analysis -** No locks or shared writes, so scaling losses come from shared resources: the L3 (each CCX holds a separate copy of the hot lines), the Infinity Fabric between CCXs and dies, and DRAM channels. At 4 threads, compact placement first spans two CCXs, and at 7 threads it reaches the second die.

### 5.5 XOR construction (static build)

![XOR build](plots/08_xor_build.png)

*Figure 8. Peeling success within 11 attempts and attempts needed, vs capacity factor.*

- TODO(final run): The threshold between 1.22 and 1.23 (`summary.txt [xorbuild]`). In the smoke run, factor 1.20 always failed and 1.23 always succeeded on the first attempt. At 1.22, success dropped with n (n = 10k: 100%; 100k: 50%). The 3-hypergraph peeling threshold is ≈ 1.222, so at large n the transition is sharp, and the +32 slack matters only for small n.

## 6. Cache behavior and internals: cross-cutting analysis

- **Lines per lookup -** Blocked Bloom 1, cuckoo 2, XOR 3, standard Bloom up to k (positives) or ~2 (negatives). TODO(final run): compare with measured L2 misses per lookup (`10_counters`, `summary.txt [counters]`). For a 1M-key filter (1.2–2.1 MB), the filter is larger than L2 (512 KB) but fits in L3, so most lines are L2 misses served from L3. At 10M the filter is 12–25 MB, so most come from DRAM, plus L2 DTLB misses with 4 KB pages.
- **Instruction count vs misses -** See §5.2. This is why an "extra" cache line (XOR) need not cost throughput when lookups are independent, while it does cost latency when lookups are serialized.
- **Fingerprint packing -** xor12 and cuckoo12 read with an unaligned 32/64-bit load plus a shift. TODO(final run): cost of 12-bit vs 8/16-bit in cache (xor8/xor12/xor16 at n = 1M), and whether it disappears from DRAM.

## 7. Correctness pitfalls demonstrated with data (experiment 5)

![Pitfalls](plots/09_pitfalls.png)

*Figure 9. (a) Overlapping negative set; (b) deleting never-inserted keys from a cuckoo filter; (c) timer overhead and resolution.*

1. **Overlapping positive/negative sets inflate the FPR -** The "negatives" are drawn from an ID universe where 1% of IDs are members (realistic: random user IDs). Measured that way, blocked Bloom shows ~2.0% instead of ~1.0% and XOR8 ~1.4% instead of 0.39%: the 1% true members are all "false positives". TODO(final run): numbers from `[pitfalls] overlap`. Fix: negative keys disjoint by construction (§2).
2. **Deleting a never-inserted key corrupts a cuckoo filter -** For 1M bogus deletes at load 0.9, each one whose fingerprint matches (≈ the FPR) removes another key's fingerprint, and that key becomes a **false negative**. cuckoo8: ~2.7% of the inserted keys lost; cuckoo16: ~0.01%. TODO(final run): `[pitfalls] bad delete`. The tests therefore only delete keys known to be present (the reference multiset).
3. **Duplicates -** Cuckoo stores copies: one key fits 8 times plus the stash, then the filter is "full" for everyone. An XOR build with 0.1% duplicate keys never succeeds (duplicates cancel in the XOR and can never be peeled), so the build must deduplicate (`build(..., dedup=true)`).
4. **Hash quality with sequential keys -** With an identity hash (what libstdc++'s `std::hash<uint64_t>` is), random keys work perfectly, which hides the bug. Sequential keys 0..n−1 put every key in block 0 / bucket 0: blocked Bloom and cuckoo answer "yes" to everything (FPR = 1.0), cuckoo refuses 99.9999% of inserts, and XOR never peels. With `mix64`, sequential and random keys give the same FPR. TODO(final run): `[pitfalls] hash ...` lines.
5. **Timer artifacts -** The Zen+ TSC advances in steps of 35 ticks = **10 ns**, and an empty serialized RDTSC pair costs ~20 ns. Every latency percentile is therefore quantized to 10 ns and includes ~20 ns of overhead, comparable to an in-cache lookup (~4–10 ns batched). `QueryPerformanceCounter` (`std::chrono::steady_clock` on Windows) has **100 ns** resolution: an empty interval reads 0 at the median, and a lookup p50 reads 100 ns. TODO(final run): `[pitfalls] timer`. For this reason, in-cache latency is reported with the empty-timer line, and batch-of-16 values are given as well.

## 8. Bugs and measurement artifacts found during implementation

| # | What happened | How it was caught | Fix |
|---|---|---|---|
| 1 | **Blocked Bloom bit generation:** after 7 indices of 9 bits, the generator re-mixed the *shifted-out* word (1 bit left) instead of the saved state. For k > 7, bits 8..k were the same for every key, so bbloom-t0.1 (k = 9) had an FPR of 0.129% vs 0.0995% theory | the FPR-vs-theory test (13σ off) | re-mix from the saved state (`BitGen` in `bloom.h`) |
| 2 | **Folded timing loop:** with `__attribute__((noinline))`, GCC still proved the lookup loop pure and executed the "P passes over the same array" loop once. XOR8 "ran" at **0.25 ns per lookup** (one cycle) and xor16 appeared 3× faster than xor8 | the number was physically impossible (3 loads + a 64-bit mixer in 1 cycle) | `__attribute__((noipa))` + empty `asm` with a memory clobber |
| 3 | **Store-forwarding stall:** blocked Bloom first built a 512-bit mask in a stack array indexed by data-dependent words, then compared it with the block: ~51 cycles per in-cache lookup | in-cache lookup cost 4× XOR's | test the k bits directly against the block (14.6 → 9.3 ns in cache, smoke) |
| 4 | **Short dependent-branch lookup:** the cuckoo lookup returned early on a hit in bucket 1, which mispredicted for mixed positive/negative streams | profile of in-cache cost | branch-free: always test both buckets (12.3 → ~7 ns in cache, smoke) |
| 5 | **"Full" flag read too late:** the load-sweep row recorded `full` after the delete/reinsert phase, which moves the stashed fingerprint back into the table, so most failures were not flagged | the summary reported a first-failure load for only 1 of 3 widths | flag = eviction failures during that step's inserts |
| 6 | **Busy machine:** smoke runs happened while other benchmarks and a game were running; the start clock read 0.64 GHz once, and some insert steps showed multi-ms stalls | env.txt clock and spikes in Figure 5 | `run_all.ps1` warns if the start clock is low; the final run is on an idle machine; medians over 3 runs |

## 9. Negative and failure cases

1. **The cuckoo filter is not space-efficient at moderate FPR -** At 1% it needs 12-bit fingerprints (12.63 bits/entry), 28% more than blocked Bloom (9.90) or XOR (9.84). Its advantage (deletes) costs space, not just code.
2. **Blocked Bloom's single cache line doesn't help when the filter is in cache -** TODO(final run): at n = 1M (L3-resident), compare bbloom-t1 with xor8. If XOR, which touches three lines, is faster, the "one line per lookup" design only pays off when misses dominate (n = 10M).
3. **Per-query latency misrepresents throughput -** A serialized, timed lookup at n = 10M takes ~120–180 ns at p50 (smoke), yet batched lookups complete every ~10–60 ns. Reporting "latency" from per-query timing would understate the filter's real capacity by several times, and in cache the timer (20 ns, 10 ns granularity) is larger than the lookup itself.
4. **More kicks give little load -** Going from 500 to 5000 max kicks raised the max load only from ~96% to ~97.6% (smoke), at roughly 3× the evictions per insert.

## 10. Limitations

- **One machine, one compiler, Windows -** 4 KB pages only (no large pages), so TLB misses are part of every DRAM-resident lookup.
- **No software prefetching or batched lookups -** These are known to raise DRAM-bound throughput a lot, and were not implemented.
- **Concurrency is read-only -** No concurrent inserts or deletes.
- **No quotient filter -** It was optional, and I didn't implement it.
- **Hardware counters are optional and aggregate -** uProf PCM counts the whole core for the window, which includes the loop overhead (and DTLB walks).
- **Fixed per-lookup timer -** The ~20 ns RDTSC overhead is reported, not subtracted, because subtracting a 10 ns-quantized constant from 10 ns-quantized samples does not give better information.

## 11. AI-use note

**Tool -** Claude Code (Anthropic's AI coding assistant).

**What it generated:**
- all C++ code (`src/`): the four filters, the experiment driver and the correctness tests;
- the PowerShell scripts (`build.ps1`, `run_all.ps1`, `run_counters.ps1`; the uProf event file is reused from my project 2);
- `plots/make_plots.py`, the README, and this report draft with `TODO(final run)` placeholders.

It also ran short smoke tests on a busy machine to check that the pipeline works. Those numbers were not used for conclusions.

**What I did and decided:**
- TODO(student): approach and design decisions, e.g. XOR + cuckoo as the static/dynamic pair, 8/12/16-bit widths, read-only concurrency;
- ran the full data collection on an idle machine;
- interpreted the results and wrote the final analysis.

**AI mistakes and wrong turns:** the bugs and artifacts in §8 (#1–#5) were introduced in the AI-generated code and caught by the tests or by sanity checks of the numbers.

**What I validated independently:** TODO(student). Suggested checks:
- re-derive the bits-per-entry table in §3 by hand;
- read the XOR peeling code and the cuckoo delete/stash logic;
- confirm the "46 passed" log;
- spot-check one FPR and one throughput number in `data/raw` against `summary.txt`;
- confirm the topology output in `env.txt`.

## 12. Reproducibility

```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1 -Test     # bin\amf.exe + 46 correctness checks
powershell -ExecutionPolicy Bypass -File .\run_all.ps1         # all experiments -> data\raw\ (~30 min)
python plots\make_plots.py                                     # data\processed\, plots\, summary.txt
```

Raw data is in `data/raw/` (with `env.txt`), and per-configuration medians are in `data/processed/*_summary.csv`. Every number quoted in this report is in `data/processed/summary.txt`.

## 13. Conclusions

TODO(final run): 3–4 conclusions tying bits per entry, FPR, lines per lookup and instruction count to the measured throughput and tail latency, and the static-vs-dynamic trade-off (XOR: smallest and fastest, but frozen; cuckoo: deletes and adaptive FPR, but +3 bits and an eviction cliff near 95% load).
