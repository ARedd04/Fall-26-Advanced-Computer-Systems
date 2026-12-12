# Project A1 Report: Thread Placement, Large Pages, and How They Interact

ECSE 4320/6320 Advanced Computer Systems · Track A · Fall 2026

> **Status:** design, hypotheses, methodology and pitfalls are final. Every number that depends on the measurement run is marked `TODO(final run):`, with the figure or `data/processed/summary.txt` section it comes from. The development smoke data in `data/smoke/` (1 run, busy machine) is **not** used for any claim here.

## Summary

I studied two mechanisms on an AMD Threadripper 2920X (Zen+) under Windows 10, then one interaction between them.

- **Mechanism 1, thread placement:** a victim thread (pointer chase or streaming read) runs next to an aggressor thread pinned to the same logical CPU, the SMT sibling, another core of the same CCX, another CCX, the other die, or left to the Windows scheduler.
- **Mechanism 2, large pages:** random pointer chases from 1 MB to 4 GB on 4 KB vs 2 MB pages.
- **Interaction:** whether a TLB-hungry thread on the SMT sibling, which shares the core's TLBs and page walkers, changes what large pages are worth to the victim.

- `TODO(final run):` one bullet per headline result, with numbers:
  - SMT vs other placements (`summary.txt`, "Mechanism 1"; Fig. 2-3)
  - large-page speedup and where it peaks (`summary.txt`, "Mechanism 2"; Fig. 4)
  - the interaction value at 16 MB and 1 GB (`summary.txt`, "Interaction"; Fig. 5)
  - the flawed vs corrected large-page "speedup" (`summary.txt`, "AI-resilience"; Fig. 6)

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
| Power plan / hypervisor | `TODO(final run): env.txt "power plan", "hypervisor present"` (expected: Ultimate Performance, False) |
| Measured clock | `TODO(final run): env.txt "measured clock at start/end"`; per process in every CSV row (`ghz`) |
| Background load before start | `TODO(final run): env.txt "background CPU load"` |
| Victim CPU | logical CPU 2 (core 1, CCX 0, die 0), HIGH priority class; aggressor CPUs derived from the topology: SMT 3, same CCX 4, other CCX 6, other die 12 |
| Repetitions | 10 fresh processes per experiment x 11 trials of ~40 ms per configuration; c2c 3 processes |
| Large pages | `SeLockMemoryPrivilege` enabled per process with `AdjustTokenPrivileges`; every 2 MB buffer verified with `QueryWorkingSetEx` (`large_frac` column) |

### 2.1 Controls common to all experiments

- **Pinning and topology:** `GetLogicalProcessorInformationEx` provides SMT pairs, L3 groups and NUMA nodes; nothing is hardcoded. With one NUMA node, dies are inferred as consecutive L3 pairs (2 CCX per Zen+ die) and checked with the core-to-core latency matrix (Fig. 1). If the BIOS / Ryzen Master is switched to NUMA ("local") mode, dies come from the NUMA nodes instead.
- **Contamination guard:** every row stores the victim's and the aggressor's CPU share (`QueryThreadCycleTime` / (TSC rate x wall time)). A value below 0.9 means another process ran on that CPU during the window. The program re-measures up to twice. `make_plots.py` drops rows that stay contaminated and reports the count (§2.3). This was added after the development runs showed it was needed (§10).
- **No page faults while timing:** 4K buffers are written once at allocation. The fault count inside every timed window (`GetProcessMemoryInfo`) is recorded and must be 0.
- **Order and drift:** configurations run in a seeded random order that changes per run, and runs of different experiments are interleaved. The clock is re-measured in every process (dependent-add chain, using only trials where the thread had its CPU to itself).
- **Statistics:** median of 11 trials per process; across the 10 processes, the median with min-max error bars.

### 2.2 Topology check (Fig. 1)

![Core-to-core latency](plots/01_topology_c2c.png)

*Figure 1. One-way cache-line transfer latency between every pair of logical CPUs (ping-pong on one line). Left: matrix; right: by relation.*

The heat map makes the topology visible without trusting the OS: SMT pairs, 3-core CCX blocks, and the CCX pairs. `TODO(final run): summary.txt "Core-to-core" (smt / ccx / xccx / xdie ns) and the INFO line saying whether cross-die is distinguishable from cross-CCX in UMA mode.`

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

`TODO(final run): paste the PASS/FAIL list, the number of rows dropped by the contamination guard, and the 16 KB cycles value.`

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

*Figure 3. Streaming-read victim: same layout.*

- `TODO(final run): SMT row - slowdown per victim size for alu / l2 / l3 / dram (summary.txt "Mechanism 1"). Is the alu-on-SMT slowdown ~1 for chase and >1 for bw (hypothesis 2)?`
- `TODO(final run): same-CCX - does l3/dram on ccx slow the 4 MB chase (shared L3) while xccx/xdie do not? Quote the 4 MB numbers.`
- `TODO(final run): xccx vs xdie - any difference (UMA interleaving predicts none for private-cache victims)?`
- `TODO(final run): aggressor side - aggressor rate on smt vs xdie (last column in summary.txt): who loses more on a shared core?`
- `TODO(final run): os placement - same_core_frac (sanity INFO line) and slowdown. Did Windows ever co-schedule the pair on one core?`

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

*Figure 4. Left: every line touched; middle: one line per 4 KB page; right: 4K/2M time ratio. Dotted lines: nominal TLB reach.*

- `TODO(final run): page layout - spans where 4K first departs from 2M, and the peak 4K/2M ratio with its span (summary.txt "Mechanism 2", page layout). Compare to the nominal reach (256 KB / 6 MB) and to project 2's ~4x coalesced reach.`
- `TODO(final run): page layout - ratio at 1-4 GB; does 2M degrade past 128 MB (L1 DTLB reach on 2 MB pages) or past 3 GB (L2 reach)?`
- `TODO(final run): line layout - ratio at <= 8 MB vs 512 MB (hypothesis 4).`
- `TODO(final run): alloc_ms for 4 GB on 4K vs 2M (pages_summary.csv), as the cost side of large pages.`
- **Known anomaly to check:** in the development data and in project 2, the 2 MB page-layout chase jumps from ~10 ns at 128 MB to ~110 ns at 256 MB, although its cache footprint (4 MB) should still fit the 8 MB L3. `TODO(final run): confirm; if present, list it under §8 as an unexplained result (candidate causes: L3 set/slice hashing with one line per 4 KB frame, or effective L3 capacity for this pattern).`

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

*Figure 5. Top: victim ns/hop on 4K (orange) and 2M (blue) pages for each sibling state. Bottom: interaction = change in the large-page benefit vs running alone.*

- `TODO(final run): 16 MB - interaction for tlb4k@smt vs tlb2m@smt vs cache@smt (summary.txt "Interaction"). Hypothesis 5 predicts tlb4k@smt > 0 and tlb2m@smt ~ 0.`
- `TODO(final run): 2 MB and 1 GB - interaction near 0 / relatively smaller?`
- `TODO(final run): tlb4k@ccx vs tlb4k@smt - is the effect core-private (TLB) or does it also appear through the shared L3 (page-table lines competing in L3)?`
- `TODO(final run): 128 MB - check whether the "spread" aggressors (tlb4k, tlb2m) push the victim out of L3 regardless of page size (link to the §4.6 anomaly). If so, interpret the 128 MB interaction through tlb4k - tlb2m only.`
- `TODO(final run): one sentence of OS-policy insight - e.g. "if a latency-sensitive 4K-page service shares a core with a TLB-heavy neighbour, large pages (or keeping the sibling idle) recover X ns per access".`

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

Configurations: 16 MB, 128 MB and 1 GB spans; 4K and 2M; states `none`, `cache@smt`, `tlb4k@smt`, `tlb2m@smt`, `tlb4k@ccx`; 2 runs.

![Hardware counters per victim hop](plots/07_counters.png)

*Figure 7. Per-hop counter values on the victim CPU, median over runs. Rows are the five counters and columns are the victim spans (16 MB, 128 MB, 1 GB). In each panel, the groups are the sibling states (idle = no aggressor; `cache`, `tlb4k`, `tlb2m` on the SMT sibling; `tlb4k` on a same-CCX core), with the 4K-page victim (orange) next to the 2M-page victim (blue). Each row shares one y-axis.*

- `TODO(final run): counters_summary.csv - L2 DTLB misses/hop and walks/hop of the 4K victim at 16 MB, alone vs tlb4k@smt; same for the 2M victim. This is the direct test of the mechanism behind hypothesis 5.`
- `TODO(final run): L2-miss and DRAM-refill per hop under tlb4k@smt vs alone, i.e. how much of the slowdown is cache rather than TLB.`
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

*Figure 6. Left: reported "large-page speedup" from the flawed and corrected designs. Middle: page faults per access in the timed window (OS statistic). Right: victim CPU share by placement.*

`TODO(final run): summary.txt "AI-resilience" - flawed vs corrected speedup at 64 MB and 1 GB and faults/access (flawed 4K ~1.0, corrected 0). Smoke data showed the expected shape (two orders of magnitude vs ~2x); quote only the final numbers.` The correction does not hide the cost of large pages, it moves it: `alloc_ms` shows the 2M allocation paying for zeroing up front.

**Flawed design B: "pin the aggressor to the victim's CPU so they are sure to interfere."** This measures **time slicing**, not shared-resource interference: each thread runs about half the time, and trials come out bimodal depending on whether a quantum boundary falls inside them. The `same` placement in `place.csv` keeps this design as a labeled control, and the OS statistic exposes it: victim `cpu_share` ≈ 0.5 vs ≈ 1.0 for every real placement (Fig. 6, right). The correction is to pin the two threads to *different* logical CPUs chosen from the detected topology (SMT sibling = shared core), and to check `cpu_share` on both threads.

Other pitfalls handled by design (not demonstrated again here):
- a sequential "pointer chase" that the prefetcher hides (shown in project 2: 37x too fast); the chains here are random permutations;
- a compiler removing the loop (`noinline` chase plus kept results);
- unpinned threads migrating (the `os` placement measures this explicitly).

## 8. Negative / failure case

- `TODO(final run): pick the clearest hypothesis that failed.` Candidates prepared by the design:
  - (a) other-die vs other-CCX placement makes no difference (UMA interleaving; the c2c INFO line);
  - (b) a single DRAM-streaming aggressor fails to slow a DRAM-latency victim on another CCX (one thread cannot saturate memory);
  - (c) the interaction is near 0 or negative because cache pollution from the sibling dominates its TLB pressure;
  - (d) the 2 MB page-layout cliff at 256 MB (§4.6), which no TLB or cache-capacity model in §1 predicts.
- Explain the cause with the counters or OS statistics, as in §3.6 and §6.
- **Measurement failure observed during development:** with other jobs running, the clock calibration once read 2.25 GHz instead of ~4.1 GHz, and some 4K rows came out 2-3x slow. The victim's `cpu_share` was 0.47 in exactly those rows: another process was pinned to the same CPU. That led to the contamination guard (§2.1). A benchmark that only reports time would have published those numbers.

## 9. Limitations

- Windows gives no user-mode view of physical addresses, so I cannot confirm 4K-page physical contiguity (which affects TLB coalescing) or L3 slice mapping. The coalescing explanation is inferred from the knee position, as in project 2.
- UMA mode interleaves memory across dies, so "remote memory latency" cannot be isolated. The code uses NUMA nodes automatically if the BIOS is switched to NUMA mode, but I did not run that configuration.
- No cgroups or scheduler classes on Windows. Scheduling is studied through affinity, priority class, and the unpinned (`os`) case only.
- Hardware counters cover the victim CPU only, count everything that runs there, and depend on AMDuProfPcm's MSR driver.
- One aggressor thread per experiment. Multi-thread bandwidth saturation was studied in project 2, not here.
- Each value is the median of 10 processes; run-to-run spread is shown, but the machine is a desktop with background services (`env.txt` records the load before the run).

## 10. AI-use note

The code (`src/`, scripts, `make_plots.py`), the README and this report draft were generated with Claude (Anthropic's AI assistant) from the assignment text, my earlier projects (whose conventions and numbers it reused), and the machine description. I ran the final measurements, checked the results, and wrote the conclusions from my data.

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

`TODO(final run): add anything you changed or found wrong yourself.`

## 11. Reproduction

```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1
powershell -ExecutionPolicy Bypass -File .\grant_large_pages.ps1   # once, as Administrator, then sign out/in
powershell -ExecutionPolicy Bypass -File .\run_all.ps1             # ~35-40 min -> data\raw\
py -3.12 plots\make_plots.py                                        # -> plots\, data\processed\summary.txt
```

Raw data: `data/raw/*.csv` (one row per configuration and process), `env.txt`, `topo.txt`. Processed: `data/processed/*_summary.csv` and `summary.txt`. Every source file's header comment documents its design choices.
