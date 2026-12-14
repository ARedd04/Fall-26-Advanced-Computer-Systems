# Project A1 Report: Thread Placement, Large Pages, and How They Interact

ECSE 4320/6320 Advanced Computer Systems · Track A · Fall 2026

> All numbers come from the final measurement run (`data/raw/`, processed into `data/processed/summary.txt` and the figures). The development smoke data in `data/smoke/` (1 run, busy machine) is **not** used for any claim here.

## Summary

I studied two mechanisms on an AMD Threadripper 2920X (Zen+) under Windows 10, then one interaction between them.

- **Mechanism 1, thread placement:** a victim thread (pointer chase or streaming read) runs next to an aggressor thread pinned to the same logical CPU, the SMT sibling, another core of the same CCX, another CCX, the other die, or left to the Windows scheduler.
- **Mechanism 2, large pages:** random pointer chases from 1 MB to 4 GB on 4 KB vs 2 MB pages.
- **Interaction:** whether a TLB-hungry thread on the SMT sibling, which shares the core's TLBs and page walkers, changes what large pages are worth to the victim.

- **SMT vs. other placements (Fig. 2–3):** An SMT sibling barely slows a latency-bound victim (≤1.10×) but slows a bandwidth-bound victim 1.4–3.1× at 256 KB–4 MB (256 KB with a DRAM-stream sibling: 113 → 36.7 GB/s). The worst latency hit comes from sharing the L3, not the core: a same-CCX aggressor slows a 4 MB chase **10.8×** (L3 sweep) to **15.0×** (DRAM stream). Moving the aggressor to another CCX or die brings that back to ≤1.02×. The SMT sibling's small effect on latency hides how one-sided the sharing is: the sibling aggressor itself drops up to ~250× (L3 sweep: 1345 → 5.5 M lines/s next to the 256 MB chase).
- **Large-page speedup (Fig. 4):** With every line touched, 2M pages give ≤1.14× up to 4 MB and only reach 1.65× at 512 MB. With one line per 4 KB page, they give 1.3–1.9× at every other span and **peak at 2.85× at 128 MB** (24.4 vs. 8.6 ns). That peak is exactly the reach of the 2M L1 DTLB (64 entries × 2 MB). The speedup then settles at 1.72× (1 GB) and 1.87× (4 GB).
- **Interaction (Fig. 5):** At 16 MB, a TLB-thrashing SMT sibling raises the large-page benefit by **+1.77 ns** [0.80, 2.66] (range over runs), from 1.68 to 3.43 ns. The same aggressor on another core in the CCX changes it by only +0.02 ns. At 128 MB a second channel appears, through the shared L3: a TLB-thrashing core in the same CCX adds **+4.70 ns** [1.16, 31.8], and the 4K victim's DRAM refills rise about five-fold (0.041 → 0.211 per hop). At 1 GB the interaction is **+5.97 ns** [1.09, 18.1] for the SMT sibling and **+8.33 ns** [3.74, 13.7] for a same-CCX core, both small next to the 85.6 ns baseline benefit.
- **Flawed vs. corrected "speedup" (Fig. 6):** Timing the first touch of each page reports a 2M speedup of **123× (64 MB) and 91× (1 GB)**, because every 4K access takes a ~1 µs page fault (1.002 faults per access). After pre-touching the buffer and confirming 0 faults in the timed window, the corrected design reports **2.8× and 4.8×**. That is a throughput speedup, because the pitfall kernel's accesses are independent. The latency speedup at those spans is 1.84× and 1.72× (Fig. 4, §7).

## Rubric map

| Rubric category (points) | Where |
|---|---|
| Technical depth (25) | §3 and §4 (mechanism design, hardware reasoning), §5 (interaction), §6 (counters) |
| Experimental rigor (25) | §2 (environment, controls, contamination guard), §2.3 (sanity checks), README |
| Analysis / insight (30) | §3.6, §4.6, §5.4, §6, §8 (negative case) |
| AI use / reproducibility (10) | §7 (AI-resilience checkpoint), §10 (AI-use note), §11 (reproduction), raw + processed data |
| Clarity (10) | figures 1-7, tables, summary.txt |

---

## 1. Hypotheses (written before the measurement run)

0. **Topology check (c2c):** One-way cache-line transfer latency should form four tiers that match the hardware hierarchy: SMT sibling (line stays in the core's own L1/L2) < same CCX (through the shared L3) < cross-CCX on the same die (over the Infinity Fabric) < cross-die (over the inter-die fabric link). The largest step should come at the CCX boundary, because Zen+ CCXs share no cache and every transfer outside a CCX goes through the fabric. If the cross-die pairs don't come out as the slowest tier, the code's "2 CCXs per die" assumption is wrong.
1. **Placement (M1):** Only resources that are actually shared can interfere.
   - An SMT sibling shares the core (ports, L1, L2, TLBs) and should hurt every victim.
   - A core in the same CCX shares only the 8 MB L3, so it should hurt only L3-resident victims, and only when the aggressor itself works in L3 or streams through it.
   - A core on another CCX or die shares only the data fabric and DRAM. It should be nearly harmless to a single-threaded victim, because one aggressor thread cannot saturate DRAM (~12 GB/s of ~50 GB/s measured in project 2).
   - Pinning both threads to the same logical CPU should halve the victim's CPU time, which is time slicing, not interference.
2. **Placement, compute-only aggressor:** an ALU-only aggressor on the SMT sibling should barely slow a latency-bound pointer chase (the chase uses one load port and waits). It should slow a bandwidth-bound victim, which competes for issue slots and load ports.
3. **Large pages (M2):** with one access per 4 KB page, 4K pages should start missing the L1 DTLB past a few hundred KB and the L2 DTLB past a few MB. Zen coalesces adjacent 4 KB translations, and project 2 measured ~4x the nominal reach, so the misses should start around 1-2 MB and 16-32 MB. 2 MB pages should stay flat until the cache footprint, not the TLB, becomes the limit. The speedup should be largest where 4K pages miss the L2 DTLB but the data still hits in cache. At DRAM-sized spans the speedup should settle near the walk cost over DRAM latency (~1.8x in project 2).
4. **Large pages, full working set:** when every line of the span is touched, data-cache misses dominate. Large pages should then help much less (mostly at spans far beyond the L3) than in the one-line-per-page layout.
5. **Interaction:** a TLB-thrashing aggressor on the SMT sibling competes for the shared L1/L2 DTLB and the page walkers.
   - A 4 KB-page victim whose translations fit the L2 DTLB alone (16 MB span) should start missing the TLB.
   - A 2 MB-page victim (8 entries) should not.
   - So **large pages should be worth more when the sibling is busy** (interaction > 0 at 16 MB).
   - At 2 MB span nothing misses, so the interaction should be ~0. At 1 GB the 4K victim misses on every hop anyway, so the sibling can only add walker contention, and the interaction should be smaller relative to the baseline benefit.
   - An aggressor with the same data footprint but on 2 MB pages (no TLB pressure) should leave the interaction near 0.

## 2. System and methodology

| Item | Value |
|---|---|
| CPU | AMD Ryzen Threadripper 2920X (Zen+, family 17h model 08h), 12 cores / 24 threads, SMT on |
| Topology (detected, `topo.txt`) | 2 dies x 2 CCX x 3 cores; SMT siblings are logical CPUs 2k / 2k+1; L3 groups CPUs 0-5, 6-11, 12-17, 18-23 |
| Caches | L1d 32 KB / core, L2 512 KB / core (both shared by the SMT pair), L3 8 MB per CCX |
| TLBs (AMD documentation) | L1 DTLB 64 entries (all page sizes), L2 DTLB 1536 entries (4K / 2M); nominal reach 256 KB / 6 MB on 4K pages, 128 MB / 3 GB on 2M pages |
| Memory | 64 GB DDR4-2133, 4 channels, UMA ("distributed"): one NUMA node, so lines interleave across both dies |
| OS | Windows 10 Home 22H2 (10.0.19045) |
| Compiler | g++ 13.1.0 (MSYS2 UCRT64), `-std=c++20 -O2 -g -Wall -Wextra -static` (`bin/compiler.txt`) |
| Power plan / hypervisor | Ultimate Performance; no hypervisor present (`env.txt`) |
| Measured clock | 4.153 GHz at the start, 4.272 GHz at the end (`env.txt`); 4.055–4.255 GHz across the page-size processes; per process in every CSV row (`ghz`) |
| Background load before start | 3.2% (3 s average over all CPUs, `env.txt`) |
| Victim CPU | logical CPU 2 (core 1, CCX 0, die 0), HIGH priority class; aggressor CPUs derived from the topology: SMT 3, same CCX 4, other CCX 6, other die 12 |
| Repetitions | 10 fresh processes per experiment x 11 trials of ~40 ms per configuration; c2c 3 processes |
| Large pages | `SeLockMemoryPrivilege` enabled per process with `AdjustTokenPrivileges`; every 2 MB buffer verified with `QueryWorkingSetEx` (`large_frac` column) |

### 2.1 Controls common to all experiments

- **Pinning and topology:** `GetLogicalProcessorInformationEx` provides SMT pairs, L3 groups and NUMA nodes; nothing is hardcoded. With one NUMA node, dies are inferred as consecutive L3 pairs (2 CCX per Zen+ die) and checked with the core-to-core latency matrix (Fig. 1). If the BIOS / Ryzen Master is switched to NUMA ("local") mode, dies come from the NUMA nodes instead.
- **Contamination guard:** every row stores the victim's and the aggressor's CPU share (`QueryThreadCycleTime` / (TSC rate x wall time)). A value below 0.9 means another process ran on that CPU during the window. The program re-measures up to twice. `make_plots.py` drops rows that stay contaminated and reports the count (§2.3). This was added after the development runs showed it was needed (§10).
- **No page faults while timing:** 4K buffers are written once at allocation. The fault count inside every timed window (`GetProcessMemoryInfo`, process-wide) is recorded for every row. The sanity check allows faults in at most 2% of rows per experiment, and the pitfall's corrected mode must have exactly 0. In the final run, 15 of 2770 rows had any faults: either a single fault, or a burst of 10–12 that appears regardless of span and with or without an aggressor thread. That pattern points to the OS or runtime touching a few pages, not to the victim's buffer. At ~1 µs per soft fault, 12 faults are ~0.003% of a configuration's 11 × 40 ms timed window, and the affected rows' times match their medians (e.g. 119.7–119.9 vs 119.95 ns for the 4 GB 2M chase).
- **Order and drift:** configurations run in a seeded random order that changes per run, and runs of different experiments are interleaved. The clock is re-measured in every process (dependent-add chain, using only trials where the thread had its CPU to itself).
- **Statistics:** median of 11 trials per process; across the 10 processes, the median with min-max error bars.

### 2.2 Topology check (Fig. 1)

![Core-to-core latency](plots/01_topology_c2c.png)

*Figure 1. One-way cache-line transfer latency between every pair of logical CPUs (ping-pong on one line). Left: matrix (each pair's median over 3 processes); right: by relation, median over pairs, with bars showing the range over pairs.*

The heat map makes the topology visible without trusting the OS: SMT pairs, 3-core CCX blocks, and the CCX pairs. Median one-way latency by relation (`summary.txt`, "Core-to-core"):

- **16 ns, SMT sibling:** the line never leaves the core's private L1/L2.
- **38 ns, same CCX:** the line goes through the CCX's shared L3.
- **~320–335 ns, other CCX or other die:** the line has to cross the Infinity Fabric. That is roughly a 10x jump, which makes the CCX, not the die, the main boundary on this chip.

The "other CCX, same die" relation has a huge range (244–391 ns) because the two dies behave differently. On the heat map, cross-CCX transfers on die 0 (CPUs 0–5 ↔ 6–11) take about 244 ns, but on die 1 (CPUs 12–17 ↔ 18–23) they take about 384 ns, which is slower than going cross-die (335 ns). One likely cause: the shared line's memory "home" is on die 0, probably because a thread there touched it first. Cross-CCX coherence traffic on Zen goes through the line's home node, so die-1 transfers would cross the fabric twice. Over all pairs, cross-die (335 ns) is still slower than cross-CCX (319 ns), so the inferred die split is supported (INFO line in §2.3).

### 2.3 Correctness and sanity checks

`make_plots.py` writes them at the end of `summary.txt`:
- every chain is one full cycle;
- the requested page size is the one received;
- no faults in timed windows;
- the pinned victim had its CPU (cpu_share ≥ 0.95);
- the `same` placement really time-slices the victim;
- pinning held (`same_core_frac` = 1 for SMT, 0 elsewhere);
- the 16 KB chase runs at ~4 cycles (Zen L1 load-to-use latency, as in project 2);
- the flawed pitfall mode takes ~1 fault per first touch and the corrected mode takes 0.

All 18 checks pass (`summary.txt`, "Sanity checks"):

```
[PASS] c2c: SMT sibling < same CCX < other CCX (confirms the SMT pairs and L3 groups Windows reported): smt 16 ns, ccx 38 ns, xccx 319 ns, xdie 335 ns
[INFO] c2c: other CCX same die 319 ns vs other die 335 ns -> the inferred die split is supported (cross-die slower)
[PASS] place: 0 of 1750 rows dropped because another process shared the victim CPU (victim or aggressor CPU share < 0.9 after 0 automatic re-measurements)
[PASS] place: all victim chains verified as one full cycle (1750 rows, 0 bad)
[PASS] place: victim buffers really on 2M pages when reported (QueryWorkingSetEx), 0 bad rows
[PASS] place: pinned victim got >=95% of its CPU in 1189/1190 rows (cpu_share)
[PASS] place: 'same lCPU' placement time-slices the victim (median cpu_share 0.49)
[PASS] place: pinning held (aggressor on victim core: smt 100%, other placements 0%)
[PASS] place: no page faults in timed windows (10 of 1750 rows had any)
[PASS] place: 16 KB chase alone = 3.99 cycles/hop (Zen L1 load-to-use = 4)
[INFO] place: unpinned (os) runs: aggressor shared the victim's core in 0.0% of samples; victim visited median 1 CPUs per config
[PASS] pages: 0 of 460 rows dropped because another process shared the victim CPU (victim or aggressor CPU share < 0.9 after 1 automatic re-measurements)
[PASS] pages: every 2M buffer verified as large pages and every 4K buffer as small pages (0 mismatches)
[PASS] pages: no page faults inside timed windows (5 of 460 rows had any)
[INFO] clock across processes (pages.csv): 4.055-4.255 GHz
[INFO] inter: 10 rows kept although the 'alu' aggressor's CPU share read < 0.9 (systematic for alu on the SMT sibling, see drop_shared; victim share checked as usual)
[PASS] inter: 0 of 560 rows dropped because another process shared the victim CPU (victim or aggressor CPU share < 0.9 after 20 automatic re-measurements)
[PASS] inter: no page faults inside timed windows (0 of 560 rows had any)
[PASS] inter: page size verified for every victim buffer (0 bad rows)
[PASS] pitfall: corrected mode has zero page faults in the timed window (0 bad rows)
[PASS] pitfall: flawed 4K mode takes ~1 fault per first touch (1.002/access)
[PASS] counters (PCM counts everything that runs on the victim CPU): 2 of 90 rows dropped because another process shared the victim CPU (victim or aggressor CPU share < 0.9 after 0 automatic re-measurements)
```

- **Contamination guard:** it dropped 0 of 1750 placement rows, 0 of 460 page-size rows, 0 of 560 interaction rows, and 2 of 90 counter rows. Both counter drops are in counter run 1 (victim share 0.74 and 0.82). a1bench re-measured automatically 21 times: once in the page-size test, and 20 times on the 10 ALU interaction rows (2 retries each, without effect; see the thresholds below).
- **L1 check:** the 16 KB chase alone runs at 3.99 cycles/hop, matching Zen's 4-cycle L1 load-to-use latency.
- **Two thresholds need comment:**
  - page faults are allowed in at most 2% of rows (§2.1);
  - the aggressor-share check is not applied to the ALU aggressor, whose measured share drops systematically next to a page-walking sibling (§5.4). That affects 10 interaction rows; their victim shares are 0.999.

---

## 3. Mechanism 1: thread placement vs topology

### 3.1 Question
When two threads share a machine, how much does one slow the other, and how does that depend on which level of the topology they share (core, L2, L3, fabric)? Is the Windows scheduler's default placement good or bad here?

### 3.2 Hypothesis
See §1, hypotheses 1-2. In short: slowdown should follow shared resources. SMT > same CCX (L3-resident victims only) > other CCX ≈ other die ≈ 1.0.

### 3.3 Microbenchmark design
- **Victims** (main thread, CPU 2): random pointer chase over every line of 16 KB / 256 KB / 4 MB / 256 MB (L1 / L2 / L3 / DRAM; one miss in flight, so it measures latency), and sequential full-line reads over 256 KB / 4 MB / 256 MB (bandwidth). Victim buffers use 2 MB pages so translation stays out of this mechanism.
- **Aggressors** (second thread, runs for the whole timed window):
  - `alu`: integer multiply/xor/shift chains in registers, no memory; a control for pure core sharing.
  - `l2`: sequential reads over 384 KB (fills the L2 it runs on).
  - `l3`: over 6 MB (fills an L3).
  - `dram`: a 256 MB stream (DRAM bandwidth and L3 pollution).
- **Placements:**
  - `same`: same logical CPU (flawed control, §7);
  - `smt`: SMT sibling;
  - `ccx`: another core, same L3;
  - `xccx`: another CCX on the same die;
  - `xdie`: the other die;
  - `os`: both threads unpinned.
- **Metric:** slowdown = time per hop (or per line) with the aggressor / time alone in the same process. Above 1 is worse for both victim kinds. The aggressor's own throughput is recorded too, since interference is two-way.

### 3.4 Controlled variables
Victim CPU, page size (2 MB), buffer contents and chain (fixed per run), trial length, process priority, configuration order (randomized), and the clock (measured). The same victim chain is reused for every aggressor/placement inside a process, so differences are placement only.

### 3.5 Metrics and OS statistics
- ns/hop, cycles/hop, GB/s;
- victim `cpu_share`; aggressor `aggr_share` and its rate (M units/s);
- `same_core_frac` (how often the aggressor sat on the victim's core, sampled every ~1 ms);
- `cpus_seen` (victim migrations; relevant for `os`);
- page faults.

### 3.6 Results

![Placement latency](plots/02_place_latency.png)

*Figure 2. Pointer-chase victim: slowdown vs alone for each aggressor kind and placement (median of 10 runs, min-max bars; log scale).*

![Placement bandwidth](plots/03_place_bandwidth.png)

*Figure 3. Streaming-read victim: same layout (median of 10 runs, min-max bars).*

All numbers are medians over the 10 runs from `summary.txt`, "Mechanism 1".

**Pointer-chase victim (Fig. 2).**
- The `same` bars (~2x) aren't interference at all. Two threads on one logical CPU are just taking turns: the victim's CPU share is 0.49 (Fig. 6, right).
- An ALU-only aggressor barely hurts, even on the SMT sibling (≤ 1.01x at every size). A pointer chase spends most of its time waiting on memory, which leaves execution slots idle, and SMT fills idle slots almost for free.
- **16 KB:** only memory-touching SMT aggressors hurt, and only a little (up to 1.10x with a DRAM stream). They share the core's 32 KB L1D, so some victim lines get pushed out to L2.
- **4 MB** is the most dramatic result: a same-CCX aggressor causes a 10.8x (L3 sweep) to 15.0x (DRAM stream) slowdown. The victim's 4 MB plus the aggressor's 6 MB don't fit in the CCX's 8 MB L3, so the victim goes from ~8 ns L3 hits to DRAM latency. Aggressors on another CCX or the other die cause ~1.0x, because they have their own L3: clean isolation.
- **Unpinned (`os`):** the median looks harmless (1.01x), but at 4 MB the whiskers reach 11.5x (L3 sweep) and 15.0x (DRAM stream). In some runs the OS put the aggressor on the victim's CCX. That's a strong negative case: leaving placement to the OS gives fine average behavior and terrible tail behavior.
- **256 MB:** only the DRAM stream matters, and its effect fades with distance: same CCX 1.16x, other CCX 1.10x, other die 1.06x. That pattern fits queueing on the CCX's link to the fabric and at the memory controller.

**Anomaly:** at 4 MB the SMT sibling running an L3 sweep or DRAM stream causes only ~1.02x slowdown, while a same-CCX core causes 11–15x. Both share the same L3, so capacity alone should hurt both equally. One possible explanation: an aggressor on the sibling competes with the victim for the core's load and miss-handling resources, so it may sweep more slowly and put less pressure on the L3. The aggressor rates confirm this: the sibling's L3 sweep runs at 59 M lines/s, against 1373 M lines/s on a same-CCX core (§8, failed hypothesis 1).

**Streaming-read victim (Fig. 3).**
- The SMT sibling is now the dominant aggressor, and even ALU-only hurts: 1.71x at 256 KB. A streaming loop uses the core's issue slots and load ports constantly, so a sibling takes real capacity. Next to Fig. 2, this is the classic SMT lesson: SMT is cheap for latency-bound code and expensive for throughput-bound code (hypothesis 2).
- **Worse than a fair split:** the SMT DRAM stream gives 3.09x at 256 KB and the L3 sweep 2.83x at 4 MB. A fair share of the core would be about 2x. The aggressor's misses probably fill the core's shared miss buffers and fill bandwidth, so the victim gets less than half.
- The same-CCX L3 sweep at 4 MB costs only 1.02x, unlike the 10.8x in the latency test. My reading: the L3 is a contest of access frequency, not just capacity. A streaming victim at ~92 GB/s re-touches its 4 MB about every 45 µs, more often than the aggressor revisits its 6 MB, so the victim's lines stay in cache. A pointer chaser revisits each line only about every 0.5 ms, so it loses the contest. That one idea explains both figures.
- **256 MB:** 15.8 GB/s alone is a single core's limit, set by how many misses it can have in flight (by Little's law, about 25 lines outstanding at ~100 ns), not by DRAM itself. Memory aggressors on the same CCX cost 1.38x because of the shared fabric port and L3 queues (1.50x on the SMT sibling). Other die: 1.06x.

- **Aggressor side:** interference is two-way, and on a shared core the aggressor can lose far more than the victim. Next to a 4 MB or 256 MB chase victim, memory aggressors on the SMT sibling run 4–270x slower than on the other die (e.g. 4 MB L3 sweep: 59 vs 1385 M lines/s), while the victim slows by only ~1.02x. Against the streaming victim the sibling aggressors lose less (4 MB L3 sweep: 199 vs 1324 M lines/s) and the victim loses up to 3.1x. See §8, failed hypothesis 1.
- **Unpinned (`os`) placement:** Windows never put the two threads on the same core. The aggressor shared the victim's core in 0.0% of the ~1 ms samples (`same_core_frac`), and the victim stayed on one CPU per configuration (median of `cpus_seen`; sanity INFO line). So the 11.5–15x tail at 4 MB is not SMT sharing or time slicing. It matches the same-CCX values (10.8x and 15.0x), consistent with the scheduler sometimes placing the aggressor in the victim's CCX.

**OS-policy insight: on this machine a latency-sensitive thread needs its own CCX more than its own core.**
- **Same CCX vs SMT sibling:** a latency-bound thread with an L3-resident working set (4 MB) loses 83 ns per access (10.8x) to an L3-sweeping neighbour in the same CCX, and 111 ns (15x) to a DRAM streamer. The same neighbours on its SMT sibling cost only ~2% (§8).
- **Moving the neighbour one CCX away** recovers essentially all of it (≤ +0.2 ns).
- **Who loses the shared L3 depends on reuse.** Between two threads that both reuse their data, the one that revisits it less often loses its lines. A 4 MB streaming victim keeps its bandwidth (1.02x), while its L3-sweeping neighbour collapses from 1324 to 250 M lines/s, roughly a single core's DRAM rate.
- **A stream with no reuse breaks this rule.** A 256 MB streaming victim and an L3-resident neighbour both lose (victim 1.38x; neighbour 7.4x, 1351 → 182 M lines/s), because the stream keeps inserting lines regardless of reuse.
- **No hardware fix:** Zen+ offers no L3 partitioning, and Windows exposes none, so placement is the only protection here.

**Expected failure mode:** a placement that "should" interfere shows nothing because the victim's working set sits in a private cache (L1/L2-resident victims vs a same-CCX aggressor), or because one aggressor thread is too weak to saturate the shared resource (DRAM stream vs DRAM-latency victim). A second failure mode is the measurement itself being polluted by other processes on either CPU. That is the reason for the contamination guard.

---

## 4. Mechanism 2: large pages vs TLB reach

### 4.1 Question
At what working-set span does address translation start to cost time on Zen+, how much does a 2 MB page recover, and how much of that survives when the data itself no longer fits in cache?

### 4.2 Hypothesis
See §1, hypotheses 3-4.

### 4.3 Microbenchmark design
A random dependent pointer chase, victim alone on CPU 2 (sibling idle), over spans of 1 MB to 4 GB in two layouts:
- **page layout:** one node per 4 KB page at a random line of the page, so the cache footprint is span/64 and every hop is a new page. This isolates translation. A fixed in-page offset would put every node in the same cache sets.
- **line layout** (1-512 MB): every line of the span is a node. This is the realistic working-set view where cache and TLB grow together.

The **same node offsets** are used on a 4K buffer and on a 2M buffer, so the cache footprint is identical and only translation differs. Every 2 MB buffer is verified with `QueryWorkingSetEx` (`large_frac` = 1.000), and each 4K buffer must report 0. Allocation failures are recorded as rows (`alloc_failed_<error>`), never replaced silently. Allocation time is recorded (`alloc_ms`), since large-page allocation has its own cost (§7).

### 4.4 Controlled variables
Node layout and visit order (identical across page sizes within a run), victim CPU, idle SMT sibling, pre-touched buffers (no faults in the window), and which page size goes first (alternates by run parity).

### 4.5 Metrics
ns/hop, cycles/hop, 4K/2M ratio; the TLB-miss and page-walk counters (§6).

### 4.6 Results

![TLB reach](plots/04_pages_tlb_reach.png)

*Figure 4. Left: every line touched; middle: one line per 4 KB page; right: 4K/2M time ratio. Points: median of 10 runs; bars: min-max over runs (for the ratio, min-max of the per-run ratio). Dotted lines: nominal TLB reach.*

- **Line layout (left):** the two curves are almost identical until ~256 MB (4K/2M ≤ 1.13x outside the noisy L3 edge). The large jump at 8–16 MB is the L3 capacity edge (8 MB per CCX), and the huge error bars at 4–8 MB are noise at that edge. Only at 256–512 MB do 4K pages pull away (194 vs 117 ns at 512 MB, 1.65x). This is the negative case of hypothesis 4: for cache-friendly access, large pages buy almost nothing until the footprint is hundreds of MB.
- **Page layout (middle):** 4K is slower at every span, because translation now dominates. The 4K curve rises in steps at 32–128 MB, later than the nominal 6 MB L2 DTLB reach. That's Zen coalescing adjacent 4K entries (hypothesis 3). The counters confirm it: at 16 MB (4096 pages) the 4K victim misses the L1 DTLB on most hops (0.89) but makes no page walks (0.000 per hop; §6).
- **Speedup (right):** page layout gains 1.3–1.9x throughout, with a peak of 2.85x at 128 MB. That's exactly the 2M L1 DTLB reach (64 x 2 MB): every 2M translation still hits the L1 DTLB while 4K walks constantly. Past it, the speedup drops to 1.66x at 256 MB (2M now misses the L1 DTLB, and the data starts spilling to DRAM), then climbs to 1.87x by 4 GB as 4K walks get more expensive, since the page-table entries themselves start missing cache. 2M shows no further step past its 3 GB L2 DTLB reach (119.4 → 120.0 ns from 2 to 4 GB).
- **Cost side:** allocating and writing a 4 GB buffer once takes 545 ms on 4K pages and 499 ms on 2M pages (`alloc_ms`, median of 10 runs, `pages_summary.csv`). Both times include the full pre-touch. The 4K buffer takes ~1 M demand-zero faults during it, while the 2M buffer was zeroed inside `VirtualAlloc`. Large pages are therefore not more expensive to set up here. Their costs are elsewhere: the `SeLockMemoryPrivilege` privilege, locked (non-pageable) memory, and allocations that can fail when physical memory is fragmented. No large-page allocation failed in this run.
- **Known anomaly, confirmed:** in the development data and in project 2, the 2M page-layout chase jumped from ~10 ns at 128 MB to ~110 ns at 256 MB, although its cache footprint (4 MB) should still fit the 8 MB L3. The final run shows the same step, smaller: 8.6 ns at 128 MB to 55 ns at 256 MB, then 117 ns at 512 MB, where the footprint (8 MB) really fills the L3. It is listed in §8 as an unexplained result.

**Expected failure mode:** large pages show no benefit in the full-line layout until far beyond the L3, because DRAM latency dominates and the hop count per page is high. The TLB knee also appears later than the documented entry counts suggest (coalescing), so a design that reads reach off the data sheet would mispredict it.

---

## 5. Interaction: large pages x SMT sibling

### 5.1 Why this pair
On Zen, the two SMT threads of a core share the L1 and L2 DTLBs (competitively, not partitioned) and the data-side page walkers. AMD's PMCx046 event has separate DcType0/DcType1 walker umasks, which suggests two walkers per core. If the sibling burns those structures, a 4 KB-page victim loses TLB reach it had when running alone, while a 2 MB-page victim needs only a handful of entries. So the value of large pages should depend on what runs on the sibling. This interaction is visible to the OS through affinity (which mechanism-1 placement it uses) and actionable through allocation policy (which mechanism-2 page size it uses).

I chose it over "affinity x memory bandwidth" because on this UMA machine one-thread bandwidth interference is weak (hypothesis 1), while TLB sharing is a per-core effect that placement controls directly.

### 5.2 Design
- **Victim:** the page-layout chase (§4.3) at 2 MB / 16 MB / 128 MB / 1 GB spans, on 4K and on 2M pages, with the same offsets.
- **Sibling states** (aggressor on CPU 3 unless noted):
  - `none`;
  - `alu`: core sharing without memory;
  - `cache`: random chase over 1 MB dense (16 384 lines in 256 x 4 KB pages; fits the L2 DTLB);
  - `tlb4k`: random chase over the **same 16 384 lines spread one per 4 KB page across 64 MB** (16 384 pages, far beyond the L2 DTLB);
  - `tlb2m`: the identical `tlb4k` layout on 2 MB pages (32 entries);
  - `cache` and `tlb4k` on another core of the same CCX (L3 shared, TLB not shared).
- **Metric:**
  - benefit = t(4K) − t(2M) of the victim;
  - **interaction = benefit(state) − benefit(alone)**, computed per run and then summarized (> 0 means large pages help *more* under that sibling).
- **Decomposition:**
  - `tlb4k` vs `tlb2m` on the SMT sibling isolates the sibling's translation pressure, with the same data footprint and layout;
  - `tlb2m` vs `cache` isolates the layout and cache effect;
  - `tlb4k` on SMT vs on the same CCX isolates core-private sharing from L3 sharing.

### 5.3 Controlled variables
Identical victim layout across page sizes; identical aggressor data footprint (1 MB) across `cache` / `tlb4k` / `tlb2m`; aggressor and victim pinned (`same_core_frac` verified); contamination guard on both threads; randomized configuration order.

### 5.4 Results

![Interaction](plots/05_interaction.png)

*Figure 5. Top: victim ns/hop on 4K (orange) and 2M (blue) pages for each sibling state. Bottom: interaction = change in the large-page benefit vs running alone. Bars: median of 10 runs; error bars: min-max over runs (bottom: min-max of the per-run interaction).*

All spans use the page layout (§5.2), so the data footprint is span/64: a 16 MB span is 4096 lines = 256 KB of data, which fits the 512 KB L2 when the victim runs alone. That's why an SMT `cache` aggressor pushes the victim's L2 misses to ~0.9 per hop at that span (Fig. 7). Numbers are from `summary.txt`, "Interaction"; brackets are the min–max of the per-run interaction.

- **2 MB:** no meaningful interaction (every range includes 0). SMT aggressors raise latency a lot (2 → 7–15 ns) for both page sizes equally. The damage is cache eviction, which page size can't fix.
- **16 MB, the clearest result:** an SMT sibling thrashing the TLB with 4K pages adds +1.77 ns [+0.80, +2.66] to a 1.68 ns baseline benefit, so large pages become roughly twice as valuable. The same aggressor on 2M pages (`tlb2m`) gives +0.02 ns and the dense `cache` aggressor +0.24 ns, so it is the sibling's translation pressure, not its data, as hypothesis 5 predicts. The counters show the cause: the 4K victim's L2 DTLB misses and page walks go from 0.000 to 0.125 per hop, while the 2M victim needs only 8 entries and is unaffected. SMT threads share the TLB. The same aggressor on another core in the CCX causes no interaction (+0.02 ns), because the TLB is private to each core. That's a precise sharing-domain demonstration.
- **128 MB:** the benefit is ~16 ns alone. Two separate effects show up:
  - **SMT shrinks the 2M advantage in relative terms.** The 2M victim's L1 DTLB misses go from 0 to ~0.43–0.57 per hop, because the 64-entry L1 DTLB covers exactly 128 MB and any use by the sibling pushes the victim past it. Under `tlb4k` the 4K/2M ratio falls from 2.87x to 1.84x, although the benefit in ns still grows (+4.9 ns, range includes 0). The 2.85x peak of Fig. 4 is also the most fragile point.
  - **A same-CCX TLB thrasher hurts 4K more (+4.7 ns [+1.2, +31.8])**, even though it can't touch the victim's TLB. The counters show page walks nearly unchanged (0.69 → 0.71 per hop) but DRAM refills rising five-fold (0.04 → 0.21 per hop). The aggressor is evicting the victim's page-table lines from the shared L3, so each walk costs more. This is a cross-core interaction channel through the shared L3.
- **1 GB:** the 2M victim stays flat at ~118–121 ns under every aggressor; it's limited by DRAM (1.0 DRAM refills per hop). The 4K victim shows ~0.97 walks per hop and 2.0 vs 1.0 L2 misses per hop. So 4K pays one extra trip through the memory hierarchy per access, for the page-table entry. Interactions of +3 to +8 ns among the memory aggressors are real but small (≤ 10%) next to an ~86 ns baseline benefit; the ALU sibling gives −0.87 ns [−5.6, +2.0], i.e. none.
- **Guard exception for the ALU aggressor:** the contamination guard's aggressor-share check misfired on the ALU sibling. For `alu@smt` the measured aggressor share falls steadily with the victim's span: 0.993 at 2 MB, 0.956 at 128 MB, 0.908 (2M) and 0.88–0.90 (4K) at 1 GB. This held in every run and every automatic re-measurement, while every other aggressor stayed ≥ 0.98. The first pass therefore dropped all 10 runs of the 1 GB 4K `SMT: ALU` configuration. Because the drop is systematic, not a sign of another process, and because an aggressor that touches no memory can only interfere less when it runs less, `make_plots.py` does not apply the aggressor check to `alu` rows. The victim check (share 0.999 in these rows) still applies. The exception affects only those 10 rows, and it is listed as an INFO line in §2.3.
- **OS-policy insight:** the value of large pages depends on the neighbour. A TLB-heavy thread on the SMT sibling doubles what 2 MB pages save a 4K-page service at 16 MB (+1.77 ns on a 1.7 ns benefit). At 128 MB, even a TLB thrasher on another core of the CCX adds +4.7 ns through the shared L3. So the allocation decision (large pages) and the placement decision (sibling, CCX) should be made together.

**Expected failure mode:**
- The sibling's *cache* pollution (both threads share the L1/L2 data caches) can dominate its TLB effect, so both page sizes slow down by similar amounts and the interaction looks small even though TLB misses rose. The counters in §6 separate the two.
- Because the TLBs are competitively shared, a victim that already overflows the TLB alone (1 GB on 4K) has nothing left to lose. The interaction should then vanish rather than grow.

---

## 6. Hardware counters and OS statistics

**OS statistics (every row, user mode):** victim and aggressor CPU share (`QueryThreadCycleTime`), page faults in the timed window (`GetProcessMemoryInfo`), CPUs visited and the aggressor's CPU (`GetCurrentProcessorNumberEx`), large-page residency (`QueryWorkingSetEx`), and allocation time.

**Hardware counters (optional, `run_counters.ps1`):** AMDuProfPcm 5.3 in counting mode, on the victim's logical CPU only, during the victim's timed loop only (the program prints READY after setup). Six events, so no multiplexing (`tools/pcm_events.conf`):

| Event | Meaning |
|---|---|
| PMCx045 umask FF | L1 DTLB misses (any page size) |
| PMCx045 umask F0 | L2 DTLB misses |
| PMCx046 umask 03 | data-side page-table walks |
| PMCx064 umask 08 | L2 misses from L1d |
| PMCx043 umask 48 | L1d refills from DRAM |
| PMCx076 | cycles |

Configurations: 16 MB, 128 MB and 1 GB spans; 4K and 2M; states `none`, `cache@smt`, `tlb4k@smt`, `tlb2m@smt`, `tlb4k@ccx`; 3 runs (`run_counters.ps1 -R 3`). PCM and the script's polling loop are pinned to the other die so they are not counted on the victim CPU.

![Hardware counters per victim hop](plots/07_counters.png)

*Figure 7. Per-hop counter values on the victim CPU, median over 3 runs (no error bars). Rows are the five counters and columns are the victim spans (16 MB, 128 MB, 1 GB). In each panel, the groups are the sibling states (idle = no aggressor; `cache`, `tlb4k`, `tlb2m` on the SMT sibling; `tlb4k` on a same-CCX core), with the 4K-page victim (orange) next to the 2M-page victim (blue). Each row shares one y-axis.*

- **The mechanism behind hypothesis 5 (16 MB, `tlb4k` on the SMT sibling):** the 4K victim's L2 DTLB misses and page walks rise from 0.000 to 0.125 per hop. It misses the L1 DTLB on most hops both alone (0.89) and with the sibling (0.96). The 2M victim stays at 0.002 walks per hop. The same aggressor on a same-CCX core leaves the 4K victim at 0.000. The sibling takes L2 DTLB capacity from the victim, and only on the shared core.
- **Cache vs TLB at the same point:** the 4K victim's L2 misses rise from 0.04 to 1.03 per hop, with no DRAM refills (0.001). The sibling's 1 MB of data pushes the victim's 256 KB out of the shared L2, so both page sizes slow down a lot (4K: 4.76 → 19.96 ns, 2M: 3.10 → 15.98 ns). Most of the slowdown is therefore cache (L2 misses served from L3). The walks add the part that differs between the page sizes: the 4K − 2M gap grows from 1.7 to 4.0 ns in this run, matching the +1.77 ns interaction in §5.4 in sign and size.
- Counters are per CPU, so anything else that runs on the victim CPU is counted too. Rows whose victim `cpu_share` < 0.9 are dropped.

---

## 7. AI-resilience checkpoint: plausible but flawed designs

**Flawed design A: "time the first pass over a freshly allocated buffer, 4K vs 2M."** This is the natural first draft of a large-page benchmark, the kind an AI assistant (or a student) writes without being asked about faults:
1. allocate the buffer with `VirtualAlloc`, with or without `MEM_LARGE_PAGES`;
2. start the timer;
3. touch one line per page in random order;
4. stop the timer.

It looks fair, because the kernel is identical for both page sizes. It is not:
- a 4 KB `VirtualAlloc` only reserves and commits, so every first touch inside the timer is a **demand-zero page fault** (kernel entry plus zeroing 4 KB);
- `MEM_LARGE_PAGES` memory is locked, allocated and zeroed **inside `VirtualAlloc`**, outside the timer.

The flawed design therefore credits large pages with the page-fault cost of small pages. `a1bench pitfall` runs both versions over the same random page order:
- **flawed:** fresh buffer, one timed pass;
- **corrected:** pre-touched buffer, an untimed warm-up pass, the median of 11 passes, and a recorded fault count that must be 0.

![Pitfalls](plots/06_pitfalls.png)

*Figure 6. Left: reported "large-page speedup" from the flawed and corrected designs. Middle: page faults per access in the timed window (OS statistic). Right: victim CPU share by placement. Left and right: median of 10 runs with min-max bars (left: of the per-run ratio); middle: median, no bars.*

The flawed design reports a "large-page speedup" of **123x at 64 MB** (4K: 1031 ns per access, 2M: 8.4 ns) and **91x at 1 GB**. The OS statistic shows why: the flawed 4K pass takes 1.002 page faults per access, one demand-zero fault per page, so it times the kernel, not translation. The corrected design takes 0 faults per access and reports **2.8x (64 MB) and 4.8x (1 GB)** (`summary.txt`, "AI-resilience").

These corrected values are not the latency speedups of Fig. 4 (1.84x at 64 MB, 1.72x at 1 GB), because the pitfall kernel is different. It does one *independent* read-modify-write per page, so many misses are in flight at once, and it measures throughput (2.8 vs 1.0 ns per access at 64 MB), not the latency of a dependent chain. The likely reason the ratio is larger: every 4K access needs a page walk, and a core has only a few walkers, so the walks limit how many 4K misses can overlap. 2M accesses need no walk and overlap freely.

The correction does not hide the cost of large pages, it moves it: `alloc_ms` shows the 2M allocation paying for zeroing up front.

**Flawed design B: "pin the aggressor to the victim's CPU so they are sure to interfere."** This measures **time slicing**, not shared-resource interference: each thread runs about half the time, and trials come out bimodal depending on whether a quantum boundary falls inside them. The `same` placement in `place.csv` keeps this design as a labeled control, and the OS statistic exposes it: victim `cpu_share` ≈ 0.5 vs ≈ 1.0 for every real placement (Fig. 6, right). The correction is to pin the two threads to *different* logical CPUs chosen from the detected topology (SMT sibling = shared core), and to check `cpu_share` on both threads.

Other pitfalls handled by design (not demonstrated again here):
- a sequential "pointer chase" that the prefetcher hides (shown in project 2: 37x too fast); the chains here are random permutations;
- a compiler removing the loop (`noinline` chase plus kept results);
- unpinned threads migrating (the `os` placement measures this explicitly).

## 8. Negative / failure case

**Failed hypothesis 1: "An SMT sibling … should hurt every victim" (§1, hypothesis 1).** For the pointer-chase victim it barely does. An L3 sweep or DRAM stream on the SMT sibling slows the chase by only 1.02x at 4 MB and at 256 MB. The same aggressors on another core of the same CCX slow the 4 MB chase by 10.8x and 15.0x (Fig. 2), although that core shares *less* with the victim (the L3 only, not the core).

The cause shows up in the aggressor's own throughput, which every row records (`aggr_rate_M`, `summary.txt` "Mechanism 1"):

| 4 MB chase victim | aggressor on SMT sibling | aggressor on same-CCX core |
|---|---|---|
| L3 sweep (6 MB) | 59 M lines/s | 1373 M lines/s |
| DRAM stream (256 MB) | 58 M lines/s | 243 M lines/s |

Next to a pointer-chasing sibling, the L3 sweep runs 23x slower than on a separate core. With a 256 MB victim it drops to 5.5 M lines/s, 250x slower. A starved aggressor touches its 6 MB too rarely to push the victim's lines out of the L3, so the victim keeps its ~8 ns L3 hits. The interference is real but runs the other way: on a shared core the latency-bound thread wins and the streaming thread loses. Why the sibling is throttled this hard is not settled by this data. The likely candidates are core resources the two threads share for misses (miss buffers, load queue). Measuring them would need per-thread counters on the aggressor's CPU, which this setup does not collect. The streaming victim (Fig. 3) behaves as hypothesis 1 predicted (1.4–3.1x on the SMT sibling at 256 KB and 4 MB), so the hypothesis fails specifically for latency-bound victims.

**Failed hypothesis 2: "`tlb4k` on another core of the CCX isolates core-private sharing" (§5.2, decomposition of hypothesis 5).** The design assumed that an aggressor which cannot share the victim's TLB cannot change what large pages are worth. At 16 MB that holds (+0.02 ns). At 128 MB the same-CCX TLB thrasher raises the large-page benefit by +4.7 ns [+1.2, +31.8] (§5.4). The counters explain it (§6): the 4K victim's page walks are nearly unchanged (0.69 → 0.71 per hop), but its DRAM refills rise five-fold (0.04 → 0.21 per hop). The aggressor's 16 384 pages evict the victim's page-table lines from the shared L3, so each walk the victim already made now goes to DRAM. TLB *entries* are core-private, but the *cost of a TLB miss* is shared through the L3. The 2M victim's DRAM refills rise too (0.004 → 0.12), because its data lines are also evicted, but the 4K victim pays more.

**Unexplained result:** the 2M page-layout chase jumps from 8.6 ns at 128 MB to 55 ns at 256 MB (§4.6), although its cache footprint (4 MB) fits the 8 MB L3 and its translations fit the 2M L2 DTLB. No hypothesis in §1 predicts it. Candidate causes are L3 set/slice hashing with one line per 4 KB frame, or a lower effective L3 capacity for this pattern. There are no counters at 256 MB to tell them apart.

- **Measurement failure observed during development:** with other jobs running, the clock calibration once read 2.25 GHz instead of ~4.1 GHz, and some 4K rows came out 2-3x slow. The victim's `cpu_share` was 0.47 in exactly those rows: another process was pinned to the same CPU. That led to the contamination guard (§2.1). A benchmark that only reports time would have published those numbers.

## 9. Limitations

- Windows gives no user-mode view of physical addresses, so I cannot confirm 4K-page physical contiguity (which affects TLB coalescing) or L3 slice mapping. The coalescing explanation is inferred from the knee position, as in project 2.
- UMA mode interleaves memory across dies, so "remote memory latency" cannot be isolated. The code uses NUMA nodes automatically if the BIOS is switched to NUMA mode, but I did not run that configuration.
- No cgroups or scheduler classes on Windows. Scheduling is studied through affinity, priority class, and the unpinned (`os`) case only.
- Hardware counters cover the victim CPU only, count everything that runs there, and depend on AMDuProfPcm's MSR driver.
- One aggressor thread per experiment. Multi-thread bandwidth saturation was studied in project 2, not here.
- Each value is the median of 10 processes; run-to-run spread is shown, but the machine is a desktop with background services (`env.txt` records the load before the run).

## 10. AI-use note

**Tool.** Claude Code & Claude Opus 5.5

I made my hypotheses, ran the final measurements, analyzed the results, and wrote the conclusions from my data. Claude was used to research the upper-level design, how my specific computer build could affect the results, and to polish up my report rough draft. The code (`src/`, scripts, `make_plots.py`), comments and the README were also generated with Claude from the assignment text, my earlier projects (whose conventions and numbers it reused), and the machine description. Claude was also used to transfer the report to markdown, as I am unfamiliar with the syntax.

What was checked independently of the AI's claims:
- Topology detection against `sysinfo` from project 2 and against the c2c matrix.
- The 16 KB chase at ~4 cycles and the DRAM latency against project 2's numbers.
- That the 2 MB buffers really are large pages (`QueryWorkingSetEx`), not just "allocation succeeded".
- The flawed-mode fault count (~1 per page) against the page count.
- Every PASS/FAIL line in `summary.txt`.
- Hardware facts (TLB sizes, walker count, coalescing) are labeled with their source: AMD documentation, the uProf event file, or project 2's measurement. They were not taken from the AI's text.

Problems found while developing with the AI (all fixed before the final run):
- The first streaming aggressor counted its work once per 256 MB pass, so in a short window its throughput read 0.
- The first clock calibration and timing had no defense against another process on the same CPU (§8).
- The first sanity check required cross-die to be slower than cross-CCX, which this UMA machine does not guarantee. It is now an INFO line.

## 11. Reproduction

```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1
powershell -ExecutionPolicy Bypass -File .\grant_large_pages.ps1   # once, as Administrator, then sign out/in
powershell -ExecutionPolicy Bypass -File .\run_all.ps1             # ~35-40 min -> data\raw\
py -3.12 plots\make_plots.py                                        # -> plots\, data\processed\summary.txt
```

Raw data: `data/raw/*.csv` (one row per configuration and process), `env.txt`, `topo.txt`. Processed: `data/processed/*_summary.csv` and `summary.txt`. Every source file's header comment documents its design choices.
