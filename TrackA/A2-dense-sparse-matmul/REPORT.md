# Project A2 Report: Dense vs. Sparse Matrix Multiplication

ECSE 4320/6320 Advanced Computer Systems · Track A · Fall 2026

> **Draft status.** Design, hypotheses, methodology and derivations are final. Every statement that depends on the final measurement is marked `TODO(final run):` and names the figure or the `data/processed/summary.txt` section to fill it from. Development smoke numbers (`data/smoke/`) are not used as results; they were taken while other benchmarks ran on the machine.

## Summary

I implemented:
- a dense GEMM in three versions: naive, i-k-j, and a BLIS-style packed/tiled version with a 6×16 AVX2 micro-kernel;
- a CSR sparse × dense SpMM, register-tiled over the columns of B, with three row schedules;
- a CSC variant and a column-major-B variant for contrast.

Each kernel is built as a scalar and a SIMD binary and run on 1–12 pinned threads of a Threadripper 2920X. The goal is to find where sparse beats dense and to explain it with arithmetic intensity, cache behaviour and the roofline.

- **Break-even density -** `TODO(final run): summary.txt [3] - crossover for simd T=1 / T=12, uniform; one sentence on how far it is from the folklore "1–10%"`.
- **Structure moves the crossover -** `TODO(final run): [3] - banded/block vs uniform vs powerlaw crossovers`.
- **SIMD vs threads -** `TODO(final run): [2] - SIMD-only, MT-only, combined for dense_tiled and csr 1%`.
- **Roofline -** Dense GEMM's arithmetic intensity is above 100 FLOP/B, so it should sit near the compute roof. CSR SpMM is limited by how often B rows are re-fetched from L3, not by DRAM. `TODO(final run): [5] - % of roof for dense and csr`.
- **Conversion -** `TODO(final run): [8] - dense->CSR time vs one GEMM; multiplies to amortize at 1% and near the crossover`.
- **GPU (optional bonus) -** Our own CUDA kernels (shared-memory tiled GEMM, warp-per-row CSR SpMM) on an RTX 3060 Ti, with cuBLAS/cuSPARSE as references. `TODO(final run): gpu_summary.txt [4] GPU crossover (uniform) vs CPU, [6] GPU speedup kernel-only vs including PCIe at d=1%`. See §4.10.
- **Failure case -** A CSR kernel that reads B column-major vectorizes according to GCC, but loses to the plain row-major kernel by `TODO(final run): [6] csr_bcol ratio`. A static row schedule on degree-sorted power-law rows loses `TODO(final run): [7]` against nnz-balanced scheduling.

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
8. **GPU (optional bonus, §4.10).** `TODO(student): your own predictions before looking at gpu_summary.txt.` Prompts:
   - Does the GPU break-even density sit above or below the CPU's? Compare the two machines' compute-to-bandwidth ratios.
   - How fast is the GPU than the 12-thread CPU, kernel only, at 1% density? How much of that survives once PCIe transfers are included?
   - Which CSR mapping wins on uniform rows, and which on degree-sorted power-law rows?
   - What happens to warp-per-row at N = 1?
   - The untiled kernel should be ~1.5–2× slower, because it re-reads and re-writes the C row for every nonzero.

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
| Priority / power | HIGH process priority; power plan `TODO(final run): env.txt` (Ultimate Performance in Projects 1–2); hypervisor `TODO(final run): env.txt` |
| Clock | measured before and after the run with a dependent-add chain: `TODO(final run): env.txt clock start/end` |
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
- **`csc`:** scatters into C rows. Threads split C's columns (chunk = N/T rounded to 8), so there are no write conflicts, but every thread walks all of A.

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

`TODO(final run): test_scalar.txt / test_simd.txt last line (checks passed) and summary.txt [correctness] (rows checked, flagged = 0, max err_ratio).`

**Sanity checks.**
- **`dense_naive`:** its inner loop compiles to separate `vmulss` + `vaddss` (no FMA contraction; see `reports/kernels_*.s`), forming one dependent add chain. When B is cache-resident it must run at 2 FLOP per 3-cycle add latency, ≈ 2.7 GFLOP/s at 4.1 GHz, in both builds. At P0, the stride-N access to B adds cache misses and makes it slower. `TODO(final run): baseline dense_naive GFLOP/s`.
- **Peak:** the measured peaks should match 16 FLOP/cycle × clock (SIMD) and 4 FLOP/cycle × clock (scalar). `TODO(final run): summary.txt [roofline ceilings]`.

## 4. Results

### 4.1 Single-thread baselines (experiment 1)

![Baselines](plots/01_baseline.png)

*Figure 1. Left: useful GFLOP/s of every kernel at P0, 1 thread, scalar vs SIMD build. Right: SIMD-only speedup.*

`TODO(final run): table from summary.txt [1]: dense_naive / dense_ikj / dense_tiled / csr tile64 / csr untiled / csc / csr_bcol at 1% and 10%, scalar -> simd, and speedup.`

Expected reading:
- `dense_tiled` is the only kernel near the compute roof.
- The gap between `dense_ikj` and `dense_tiled` is the value of blocking and register tiling.
- Compare each SIMD-only speedup with the 4× hardware ratio (hypothesis 1).

### 4.2 SIMD-only, MT-only and combined (experiment 2)

![Speedup decomposition](plots/02_speedup_decomposition.png)

*Figure 2. Left: speedup over scalar/1T vs threads (dashed: scalar build = MT-only; solid: SIMD build). Right: the three factors at 12 threads.*

`TODO(final run): summary.txt [2] - SIMD-only, MT-only, combined and "product of parts" for dense_tiled, csr 1%, csr 10%.`

What to look for:
- **Combined vs product of parts:** combined < SIMD-only × MT-only means the two compete for a shared resource (shared L3/DRAM bandwidth for SpMM); equal means they are independent (dense GEMM).
- **SMT point (24 threads):** it should add nothing to dense GEMM.
- **Placement:** threads 1–4 land on different CCXs, so expect the per-thread gain to fall from 5 threads on, once threads start sharing a CCX.

### 4.3 Density break-even (experiment 3)

![Break-even](plots/03_breakeven.png)

*Figure 3. Time per multiply vs density for 5 structures, with the dense tiled GEMM as the horizontal line; X marks the interpolated crossover. Panels: SIMD/scalar × 1/12 threads.*

| Crossover density | uniform | banded | block | powerlaw | powerlaw_sorted |
|---|---|---|---|---|---|
| simd, 1 thread | `TODO` | `TODO` | `TODO` | `TODO` | `TODO` |
| simd, 12 threads | `TODO` | `TODO` | `TODO` | `TODO` | `TODO` |
| scalar, 1 thread | `TODO` | `TODO` | `TODO` | `TODO` | `TODO` |
| scalar, 12 threads | `TODO` | `TODO` | `TODO` | `TODO` | `TODO` |

`TODO(final run): fill from summary.txt [3]; then 3 bullets: (a) the uniform crossover vs hypothesis 3, (b) the structure ranking vs hypothesis 4, (c) whether SIMD moved the crossover down (scalar vs simd rows), explained with the "rate model" lines and d* = R_sparse/R_dense.`

How the crossover is computed: log-log interpolation between the last density where CSR is faster and the first where it is not. The 100% point shows the pure format overhead: 8 bytes per nonzero and indirect B access, against packed, register-blocked dense.

### 4.4 Working-set transitions (experiment 4)

![Working set](plots/04_working_set.png)

*Figure 4. Useful GFLOP/s vs working set (A as stored + B + C) for CSR at 1% (uniform and banded) and dense tiled, 1 and 12 threads; dashed lines mark L2, CCX L3 and total L3.*

Design: M = K is swept with N = 256 and d = 1%, so B = 1 KB × K. B fits L2 up to K = 512 and one CCX's L3 up to K = 8192; beyond 16384 it exceeds the whole chip's L3.

`TODO(final run): summary.txt [4] - CSR rate per size; identify the steps (expected at K ~ 512 and K ~ 8192-16384); banded vs uniform; dense tiled flat once M >= ~1024.`

### 4.5 Roofline (experiment 5)

![Roofline](plots/05_roofline.png)

*Figure 5. Roofline with ceilings measured in the same run: DRAM read bandwidth, L2 read bandwidth, SIMD and scalar peak. Filled markers: arithmetic intensity counting compulsory traffic only (AI_min). Open markers: the same achieved rate at the intensity with no B reuse (AI_noreuse).*

`TODO(final run): ceilings from summary.txt [roofline ceilings] (peak simd 1T/12T, scalar 1T, DRAM read/triad 1T/12T, ridge points); then for dense tiled and CSR at 0.1/1/10/50/100%: achieved GFLOP/s and % of the DRAM roof at AI_min (summary.txt [5]). Points above 100% are served from cache.`

Interpretation (derivations in §5):
- **Dense GEMM:** AI ≈ 114 FLOP/B, far to the right of the ridge (≈ 2.7–5 FLOP/B on 1 thread, ≈ 15–20 on 12), so it should be compute-bound. Its distance from the peak line is micro-kernel efficiency plus packing overhead.
- **CSR SpMM:**
  - AI_min is 1–60 FLOP/B depending on density, which would suggest compute-bound behaviour at moderate density. That suggestion is misleading.
  - The binding roof is **L3 → core**: each nonzero re-fetches a 1 KB B row (N = 256) that doesn't fit in L2. The intensity against that traffic is AI_noreuse ≈ 2N/(4N + 8) ≈ 0.5 FLOP/B.
  - `TODO(final run): compare the 1-thread CSR rate with 0.5 FLOP/B × single-core L3 bandwidth (~59 GB/s, Project 2 §6) ≈ 30 GFLOP/s.`

### 4.6 Layout and tiling knobs

![Layout and tiling](plots/06_layout_tiling.png)

*Figure 6. Left: CSR tile width (untiled, 8…128). Middle: CSR with row-major B vs column-major B vs CSC. Right: dense GEMM blocking variants and the unblocked i-k-j loop.*

`TODO(final run): summary.txt [6] - best tile width, untiled penalty, tile-128 drop (register spill, hypothesis 7), csr_bcol and csc as a fraction of CSR, which dense blocking wins and how much ikj loses.`

Expected mechanisms:
- **Untiled:** loads and stores the whole C row for every nonzero, i.e. 2 extra memory operations per FMA.
- **Tile 128:** needs 16 accumulators plus a broadcast register, more than the 16 ymm registers, so it spills.
- **Blocking `6:16:16`:** re-packs constantly.
- **Blocking `48:2048:4096`:** makes the B micro-panel 128 KB, larger than L1.

### 4.7 Load balance on skewed structure

![Load balance](plots/07_load_balance.png)

*Figure 7. CSR (SIMD build, d = 1%) GFLOP/s vs threads for the three schedules. Left: power-law rows in random order. Right: heaviest rows first. Dotted line: uniform matrix.*

`TODO(final run): summary.txt [7] - GFLOP/s at 12 threads by schedule for powerlaw and powerlaw_sorted.`

- **Random row order:** each static chunk (341 rows at 12 threads) averages out the skew, so all three schedules should be close.
- **Heaviest rows first:** the static schedule gives thread 0 most of the nonzeros, so the run waits on that thread.
- **`nnzbal`:** partitions by nonzeros + rows and should match the uniform case.
- **`dynamic`:** should land between the two, slowed by its 16-row chunk overhead.

### 4.8 Conversion cost and amortization

![Conversion](plots/08_conversion.png)

*Figure 8. Left: generation, dense→CSR (1 and 12 threads), CSR→CSC and CSR→dense vs density, with one dense GEMM and one CSR SpMM for scale. Right: multiplies with the same A needed to repay the dense→CSR conversion.*

**Model.** If A arrives dense, the sparse path costs t_conv + n·t_csr and the dense path costs n·t_dense. Conversion is amortized after **n\* = t_conv / (t_dense − t_csr)** multiplies, or never if t_csr ≥ t_dense.

**Cost of dense→CSR.**
- It reads A twice (one count pass, one fill pass), so its lower bound is 8·M·K bytes / bandwidth: about 3–5 ms for P0 at full-chip bandwidth.
- The fill pass branches on `a != 0`. Near 50% density that branch is unpredictable, so conversion should be slowest there and faster again at 100% (hypothesis 6).

`TODO(final run): summary.txt [8] - t_conv (1T, 12T) at 1%, t_dense, t_csr, n* at 0.1/1/10/30%, and "conversion = X sparse multiplies"; where n* exceeds 1 and where it diverges (at the crossover); whether the 50%-density bump appears.`

**Generation** (`gen_csr`) is reported separately and is not counted as conversion cost.

**Small N.** Dense GEMV is itself a single pass over A, so conversion costs about one dense multiply and needs several reuses. `TODO(final run): use shape.csv N=1 rows (summary.txt [9]) for t_dense and t_csr at N=1.`

### 4.9 Shapes and the N sweep

![Shapes](plots/09_shape.png)

*Figure 9. Left: useful GFLOP/s vs N for CSR (d = 1%) and dense tiled, M = K = 4096. Right: CSR AI_min vs N.*

- CSR AI_min grows with N until the 8 bytes per nonzero are amortized (§5); AI_noreuse stays ≈ 0.5.
- At N = 1, SpMM is SpMV: bandwidth-bound, and narrower than the 8-wide tile, so it runs through the leftover-column (tail) code path.
- Dense GEMM at small N becomes GEMV, which is memory-bound on A.
- For large N or a wide A, B outgrows one CCX's L3, and CSR then streams B rows from DRAM.

`TODO(final run): summary.txt [9] - N sweep, tall/wide rectangular rows (dense vs CSR at 1% and 10%).`

### 4.10 GPU / CUDA (optional bonus)

**Question.** Does the dense-vs-sparse answer change on a GPU, where FP32 peak and memory bandwidth are each roughly an order of magnitude above the CPU's, but data must cross PCIe first?

**Hardware.** NVIDIA GeForce RTX 3060 Ti (Ampere GA104, compute 8.6): 38 SMs, 8 GB GDDR6 on a 256-bit bus, 3 MB L2, 48 KB shared memory per block, PCIe 3.0 ×16 (the X399 platform's limit). Driver 616.64. Measured ceilings are in `gpu_summary.txt [1]`: `TODO(final run): FP32 FMA peak, DRAM read/copy GB/s, H2D/D2H pinned GB/s, ridge point`. The ceilings use the best of the 3 runs, with the median shown in brackets. The FMA-peak kernel varied up to 1.8× between runs, while the SpMM/GEMM measurements varied about 9% (median run-to-run spread). The slow peak runs were most likely disturbed by display (WDDM) or power-management activity on a GPU that also drives the desktop. Run 1 reached about 97% of the theoretical 4864 cores × 2 FLOP × ~1.9 GHz.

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
- **Correctness (`gpu_summary.txt [2]`):** `TODO(final run): number of checked rows, max err_ratio (expect << 1), failures (expect 0)`.
- **Kernel quality (`[3]`):** `TODO(final run): our tiled GEMM as % of cuBLAS; naive as % of cuBLAS; csr_warp as % of cuSPARSE; csr_rowthread slowdown`. A hand-written 64×64 tile without double-buffering or async copies is expected to land well below cuBLAS. The gap is the price of the missing pipelining.
- **Break-even density (`plots/10_gpu_density.png`, `[4]`):** `TODO(final run): GPU crossover (ours and library) per structure vs the CPU T=12 crossover`. Expectation (§1): the GPU's dense GEMM is closer to its compute roof than any SpMM is to its bandwidth roof, so the GPU crossover should sit at a **lower** density than the CPU's. Dense hardware is relatively better on the GPU.
- **Skew (`10_gpu_density.png`, powerlaw_sorted panel):** warp-per-row hands each heavy row to a single warp. A full 4096-nonzero row then runs serially on one warp while the rest of the GPU idles, the GPU version of the static-schedule imbalance in §4.7. Thread-per-element spreads a heavy row over N/32 warps. `TODO(final run): csr_warp vs csr_scalar on powerlaw_sorted at 0.1–1%`.
- **Roofline (`11_gpu_roofline.png`, `[5]`):** `TODO(final run): % of roof for csr_warp at 0.1/1/10/100% and for tiled GEMM / cuBLAS`.
- **End to end vs CPU (`12_gpu_end_to_end.png`, `[6]`, `[7]`):** `TODO(final run): GPU kernel-only speedup over the 12-thread CPU at 0.1/1/10/100%; speedup including PCIe; PCIe share of e2e time at 1%; multiplies needed with A resident before the GPU pays off`. PCIe 3.0 moves roughly 13 GB/s host-to-device, far below on-card bandwidth. At low density, shipping B (4 MB) and C (4 MB) costs more than the multiply itself, so the GPU wins only when operands stay resident across many multiplies. This is the GPU version of the conversion-amortization argument in §4.8.
- **N sweep and working set (`13_gpu_shape_size.png`, `[8]`, `[9]`):** `TODO(final run): csr_warp at N=1 vs csr_scalar/cuSPARSE; small sizes vs 38 SMs; B exceeding the 3 MB L2 at M=K=16384`. At N = 1, 31 of 32 lanes in warp-per-row are idle (SpMV needs lanes over nonzeros, not columns). Small problems cannot fill 38 SMs × 48 warps. Once B (K×N×4 bytes) exceeds L2, B-row gathers go to GDDR6.

## 5. Arithmetic intensity derivations

All values fp32 (4 bytes) with 4-byte indices. F = useful FLOPs. Q = compulsory bytes: each operand read once and C written once (write-allocate would add 4·M·N).

**Dense GEMM:** F = 2MKN, Q = 4(MK + KN + MN).
- P0: F = 8.59 GFLOP, Q = 4(16.8 M + 1.05 M + 1.05 M) = 75.5 MB, so **AI = 114 FLOP/B**.
- The blocked algorithm actually re-reads and re-writes C once per kc panel: K/kc = 16 times, 2·4·MN·16 = 134 MB. Even then AI ≈ 40, still compute-bound.

**CSR SpMM:** F = 2·nnz·N.
- A costs 8·nnz + 4(M+1) bytes.
- B costs between 4KN (each row fetched once, perfect reuse) and 4·nnz·N (re-fetched for every nonzero).
- C costs 4MN.

| | AI_min = F / (8nnz + 4(M+1) + 4KN + 4MN) | AI_noreuse = F / (8nnz + 4(M+1) + 4·nnz·N + 4MN) |
|---|---|---|
| P0, d = 0.1% (nnz = 16.8 k) | 8.6 MFLOP / 8.5 MB = **1.0** | ≈ 0.4 |
| P0, d = 1% (168 k) | 85.9 MFLOP / 9.7 MB = **8.8** | ≈ 0.5 |
| P0, d = 10% (1.68 M) | 859 MFLOP / 21.8 MB = **39** | ≈ 0.5 |
| P0, d = 50% (8.4 M) | 4.29 GFLOP / 75.5 MB = **57** | ≈ 0.5 |
| limit d → 1, any size | → 2N/8 = **N/4** (= 64 at N = 256) | → 2N/(4N + 8) ≈ **0.5** |

Consequences:
1. **The format limits intensity.** Even with perfect B reuse, a CSR nonzero costs 8 bytes and yields 2N FLOPs, so SpMM can't exceed N/4 FLOP/B. Dense GEMM's intensity instead grows with problem size.
2. **Cache reuse of B decides SpMM performance, not DRAM.**
   - The real intensity lies between the two columns, depending on how many B-row fetches hit in L1/L2.
   - The register tile changes the unit of a fetch from N floats to W floats, not the number of fetches.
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

The "rate model" lines in summary.txt [3] list R_csr(d) per density, so d\* can be checked against the interpolated crossover. `TODO(final run): one line confirming the two agree.`

## 7. AI-resilience checkpoint and negative results

The assignment asks for a case where an apparently optimized implementation loses because of layout, memory bandwidth, sparsity structure or conversion overhead. Four cases were measured:

1. **Layout: CSR with column-major B (`csr_bcol`).**
   - It looks sensible: each output is a sparse dot product, and GCC vectorizes the reduction (`omp simd reduction`).
   - But each nonzero now reads one float from an effectively random row of a 4096-float column, so every FMA costs a full cache line.
   - GCC's Zen+ tuning avoids hardware gathers, so the "vector" loop is scalar loads plus inserts. In `reports/vector_summary.csv`, `spmm_csr_bcol` in the SIMD build is mostly scalar arithmetic.
   - `TODO(final run): summary.txt [6] csr_bcol = X× CSR at 1%/10%, 1T/12T; and baseline scalar vs simd for csr_bcol (smoke runs showed SIMD slower than scalar).`
2. **Sparsity structure: static row partitioning on degree-sorted rows.**
   - `TODO(final run): [7] static vs nnzbal on powerlaw_sorted at 12T.`
   - The same code is fine on randomly ordered rows, so testing only uniform or shuffled matrices would never catch it.
3. **Conversion overhead.**
   - A "sparse is faster" result that ignores the dense→CSR conversion is wrong for one-shot use when A arrives dense.
   - `TODO(final run): [8] densities where n* > 1, i.e. where one multiply including conversion loses to dense although the SpMM alone wins.`
4. **Memory bandwidth: the CSC variant.**
   - CSC is the "natural" alternative format, but the scatter into C rows forces threads to split C's columns, so every thread streams all of A.
   - `TODO(final run): [6] csc as a fraction of csr at 12T.`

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
- **Every measurement is checked:** a wrong but fast kernel would win the break-even plot, so C is NaN-filled before each run and sampled against the double reference afterwards.
- **The SIMD/scalar split is enforced:** `build.ps1 -Verify` fails if the scalar binary contains packed FP arithmetic.
- **The dense baseline has to be strong:** the break-even density scales with 1/R_dense (§6), so a weak GEMM changes the conclusion, not just the numbers.
- **`nnzbal` weights each row as nnz + 1,** so long runs of empty rows still cost something.
- **CSC parallelization:** the race-free choice (splitting C's columns) caps parallelism at N/8 chunks. Atomics or per-thread copies of C would cost more memory traffic.

## 9. Limitations

- No hardware counters: uProf needs administrator rights. Cache behaviour is inferred from working-set steps and roofline intensities.
- One machine, one compiler (GCC 13.1). The SIMD kernels are AVX2 intrinsics.
- Times are for warm-cache, repeated multiplies. A one-shot multiply on a cold A would add DRAM time to both paths.
- The matrices are synthetic: the power-law generator mimics graph degree skew, but not graph column locality. No real SuiteSparse matrices were tested.
- No SpGEMM (optional). The GPU part (§4.10) uses NVRTC run-time compilation instead of nvcc, and its matrices come from a numpy generator with the same distributions as the CPU generator but a different RNG stream.
- The GPU also drives the display (Windows WDDM), and consumer GeForce cards run CUDA work in the P2 state, with a lower memory clock than in games. The GPU's clock and utilization before and after the run are in `data/raw/gpu_env.txt`. No GPU hardware counters were collected (Nsight Compute is not installed).
- `TODO(final run): note any anomaly in the final data (bimodal runs, wide min–max bars, pin_ok = 0 rows).`

## 10. Practical recommendations

`TODO(final run): adjust the numbers; the logic follows from §5–§7.`

1. **Sparse wins only below the crossover:** with a good dense GEMM, about `TODO` % for uniform sparsity on this machine, not the often-quoted 1–10%. Above it, store A dense.
2. **Measure the crossover with your own dense kernel and thread count.** It moves with SIMD, with threads and with structure (§4.3).
3. **For CSR SpMM:** keep B row-major, register-tile 32–64 columns of C, and use nnz-balanced row partitions. Reorder rows or use banded/block sparsity where possible, because B reuse is what sets the rate.
4. **Convert to CSR only when A is reused:** about `TODO` multiplies at 1% density, and more for small N. A single SpMV on a matrix stored dense never pays for the conversion.

## 11. AI-use note

**Tool.** Claude Code (Anthropic's AI coding assistant).

**What the AI generated.** From the assignment text and the conventions of my Projects 1–2:
- the C++ kernels, harness and correctness suite (`src/`);
- `build.ps1`, `run_all.ps1` and `tools/vec_summary.py`;
- `plots/make_plots.py`;
- the README and this report draft;
- the optional GPU part: `gpu/kernels.cu`, `gpu/gpu_bench.py`, `gpu/run_gpu.ps1`, `gpu/setup_gpu.ps1`, `plots/make_gpu_plots.py` and §4.10.

**What I did and decided.** `TODO(student): own contributions - e.g. design decisions, review, running the final measurements, analysis and final text.`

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

**What should be validated independently:** `TODO(student): e.g. re-derive the AI table in §5, spot-check err_ratio and pin_ok in the raw CSVs, read the micro-kernel in reports/kernels_simd.s, check every number in this report against data/processed/summary.txt.`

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
- A full run takes `TODO(final run): env.txt wall time` minutes.
