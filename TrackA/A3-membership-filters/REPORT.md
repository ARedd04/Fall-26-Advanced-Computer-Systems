# Project A3 Report: Approximate Membership Filters

ECSE 4320/6320 Advanced Computer Systems, Track A · Fall 2026

## Summary

I implemented a blocked Bloom filter (the baseline), a static 3-wise XOR filter and a dynamic 4-way cuckoo filter with 8/12/16-bit fingerprints, plus a standard Bloom filter as a reference. I measured them with 1M, 5M and 10M 64-bit keys on an AMD Threadripper 2920X (Zen+).

- **Space vs accuracy -** At a 1% target, the XOR filter (8-bit, 9.84 bits/entry, FPR 0.39%) and the blocked Bloom filter (9.90 bits/entry) need about the same space. The cuckoo filter needs 12-bit fingerprints (12.63 bits/entry at 95% load), because a lookup compares against up to 8 slots. Measured FPRs at n = 10M: blocked Bloom 1.004%, XOR8 0.392%, cuckoo12 0.187%. Every configuration is within 3.2% of theory.
- **Blocked Bloom costs space -** Restricting each key to one 512-bit block costs +0.12 / +0.31 / +1.12 bits per entry at 5% / 1% / 0.1% FPR compared with a standard Bloom filter (theory). In exchange, a lookup touches one cache line instead of up to k.
- **Lookup throughput -** Whether the filter fits in the 8 MB L3 of one CCX matters more than its type. From DRAM, XOR8 beats blocked Bloom (33.5 vs 22.7 M lookups/s) even though it touches 3 cache lines to Bloom's 1. It runs ~40 instructions per lookup against ~141, so more lookups are in flight at once.
- **Dynamic behavior -** Cuckoo evictions per insert follow the same curve for every fingerprint width and table size. From 50% to 95% load, insert throughput falls ~11× in cache and ~27× in DRAM, while deletes drop only ~15%. With 500 max kicks, the first insert failure comes at 0.958–0.963 load.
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

### 1.1 My predictions (written before viewing the final data)

1. **Space vs accuracy -** XOR should be the smallest filter (≈ 1.23 bits per fingerprint bit), then cuckoo, then blocked Bloom, which pays a premium over an ideal Bloom filter (≈ 1.44·log2(1/ε)) that grows at low FPR. I expect blocked Bloom to need ~10.5–11.5 bits/entry at 1% and ~17–20 at 0.1%. Cuckoo should beat Bloom only below a few percent FPR. With ~10M independent negatives, measured FPRs should match theory within a few percent. Fixed fingerprint widths only reach certain FPRs (e.g. 8-bit cuckoo lands near 3%, never 1%), so the achieved FPR should be reported next to each target. (I also made predictions for a quotient filter, but it was not implemented; see §10.)
2. **Lookups -** The filter's size relative to the cache sets the speed: on the order of 50–150 M lookups/s per thread when the filter fits in L3 (n = 1M), and 10–30 M/s once it spills to DRAM (n = 10M). Blocked Bloom touches 1 cache line, cuckoo 2 and XOR 3. Cuckoo and XOR overlap their loads, so from DRAM they should be only ~1.3–2× slower than Bloom. The negative share should matter little: XOR unaffected, cuckoo negatives somewhat slower in cache, and for branchy code a 50/50 mix could be the worst case because of mispredictions.
3. **Tail latency -** From DRAM, p50 around 100 ns and p99 a few hundred ns, with TLB misses driving the tail (so huge pages would help). The per-operation timer overhead (~10–20 ns) is comparable to an in-cache lookup, so timing batches of operations is more trustworthy.
4. **Inserts/deletes vs load -** Cuckoo inserts stay fast until roughly 85% load, then evictions grow steeply, and inserts start failing around 95–97%. A delete should cost about the same as a lookup. The XOR build should cost on the order of 100–300 ns/key, with occasional construction failures that need a retry (counted).
5. **Thread scaling (read-only) -** ~10–11× at 12 threads in cache, and ~7–10× from DRAM, where the limit is memory latency rather than bandwidth. SMT should help DRAM-bound lookups by +20–50%. Placement across the two dies matters, so threads should be pinned.
6. **Pitfalls I expect -** correlated double hashing pushing the FPR above theory; negatives that overlap the key set inflating the FPR; deleting never-inserted keys (or inserting too many copies of one key) breaking a cuckoo filter; the compiler deleting lookups whose results are unused; and queries in insertion order warming the cache and inflating throughput.

### 1.2 Design-stage hypotheses (drafted with the AI assistant)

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
| Power plan / hypervisor | Ultimate Performance; hypervisor not present (`data/raw/env.txt`) |
| Measured clock | 4.28 GHz at start, 4.26 GHz at end (dependent-add calibration on CPU 2); full run 22.2 min |
| TSC | 3.4934 ticks/ns (P0 3.5 GHz, invariant); advances in steps of 35 ticks = 10 ns |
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

Final run: `tests.txt` ends with "46 passed, 0 failed (1.2 s)". `summary.txt` reports 0 false negatives over all space rows, 0 lookup rows with a missed positive, and 0 delete failures or missing positives in the dynamic sweep.

---

## 5. Results

### 5.1 Space vs accuracy (experiment 1)

**Setup -** n ∈ {1M, 5M, 10M}. Each configuration is built, all n keys are queried (false-negative check), and the FPR is measured on 10M independent negatives. Blocked and standard Bloom are swept over c = 6…20 bits/key, plus the three target-sized configurations. XOR and cuckoo use F = 8/12/16.

![Space vs FPR](plots/01_space_vs_fpr.png)

*Figure 1. Measured FPR vs measured bits per entry. Dashed: Bloom theory (best k); dotted: information-theoretic bound 2^−bpe. Hollow markers: XOR/cuckoo theory.*

![Space at target](plots/02_space_at_target.png)

*Figure 2. Bits per entry needed to meet each target FPR (n = 10M). Bar labels: the configuration used.*

- **Measured vs theory (n = 10M) -** blocked Bloom 1% 1.0043% vs 0.9983% (+0.6%); standard Bloom 1% 1.0032% vs 1.0039% (−0.1%); XOR8 0.3924% vs 0.3906% (+0.5%); XOR12 0.0246% vs 0.0244% (+1.0%); cuckoo8 2.936% vs 2.942% (−0.2%); cuckoo12 0.1868% vs 0.1854% (+0.7%); cuckoo16 0.0120% vs 0.0116% (+3.2%). The largest deviation, cuckoo16's +3.2%, is ~1.2σ (1200 hits vs 1160 expected). Blocked Bloom is slightly above its formula at every target configuration (+0.5 to +0.8%).
- **Blocked vs standard Bloom -** Blocking costs only +1.8 / +3.3 / +7.8% more bits per entry at 5 / 1 / 0.1% FPR.
- **XOR vs Bloom at equal bits -** XOR's advantage grows with bits per entry. Its FPR is ~2–2.5× lower near 10 bits/entry, 3.4× (vs standard) to 5.6× (vs blocked) lower near 15, and ~4–13× lower near 20 (interpolated from the c = 10/12/16/20 sweep).
- **Cuckoo vs Bloom -** Cuckoo wins only at 12–16-bit fingerprints: cuckoo12 is 1.2–1.7× better than Bloom at the same bits per entry, while cuckoo8 loses.
- **Blocked Bloom above theory at k = 11 -** The c = 20 configuration (k = 11) measures +4.2 / +5.5 / +6.7% above theory (10M / 1M / 5M), against +1–2% at k = 10. The formula assumes the k probed bits are distinct, but `BitGen` draws 9-bit indices with replacement. A repeated index means fewer distinct bits are tested, and the chance of a repeat grows with k.
- **FPR does not depend on n -** At n = 1M the deviations are similar: blocked Bloom 1% +1.0%, XOR8 −0.2%, cuckoo12 −0.8%.
- **Overhead over the lower bound -** At 1%, the bound is 6.64 bits. XOR uses 9.84 (1.48×, but its FPR is 0.39%, not 1%), blocked Bloom 9.90 (1.49×), standard Bloom 9.59 (1.44×), and cuckoo 12.63 (1.90×).
- **Analysis -** The cuckoo filter pays log2(2b) = 3 extra fingerprint bits because a negative is compared against 8 slots. That only pays off when ε is small enough that Bloom's 1.44 factor costs more than 3/α bits, i.e. below roughly 0.1%. With only 8/12/16-bit widths, XOR overshoots most targets. A 10-bit XOR would hit 0.1% at 12.3 bits, but costs another packing variant.
- **Build throughput -** At n = 1M: XOR8 8.1 M keys/s, blocked Bloom 77.8, standard Bloom 70.4, cuckoo8 32.3, so XOR is ~10× slower than Bloom inserts. At n = 10M: XOR8 5.0, blocked Bloom 21.2, standard Bloom 12.3, cuckoo12 7.9. XOR builds needed 0 retries at every n, and no Bloom or cuckoo configuration had an insert failure.

### 5.2 Lookup throughput and tail latency vs negative share (experiment 2)

**Setup -** n ∈ {1M, 5M, 10M}. Filters: bbloom-t1, sbloom-t1, xor8, xor12, xor16, cuckoo8, cuckoo12, cuckoo16. Negative share ∈ {0, 25, 50, 75, 90, 100}%. Throughput is batched (median of 5 trials). Latency is 512k individually timed lookups from the same shuffled stream.

![Lookup throughput](plots/03_lookup_throughput.png)

*Figure 3. Single-thread lookup throughput vs negative share.*

![Tail latency](plots/04_lookup_tail_latency.png)

*Figure 4. Top: p99 per-lookup latency vs negative share (dotted: empty timer). Bottom: p50/p95/p99/p99.9 at 50% negatives; black tick: 1/throughput.*

- **Fit in L3, not filter type, sets the speed -** At n = 5M, the filters under 8 MB (the L3 of one CCX) run at 55–231 M lookups/s. cuckoo12, at 7.9 MB right at the edge, is the slowest of them. The ones over it (xor12, xor16, cuckoo16) drop to ~30. At n = 10M, the L3 hit fraction is roughly 8 MB / filter size: xor8 63% (12.3 MB), xor16 31% (24.6 MB). cuckoo12 is lower than this predicts (43% vs 51%).
- **XOR beats blocked Bloom from DRAM -** At n = 10M, blocked Bloom (1 line per lookup) does 22.7 M/s and XOR8 (3 lines) 33.5. Blocked Bloom runs ~141 instructions per lookup and XOR8 ~40 (ns/lookup × clock × IPC from the counters), so the 192-entry ROB holds ~1.4 Bloom lookups at once against ~5 XOR lookups. From DRAM, the number of lookups in flight sets throughput, not the lines each one touches. This refutes design-stage hypothesis 3. (The ROB is only one limit; the load queue and miss buffers also cap misses in flight.)
- **Negative share -** No effect on the branch-free filters (flat within 3%). sbloom slows down with more negatives in cache (worst at 90%: 56.0 vs 88.6 M/s at 0%), because the early-exit position is mispredicted. In DRAM it speeds up (12.9 → 21.8 M/s from 0% to 100%), because an early exit skips cache misses.
- **p50 vs 1/throughput (n = 10M, 50% negatives) -** Timed p50 is 110–170 ns for every filter except blocked Bloom (40 ns, an L3 hit: ~61% of its lines still come from L3), while batched lookups complete every 29.8–61.3 ns. Mean timed latency / batched ns per query: xor8 129 / 29.8 = 4.3×, cuckoo12 136 / 46.8 = 2.9×, sbloom 138 / 61.3 = 2.2×, blocked Bloom 91 / 43.9 = 2.1×.
- **Tail -** At n = 10M, p99.9 is ~511 ns (501–521) for every filter, so it reflects the machine's memory rather than the filters. At n = 1M it is 50–117 ns.
- **Analysis -** In cache, cost ≈ instructions. XOR is a hash, three independent loads and two XORs. Blocked Bloom generates k 9-bit indices (re-mixing every 7). Cuckoo computes a second hash for the alternate bucket. From DRAM, the number of lookups in flight is limited by the instruction window: a lookup of ~40 instructions lets only ~4–5 lookups overlap in the ROB. **Fewer instructions per lookup therefore means more misses in flight**, which can let XOR's three lines beat blocked Bloom's one. The 10M numbers confirm this (see above).

*Plot note (Figure 3): the 10M panel would read better on a log y-axis.*

### 5.3 Dynamic filter: insert/delete vs load factor (experiment 3)

**Setup -** Power-of-two cuckoo tables with 2^18 buckets (1M slots, 4–8 MB) and 2^22 buckets (16M slots, 16–33 MB), F = 8/12/16, 500 max kicks. Keys are inserted in 5% load steps up to 90%, then 1% steps until the first failure. At every step the experiment measures insert throughput, evictions per insert (mean, p99, max), positive and negative lookup throughput, FPR, and the bucket occupancy histogram. Then it deletes a 1% sample of present keys (timed) and re-inserts them (timed). The max-load experiment fills tables of 256k / 4M / 32M slots until the first eviction failure, for 50 / 500 / 5000 max kicks, with power-of-two and non-power-of-two tables.

![Cuckoo vs load](plots/05_cuckoo_vs_load.png)

*Figure 5. Cuckoo filter vs load factor: insert and delete throughput, evictions per insert, negative-lookup throughput, fraction of full buckets, measured vs theoretical FPR.*

![Max load](plots/06_cuckoo_max_load.png)

*Figure 6. Load at the first insert failure vs the eviction limit.*

- **Evictions -** The eviction curve is the same for every fingerprint width and table size (19.3–20.1 kicks per insert at 95% load).
- **Inserts and deletes -** From 50% to 95% load, insert throughput falls ~11–12× in cache (1M slots) and ~26–28× in DRAM (16M slots). Deletes drop only ~15% (69 → 59 M/s). The first insert failure comes at 0.958–0.963 load.
- **Max load -** 50, 500 and 5000 max kicks reach about 0.86, 0.96 and 0.976 load. With 50 kicks the result depends on table size (0.88 at 256k slots, 0.85 at 32M). Fingerprint width has no effect, even 8-bit at 32M slots.

*Plot notes (Figure 5):*
- *The final point of each curve should be dropped. In the failing step most inserts are refused, and a refused insert returns quickly (256k buckets, 8-bit: 2.5 → 42.8 M/s with 10,108 of 10,486 refused).*
- *The delete spikes appear at the same loads for every width, because every width deletes the same contiguous slice of keys (same RNG seed, `bench.cpp:281-285`), and each delete window is only ~10k deletes (~0.17 ms). Randomly sampled, larger delete sets would fix this.*
- *Positive lookups slow down with load in the 1M-slot table (165 → ~125 M/s) because the set of buckets touched grows with the number of present keys, not because of the filter. In the 16M-slot table they are flat (~26 M/s), since lookups go to DRAM even at low load.*
- **Analysis -** The fraction of full buckets (Figure 5) explains the evictions. A new key needs a kick only if both of its buckets are full, which happens with probability ≈ (fraction full)². That stays small until ~60% load and approaches 0.8 near 95%. Eviction chains are random walks through full buckets, and each step is a dependent cache miss in the large table. The measured FPR tracks 8α/2^F (Figure 5, bottom right), so **a lightly loaded cuckoo filter is more accurate than its nominal FPR**. A Bloom filter's FPR also grows with the number of keys, but its size can't adapt either.
- **Static vs dynamic -** The XOR filter has no load factor: it is built once at 1.23n slots, and below ~1.22n peeling fails (Figure 8, §5.5). It supports no inserts or deletes, and any change means a full rebuild at the build rate from §5.1. The cuckoo filter trades ~3 extra fingerprint bits, plus slack to stay below ~95% load, for O(1) inserts and deletes.

### 5.4 Thread scaling of read-only lookups (experiment 4)

**Setup -** n ∈ {1M, 10M}. Filters bbloom-t1, sbloom-t1, xor8 and cuckoo12, 50% negatives. Threads 1–12 use one per physical core (CCX0 first, then CCX1 and so on); 13–24 add the SMT siblings. Each thread has its own 1M-query slice (8 MB). Aggregate throughput = total lookups / (last finish − first start), median of 3 trials.

![Thread scaling](plots/07_thread_scaling.png)

*Figure 7. Aggregate lookups/s and speedup vs threads; the dashed line marks the start of SMT.*

- **Scaling -** ~10–11× at 12 threads (n = 1M: 10.2–11.4×; n = 10M: 9.9–10.3×).
- **SMT -** SMT helps blocked Bloom in DRAM by +43%, but xor8 and sbloom by 0% and cuckoo12 by +3%. sbloom also has few misses in flight per thread, so per-thread miss limits can't explain its 0%. A shared limit fits better. Using DRAM lines per lookup from the counters, xor8 and sbloom move ~30 GB/s of random lines at 12 threads, cuckoo12 ~26, and blocked Bloom only ~7. Blocked Bloom is therefore the one filter with bandwidth left for SMT to use. For reference, the theoretical peak of 4 × DDR4-2133 is 68.3 GB/s.
- **Dip at 16 threads -** This is an artifact of how the work is split. Threads fill all 12 physical cores first, so at 16 threads 4 cores run two threads each, and the other 8 cores finish early and sit idle. Each thread has a fixed slice and throughput is total / last finish, so the slowest (SMT-paired) threads set the result: ≈ 16 × the per-thread rate at 24 threads. For xor8 at 1M that predicts 1897 M/s (2063 measured), and at 20 threads 2371 (2496 measured). Blocked Bloom at 10M doesn't dip (223 → 235) and sbloom at 1M is flat (760 → 757), because SMT costs them little per thread.
- **Analysis -** No locks or shared writes, so scaling losses come from shared resources: the L3 (each CCX holds a separate copy of the hot lines), the Infinity Fabric between CCXs and dies, and DRAM channels. At 4 threads, compact placement first spans two CCXs, and at 7 threads it reaches the second die.

### 5.5 XOR construction (static build)

![XOR build](plots/08_xor_build.png)

*Figure 8. Peeling success within 11 attempts and attempts needed, vs capacity factor.*

- **Threshold -** The size threshold is sharp between 1.22 and 1.23 times the key count, as peeling theory predicts (≈ 1.222).
- **Cost of failure -** A failed build (all 11 attempts) costs ~6–7× a successful one (n = 1M: 873 vs 122 ms). A single failed attempt is cheaper than a successful build (~79 vs 122 ms), because peeling stops at the stall and never runs the assignment pass.

*Plot note (Figure 8): the "7 attempts" point at n = 1M, factor 1.22 rests on 1 successful build out of 15.*

## 6. Cache behavior and internals: cross-cutting analysis

- **Lines per lookup -** Blocked Bloom 1, cuckoo 2, XOR 3, standard Bloom up to k (positives) or ~2 (negatives). Measured L2 misses per lookup at n = 10M: blocked Bloom 1.26, xor8 3.78, xor16 3.91, cuckoo12 3.21, sbloom 8.06. The streaming query array adds ~0.125 lines/query, so blocked Bloom and XOR match the model. Cuckoo12 and sbloom are above it (see the Figure 10 note). At n = 1M the counts are lower (blocked Bloom 0.84, xor8 2.33, cuckoo12 2.17), because part of each 1.2–2.5 MB filter stays in the 512 KB L2. For a 1M-key filter (1.2–2.1 MB), the filter is larger than L2 (512 KB) but fits in L3, so most lines are L2 misses served from L3. At 10M the filter is 12–25 MB, so most come from DRAM.
- **TLB -** There are essentially no L2 DTLB misses, even at 10M with 4 KB pages. Zen's PTE coalescing likely gives the L2 DTLB ~24 MB of reach. That fits xor16 (24.6 MB, just over it) being the only filter with measurable misses (0.055 per lookup).

*Plot note (Figure 10): cuckoo12 at 10M shows more L2 misses (3.21) than L1 refills (2.93). The L2 event probably also counts prefetch requests; this is not confirmed.*
- **Instruction count vs misses -** See §5.2. This is why an "extra" cache line (XOR) need not cost throughput when lookups are independent, while it does cost latency when lookups are serialized.
- **Fingerprint packing -** xor12 and cuckoo12 read with an unaligned 32/64-bit load plus a shift. In cache this costs ~35% for XOR (xor12 vs xor8) and 8–12% for cuckoo (cuckoo12 vs cuckoo16/cuckoo8).

## 7. Correctness pitfalls demonstrated with data (experiment 5)

![Pitfalls](plots/09_pitfalls.png)

*Figure 9. (a) Overlapping negative set; (b) deleting never-inserted keys from a cuckoo filter; (c) timer overhead and resolution.*

1. **Overlapping positive/negative sets inflate the FPR -** The "negatives" are drawn from an ID universe where 1% of IDs are members (realistic: random user IDs). Measured that way, blocked Bloom shows 1.99% instead of 1.01% (2×), and XOR8 1.39% instead of 0.39% (3.6×): the 1% true members are all "false positives". Fix: negative keys disjoint by construction (§2).
2. **Deleting a never-inserted key corrupts a cuckoo filter -** For 1M bogus deletes at load 0.9, each one whose fingerprint matches (≈ the FPR) removes another key's fingerprint, and that key becomes a **false negative**. cuckoo8: 2.7% of the inserted keys lost; cuckoo16: 0.01%. The tests therefore only delete keys known to be present (the reference multiset).
3. **Duplicates -** Cuckoo stores copies: one key fits 8 times plus the stash, then the filter is "full" for everyone. An XOR build with 0.1% duplicate keys never succeeds (duplicates cancel in the XOR and can never be peeled), so the build must deduplicate (`build(..., dedup=true)`).
4. **Hash quality with sequential keys -** With an identity hash (what libstdc++'s `std::hash<uint64_t>` is), random keys work perfectly, which hides the bug. Sequential keys 0..n−1 put every key in block 0 / bucket 0: blocked Bloom and cuckoo answer "yes" to everything (FPR = 1.0), cuckoo refuses 99.9999% of inserts, and XOR never peels. With `mix64`, sequential and random keys give the same FPR. The final run confirms that the identity hash on sequential keys breaks all three filters.
5. **Timer artifacts -** The Zen+ TSC advances in steps of 35 ticks = **10 ns**, and an empty serialized RDTSC pair costs ~20 ns. Every latency percentile is therefore quantized to 10 ns and includes ~20 ns of overhead, comparable to an in-cache lookup (~4–10 ns batched). `QueryPerformanceCounter` (`std::chrono::steady_clock` on Windows) has **100 ns** resolution: an empty interval reads 0 at the median, and a lookup p50 reads 100 ns. Final run: TSC median step 35 ticks = 10.0 ns; empty RDTSC pair p50 20.0 ns. On the same lookups, RDTSC gives p50 40.1 ns, while QPC gives 100.0 ns from only 23 distinct values. The batched cost is 43.6 ns/query. For this reason, in-cache latency is reported with the empty-timer line, and batch-of-16 values are given as well.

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
2. **Blocked Bloom's single cache line doesn't help, in cache or from DRAM -** XOR8, which touches three lines, beats blocked Bloom at both 1M and 10M (33.5 vs 22.7 M/s from DRAM). The "one line per lookup" design costs ~141 instructions per lookup, which limits the misses it can keep in flight (§5.2).
3. **Per-query latency misrepresents throughput -** A serialized, timed lookup at n = 10M takes 110–170 ns at p50 for most filters, yet batched lookups complete every 30–61 ns. Reporting "latency" from per-query timing would understate xor8's real capacity by 4.3× (mean vs batched), and in cache the timer (20 ns, 10 ns granularity) is larger than the lookup itself.
4. **More kicks give little load -** Going from 500 to 5000 max kicks raised the max load only from ~0.96 to ~0.976, at roughly 3× the evictions per insert.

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

1. **Bits per entry decide whether the filter fits in L3, and that matters more for speed than the filter's design.** Measured FPR matched theory within ~3% for every target configuration at every n, so bits per entry is a reliable design input. In practice it sets the filter's size against the 8 MB L3 of one CCX. At 5M keys, filters under 8 MB ran at 55–231 Mops/s (xor8 6.2 MB, cuckoo8 5.3 MB, the Blooms ~6 MB, with cuckoo12 at 7.9 MB right at the edge). Filters over it fell to ~30 Mops/s (xor12 9.2 MB, cuckoo16 10.5 MB). At 10M keys every filter spilled past L3, and the L3 hit fraction followed roughly 8 MB / filter size. A few extra bits per key spent to lower the FPR can cost 5–8× in throughput if they push the filter past a cache boundary.
2. **From DRAM, instructions per lookup decide single-thread throughput, not cache lines per lookup.** Blocked Bloom touches one line per query yet ran 1.5× slower than XOR8, which touches three (22.7 vs 33.5 Mops/s). At ~141 instructions per lookup, the 192-entry ROB overlaps only ~1.4 Bloom lookups, against ~5 for XOR8 (~40 instructions). With many threads, a second limit appears: shared DRAM bandwidth. XOR8 and sbloom reach ~30 GB/s of random-line traffic at 12 threads and gain 0% from SMT. Blocked Bloom uses only ~7 GB/s and gains +43%. The tail belongs to the machine, not the filter: p99.9 is ~511 ns for every filter at 10M, and L2 DTLB misses are essentially zero.
3. **XOR is the best static filter: the smallest and fastest, but it can't change after it's built.** At equal bits per entry its FPR is ~2–2.5× below Bloom's near 10 bits/entry, and the gap widens at more bits. It has the highest throughput both in cache (257 Mops/s) and from DRAM, and its FPR is fixed at 2⁻ᶠ regardless of set size. The costs:
   - building is ~4–10× slower than blocked Bloom inserts;
   - construction fails below ~1.22× capacity, and a failed build (11 attempts) costs ~6–7× a successful one;
   - duplicate keys must be removed first;
   - any change to the set means a full rebuild.
4. **Cuckoo buys inserts and deletes with ~3 extra bits per key and an insertion cliff near 95% load.** At ~1% FPR it needs 12.63 bits/entry (cuckoo12) against 9.84 for xor8. It beats Bloom only with 12–16-bit fingerprints (≈ 0.2% FPR and below), and never beats XOR. Its FPR grows with load (≈ 8α/2ᶠ), so a lightly loaded table filters better than its target. Deletes stay nearly flat with load (−15%). Inserts are the weak point:
   - evictions per insert rise from 0.02 at 50% load to 20 at 95%, on the same curve for every width and table size;
   - insert throughput falls ~11× in cache and ~27× in DRAM over that range;
   - the first insert failure arrives at ~0.96 load.

   Deletes also need care: deleting never-inserted keys silently removed 2.7% of cuckoo8's real keys.

**Practical rule -** Use XOR when the set is fixed. Use cuckoo when the set changes, sized for at most ~90% load with 12-bit or wider fingerprints. Use blocked Bloom when inserts must be cheap and deletes aren't needed.
