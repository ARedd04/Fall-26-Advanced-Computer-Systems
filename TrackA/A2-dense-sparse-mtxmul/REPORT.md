# Project A2 Report: Dense vs. Sparse Matrix Multiplication

ECSE 4320/6320 Advanced Computer Systems · Track A · Fall 2026

> All numbers come from the final measurement run (`data/raw/`, processed into `data/processed/summary.txt`, `gpu_summary.txt` and the figures). The layout experiment and the correctness suite were re-run after the CSC fix (§7); that run's environment and the `OMP_WAIT_POLICY` test are in `data/raw_cscfix/`. Development smoke numbers (`data/smoke/`) were taken while other benchmarks ran on the machine and are **not** used for any claim here.

## Summary

I implemented:
- a dense GEMM in three versions: naive, i-k-j, and a BLIS-style packed/tiled version with a 6×16 AVX2 micro-kernel;
- a CSR sparse × dense SpMM, register-tiled over the columns of B, with three row schedules;
- a CSC variant and a column-major-B variant for contrast.

Each kernel is built as a scalar and a SIMD binary and run on 1–12 pinned threads of a Threadripper 2920X. The goal is to find where sparse beats dense and to explain it with arithmetic intensity, cache behaviour and the roofline.

- **Break-even density -** For uniform sparsity, CSR beats tiled GEMM below **33.4% density (SIMD, 1 thread)** and **37.4% (SIMD, 12 threads)**. That is several times higher than the folklore "1–10%", because our dense GEMM is only about 2–2.7× faster than CSR per useful FLOP (477 vs. ~225 GFLOP/s at low density and ~175–185 near the crossover, 12 threads). The crossover reflects how fast each kernel runs on this machine, not sparsity alone.
- **Structure moves the crossover -** At 12 threads (SIMD), the crossover is 37.4% for uniform, 38.2% for powerlaw_sorted, 49.5% for powerlaw, 70.7% for block and 74.7% for banded. At 1 thread the order is the same: 33.4 / 43.5 / 43.7 / 57.1 / 62.8%. Banded and block rows read B in contiguous runs, and neighbouring rows reuse the same B rows from L1/L2, so CSR stays faster up to much higher densities.
- **SIMD vs threads -** For dense_tiled, SIMD alone gives **5.88×**, threads alone **9.93×**, and both together **46.9×** (80% of the 58.5× product). For CSR at d = 1% the figures are **3.83×**, **10.39×** and **35.1×** (88% of 39.8×). The combined speedup falls short of the product because the two share limits. CSR's 12 threads compete for L3 and DRAM bandwidth. Dense GEMM's per-panel barriers and packing weigh more once each core is ~6× faster.
- **Roofline -** Dense GEMM's arithmetic intensity is above 100 FLOP/B, so it should sit near the compute roof. CSR SpMM is limited by how often B rows are re-fetched from L3, not by DRAM. Dense reaches **89% of peak at 1 thread** (59.6 of 67.0 GFLOP/s) and **61% at 12 threads** (477 of 777). Uniform CSR at d = 1% reaches **44% (1 thread) and 63% (12 threads) of the L2-bandwidth roof** at its re-fetch intensity (~0.48 FLOP/B), and **88% of the single-core L3 roof** on 1 thread.
- **Conversion -** At d = 1%, dense→CSR takes **15.4 ms vs. 144 ms for one GEMM at 1 thread** and **2.7 ms vs. 18.0 ms at 12 threads**. It pays for itself after **0.11 multiplies (1 thread) / 0.15 (12 threads)**. Near the crossover (30%) it needs **4.4 / 1.95 multiplies**, and at 50% density and above it never pays off.
- **GPU (optional bonus) -** Our own CUDA kernels (shared-memory tiled GEMM, warp-per-row CSR SpMM) on an RTX 3060 Ti, with cuBLAS/cuSPARSE as references. For uniform sparsity the GPU crossover is **11.9% with our kernels and 6.2% with the libraries**, versus 37.4% on the 12-thread CPU. At d = 1% the GPU kernel alone is **2.6× faster** than the CPU, but **0.23× (4.4× slower)** once PCIe transfers are included. See §4.10.
- **Failure case -** A CSR kernel that reads B column-major vectorizes according to GCC, but runs at only **0.11× of the plain row-major kernel** (2.7 vs. 25.0 GFLOP/s at 1 thread, d = 1%; 0.12–0.17× elsewhere). On degree-sorted power-law rows, a static row schedule reaches **33.4 vs. 183.2 GFLOP/s** with nnz-balanced scheduling (**5.5× slower**), because thread 0 gets about two thirds of the nonzeros.

## Rubric map

| Rubric category (points) | Where |
|---|---|
| Implementation correctness: dense + CSR/CSC kernels, tests, robust threading (60) | §2, §3 |
| Experimental design (35) | §1, §2, §4 (every experiment states its knobs) |
| Break-even + roofline analysis (45) | §4.3, §4.5, §5, §6 |
| Reproducibility + AI use (20) | §11, §12, README |
| Report quality (30) | figures throughout, §7, §8, §10 |
| Optional bonus: CUDA/GPU | §4.10, `gpu/`, plots 10–13 |

---

## 1. Hypotheses (written before the final results)

These follow from the machine and from the kernels' arithmetic intensity (§5). Zen+ has 2 FMA pipes, each 128 bits wide, so a 256-bit FMA takes two pipe slots.

1. **SIMD-only speedup for compute-bound code is capped near 4×, not 8×.**
   - Zen+ issues two 128-bit FMAs per cycle: peak is 2 × 4 lanes × 2 FLOP = 16 FLOP/cycle with vectors, vs 2 × 1 × 2 = 4 FLOP/cycle with scalar FMA.
   - Dense tiled GEMM should land near 4×, above it only if the scalar version is further from its own peak.
   - CSR SpMM should gain less (2–4×), because each nonzero streams a row of B from L2/L3.
2. **MT-only speedup is near-linear for dense GEMM: 10–11× at 12 cores.**
   - Dense GEMM is compute-bound, and the all-core clock is only a few percent lower.
   - CSR SpMM should scale less (6–9×), limited by shared L3/DRAM bandwidth and C write traffic.
   - SMT (24 threads) should add nothing to dense GEMM, because the FMA pipes are already full.
3. **The crossover is far above 1%.**
   - With a register-tiled SpMM, the crossover follows d\* ≈ R_sparse(d\*) / R_dense (§6).
   - I expect SpMM to reach about a third of the dense GEMM rate, so the crossover should be around **20–40%** for the SIMD build.
   - It should be **higher for the scalar build**, because SIMD helps compute-bound dense GEMM more than bandwidth-bound SpMM.
4. **Structure.**
   - `banded` and `block` should cross over at the highest densities, because neighbouring rows reuse the same B rows from L1/L2.
   - `uniform` and `powerlaw` should cross over lower.
   - At 12 threads, `powerlaw_sorted` with a static schedule should lose a large factor to load imbalance; nnz-balanced scheduling should recover it.
5. **Working set.** CSR performance should step down twice:
   - when B (4·K·N bytes) outgrows L2 (512 KB; K > 512 at N = 256);
   - when B outgrows the 8 MB L3 of one CCX (K > 8192).

   Dense tiled GEMM should stay flat once the matrices are large enough to amortize packing.
6. **Conversion is cheap compared with a dense GEMM, but expensive compared with a sparse multiply.**
   - dense→CSR is a memory-bound scan (2 passes over 4·M·K bytes), so it costs a few milliseconds. That is less than one dense GEMM at N = 256, so at low density it pays for itself within the first multiply.
   - Near the crossover it never pays.
   - For small N (SpMV-like) the dense multiply is itself one scan of A, so conversion needs more than one reuse.
   - The scan has a data-dependent branch (`a != 0`), so it should be slowest near 50% density, where that branch is unpredictable.
7. **Layout and tiling.**
   - CSR with column-major B turns every nonzero into a scattered load. It should be several times slower, with no SIMD benefit.
   - Tile widths of 32–64 columns should be best. Width 128 needs 16 accumulators plus a broadcast register, more than the 16 ymm registers, so it should spill.
   - The untiled kernel should be ~1.5–2× slower, because it re-reads and re-writes the C row for every nonzero.
8. **GPU (optional bonus, §4.10).**
   - GPU dense GEMM should gain ~15–20× over the 12-thread CPU, GPU sparse only ~2–5×.
   - So the break-even density should fall from ~40% on the CPU to ~5–15% on the GPU.
   - Warp-per-row should beat cuSPARSE on even rows but lose on power-law rows.
   - Small problems and small N should underuse the GPU.
   - With PCIe transfers included, the GPU should lose at low density and win only at high density, or when the data stays on the device.

## 2. System, methodology and design

| Item | Value |
|---|---|
| CPU | AMD Ryzen Threadripper 2920X (Zen+, `znver1`), 12 cores / 24 threads, SMT on; 2 dies × 2 CCX × 3 cores |
| Caches | L1d 32 KB/core, L2 512 KB/core, L3 8 MB per CCX (32 MB total) |
| Memory | 64 GB DDR4-2133, 4 channels, UMA (one NUMA node); 68.3 GB/s theoretical |
| OS | Windows 10 Home 22H2 (10.0.19045) |
| Compiler | g++ 13.1.0 (MSYS2 UCRT64), `-std=c++17 -O3 -march=native -fopenmp -static` plus per-build flags (below); exact flags in `bin/compiler.txt` and `data/raw/env.txt` |
| Threads | OpenMP (libgomp). One thread per **physical** core, pinned with `SetThreadAffinityMask` in `spread` order over the four CCXs, so threads 1–4 sit on four different L3s. 24 = both SMT siblings. Pinning verified after every measurement (`pin_ok`) |
| OpenMP wait policy | libgomp default (spin, then sleep). The machine's user-level `OMP_WAIT_POLICY=PASSIVE` is unset for the benchmark processes; both values are in `env.txt` |
| Priority / power | HIGH process priority; power plan Ultimate Performance (as in Projects 1–2); no hypervisor present (`env.txt`) |
| Clock | measured before and after the run with a dependent-add chain: 4.245 GHz at the start, 4.233 GHz at the end (`env.txt`) |
| Repetitions | 3 fresh processes × 5 timed trials (3 trials if a call takes > 1 s). Each trial is a batch of ≥ 30 ms, after a warm-up. Plots show the median of runs with min–max bars |
| Precision | fp32: the precision of ML and graph SpMM; 8 lanes per 256-bit register; matches Project 1's peak |

**Builds.** Only the flags differ:

| Build | Extra flags | Arithmetic generated (verified in `reports/vector_summary.csv`) |
|---|---|---|
| `scalar` | `-fno-tree-vectorize -fno-tree-slp-vectorize -DBUILD_SCALAR` | scalar `vfmadd…ss` only; the build **fails** if a kernel contains packed FP arithmetic |
| `simd` | `-mprefer-vector-width=256` | AVX2 `vfmadd…ps ymm` in the micro-kernel and CSR tile (intrinsics); `omp simd` loops elsewhere |

Running each build at T = 1 and T = 12 gives four corners: scalar/1T, **SIMD-only** (simd/1T), **MT-only** (scalar/12T) and **SIMD+MT** (simd/12T).

**Kernels** (`src/kernels.cpp`; a separate translation unit, all `noinline`):
- **`dense_naive`:** i-j-k loop with a strict-order dot product.
- **`dense_ikj`:** contiguous axpy inner loop, vectorized, no blocking.
- **`dense_tiled`:** BLIS loop nest jc → pc → ic → jr → ir.
  - B panels (kc × nc) are packed cooperatively by all threads.
  - Each thread packs its own mc × kc block of A and runs a register micro-kernel: 6×16 with 12 ymm accumulators (SIMD build) or 4×4 (scalar build).
  - Defaults: mc = 48 (A block 48 KB, fits L2), kc = 256 (B micro-panel 16 KB, fits L1), nc = 4096 (B panel ≤ 4 MB, fits L3).
  - M blocks are scheduled dynamically.
- **`csr`:**
  - For each row and each `tile`-wide column slice of C, the accumulators stay in registers while the row's nonzeros stream B rows; then they are stored once. Tile 64 = 8 ymm accumulators.
  - Columns left over after the last full tile go through 8-wide code, then scalar code.
  - Schedules: `static` (equal row counts), `dynamic` (16-row chunks), `nnzbal` (contiguous row ranges with equal nnz + rows, found by binary search on `rowptr`).
- **`csr_bcol`:** B stored column-major. Each C element is a sparse dot product that gathers `B[col[p], j]`.
- **`csc`:** scatters into C rows. Threads split C's columns (chunk = N/T rounded up to 16 floats, one 64 B cache line, so no two threads write the same line), so there are no write conflicts, but every thread walks all of A.

**Sparsity structures** (`gen_csr` in `src/bench.cpp`; values ±[0.5, 1.5), never zero):

| Structure | Definition | Why |
|---|---|---|
| `uniform` | i.i.d. Bernoulli(d) entries (geometric skipping) | textbook random sparsity; worst B locality |
| `banded` | round(d·K) consecutive columns per row, around the scaled diagonal | best B reuse between neighbouring rows (stencils, FEM) |
| `block` | 32×32 dense blocks, each chosen with probability d | block-pruned neural networks |
| `powerlaw` | Zipf row lengths (row of rank r gets ∝ 1/(r+1) nonzeros, capped at K), rows in random order | graphs: many empty rows, a few full ones |
| `powerlaw_sorted` | same row lengths, heaviest rows first | degree-ordered graphs; worst case for static partitioning |

**Problem sizes.** The base problem is **P0: M = K = 4096, N = 256**.
- Dense A is 64 MiB, larger than all of L3. B is 4 MiB: it fits one CCX's L3 but not L2. C is 4 MiB.
- Densities: 0.1% to 100% (12 points). The 100% point is dense data stored as CSR.
- Other sweeps: M = K from 256 to 32768 (working set), N from 1 to 1024 (intensity), and tall (16384 × 1024) and wide (1024 × 16384) A.

**Metrics.** Useful GFLOP/s counts 2·nnz·N (sparse) or 2·M·K·N (dense) per second. The dense-equivalent rate, 2·M·K·N / t for every kernel, is in the `gflops_deq` column. Times are per multiply, with warm caches.

## 3. Correctness

1. **Test suite** (`--mode test`). `run_all.ps1` runs it for both builds and stops on failure.
   - About 30 shapes: 1×1×1, single rows and columns, fewer rows than threads, odd sizes, sizes that are not multiples of 8, MR, NR or the tile width, and K > kc (so the micro-kernel's accumulate path is exercised).
   - Each shape is run with 4 structures × densities {0, 3%, 30%, 100%}. This covers empty rows and empty matrices.
   - Each case runs 25 kernel variants (3 dense kernels, 4 GEMM blockings including degenerate ones, 6 tile widths × 3 schedules, `csr_bcol`, `csc`) on 1, 3 and 12 threads.
2. **Exact integer check.**
   - A ∈ {±1, ±2}, B ∈ {−3…3}. Every partial sum is an integer below 2²⁴, so every summation order is exact, and each kernel must match the double reference **bit for bit**.
   - This catches indexing bugs that a tolerance could hide.
   - C is pre-filled with NaN, so an unwritten element also fails.
3. **Real-valued check with a justified tolerance.**
   - For an n-term fp32 dot product in any order (including FMA and SIMD reassociation), |ĉ − c| ≤ γ_n Σ|a_k b_k|, with γ_n = n·u/(1 − n·u) and u = 2⁻²⁴ (Higham, *Accuracy and Stability of Numerical Algorithms*, §3.1).
   - With n = K, this bound holds for every kernel here, so error/bound > 1 means a bug, not rounding.
   - The largest observed ratio approaches 1 only for K = 1 shapes, where the single rounding of one product can approach γ₁.
4. **Conversions.**
   - The dense→CSR round trip must reproduce `rowptr`, `col` and `val` exactly, on 1 and 12 threads.
   - CSR→CSC is checked by converting back to dense.
   - Generator output is checked for monotone `rowptr`, sorted unique in-range columns and nonzero values, and actual density within 10% of the target.
5. **Every benchmark row** recomputes 8 rows (first, last and 6 random) in double after timing and records `err_ratio`. `data/processed/correctness_flags.csv` lists any row with `err_ratio > 1` or `pin_ok = 0`.
6. **Pinning:** the test checks `GetCurrentProcessorNumber()` for every thread.

**Final run:**
- **Test suite:** both builds report `ALL TESTS PASSED (51912 checks)`. The largest real-valued error is 0.993 of the bound, from the K = 1 shapes described in item 3 (`test_scalar.txt`, `test_simd.txt`).
- **Benchmark rows:** of 1986 rows, 1692 were checked against the double reference. The largest `err_ratio` is 0.0057, and 0 rows are flagged for `err_ratio > 1` or `pin_ok = 0` (`summary.txt` [correctness]).

**Sanity checks.**
- **`dense_naive`:** its inner loop compiles to separate `vmulss` + `vaddss` in the scalar build, and to a 2-lane `vmulps` followed by 2 in-order `vaddss` (with a `vfmadd231ss` remainder) in the SIMD build (see `reports/kernels_*.s`; `vector_summary.csv` shows packed128 = 1, fma = 1). Either way it is one dependent add chain. When B is cache-resident it must run at 2 FLOP per 3-cycle add latency, ≈ 2.7 GFLOP/s at 4.1 GHz, in both builds. At P0, the stride-N access to B adds cache misses and makes it slower. Measured: 1.71 GFLOP/s (scalar build) and 1.70 GFLOP/s (SIMD build). That is the same in both builds, and below the 2.8 GFLOP/s chain bound at the measured 4.245 GHz.
- **Peak:** the measured peaks should match 16 FLOP/cycle × clock (SIMD) and 4 FLOP/cycle × clock (scalar). At the measured 4.245 GHz (`summary.txt` [roofline ceilings]):
  - **1 thread:** 67.0 GFLOP/s SIMD (98.7% of 67.9) and 16.7 GFLOP/s scalar (98.3% of 17.0).
  - **12 threads:** 776.8 GFLOP/s SIMD (95.3% of 12 × 67.9) and 195.0 GFLOP/s scalar (95.7%). The clock was measured on one core only, so the all-core clock during the 12-thread peak is unknown.
  - **24 threads (SMT):** 782.3 GFLOP/s, +0.7% over 12 threads.

## 4. Results

### 4.1 Single-thread baselines (experiment 1)

![Baselines](plots/01_baseline.png)

*Figure 1. Left: useful GFLOP/s of every kernel at P0, 1 thread, scalar vs SIMD build. Right: SIMD-only speedup.*

Useful GFLOP/s at P0, 1 thread (`summary.txt` [1]):

| Kernel | d | scalar build | SIMD build | SIMD-only speedup |
|---|---|---|---|---|
| `dense_naive` | dense | 1.71 | 1.70 | 1.00× |
| `dense_ikj` | dense | 5.28 | 19.15 | 3.63× |
| `dense_tiled` | dense | 10.10 | 59.63 | 5.91× |
| `csr`, tile 64 | 1% | 6.37 | 24.99 | 3.93× |
| `csr`, untiled | 1% | 3.55 | 14.86 | 4.19× |
| `csc` | 1% | 4.68 | 13.98 | 2.99× |
| `csr_bcol` | 1% | 2.33 | 2.72 | 1.17× |
| `csr`, tile 64 | 10% | 5.60 | 23.36 | 4.17× |
| `csr`, untiled | 10% | 3.66 | 16.84 | 4.60× |
| `csc` | 10% | 4.83 | 15.51 | 3.21× |
| `csr_bcol` | 10% | 2.82 | 3.88 | 1.37× |

### 4.2 SIMD-only, MT-only and combined (experiment 2)

![Speedup decomposition](plots/02_speedup_decomposition.png)

*Figure 2. Left: speedup over scalar/1T vs threads (dashed: scalar build = MT-only; solid: SIMD build). Right: the three factors at 12 threads.*

Measured (`summary.txt` [2]; speedups over the scalar build on 1 thread; MT-only = scalar build on 12 threads):

| Kernel | SIMD only | MT only | Combined | Product of parts | Combined / product |
|---|---|---|---|---|---|
| dense_tiled | 5.88× | 9.93× | 46.9× | 58.5× | 0.80 |
| CSR 1% | 3.83× | 10.39× | 35.1× | 39.8× | 0.88 |
| CSR 10% | 4.19× | 11.02× | 40.3× | 46.2× | 0.87 |

- **H1, dense: above the 4× cap, for the reason the hypothesis allowed.**
  - The measured ratio of SIMD to scalar peak is 67.0 / 16.7 = 4.01×. That confirms the 16 vs 4 FLOP/cycle model: 67.0 GFLOP/s at 4.24 GHz is 15.8 FLOP/cycle.
  - Dense goes past 4× because the scalar tiled GEMM reaches only 60% of its own peak (10.1 / 16.7), while the SIMD version reaches 89% (59.6 / 67.0). 4.01 × 0.89 / 0.60 = 5.9×.
- **H1, CSR: at or just above the top of the predicted 2–4×** (3.83× at 1%, 4.19× at 10%). Nearly the full 4× is reachable because B is cached at this size (4 MB, inside one CCX's L3). The kernel is limited by loads, not by DRAM.
- **H2, dense: just under the predicted 10–11×** (9.93×).
  - The clock is not the cause, since the FMA peak scales 11.6× from 1 to 12 threads.
  - The work is split into 48-row blocks: 4096 / 48 = 85.3, so 86 blocks for 12 threads. The busiest thread runs 8 blocks against an average of 7.1, which caps efficiency at 89%, and 11.59 × 0.889 ≈ 10.3×.
  - The same block-quantization model predicts the 480-row blocking result in §4.6.
- **H2, CSR: contradicted.** CSR scales better than dense (10.4–11.0× against 9.93×), not the predicted 6–9×.
  - Shared bandwidth is not the limit. The scalar CSR run at 12 threads (66 GFLOP/s) implies only ~7.5 GB/s of DRAM traffic at AI_min. Even the SIMD run (222 GFLOP/s) implies only 25.3 GB/s, about half the 49.5 GB/s read roof.
  - Scalar CSR is latency-bound inside each core, and `nnzbal` gives it near-perfect balance. Dense loses 11% to block quantization.
- **Combined vs product:** the combined speedup falls 12–20% short of the product of parts, and dense loses the most. SIMD dense gets only 7.97× from threads (59.4 → 473.7 GFLOP/s): once the FMA pipes are ~6× faster, the fixed costs weigh more. Those are packing, the C passes and the 32 team barriers per multiply (§4.6, kc = 2048).
- **H2, SMT: confirmed for the SIMD kernels.**
  - The FMA peak is the same at 24 threads (782 against 777 GFLOP/s).
  - In the threads sweep, SIMD dense drops from 474 to 445 GFLOP/s and SIMD CSR from 223 to 200 (1%).
  - Only the scalar kernels, whose pipes are not full, gain: scalar dense +8% (100.3 → 108.7) and scalar CSR at 10% +9% (61.7 → 67.4). Scalar CSR at 1% loses 8% (66.1 → 60.7).

### 4.3 Density break-even (experiment 3)

![Break-even](plots/03_breakeven.png)

*Figure 3. Time per multiply vs density for 5 structures, with the dense tiled GEMM as the horizontal line; X marks the interpolated crossover. Panels: SIMD/scalar × 1/12 threads.*

| Crossover density | uniform | banded | block | powerlaw | powerlaw_sorted |
|---|---|---|---|---|---|
| simd, 1 thread | 33.4% | 62.8% | 57.1% | 43.7% | 43.5% |
| simd, 12 threads | 37.4% | 74.7% | 70.7% | 49.5% | 38.2% |
| scalar, 1 thread | 53.3% | 76.4% | 72.5% | 63.3% | 63.3% |
| scalar, 12 threads | 57.2% | 81.3% | 78.5% | 68.2% | 56.6% |

- **(a) Uniform crossover vs H3: confirmed.**
  - With SIMD on 12 threads, CSR wins up to 37.4% density, inside the predicted 20–40%.
  - The rate model holds: at 30–50% density R_sparse = 174–184 GFLOP/s and R_dense = 477, so d\* = 0.37–0.39. SpMM runs at the "about a third of dense" rate the hypothesis assumed.
  - On 1 thread the crossover is 33.4% (d\* = 19.7–21.0 / 59.6 = 0.33–0.35).
- **(b) Structure ranking vs H4: mostly confirmed.**
  - At 12 threads, banded (74.7%) and block (70.7%) cross over highest, as predicted. Their CSR rate stays at 307–430 GFLOP/s from 10% to 50% density, while uniform falls to 174.
  - Uniform is lowest at 37.4%.
  - `powerlaw` (49.5%) does not cross lower; it beats uniform by 12 points. Its 12-thread rate stays at 230–236 GFLOP/s from 10% to 50% density while uniform drops.
  - The generator explains why. It draws columns uniformly within a row (no hot columns), but rows whose Zipf length reaches K become full rows with sequential column indices. Those full rows hold 20%, 29% and 37% of all nonzeros at 10%, 30% and 50% density. They stream B like the 100% uniform case, and their length spreads the C-tile load and store over many FMAs.
  - On 1 thread, `powerlaw` and `powerlaw_sorted` cross at the same density (43.7% vs 43.5%). Sorting changes only how the work divides across threads, which is why sorted falls to 38.2% at 12 threads even with `nnzbal`.
- **(c) SIMD moved the crossover down: yes, confirming H3.**
  - At 12 threads it fell from 57.2% (scalar) to 37.4% (SIMD); on 1 thread from 53.3% to 33.4%.
  - SIMD multiplies R_dense by 4.75× (100.3 → 476.8) but R_sparse by only 3.1–3.4× (55.7 → 174.4 at 30%, 54.8 → 184.0 at 50%), so d\* drops from about 0.55 to 0.37.
  - Every structure moved the same way, by 7–20 points at 12 threads.
- **Anomaly:** uniform CSR speeds up again at high density (12 threads: 184 at 50% → 231 at 70% → 363 at 100%). At 100% the column indices are sequential, so uniform behaves like banded. The rise starts after the crossover, so the crossover value is unaffected.

How the crossover is computed: log-log interpolation between the last density where CSR is faster and the first where it is not. The 100% point shows the pure format overhead: 8 bytes per nonzero and indirect B access, against packed, register-blocked dense.

The `block` matrices are stored and multiplied as plain CSR. Each nonzero inside a 32×32 block still carries its own 4-byte column index, and the kernel still loads one B row per nonzero. It never sees the blocks. A block format (BSR) would store one index per block and could run a dense 32×32 × B micro-kernel on each block, so the `block` crossovers above (57.1% / 70.7% with SIMD) are a lower bound for what that structure allows.

### 4.4 Working-set transitions (experiment 4)

![Working set](plots/04_working_set.png)

*Figure 4. Useful GFLOP/s vs working set (A as stored + B + C) for CSR at 1% (uniform and banded) and dense tiled, 1 and 12 threads; dashed lines mark L2, CCX L3 and total L3.*

Design: M = K is swept with N = 256 and d = 1%, so B = 1 KB × K. B fits L2 up to K = 512 and one CCX's L3 up to K = 8192; beyond 16384 it exceeds the whole chip's L3.

Measured (`summary.txt` [4]; SIMD build, d = 1%, N = 256; B = 4·K·N bytes = K KB; nonzeros per row = K·d):

| K = M | 256 | 512 | 1024 | 2048 | 4096 | 8192 | 16384 | 32768 |
|---|---|---|---|---|---|---|---|---|
| B size | 256 KB | 512 KB | 1 MB | 2 MB | 4 MB | 8 MB | 16 MB | 32 MB |
| nonzeros/row | 2.6 | 5 | 10 | 20 | 41 | 82 | 164 | 328 |
| CSR uniform, 1T (GFLOP/s) | 21.5 | 27.5 | 30.0 | 28.1 | 24.8 | 13.9 | 7.0 | 5.8 |
| CSR uniform, 12T | 5.0 | 19.3 | 65.8 | 158 | 228 | 129 | 32.9 | 23.4 |
| CSR banded, 12T | 5.9 | 18.2 | 66.5 | 189 | 322 | 413 | 429 | 448 |

- **L2 step (K > 512): not visible as a step.**
  - On 1 thread the rate rises until K = 1024, where B is already twice the size of L2. After that it falls only 17% by K = 4096.
  - The L2 transition is probably masked by a second effect pulling the other way. At K ≤ 1024 a row holds only 2.6–10 nonzeros, so loading and storing the 64-wide C tile of each row dominates.
  - Losing L2 costs little because B is still served from the 8 MB L3, consistent with §4.2: CSR is limited by loads, not DRAM.
- **L3 step: confirmed, and sharp, but already at K = 8192.** B alone is 8 MB there, and A and C compete for the same L3.
  - On 1 thread the rate drops 44% exactly when B reaches 8 MB, one CCX's L3 (24.8 → 13.9). It halves again at 16 MB (7.0).
  - At 12 threads it falls 1.8× and then 3.9× (228 → 129 → 32.9). Each CCX's 8 MB L3 needs its own copy of B, so beyond 8 MB all four CCXs miss to DRAM together.
- **Banded CSR has no step at all.** It climbs to 448 GFLOP/s at K = 32768, 19× uniform at that size. Each row uses a narrow window of B, so the working set does not grow with K.
- **Dense flat: confirmed on 1 thread** (57.8–61.6 GFLOP/s from M = 512 on).
  - At 12 threads dense keeps rising until M = 8192 (543 GFLOP/s).
  - Small M gives too few 48-row blocks for 12 threads (M = 1024 → 22 blocks), the same quantization effect as in §4.2.
- **Small sizes:** at M ≤ 512, 12-thread CSR is slower than 1 thread (67 µs against 16 µs at M = 256). One 12-thread parallel multiply costs at least ~65–70 µs on this machine, and `OMP_WAIT_POLICY=ACTIVE` does not remove it (§8).

### 4.5 Roofline (experiment 5)

![Roofline](plots/05_roofline.png)

*Figure 5. Roofline with ceilings measured in the same run: DRAM read bandwidth, L2 read bandwidth, SIMD and scalar peak. Filled markers: arithmetic intensity counting compulsory traffic only (AI_min). Open markers: the same achieved rate at the intensity with no B reuse (AI_noreuse).*

Ceilings measured in this run (`summary.txt` [roofline ceilings]):

| | SIMD peak | scalar peak | DRAM read | DRAM triad | L2 read | ridge (SIMD peak / DRAM read) |
|---|---|---|---|---|---|---|
| 1 thread | 67.0 GFLOP/s | 16.7 GFLOP/s | 16.2 GB/s | 18.0 GB/s | 117.6 GB/s | 4.1 FLOP/B |
| 12 threads | 776.8 GFLOP/s | 195.0 GFLOP/s | 49.5 GB/s | 36.2 GB/s | 725.2 GB/s | 15.7 FLOP/B |

Achieved rate and its share of the roof at AI_min, where roof = min(SIMD peak, AI_min × DRAM read), SIMD build, uniform CSR (`summary.txt` [5]; banded and powerlaw_sorted are listed there too). Points above 100% are served from cache.

| Kernel | AI_min (FLOP/B) | 1 thread: GFLOP/s (% of roof) | 12 threads: GFLOP/s (% of roof) |
|---|---|---|---|
| dense tiled | 113.8 | 59.6 (89.0%) | 476.8 (61.4%) |
| CSR 0.1% | 1.0 | 20.0 (123.2%) | 87.4 (176.0%) |
| CSR 1% | 8.8 | 25.1 (37.4%) | 222.1 (51.1%) |
| CSR 10% | 39.4 | 23.2 (34.6%) | 225.7 (29.1%) |
| CSR 50% | 56.9 | 21.0 (31.3%) | 184.0 (23.7%) |
| CSR 100% | 60.2 | 37.5 (56.0%) | 362.6 (46.7%) |

Interpretation (derivations in §5):
- **Dense GEMM:** AI ≈ 114 FLOP/B, far to the right of the ridge (4.1 FLOP/B on 1 thread, 15.7 on 12), so it should be compute-bound. Its distance from the peak line is micro-kernel efficiency plus packing overhead.
- **CSR SpMM:**
  - AI_min is 1–60 FLOP/B depending on density, which would suggest compute-bound behaviour at moderate density. That suggestion is misleading.
  - The binding roof is **L3 → core**: each nonzero re-fetches a 1 KB B row (N = 256) that doesn't fit in L2. The intensity against that traffic is AI_noreuse ≈ 2N/(4N + 8) ≈ 0.5 FLOP/B.
  - That bound is 0.484 FLOP/B × single-core L3 bandwidth (~59 GB/s, Project 2 §6) ≈ 28.6 GFLOP/s. The measured 1-thread rate for uniform CSR at 1% is 25.1 GFLOP/s, 88% of it. The best uniform point of the size sweep (M = K = 1024) reaches 30.0 GFLOP/s. Banded CSR at 1% reaches 36.0 GFLOP/s, above the bound, because neighbouring rows reuse B rows from L1/L2.
  - **Share of each cache roof at AI_noreuse** (uniform, 1 thread):

    | Density | AI_noreuse | L2 roof (× 117.6 GB/s) | L3 roof (× ~59 GB/s) | achieved | % of L2 roof | % of L3 roof |
    |---|---|---|---|---|---|---|
    | 1% | 0.484 | 56.9 GFLOP/s | 28.6 GFLOP/s | 25.1 | 44% | 88% |
    | 10% | 0.495 | 58.2 GFLOP/s | 29.2 GFLOP/s | 23.2 | 40% | 79% |

    CSR runs at less than half the L2 roof but close to the L3 roof, which is what the B-row re-fetch model predicts: the B rows come from L3, not L2. On 12 threads the 1% point (222.1 GFLOP/s) is 63% of the aggregate L2 roof (725.2 GB/s × 0.484 = 351 GFLOP/s). The aggregate L3 bandwidth was not measured in this project, so no 12-thread L3 share is given. The L3 ceiling comes from Project 2 and is not drawn in Figure 5.

### 4.6 Layout and tiling knobs

![Layout and tiling](plots/06_layout_tiling.png)

*Figure 6. Left: CSR tile width (untiled, 8…128). Middle: CSR with row-major B vs column-major B vs CSC. Right: dense GEMM blocking variants and the unblocked i-k-j loop.*

Measured (`summary.txt` [6], P0; layout experiment re-run after the CSC fix, §7):
- **Tile width:**
  - At 1%, tile 64 is best: 24.7 GFLOP/s on 1 thread and 223 on 12, with 32 close behind (24.6 and 209). This matches the predicted 32–64.
  - At 10%, tile 128 is best (23.9 and 230.0), against the prediction.
- **Untiled penalty** (against the default tile 64):
  - At 1%: 1.67× slower on 1 thread and 1.50× on 12, inside the predicted 1.5–2×.
  - At 10%: 1.43× and 1.37×, just below the range. With 410 nonzeros per row instead of 41, the re-read cost on C is spread over more FMAs.
  - Tile 8 at 10% is slower than untiled (13.2 vs 16.4 GFLOP/s): with a single vector per tile, the loop overhead outweighs the benefit.
- **Tile-128 spill (H7): the spill is real, but it does not make 128 lose everywhere.**
  - At 1%, tile 128 loses 20% on 1 thread (24.7 → 19.8) and 15% on 12 (223.2 → 190.8). At 10% it is the best width.
  - The assembly (`reports/kernels_simd.s`, `row_tile<128>`) shows two costs:
    - **In the loop over nonzeros:** GCC keeps 14 of the 16 accumulators in registers and spills 2 to the stack. That adds 2 loads and 2 stores per 16 FMAs, plus a store→load dependency through memory on those two accumulators.
    - **Once per row tile:** `row_tile<128>` is not inlined (tiles 8–64 are). xmm6–xmm15 are callee-saved in the Windows x64 ABI, so each call saves and restores 10 vector registers.
  - The in-loop cost is the same per nonzero at both densities. The per-call cost is spread over 41 nonzeros at 1% and 410 at 10%.
  - At 10%, the per-call cost is small, and making 2 passes over each A row instead of 4 (half the index loads and broadcasts) outweighs the in-loop spill. So 128 wins there narrowly (23.9 vs 23.4 on 1 thread).
  - **The 8-wide leftover-column path also spills:** it keeps its accumulator at `240[rsp]` and does a load, an FMA and a split store per nonzero. This doesn't affect P0 (N = 256 has no leftover columns), but at N = 16 with tile 64 all columns go through it, which may help explain the weak CSR rate at N = 16. C stores are also split into 128-bit halves (`vextractf128`), as GCC does when tuning for Zen.
  - The scalar build points the same way. Tile 8, which fits in scalar registers, is 16% faster than tile 64 at 1% (7.4 vs 6.4) and 9% faster at 10% (6.1 vs 5.6).
- **Column-major B: confirmed.** `csr_bcol` runs at 0.11–0.17× of CSR, i.e. 6–9× slower. Its SIMD gain is only 1.17× at 1% and 1.37× at 10%, against 3.9–4.2× for CSR with row-major B.
- **CSC:** 0.56–0.65× of CSR on 1 thread, but 0.02–0.03× on 12. That is 2.4–2.5× slower than its own 1-thread time (1%: 6.2 → 15.4 ms), because every column chunk re-walks all of A (§7, case 4). It is the clearest case of an optimization that loses.
- **Dense blocking:**
  - `48:2048:4096` is best (61.5 GFLOP/s on 1 thread, 517.8 on 12; explained below). The unblocked ikj loop is 3.3× slower on 1 thread (18.8) and 2.7× slower on 12 (190.9).
  - `480:256:4096` confirms the quantization model of §4.2. It matches the default on one thread (59.0) but drops to 359.0 on 12 (−26%). 4096 / 480 = 8.5 blocks can keep at most about 8.5 of 12 threads busy (71%); the measured ratio is 359.0 / 484.5 = 74%.
  - `6:16:16` is the worst at 10.9 GFLOP/s.
  - `dense_naive` gets 1.00× from SIMD: its inner loop is a strided reduction that GCC does not vectorize without reassociation (`reports/vector_summary.csv` shows no packed-256 instructions in it).

**The kc = 2048 blocking beats the default (`48:256:4096`).** Measured (`summary.txt` [6]): 517.8 vs 484.5 GFLOP/s on 12 threads (+6.9%) and 61.5 vs 59.3 on 1 thread (+3.7%). The prediction above (L1 spill) was wrong, for three reasons:
- **The spill does not hurt.** The micro-kernel needs 2 B loads per 12 FMAs, which L2 sustains. The 128 KB micro-panel plus the 384 KB A block (48 × 2048 × 4 B) exactly fill the 512 KB L2, leaving it no spare room. The packed B panel is kc × N = 2 MB, still within one CCX's L3 (nc is capped at N = 256).
- **Fewer passes over C.** C is read and written once per kc panel: K/kc = 16 times with kc = 256, 2 times with kc = 2048. The 6×16 micro-tile also loads and stores C once every 256 k-steps instead of every 2048. This is the whole gain on 1 thread.
- **Fewer barriers.** Each kc panel costs 2 team barriers (B packed, then B released), so 32 per multiply against 4. With a team-wide synchronization costing tens of µs on this machine (§8, wait policy), that is ~1 ms of a ~17.7 ms multiply. This is consistent with the gain being twice as large on 12 threads.

The default stays at kc = 256 for all other experiments, because the blocking was fixed before the final run. **Effect on the break-even:** d\* ∝ 1/R_dense (§6) and the CSR rate is nearly flat between 30% and 50%, so the faster dense kernel would lower the uniform crossover from 37.4% to ~35.0% on 12 threads and from 33.4% to ~32.2% on 1 thread. The conclusions do not change.

### 4.7 Load balance on skewed structure

![Load balance](plots/07_load_balance.png)

*Figure 7. CSR (SIMD build, d = 1%) GFLOP/s vs threads for the three schedules. Left: power-law rows in random order. Right: heaviest rows first. Dotted line: uniform matrix.*

Measured (`summary.txt` [7]; SIMD build, d = 1%, 12 threads, GFLOP/s):

| | static | dynamic | nnzbal |
|---|---|---|---|
| powerlaw | 181.4 | 188.1 | 202.7 |
| powerlaw_sorted | 33.4 | 98.6 | 183.2 |

- **H4: confirmed.**
  - On sorted rows a static schedule is 5.5× slower than `nnzbal`. Even at 12 threads it takes 71% of its own 1-thread time (23.7 / 33.4 GFLOP/s).
  - That matches the generator: with 12 equal row ranges, thread 0's 342 rows hold 67% of the nonzeros (4096 = 12 × 341 + 4, so OpenMP gives the first 4 threads 342 rows).
- `nnzbal` recovers 90% of the unsorted rate (183.2 / 202.7).
- With unsorted rows, all three schedules land within 12% of each other.
- **`dynamic` levels off at ~0.86 ms from 6 threads up** (threads sweep). The heaviest 16-row chunk sets the runtime: the first chunk holds 26.8% of all nonzeros (5 rows are full), about 25% of the 1-thread time. A smaller chunk for the head of the matrix would fix it; not tested.
- The remaining 10% gap for `nnzbal` (183.2 vs 202.7) probably comes from balancing on nonzeros (plus one per row), which underweights the per-row cost of loading and storing C.


### 4.8 Conversion cost and amortization

![Conversion](plots/08_conversion.png)

*Figure 8. Left: generation, dense→CSR (1 and 12 threads), CSR→CSC and CSR→dense vs density, with one dense GEMM and one CSR SpMM for scale. Right: multiplies with the same A needed to repay the dense→CSR conversion.*

**Model.** If A arrives dense, the sparse path costs t_conv + n·t_csr and the dense path costs n·t_dense. Conversion is amortized after **n\* = t_conv / (t_dense − t_csr)** multiplies, or never if t_csr ≥ t_dense.

**Cost of dense→CSR.**
- It reads A twice (one count pass, one fill pass), so its lower bound is 8·M·K bytes / bandwidth: about 3–5 ms for P0 at full-chip bandwidth.
- The fill pass branches on `a != 0`. Near 50% density that branch is unpredictable, so conversion should be slowest there and faster again at 100% (hypothesis 6).

Measured (`summary.txt` [8]; 12 threads unless marked; one dense GEMM = 18.0 ms on 12 threads, 144 ms on 1):

| Density | Convert | CSR multiply | n\* | Conversion cost in sparse multiplies |
|---|---|---|---|---|
| 0.1% | 2.56 ms | 0.098 ms | 0.14 | 26.1 |
| 1% | 2.68 ms (1T: 15.4) | 0.386 ms | 0.15 (1T: 0.11) | 6.9 (1T: 4.5) |
| 10% | 3.54 ms | 3.81 ms | 0.25 | 0.9 |
| 20% | 4.75 ms | 9.28 ms | 0.54 | 0.5 |
| 30% | 6.33 ms | 14.77 ms | 1.95 (1T: 4.40) | 0.4 |
| ≥ 50% (past the crossover) | | ≥ dense | never | |

- **Cheap relative to dense, expensive relative to sparse: confirmed.** At 1%, conversion takes 2.7 ms against 18.0 ms for one dense GEMM, but it costs as much as 6.9 sparse multiplies (26 at 0.1%).
- **Conversion runs at the DRAM roof:** about 50.7 GB/s counting its two passes over A plus the CSR output, against a 49.5 GB/s read ceiling.
- **Pays back within the first multiply at low density: confirmed** (n\* = 0.14–0.25 up to 10%).
- **Never pays near the crossover: confirmed.** n\* first passes 1 between 20% and 30% (1.95 at 12 threads, 4.40 on 1), diverges at the crossover, and is undefined from 50% up.
- **Small N: not supported against our dense kernel** (n\* = 0.54 at 12 threads, 0.87 on 1; details below). This is not because conversion is cheaper than predicted. Our dense GEMM is a poor GEMV.
- **50% branch bump: confirmed on 1 thread.**
  - Conversion takes 77.5 ms at 50%, against 57.2 ms at 30% and 58.7 ms at 70% (+33%).
  - At 12 threads the bump is smaller (8.17 ms against 6.77 ms at 70%), since memory bandwidth hides part of the misprediction cost. The 100% point at 12 threads is 8.05 ms, because twice as much CSR output is written as at 50%.
  - Without branch-miss counters (§9) or a branchless variant, this is consistent with the data rather than demonstrated.

**Generation** (`gen_csr`) is reported separately and is not counted as conversion cost.

**Small N.** Hypothesis 6 expected conversion to cost about one dense multiply here, because dense GEMV is a single pass over A, so it would need several reuses. Measured at N = 1, d = 1% (`shape_summary.csv`; `summary.txt` [9]):
- **Multiply times:** t_dense = 18.0 ms on 1 thread and 5.06 ms on 12; t_csr = 0.33 ms and 0.097 ms.
- **Conversion:** 15.4 ms and 2.68 ms at 1% (§4.8; independent of N), i.e. 0.86× and 0.53× of one dense GEMV.
- **Break-even:** n\* = 0.87 (1T) and 0.54 (12T).
- **Why dense GEMV is so slow here:** the dense kernel is not a GEMV kernel. Its 6×16 micro-kernel pads B to 16 columns, so at N = 1 it does 16× the useful FLOPs (15/16 of them on zeros). The dense time on 1 thread is about the same, ~18 ms, at N = 1, 4 and 16. The useful rate therefore scales with N/16: 1.9, 7.4 and 29.6 GFLOP/s, which is ~30 GFLOP/s executed in all three cases (`summary.txt` [9]). On 12 threads the tiled kernel streams A at only 13.3 GB/s (64 MB in 5.06 ms), while conversion reads the same A twice at ~50 GB/s. A real GEMV kernel would be bound by streaming A once, 64 MB at 16.2 GB/s ≈ 4.1 ms on 1 thread. Against that, n\* = 15.4 / (4.1 − 0.33) ≈ 4 multiplies instead of 0.87. On 12 threads (64 MB at 49.5 GB/s ≈ 1.36 ms) it would be 2.68 / (1.36 − 0.10) ≈ 2.1 instead of 0.54. So the measured n\* < 1 at small N reflects the padded dense baseline, and the "needs several reuses" expectation still holds against a dedicated GEMV.

### 4.9 Shapes and the N sweep

![Shapes](plots/09_shape.png)

*Figure 9. Left: useful GFLOP/s vs N for CSR (d = 1%) and dense tiled, M = K = 4096. Right: CSR AI_min vs N.*

- CSR AI_min grows with N until the 8 bytes per nonzero are amortized (§5); AI_noreuse stays ≈ 0.5.
- At N = 1, SpMM is SpMV: bandwidth-bound, and narrower than the 8-wide tile, so it runs through the leftover-column (tail) code path.
- Dense GEMM at small N becomes GEMV, which is memory-bound on A.
- For large N or a wide A, B outgrows one CCX's L3, and CSR then streams B rows from DRAM.

Measured (`summary.txt` [9]; SIMD build, 12 threads):
- **N sweep (M = K = 4096, d = 1%):**
  - CSR: 3.5 / 13.5 / 53.9 / 146 / 227 / 38.1 GFLOP/s for N = 1, 4, 16, 64, 256, 1024. Dense: 6.6 / 26.6 / 103 / 292 / 484 / 599.
  - At N ≤ 16 a CSR multiply stays at about 0.1 ms, close to the 12-thread fork/join floor (§8).
  - At N = 1024 CSR collapses 6×, because B becomes 16 MB, twice the L3 of one CCX. This is the same L3 cliff as in §4.4, triggered by N instead of K.
  - CSR still wins on time at 1% (9.0 vs 57.4 ms), but the rate-model estimate d\* ≈ R_csr(1%) / R_dense falls from 47% (227 / 484) at N = 256 to about 6% (38.1 / 599) at N = 1024. (The measured P0 crossover, from the full density sweep, is 37.4%.)
- **Tall (M = 16384, K = 1024; B = 1 MB):** CSR's best shape, at 26.9 GFLOP/s on 1 thread and 254 (1%) / 277 (10%) on 12. At 10%, CSR is 5.0× faster than dense (3.1 vs 15.6 ms).
- **Wide (M = 1024, K = 16384; B = 16 MB):**
  - CSR drops to 32.1 (1%) / 28.1 (10%) GFLOP/s on 12 threads.
  - Dense reaches only 339.6 here, because 1024 rows make just 22 blocks. Even so, at 10% dense beats CSR (25.3 vs 30.6 ms).
  - The crossover falls from 37.4% on square matrices to below 10%, mainly because B outgrows the CCX L3. This is a second failure case next to CSC: the same density favours CSR on one shape and dense on another.

### 4.10 GPU / CUDA (optional bonus)

**Question.** Does the dense-vs-sparse answer change on a GPU, where FP32 peak and memory bandwidth are each roughly an order of magnitude above the CPU's, but data must cross PCIe first?

**Hardware.** NVIDIA GeForce RTX 3060 Ti (Ampere GA104, compute 8.6): 38 SMs, 8 GB GDDR6 on a 256-bit bus, 3 MB L2, 48 KB shared memory per block, PCIe 3.0 ×16 (the X399 platform's limit). Driver 616.64. Measured ceilings are in `gpu_summary.txt [1]`:
- FP32 FMA peak 17.9 TFLOP/s [median 13.2];
- DRAM read 419 GB/s [323], copy 403 GB/s [352];
- pinned host-to-device 13.1 GB/s [13.1], device-to-host 4.7 GB/s [4.6];
- ridge point 42.6 FLOP/B (FMA peak / DRAM read).

Against the card's ratings:
- **FP32:** the best FMA peak is above the 16.2 TFLOP/s rated at the 1.665 GHz boost clock, because the card boosts to ~1.9 GHz under this load. The median (13.2 TFLOP/s) reflects run-to-run clock variance.
- **DRAM:** read reaches 94% of the rated 448 GB/s and copy 90% (medians 72–79%).
- **PCIe:** host-to-device runs at 13.1 GB/s, 32× slower than GPU memory. Device-to-host reaches only 4.7 GB/s. That copy uses pinned buffers and `cudaMemcpy` (checked in `gpu/gpu_bench.py`), so the low value is a property of this platform, not a measurement artifact. Its cause was not identified.

The ceilings use the best of the 3 runs, with the median shown in brackets. The FMA-peak kernel varied up to 1.8× between runs, while the SpMM/GEMM measurements varied about 9% (median run-to-run spread). The slow peak runs were most likely disturbed by display (WDDM) or power-management activity on a GPU that also drives the desktop. Run 1 reached about 97% of the theoretical 4864 cores × 2 FLOP × ~1.9 GHz.

**Toolchain.** The kernels are our own CUDA C (`gpu/kernels.cu`), compiled at run time by NVRTC through CuPy's `RawModule`. This avoided installing the CUDA Toolkit and Visual Studio (nvcc's required host compiler on Windows) on the due date. The device code is ordinary CUDA C, and NVRTC is the same front end nvcc uses. cuBLAS SGEMM and cuSPARSE SpMM serve only as references, like BLAS on the CPU side. cuSPARSE is called directly through its generic `cusparseSpMM` API with **row-major** dense descriptors. CuPy's own `csr @ B` path supports only column-major and transposes B and C on every call, which made cuSPARSE look about 5× slower than it is (caught during development; see §11).

**Kernels (ours).**

| Kernel | Mapping | Why |
|---|---|---|
| `gemm_naive` | 1 thread per C element | Baseline: B reads coalesced, no reuse |
| `gemm_tiled` | 64×64 C tile per 256-thread block, BK = 16 slabs of A (transposed) and B in shared memory, 4×4 register tile per thread, float4 shared loads | The GPU analogue of BLIS packing and the 6×16 micro-kernel: each staged value is reused 64× from shared memory, and each shared load feeds 4 FMAs |
| `spmm_csr_rowthread` | 1 thread per row, loops over N | The "direct port" of the CPU loop: the negative case (only M threads, uncoalesced B, one heavy row serializes the kernel) |
| `spmm_csr_scalar` | 1 thread per C element, j fastest | Coalesced B rows and C writes; every thread re-reads the row's index list from cache |
| `spmm_csr_warp` | 1 warp per row; 32 (col, val) pairs loaded per coalesced load and broadcast with `__shfl_sync`; lane l keeps 8 columns of the C row in registers | The GPU analogue of the CPU register tile: the index list is read once, every B access is a 128-byte coalesced transaction, and accumulators stay in registers |

**Method.** These mirror the CPU experiments:
- **Problem:** the same P0 (M = K = 4096, N = 256), the same five structures and the same 12-point density list. The generator uses the same distributions but a different RNG stream.
- **Timing:** CUDA events around back-to-back launches, with trials of at least 30 ms (300 ms for the peaks). Each process first runs a ~2 s warm-up so GPU Boost leaves idle clocks. 5 trials per process, 3 fresh processes, and the median of medians is reported.
- **Correctness:** checked against an fp64 reference with the same γ_K·|A||B| bound as the CPU. The verify pass covers odd sizes, N = 1–300 and d = 0–100% for every kernel.
- **PCIe:** measured with pinned host buffers (`cudaMemcpy`).
- **Other sweeps:** the size and shape sweeps reuse the CPU's design (M = K from 256 to 16384, and N from 1 to 1024).

Results:
- **Correctness (`gpu_summary.txt [2]`):** the verify pass ran 380 cases (odd sizes, N = 1–300, all structures, d = 0–100%, every kernel). Over 1139 checked rows, the largest `err_ratio` is 0.031, with 0 failures. The GPU kernels sum in a different order from the CPU, but the γ_K bound holds for any summation order (§3), so the same test applies.
- **Dense kernels (`[3]`, `[5]`; P0):**
  - **Against cuBLAS:** our tiled GEMM reaches 6402 GFLOP/s, 65% of cuBLAS (9785); the naive GEMM reaches 1049 GFLOP/s, 11%. A hand-written 64×64 tile without double-buffering or async copies was expected to land well below cuBLAS; the gap is the price of the missing pipelining.
  - **Against the best FMA peak:** cuBLAS reaches 55% (74% of the median peak), our tiled GEMM 36% and the naive GEMM 5.9%.
  - **Against the CPU:** the GPU GEMM is 13.4× (ours) to 20.5× (cuBLAS) faster than the 12-thread CPU GEMM (476.8 GFLOP/s).
- **Sparse kernels (`[3]`, `[5]`; P0, uniform, d = 1%):**
  - **Rates:** `csr_warp` reaches 577 GFLOP/s, 110% of cuSPARSE (524), but only ~3% of the FMA peak. Every nonzero gathers a 1 KB row of B, and B (4 MB) is larger than the 3 MB L2.
  - **Thread-per-row** is the slowest mapping, as expected from its uncoalesced B reads and only M threads: `csr_rowthread` takes 2.41 ms against 0.149 ms for `csr_warp`, 16× slower.
  - **Against the CPU:** kernel only, the best GPU CSR is 2.2–2.9× faster than the 12-thread CPU CSR at 0.1–10% density, far less than the dense gain.
- **Break-even density (`plots/10_gpu_density.png`, `[4]`):** the GPU's crossover is far lower than the CPU's. As in §6, d\* ≈ R_sparse / R_dense, and the GPU's dense rate grows 13–20× over the CPU while its sparse rate grows only 2–3×. A more compute-rich machine needs a sparser A before sparse wins.

  | Crossover | uniform | banded | block | powerlaw | powerlaw_sorted |
  |---|---|---|---|---|---|
  | GPU, ours (best CSR vs tiled GEMM) | 11.9% | 21.8% | 21.0% | 6.05% | 7.78% |
  | GPU, library (cuSPARSE vs cuBLAS) | 6.2% | 7.75% | 7.49% | 5.95% | 5.97% |
  | CPU, 12 threads | 37.4% | 74.7% | 70.7%¹ | 49.5% | 38.2% |

  ¹ `gpu_summary.txt` reports 70.1%, because it interpolates from the nominal 70% density point instead of the measured 70.6% that `summary.txt` uses.

  Our crossover sits above the library's mostly on banded and block matrices, and not because our sparse kernel is weak there. Warp-per-row reaches 1230–1400 GFLOP/s on them at 5–30%, 1.4–2.1× cuSPARSE (660–905; mostly 1.8–2.0×), because neighbouring rows reuse B rows from cache. Combined with our weaker GEMM (65% of cuBLAS), that raises d\*.
- **Skew (`10_gpu_density.png`, powerlaw_sorted panel):** warp-per-row hands each heavy row to a single warp. A full 4096-nonzero row then runs serially on one warp while the rest of the GPU idles, the GPU version of the static-schedule imbalance in §4.7. Thread-per-element spreads a heavy row over N/32 warps. Measured at d = 1%:
  - **Sorted power-law rows:** `csr_warp` reaches 80 GFLOP/s against 289 for `csr_scalar` (3.6× slower) and 467 for cuSPARSE.
  - **Random-order power-law rows:** 53 against 198 and 432.
  - **At 0.1%:** warp-per-row is 14–16 GFLOP/s on both power-law structures, against 121–142 for cuSPARSE.
  - **Least sensitive to structure:** cuSPARSE, at 432–524 GFLOP/s across uniform, powerlaw and powerlaw_sorted at 1%, against 53–577 for `csr_warp` and 198–481 for `csr_scalar`.
- **Roofline (`11_gpu_roofline.png`, `[5]`):** share of the roof at AI_min:
  - **`csr_warp`:** 44.9% at 0.1%, 15.6% at 1%, 4.0% at 10% and 7.7% at 100%. From 0.1% to 10% the share falls, because AI_min grows while the real traffic, a B row per nonzero, does not shrink.
  - **Dense:** cuBLAS reaches 54.8%, our tiled GEMM 35.8% and the naive GEMM 5.9%.
- **End to end vs CPU (`12_gpu_end_to_end.png`, `[6]`, `[7]`):** "e2e" adds the PCIe copies of A and B to the GPU and C back. PCIe 3.0 is far slower than on-card memory, so at low density the copies cost more than the multiply, and the GPU wins only when operands stay resident. This is the GPU version of the conversion-amortization argument in §4.8.

  | Density | CPU, 12 threads | GPU kernel only | GPU e2e |
  |---|---|---|---|
  | 0.1% | 0.098 ms | 0.045 ms (2.2×) | 1.507 ms (0.07×) |
  | 1% | 0.386 ms | 0.149 ms (2.6×) | 1.705 ms (0.23×) |
  | 10% | 3.807 ms | 1.303 ms (2.9×) | 3.803 ms (1.00×) |
  | 50% | 18.015 ms | 1.342 ms (13.4×) | 7.812 ms (2.31×) |
  | 100% | 18.015 ms | 1.342 ms (13.4×) | 7.819 ms (2.30×) |

  - **At 1%:** PCIe is 91% of the e2e time (~1.56 ms). The 4 MB of C coming back alone takes ~0.9 ms at the measured 4.7 GB/s, more than the CPU's whole SpMM (0.386 ms). Even with A resident, a multiply that still moves B and C costs 1.47 ms against 0.386 ms on the CPU, so the GPU only wins if B and C stay on the device too.
  - **Dense (50–100%):** the GPU wins 2.3× including transfers (7.8 vs 18.0 ms). Shipping the 64 MB dense A takes 5.2 ms of that. The slow device-to-host copy of C adds ~0.6 ms over what 13 GB/s would cost; at that speed the win would be ~2.5×.
  - **Format crossover:** shipping CSR costs as much as shipping dense at 48.9% density, as expected from 8 bytes per nonzero against 4 per entry.
- **Working set (`13_gpu_shape_size.png`, `[9]`; d = 1%, N = 256):**
  - **Small problems:** they cannot fill 38 SMs × 48 warps, so throughput rises steeply with size: `csr_warp` from 34 GFLOP/s at M = K = 256 to 622 at 4096, and our tiled GEMM from 1823 to 6754 GFLOP/s.
  - **Sparse drop:** sparse throughput falls one size later than the L2 capacity suggests. B is already 4 MB (more than the 3 MB L2) at M = K = 4096, where `csr_warp` peaks. It drops at 8192 (B = 8 MB; 393 GFLOP/s) and 16384 (253). cuSPARSE follows the same pattern (522 → 487 → 279).
  - **Dense:** our tiled GEMM stays within 4993–6754 GFLOP/s from M = K = 1024 up.
- **N sweep (`13_gpu_shape_size.png`, `[8]`; d = 1%, M = K = 4096):**
  - **N = 1:** warp-per-row leaves 31 of its 32 lanes idle (SpMV needs lanes over nonzeros, not columns). It reaches 6 GFLOP/s, against 18 for `csr_scalar` and 17 for cuSPARSE. The dense kernels are mostly padding: our 64-wide tiles do 1/64 useful work (81 GFLOP/s), and cuBLAS reaches 199.
  - **Larger N:** sparse throughput rises with N up to 256 (`csr_warp` 581 GFLOP/s), then falls at N = 1024, where B is 16 MB (292). `csr_scalar` peaks earlier (541 at N = 64). cuSPARSE keeps rising (550 at 1024).

### 4.11 Hypotheses vs results

| | Prediction (§1) | Result | Verdict |
|---|---|---|---|
| H1 | SIMD-only ≈ 4× for dense; 2–4× for CSR | Dense 5.88×; CSR 3.83–4.19× | Dense above the cap, for the reason the hypothesis allowed (scalar GEMM at 60% of its own peak, §4.2); CSR at or just above the top of the range |
| H2 | MT-only: dense 10–11×, CSR 6–9×; SMT adds nothing | Dense 9.93×; CSR 10.4–11.0×; SMT −6% for SIMD dense | Dense just under the range (block quantization); CSR contradicted (not bandwidth-bound); SMT confirmed for SIMD kernels, scalar dense gains 8% |
| H3 | Crossover 20–40% (SIMD); higher for scalar | 37.4% SIMD vs 57.2% scalar (12T) | Confirmed |
| H4 | Banded/block highest; sorted + static collapses, nnzbal fixes it | 74.7% / 70.7% highest; static 5.5× slower, nnzbal at 90% of the shuffled-row rate | Confirmed, except that powerlaw crosses higher than uniform (full rows with sequential columns) |
| H5 | Steps at K > 512 (L2) and K > 8192 (L3) | No step at L2; sharp step at K = 8192 | Half confirmed |
| H6 | Conversion: a few ms, pays back at low density, never near the crossover, more than one reuse at small N, slowest near 50% | All confirmed except small N (n\* = 0.54 at 12T) | Mostly confirmed; small N fails only against our padded dense kernel (n\* ≈ 2–4 against a streaming GEMV) |
| H7 | B column-major several times slower; best tile 32–64; 128 spills; untiled 1.5–2× slower | 6–9× slower; tile 64 best at 1%, 128 best at 10% despite a spill; untiled 1.37–1.67× | Partly confirmed |
| H8 | GPU dense 15–20×, sparse 2–5×; break-even 5–15%; e2e wins only at high density | 13–21×, 2.2–2.9×, 6–12% for uniform (banded 21.8%, block 21.0% with our kernels); e2e 0.07× → 2.3× | Mostly confirmed (break-even only for uniform) |

## 5. Arithmetic intensity derivations

All values fp32 (4 bytes) with 4-byte indices. F = useful FLOPs. Q = compulsory bytes: each operand read once and C written once (write-allocate would add 4·M·N).

**Dense GEMM:** F = 2MKN, Q = 4(MK + KN + MN).
- P0: F = 8.59 GFLOP, Q = 4(16.8 M + 1.05 M + 1.05 M) = 75.5 MB, so **AI = 114 FLOP/B**.
- The blocked algorithm actually re-reads and re-writes C once per kc panel: K/kc = 16 times, 2·4·MN·16 = 134 MB. Replacing the single C write with this traffic gives Q = 67.1 + 4.2 + 134.2 = 205.5 MB and AI ≈ 42, still compute-bound.

**CSR SpMM:** F = 2·nnz·N.
- A costs 8·nnz + 4(M+1) bytes.
- B costs between 4KN (each row fetched once, perfect reuse) and 4·nnz·N (re-fetched for every nonzero).
- C costs 4MN.

| | AI_min = F / (8nnz + 4(M+1) + 4KN + 4MN) | AI_noreuse = F / (8nnz + 4(M+1) + 4·nnz·N + 4MN) |
|---|---|---|
| P0, d = 0.1% (nnz = 16.8 k) | 8.6 MFLOP / 8.5 MB = **1.0** | ≈ 0.4 |
| P0, d = 1% (168 k nominal) | 85.9 MFLOP / 9.7 MB = **8.8** | ≈ 0.5 |
| P0, d = 10% (1.68 M) | 859 MFLOP / 21.8 MB = **39** | ≈ 0.5 |
| P0, d = 50% (8.4 M) | 4.29 GFLOP / 75.5 MB = **57** | ≈ 0.5 |
| P0, d = 1 | 8.59 GFLOP / 142.6 MB = **60** (upper bound N/4 = 64) | → 2N/(4N + 8) ≈ **0.5** |

The table uses nominal nnz. The measured nnz at 1% (167,245) gives 85.6 MFLOP and AI 8.79, the value in `summary.txt` and the roofline plot. At full density AI_min = 2N / (8 + 4N/M + 4N/K) = 60.2 at P0; it approaches N/4 only when N ≪ M, K.

Consequences:
1. **The format limits intensity.** Even with perfect B reuse, a CSR nonzero costs 8 bytes and yields 2N FLOPs, so SpMM can't exceed N/4 FLOP/B at any density. Dense GEMM is bounded the same way at fixed N, by 2MKN / 4MK = N/2 = 128. So at fixed N, CSR's ceiling is half of dense's, because a nonzero costs 8 bytes (value + index) against 4 for a dense entry. That factor of 2 is also why CSR at d = 1 (60) sits at about half of dense (114). Dense intensity grows with problem size only if N grows too.
2. **At d = 0.1% SpMM is memory-bound even with perfect reuse.** AI_min = 1.0 is below both ridge points (4.1 FLOP/B on 1 thread, 15.7 on 12). The 123–176% "of DRAM roof" values in §4.5 therefore mean B was served from cache.
3. **Cache reuse of B decides SpMM performance, not DRAM.**
   - The real intensity lies between the two columns, depending on how many B-row fetches hit in L1/L2.
   - The register tile changes the unit of a fetch from N floats to W floats, not the number of fetches. It does re-read each A row N/W times, adding 8·nnz·(N/W − 1) bytes, but those re-reads come from L1, so DRAM traffic is unchanged.
   - Banded and block structures raise reuse.

## 6. Break-even model

The two times per multiply are:
- t_dense = 2MKN / R_dense
- t_csr(d) = 2·d·MKN / R_csr(d)

where R is each kernel's useful FLOP rate. They are equal at

**d\* = R_csr(d\*) / R_dense**

So the crossover is the ratio of the two kernels' achieved rates:
- It drops when the dense kernel gets faster (better micro-kernel, SIMD).
- It rises when SpMM gets faster (tiling, structure with B reuse).
- SIMD speeds up compute-bound dense GEMM more than bandwidth-bound SpMM, so **vectorizing both moves the crossover to lower density**. Hypothesis 3 tests this with the scalar vs SIMD rows of Figure 3.

The "rate model" lines in summary.txt [3] list R_csr(d) per density, so d\* can be checked against the interpolated crossover. With the SIMD 1-thread rates, R_csr/R_dense is 19.7/59.6 = 0.33 at 30% and 21.0/59.6 = 0.35 at 50%. So CSR still wins at 30% (0.33 > 0.30) and loses at 50% (0.35 < 0.50), and d\* ≈ 33–35% brackets the interpolated 33.4%. At 12 threads, 174.4/476.8 = 0.37 and 184.0/476.8 = 0.39 bracket the interpolated 37.4%. The model and the interpolation agree.

## 7. AI-resilience checkpoint and negative results

The assignment asks for a case where an apparently optimized implementation loses because of layout, memory bandwidth, sparsity structure or conversion overhead. Four cases were measured:

1. **Layout: CSR with column-major B (`csr_bcol`).**
   - It looks sensible: each output is a sparse dot product, and GCC vectorizes the reduction (`omp simd reduction`).
   - But each nonzero now reads one float from an effectively random row of a 4096-float column, so every FMA costs a full cache line.
   - GCC's Zen+ tuning avoids hardware gathers, so the "vector" loop is scalar loads plus inserts. In `reports/vector_summary.csv`, `spmm_csr_bcol` in the SIMD build is mostly scalar arithmetic.
   - Measured (`summary.txt` [6]): `csr_bcol` runs at 0.11× CSR at 1% and 0.17× at 10% on 1 thread, and 0.12× / 0.17× on 12 threads (12T: 26.4 and 37.7 GFLOP/s).
   - **Scalar vs SIMD build** (`summary.txt` [1]): 2.33 → 2.72 GFLOP/s at 1% and 2.82 → 3.88 GFLOP/s at 10%. In the final run the SIMD build is slightly faster (1.17–1.37×), unlike the smoke runs, where it was slower. Either way it gains far less than the 3.9–4.2× of row-major CSR.
2. **Sparsity structure: static row partitioning on degree-sorted rows.**
   - Measured at 12 threads, d = 1% (`summary.txt` [7]): on `powerlaw_sorted`, `static` reaches 33.4 GFLOP/s against 183.2 for `nnzbal` (5.5× slower), with `dynamic` at 98.6. On the same rows in random order (`powerlaw`), all three are close: 181.4 / 188.1 / 202.7 GFLOP/s.
   - The same code is fine on randomly ordered rows, so testing only uniform or shuffled matrices would never catch it.
3. **Conversion overhead.**
   - A "sparse is faster" result that ignores the dense→CSR conversion is wrong for one-shot use when A arrives dense.
   - Measured (`summary.txt` [8], uniform, P0): n\* > 1 only at 30% density, where n\* = 4.40 on 1 thread and 1.95 on 12 threads.
     - From 50% up, CSR never beats dense.
     - From 0.1% to 20%, n\* = 0.10–0.67, so a single multiply including the conversion already beats one dense GEMM.
4. **Memory bandwidth: the CSC variant.**
   - CSC is the "natural" alternative format, but the scatter into C rows forces threads to split C's columns, so every thread streams all of A.
   - Measured (`summary.txt` [6]): at 12 threads, `csc` reaches 5.6 and 6.3 GFLOP/s at 1% and 10%, 0.02–0.03× CSR, slower than its own 1-thread run (13.8 and 15.1). On 1 thread it is 0.56× and 0.65× CSR, so almost all of the loss comes from the parallelization.
   - **First suspect, false sharing, was tested and rejected.**
     - The first version rounded the chunk width to 8 floats. At N = 256 and T = 12 that gave 24-float (96 B) chunks, so neighbouring chunks shared a cache line of every C row, and threads on different CCXs wrote the same lines.
     - Rounding to 16 floats (64 B) puts every chunk edge on a line boundary (C is 64 B aligned, a C row is 1 KB). It also leaves 8 chunks of 32 floats instead of 11, so only 8 of the 12 threads get work.
     - The fixed kernel moved from 5.4 → 5.6 GFLOP/s at 1% and 5.7 → 6.3 at 10% (layout experiment re-run with the fix; the old rows are superseded). False sharing cost at most ~10%, not the ~36–40× gap (CSR/CSC at 12 threads: 222/5.6 at 1%, 226/6.3 at 10%).
   - **Bandwidth is not the limit either.** Each thread reads A (1.4 MB at 1%) plus a 128 B slice of every B row and every C row (0.5 MB each). Eight threads together move about 20 MB in 15 ms, about 1.3 GB/s, far below the 49.5 GB/s DRAM ceiling.
   - **What does explain it: the column split duplicates the per-nonzero work.**
     - Every chunk is a full pass over A, so the critical path is one pass over all 167,245 nonzeros whatever the thread count.
     - On 1 thread that pass handles a full 256-float row per nonzero in 6.2 ms, 37 ns per nonzero.
     - On 12 threads each chunk handles only 32 floats per nonzero, yet takes ~15 ms, ~92 ns per nonzero. The cost is per nonzero (index load, one random C row, one B row), not per float, so cutting the width 8× saves almost nothing.
     - Why each nonzero is 2.5× slower when 8 threads run at once was not isolated (no counters; §9).
   - The lesson: a race-free parallelization can be correct and still unable to scale. Here the critical path does not shrink with T, and no layout fix changes that. CSC needs row ownership of C (per-thread C copies, or atomics) or a conversion to CSR.

**Development negative result: code generation.**
- The first 6×16 AVX2 micro-kernel kept its accumulators in an array, `__m256 c[6][2]`. It looked like textbook code.
- GCC 13 kept the array on the stack and stored all 12 accumulators every k iteration: 24 store µops per 12 FMAs, on a core that does one store per cycle.
- It ran at **~29 GFLOP/s, 44% of the 66 GFLOP/s single-core peak**. With 12 named accumulators, GCC keeps them in registers and the same algorithm reaches **~57 GFLOP/s, 86%** (development measurements at P0, 1 thread; final numbers are in Figure 1).
- Because d\* ∝ 1/R_dense (§6), **this fix halves the break-even density.** A benchmark built on the slow kernel would have reported sparse winning up to twice the true density.
- It was found by reading the assembly: `vmovups [rax+…], ymm` stores sat inside the FMA loop.

The scalar baseline had the mirror-image trap. A `float acc[64]` tile lives in memory, which made scalar CSR look about 2× slower and would have inflated the SIMD-only speedup. The scalar tile now uses 8 register accumulators per pass.

## 8. Design pitfalls and decisions

- **Pinning on Windows:** libgomp silently ignores `OMP_PLACES`/`OMP_PROC_BIND` on MinGW, so "pinned" runs would really be unpinned. Pinning is therefore done inside the parallel region, using the core/L3 map from `GetLogicalProcessorInformationEx`, and `pin_ok` is recorded for every row.
- **Wait policy:** the user-level `OMP_WAIT_POLICY=PASSIVE` puts idle threads to sleep. Each parallel region then pays a wake-up, which dominates sub-millisecond multiplies at 12 threads. `run_all.ps1` uses the libgomp default for the benchmark processes and records the choice.
  - **Remaining fork/join floor, checked against `OMP_WAIT_POLICY=ACTIVE`** (`data/raw_cscfix/waitpolicy.csv`; 2 alternating runs per policy, same session):
    - With the default policy, a 12-thread CSR call never takes less than ~65–70 µs. At M = K = 256, d = 1% it takes 66–70 µs (4.9–5.2 GFLOP/s), against 16 µs on 1 thread.
    - ACTIVE (threads always spin) gives the same 68–71 µs. At M = K = 1024 both policies take 81–86 µs. At P0, d = 0.1% (~100 µs), ACTIVE is 4–14% faster per run (89.4–89.7 vs 78.6–86.4 GFLOP/s).
    - So the floor is not thread wake-up: back-to-back calls already find the libgomp default spinning. It is the cost of one parallel region over 12 threads on 2 dies, plus whatever the first touches of shared data cost after the previous call. Its parts were not separated.
    - Practical consequence: on this machine, multiplies shorter than ~0.1 ms should run on fewer threads.
- **Every measurement is checked:** a wrong but fast kernel would win the break-even plot, so C is NaN-filled before each run and sampled against the double reference afterwards.
- **The SIMD/scalar split is enforced:** `build.ps1 -Verify` fails if the scalar binary contains packed FP arithmetic.
- **The dense baseline has to be strong:** the break-even density scales with 1/R_dense (§6), so a weak GEMM changes the conclusion, not just the numbers.
- **`nnzbal` weights each row as nnz + 1,** so long runs of empty rows still cost something.
- **CSC parallelization:** the race-free choice (splitting C's columns) caps parallelism at N / (chunk width) chunks, where the chunk width is N/T rounded up to 16 floats: 8 chunks at N = 256 and T = 12 (21.3 rounded up to 32), and every chunk re-walks all of A (§7, case 4). Atomics or per-thread copies of C would cost more memory traffic. Chunks are rounded to whole cache lines. The first version rounded to 8 floats and falsely shared C lines, which cost up to ~10%.

## 9. Limitations

- No hardware counters: uProf needs administrator rights. Cache behaviour is inferred from working-set steps and roofline intensities.
- One machine, one compiler (GCC 13.1). The SIMD kernels are AVX2 intrinsics.
- Times are for warm-cache, repeated multiplies. A one-shot multiply on a cold A would add DRAM time to both paths.
- The matrices are synthetic: the power-law generator mimics graph degree skew, but not graph column locality. No real SuiteSparse matrices were tested.
- No SpGEMM (optional). The GPU part (§4.10) uses NVRTC run-time compilation instead of nvcc, and its matrices come from a numpy generator with the same distributions as the CPU generator but a different RNG stream.
- The GPU also drives the display (Windows WDDM), and consumer GeForce cards run CUDA work in the P2 state, with a lower memory clock than in games. The GPU's clock and utilization before and after the run are in `data/raw/gpu_env.txt`. No GPU hardware counters were collected (Nsight Compute is not installed).
- **Anomalies and noise in the final data:**
  - **Correctness and pinning are clean.** 1692 bench rows were checked against a double-precision reference: 0 flagged (err_ratio > 1 or pin_ok = 0), maximum err_ratio 0.0057. Both test suites pass (51,912 checks each). On the GPU the maximum err_ratio is 0.031 across 1139 checked rows.
  - **The clock was stable:** 4.245 GHz at the start, 4.233 at the end (−0.3%).
  - **CPU spread:**
    - 41 of 662 CPU configurations (6%) have a min–max spread above 10% of the median. 32 of them are 12-thread runs, mostly block and banded CSR (up to 46%).
    - The largest is `csr_to_csc` at 0.1% on 1 thread (48% of a 0.06 ms call). The pattern is nearly always one slow run, with t_min close to the median.
    - The error bars are the min and max of 3 per-run medians, each the median of 5 trials (per-run trial min/max are in the raw CSVs). With 3 points per bar, bimodal behaviour cannot be told apart from a single outlier.
  - **GPU noise:** 98 of 682 GPU configurations exceed a 20% spread. The FMA-peak benchmark varies most: 17.9 TFLOP/s in the best run against a 13.2 median. The GPU roofline uses the best run and is labelled as such (§4.10).
  - **Non-monotonic results:**
    - Uniform CSR speeds up again at 70% and 100% density (sequential columns, §4.3).
    - `csr_to_csc` takes 3.8× longer at 100% than at 70% (467 vs 122 ms) for 1.4× the nonzeros. Not explained.
    - CSC slows down with more threads (§7, case 4).
    - 24 threads (SMT) is slower than 12 for the SIMD dense and uniform/unsorted CSR kernels. Sorted power-law rows with `static` (+12%) or `nnzbal` (+1%) are the exceptions.

## 10. Practical recommendations

1. **Sparse wins only below the crossover:** with a good dense GEMM, about 33–37% for uniform sparsity on this machine (1 and 12 threads; ~32–35% with the kc = 2048 blocking), not the often-quoted 1–10%. Above it, store A dense.
2. **Measure the crossover with your own dense kernel and thread count.** It moves with SIMD, with threads and with structure (§4.3).
3. **For CSR SpMM:** keep B row-major, register-tile 32–64 columns of C, and use nnz-balanced row partitions. Reorder rows or use banded/block sparsity where possible, because B reuse is what sets the rate.
4. **Converting is cheap against dense GEMM, not against sparse:** at 1% the conversion pays back within the first multiply (n\* = 0.11–0.15) but costs as much as 4.5–6.9 sparse multiplies, so build A in CSR directly when possible. Near the crossover (30%) it needs 2–4.4 multiplies. For SpMV, against a proper streaming GEMV, it needs ~2–4 reuses (§4.8).
5. **Check B against one CCX's L3 (8 MB):** once B outgrows it (large K or N, wide A), CSR's rate falls 2–6× and the crossover drops below 10% (§4.4, §4.9).

## 11. AI-use note

**Tool.** Claude Code & Claude Opus 5.5

I made my hypotheses, ran the final measurements, analyzed the results, and wrote the conclusions from my data. Claude was used to research the upper-level design, how my specific computer build could affect the results, and to polish up my report rough draft. The code (`src/`, scripts, `make_plots.py`), comments and the README were also generated with Claude from the assignment text, my earlier projects (whose conventions and numbers it reused), and the machine description. Claude was also used to transfer the report to markdown, as I am unfamiliar with the syntax.

**AI mistakes caught during development, and how:**

| # | What went wrong | How it was caught / fixed |
|---|---|---|
| 1 | Dense micro-kernel accumulators spilled to the stack every iteration (44% of peak) | Rate far below peak; the assembly showed stores in the FMA loop; rewritten with named registers (86%) |
| 2 | Scalar CSR tile used a memory array, so the scalar baseline was about 2× too slow and the SIMD-only speedup inflated | Scalar rate far below scalar peak; rewritten with 8 register accumulators |
| 3 | The real-valued test subset selector (`case % 3`) was aliased with the density loop and ran **zero** real-valued cases | Quick test printed "max error 0"; switched to an independent RNG; the suite now fails if no real-valued case runs |
| 4 | `run_all.ps1` used `$K`/`$N`/`$Out`, and PowerShell names are case-insensitive, so loop variables `$k`/`$n`/`$out` overwrote them (K became "gpu") | First smoke run failed with `stoi` errors and a missing output path; sizes renamed `$PM/$PK/$PN` |
| 5 | `vec_summary.py` ignored non-inlined helpers (`micro`, `csr_rows`) and reported "no FMA" for the SIMD GEMM | Contradicted the measured speed; helpers now attributed to their kernels |
| 6 | The L2 bandwidth ceiling first came out at 11 GB/s: a 64 KB read per call was dominated by fork/join cost | Implausible value; passes now repeat inside one parallel region |
| 7 | GPU: cuSPARSE was called through CuPy's `csr @ B`, which only supports column-major dense operands and transposes B and C on every call, so cuSPARSE looked ~5× slower than our kernel | Implausibly low reference rate; read CuPy's source; now calls `cusparseSpMM` directly with row-major descriptors |
| 8 | GPU: the transfer experiment built the CSR matrix before copying its arrays to the device; recycled pool memory held the previous density's row pointers | CuPy's index validation raised "last index pointer exceeds data size"; copy now happens first |
| 9 | GPU: the FP32 peak kernel spent issue slots on loop-counter integer ops (62% of theoretical), and the first measurement in a process ran at idle clocks, so cuBLAS appeared *above* the "peak" | The roofline had a point above the roof; the loop is now unrolled ×16 and every process warms the GPU up for ~2 s first |
| 10 | GPU: development measurements varied by 2× because a game (Destiny 2) held the GPU at 25–42% utilization | `nvidia-smi` showed utilization and the process; `run_gpu.ps1` now records GPU utilization and warns about GPU-heavy processes before starting |

## 12. Reproducibility

```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1            # bin\spmm_scalar.exe, bin\spmm_simd.exe
powershell -ExecutionPolicy Bypass -File .\run_all.ps1          # verify + tests + all experiments -> data\raw\
py -3.12 plots\make_plots.py                                    # data\processed\ + plots\
# optional GPU part (one-time setup, then ~7 min):
powershell -ExecutionPolicy Bypass -File .\gpu\setup_gpu.ps1     # .venv-gpu with CuPy + CUDA 13 wheels
powershell -ExecutionPolicy Bypass -File .\gpu\run_gpu.ps1       # data\raw\gpu.csv -> plots 10-13, gpu_summary.txt
```

- Raw data, plus `env.txt`, is in `data/raw/`. Processed tables and `summary.txt` are in `data/processed/`. Vectorization evidence is in `reports/`.
- `data/smoke/` holds development smoke-run output and is not used for results.
- Run on an idle machine, plugged in, with the same power plan as Projects 1–2.
- A full run took 22.2 minutes for the CPU part (`env.txt`), plus 5.1 minutes for the optional GPU part (`gpu_summary.txt`).
