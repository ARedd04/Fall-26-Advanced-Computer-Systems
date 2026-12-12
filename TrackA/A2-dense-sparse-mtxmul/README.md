# Project A2: Dense vs. Sparse Matrix Multiplication

This project compares dense GEMM with sparse × dense multiplication (CSR SpMM, plus a CSC variant), C = A·B in fp32, on an AMD Ryzen Threadripper 2920X (Zen+, 12 cores / 24 threads, AVX2+FMA) running Windows 10. The same sources (`src/`) are compiled twice:

| Build | Flags (on top of `-std=c++17 -O3 -march=native -fopenmp -static`) | Role |
|---|---|---|
| `scalar` | `-fno-tree-vectorize -fno-tree-slp-vectorize -DBUILD_SCALAR` | no packed arithmetic (still scalar FMA) |
| `simd` | `-mprefer-vector-width=256`, AVX2/FMA intrinsics in the hot kernels, `omp simd` elsewhere | 8 fp32 lanes |

Each binary runs with 1 to 12 threads (one per physical core), plus 24 as an SMT point. Those runs give the scalar, SIMD-only, MT-only and SIMD+MT results.

## Kernels (`src/kernels.cpp`)

| Kernel | What it is |
|---|---|
| `dense_naive` | i-j-k triple loop, strict-order dot product (reference-style baseline) |
| `dense_ikj` | i-k-j, contiguous axpy inner loop, vectorizable, no blocking |
| `dense_tiled` | BLIS-style packed GEMM: blocks `mc:kc:nc` (default 48:256:4096); 6×16 AVX2 register micro-kernel (4×4 scalar) |
| `csr` | CSR SpMM, row-parallel. Each row keeps a `tile`-wide accumulator for C in registers (0 = untiled, 8…128; default 64). Schedules: `static`, `dynamic`, `nnzbal` (equal nonzeros per thread; default) |
| `csr_bcol` | CSR with **column-major B** (each output is a sparse dot product that gathers from a column of B) |
| `csc` | CSC SpMM: scatters into rows of C. Parallel over column chunks of C, so it needs no atomics |
| `dense_to_csr`, `csr_to_csc`, `csr_to_dense` | format conversion (two-pass parallel dense→CSR) |
| `peak_flops_kernel`, `stream_read`, `stream_triad` | roofline ceilings, measured in the same run |

Sparsity structures (`src/bench.cpp`, `gen_csr`):
- `uniform`: i.i.d. Bernoulli entries.
- `banded`: a contiguous band per row.
- `block`: dense 32×32 blocks.
- `powerlaw`: Zipf row lengths, rows in random order.
- `powerlaw_sorted`: the same row lengths with the heaviest rows first, like a degree-ordered graph.

## Required experiment → output → figure

| Required experiment | Output (`data/raw/`) | Figure |
|---|---|---|
| Correctness (all kernels, odd shapes, empty rows, density 0 and 1, 1/3/12 threads) | `test_scalar.txt`, `test_simd.txt`; `err_ratio` column of every bench row | — |
| (1) Scalar and SIMD single-thread baselines | `baseline.csv` | `01_baseline` |
| (2) SIMD-only / MT-only / combined | `threads.csv` | `02_speedup_decomposition` |
| (3) Density break-even with crossover, 5 structures | `density.csv` | `03_breakeven` |
| (4) Working-set transitions (L2 → L3 → DRAM) | `size.csv` | `04_working_set` |
| (5) Roofline (measured bandwidth and peak FLOP/s, arithmetic intensity) | `roof.csv` + `density.csv` | `05_roofline` |
| Layout and tiling knobs (tile width, B column-major, CSC, GEMM blocking) | `layout.csv` | `06_layout_tiling` |
| Load balance on skewed structure (static / dynamic / nnz-balanced) | `threads.csv` | `07_load_balance` |
| Conversion cost and amortization | `convert.csv` + `density.csv` | `08_conversion` |
| Rectangular shapes and N sweep (arithmetic intensity) | `shape.csv` | `09_shape` |
| (6) AI-resilience / negative cases | `layout.csv`, `threads.csv`, `convert.csv` | `06`, `07`, `08` |
| (7) Optional GPU (CUDA): density break-even, roofline, PCIe end-to-end, N/size sweeps | `gpu.csv`, `gpu_env.txt` (`gpu\run_gpu.ps1`) | `10_gpu_density`, `11_gpu_roofline`, `12_gpu_end_to_end`, `13_gpu_shape_size` |
| Environment (CPU, OS, compiler, flags, topology, pinning, clock, power plan) | `env.txt` | — |

Key numbers (crossover densities, speedup decomposition, roofline percentages, amortization counts) are written to `data/processed/summary.txt`.

## Build and run

```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1             # bin\spmm_scalar.exe, bin\spmm_simd.exe
powershell -ExecutionPolicy Bypass -File .\build.ps1 -Verify     # + vectorization evidence in reports\
.\bin\spmm_simd.exe --mode test                                  # correctness suite (exit code 1 on failure)
powershell -ExecutionPolicy Bypass -File .\run_all.ps1           # everything -> data\raw\ (~35-50 min)
powershell -ExecutionPolicy Bypass -File .\run_all.ps1 -Only "density,convert"
powershell -ExecutionPolicy Bypass -File .\run_all.ps1 -Quick    # smoke test (~5-8 min)
py -3.12 plots\make_plots.py                                     # data\processed\ + plots\
```

**Optional GPU part (`gpu/`).** Our own CUDA kernels (`gpu/kernels.cu`: naive and shared-memory tiled GEMM; CSR SpMM thread-per-row, thread-per-element and warp-per-row) are compiled at run time by NVRTC through CuPy, so no CUDA Toolkit, nvcc or Visual Studio is needed. cuBLAS and cuSPARSE are measured as references.

```powershell
powershell -ExecutionPolicy Bypass -File .\gpu\setup_gpu.ps1     # once: .venv-gpu (CuPy + CUDA 13 wheels, ~1.5 GB)
powershell -ExecutionPolicy Bypass -File .\gpu\run_gpu.ps1       # ~7 min: verify + 3 runs -> data\raw\gpu.csv, plots 10-13
powershell -ExecutionPolicy Bypass -File .\gpu\run_gpu.ps1 -Quick
```

Close games and other GPU-heavy programs first. The script records GPU utilization and clocks in `gpu_env.txt` and warns if the GPU is busy. `make_gpu_plots.py` reads the CPU's `density.csv` and `convert.csv` for the GPU-vs-CPU comparison, so run it after the CPU part.

`run_all.ps1` rebuilds with `-Verify` and runs the correctness suite for both builds before measuring. If a test fails, it stops. A single configuration can also be run by hand, for example:

```powershell
.\bin\spmm_simd.exe --mode bench --header --kernels csr,dense_tiled --M 4096 --K 4096 --N 256 `
    --density 0.01,0.1 --structure uniform,powerlaw_sorted --threads 1,12
```

All options are listed in the header comment of `src/bench.cpp`. `data/smoke/` holds the output of a `-Quick` run made while developing, on a busy machine. It shows the file formats only; **don't use it for conclusions.**

## Vectorization evidence (`reports/`, from `build.ps1 -Verify`)

- `vec_<build>.txt` / `missed_<build>.txt`: GCC `-fopt-info` lists of loops that were / were not vectorized.
- `kernels_<build>.s`: assembly of `kernels.cpp`.
- `vector_summary.csv`: per-kernel count of packed-256, packed-128 and scalar FP arithmetic and of FMA instructions, from the disassembly (`tools/vec_summary.py`). The build **fails** if the scalar binary contains any packed FP arithmetic in a kernel, or if the SIMD binary lacks 256-bit FMAs in `gemm_tiled` / `spmm_csr`.

## Methodology notes

- **Pinning:** libgomp ignores `OMP_PLACES` / `OMP_PROC_BIND` on Windows, so `bench.cpp` pins each OpenMP thread with `SetThreadAffinityMask` to one logical CPU of a distinct physical core. The order is read from the OS topology (L3 groups). `spread` (the default) puts threads 1–4 on four different CCXs. The pinning is re-checked after every measurement (`pin_ok` column). The process runs at HIGH priority.
- **OpenMP wait policy:** this machine has `OMP_WAIT_POLICY=PASSIVE` set at user level, which adds wake-up latency to every parallel region. `run_all.ps1 -WaitPolicy default` (the default) unsets it for the benchmark processes only, so libgomp's normal spin-then-sleep applies. The user setting is not changed. `env.txt` records both the inherited and the used value.
- **Timing:** each configuration gets a warm-up call, then 5 timed trials (3 if a call takes over 1 s); each trial is a batch of at least 30 ms. A row reports the median of its trials, and every configuration runs in 3 fresh processes. Plots show the median of the runs with min–max bars. Caches are warm: B and C stay resident between calls if they fit.
- **Metrics:** *useful* GFLOP/s counts 2·nnz·N for sparse and 2·M·K·N for dense. `gflops_deq` (dense-equivalent) is 2·M·K·N / time for every kernel, so it answers "how fast would this look as a dense multiply". `ws_bytes` is the compulsory traffic (A as stored + B + C).
- **Correctness inside the benchmark:** C is filled with NaN before each configuration. After timing, 8 rows are recomputed in double and checked against the fp32 bound γ_K·Σ|a||b| (`err_ratio` must be ≤ 1).
- **fp32** is used because it is the precision of the ML and graph workloads where SpMM matters. It also gives 8 SIMD lanes per 256-bit register, matching Project 1's peak measurement.
- **Optional counters:** AMD uProf (`AMDuProfPcm`) is installed but needs administrator rights, so `run_all.ps1` doesn't use it. Cache behaviour is inferred from the working-set sweep and the roofline instead.
