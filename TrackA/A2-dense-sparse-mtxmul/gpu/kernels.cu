// kernels.cu - A2 optional GPU part: our own CUDA kernels for dense GEMM and CSR SpMM.
// Compiled at run time by NVRTC (through CuPy's RawModule), so no nvcc / MSVC is needed.
// cuBLAS (SGEMM) and cuSPARSE (SpMM) are used only as reference points, like BLAS on the CPU.
//
// Layouts match the CPU code: A is M x K, B is K x N, C is M x N, all row-major fp32.
// CSR: rowptr[M+1], col[nnz], val[nnz] with 32-bit indices.

extern "C" {

// ---------------------------------------------------------------------------------------
// Dense GEMM
// ---------------------------------------------------------------------------------------

// One thread per C element, no reuse through shared memory. Each warp covers 32 consecutive
// columns of one row: B reads are coalesced, A[i,k] is a broadcast. Launch: block (32, 8).
__global__ void gemm_naive(int M, int N, int K, const float* __restrict__ A,
                           const float* __restrict__ B, float* __restrict__ C) {
    const int j = blockIdx.x * blockDim.x + threadIdx.x;
    const int i = blockIdx.y * blockDim.y + threadIdx.y;
    if (i >= M || j >= N) return;
    float acc = 0.f;
    for (int k = 0; k < K; ++k) acc = fmaf(A[(size_t)i * K + k], B[(size_t)k * N + j], acc);
    C[(size_t)i * N + j] = acc;
}

// Shared-memory tiled GEMM with register blocking (the GPU analogue of the CPU's BLIS-style
// cache blocking + 6x16 micro-kernel). A block computes a 64 x 64 tile of C; each of its
// 256 threads owns a 4 x 4 register tile. Per BK = 16 step the block stages a 64 x 16 slab
// of A (stored transposed, so a thread's 4 A values are one float4) and a 16 x 64 slab of B
// in shared memory. Each staged value is reused 64 times from shared memory and each shared
// load feeds 4 FMAs from registers.  Launch: block 256, grid (ceil(N/64), ceil(M/64)).
#define TBM 64
#define TBN 64
#define TBK 16
__global__ void __launch_bounds__(256) gemm_tiled(int M, int N, int K, const float* __restrict__ A,
                                                  const float* __restrict__ B, float* __restrict__ C) {
    __shared__ __align__(16) float As[TBK][TBM + 4];  // +4 floats: staggers banks on the transposed store
    __shared__ __align__(16) float Bs[TBK][TBN];
    const int tid = threadIdx.x, tx = tid & 15, ty = tid >> 4;
    const int row0 = blockIdx.y * TBM, col0 = blockIdx.x * TBN;
    float acc[4][4];
#pragma unroll
    for (int m = 0; m < 4; ++m)
#pragma unroll
        for (int n = 0; n < 4; ++n) acc[m][n] = 0.f;

    for (int k0 = 0; k0 < K; k0 += TBK) {
#pragma unroll
        for (int l = 0; l < 4; ++l) {  // A slab: 64 rows x 16 k, consecutive threads -> consecutive k
            const int e = tid + l * 256, r = e / TBK, c = e % TBK;
            const int gr = row0 + r, gc = k0 + c;
            As[c][r] = (gr < M && gc < K) ? A[(size_t)gr * K + gc] : 0.f;
        }
#pragma unroll
        for (int l = 0; l < 4; ++l) {  // B slab: 16 k x 64 cols, consecutive threads -> consecutive cols
            const int e = tid + l * 256, r = e / TBN, c = e % TBN;
            const int gr = k0 + r, gc = col0 + c;
            Bs[r][c] = (gr < K && gc < N) ? B[(size_t)gr * N + gc] : 0.f;
        }
        __syncthreads();
#pragma unroll
        for (int kk = 0; kk < TBK; ++kk) {
            const float4 a = *reinterpret_cast<const float4*>(&As[kk][ty * 4]);
            const float4 b = *reinterpret_cast<const float4*>(&Bs[kk][tx * 4]);
            const float av[4] = {a.x, a.y, a.z, a.w}, bv[4] = {b.x, b.y, b.z, b.w};
#pragma unroll
            for (int m = 0; m < 4; ++m)
#pragma unroll
                for (int n = 0; n < 4; ++n) acc[m][n] = fmaf(av[m], bv[n], acc[m][n]);
        }
        __syncthreads();
    }
#pragma unroll
    for (int m = 0; m < 4; ++m) {
        const int gr = row0 + ty * 4 + m;
        if (gr >= M) continue;
#pragma unroll
        for (int n = 0; n < 4; ++n) {
            const int gc = col0 + tx * 4 + n;
            if (gc < N) C[(size_t)gr * N + gc] = acc[m][n];
        }
    }
}

// ---------------------------------------------------------------------------------------
// CSR SpMM  C = A_csr * B
// ---------------------------------------------------------------------------------------

// "Direct port" of the CPU row loop: one thread per ROW, looping over all N columns.
// Deliberately poor (the AI-resilience negative case): only M threads exist, neighbouring
// threads read B rows that are far apart (uncoalesced), and one heavy row serialises the
// whole kernel (a power-law matrix's full row is K*N FMAs on a single thread).
// Launch: block 128, grid ceil(M/128).
__global__ void spmm_csr_rowthread(int M, int N, const int* __restrict__ rp, const int* __restrict__ ci,
                                   const float* __restrict__ v, const float* __restrict__ B,
                                   float* __restrict__ C) {
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= M) return;
    const int p0 = rp[i], p1 = rp[i + 1];
    for (int j = 0; j < N; ++j) {
        float acc = 0.f;
        for (int p = p0; p < p1; ++p) acc = fmaf(v[p], B[(size_t)ci[p] * N + j], acc);
        C[(size_t)i * N + j] = acc;
    }
}

// One thread per C ELEMENT (i, j), j fastest: a warp is 32 consecutive columns of one row,
// so B-row reads and C writes are coalesced and (col, val) of row i are warp broadcasts.
// Simple and massively parallel, but every one of the N threads of a row re-reads the row's
// (col, val) list (from L1/L2).  Launch: block (32, 8) -> grid (ceil(N/32), ceil(M/8)).
__global__ void spmm_csr_scalar(int M, int N, const int* __restrict__ rp, const int* __restrict__ ci,
                                const float* __restrict__ v, const float* __restrict__ B,
                                float* __restrict__ C) {
    const int j = blockIdx.x * blockDim.x + threadIdx.x;
    const int i = blockIdx.y * blockDim.y + threadIdx.y;
    if (i >= M || j >= N) return;
    const int p0 = rp[i], p1 = rp[i + 1];
    float acc = 0.f;
    for (int p = p0; p < p1; ++p) acc = fmaf(v[p], B[(size_t)ci[p] * N + j], acc);
    C[(size_t)i * N + j] = acc;
}

// One WARP per row (the GPU analogue of the CPU register tile). The warp loads 32 (col, val)
// pairs at once with one coalesced load each, then broadcasts them lane-to-lane with
// __shfl_sync, so the row's index list is read from memory exactly once. Lane l owns columns
// c0 + l + 32q (q < CPL) of the C row in registers: every B-row access is a coalesced
// 128-byte transaction and the accumulators never touch memory until the row is done.
// Row-to-warp assignment is dynamic in hardware (blocks are scheduled as SMs free up), so
// skewed rows are balanced without the CPU's nnz-balanced partitioning.
// Launch: block 256 (8 rows per block), grid ceil(M/8).
#define CPL 8  // columns per lane per pass -> 256 columns of C per pass
__global__ void __launch_bounds__(256) spmm_csr_warp(int M, int N, const int* __restrict__ rp,
                                                     const int* __restrict__ ci, const float* __restrict__ v,
                                                     const float* __restrict__ B, float* __restrict__ C) {
    const int lane = threadIdx.x & 31;
    const int row = (blockIdx.x * blockDim.x + threadIdx.x) >> 5;
    if (row >= M) return;  // warp-uniform: the whole warp leaves together
    const int p0 = rp[row], p1 = rp[row + 1];
    for (int c0 = 0; c0 < N; c0 += 32 * CPL) {
        const bool full = c0 + 32 * CPL <= N;  // warp-uniform fast path (no per-column guards)
        float acc[CPL];
#pragma unroll
        for (int q = 0; q < CPL; ++q) acc[q] = 0.f;
        for (int p = p0; p < p1; p += 32) {
            const int pp = p + lane;
            const int myc = pp < p1 ? ci[pp] : 0;
            const float myv = pp < p1 ? v[pp] : 0.f;
            const int cnt = min(32, p1 - p);
            for (int t = 0; t < cnt; ++t) {
                const int c = __shfl_sync(0xffffffffu, myc, t);
                const float a = __shfl_sync(0xffffffffu, myv, t);
                const float* br = B + (size_t)c * N + c0 + lane;
                if (full) {
#pragma unroll
                    for (int q = 0; q < CPL; ++q) acc[q] = fmaf(a, __ldg(br + 32 * q), acc[q]);
                } else {
#pragma unroll
                    for (int q = 0; q < CPL; ++q)
                        if (c0 + lane + 32 * q < N) acc[q] = fmaf(a, __ldg(br + 32 * q), acc[q]);
                }
            }
        }
#pragma unroll
        for (int q = 0; q < CPL; ++q) {
            const int j = c0 + lane + 32 * q;
            if (j < N) C[(size_t)row * N + j] = acc[q];
        }
    }
}

// ---------------------------------------------------------------------------------------
// Machine characterisation (GPU roofline)
// ---------------------------------------------------------------------------------------

// Peak FP32: 8 independent FMA chains per thread (hides the 4-cycle FMA latency).
// FLOPs = 2 * 8 * iters * total threads.
__global__ void fma_peak(float* out, int iters, float s) {
    float a0 = threadIdx.x * 1e-7f, a1 = a0 + 1e-3f, a2 = a0 + 2e-3f, a3 = a0 + 3e-3f;
    float a4 = a0 + 4e-3f, a5 = a0 + 5e-3f, a6 = a0 + 6e-3f, a7 = a0 + 7e-3f;
#pragma unroll 16
    for (int i = 0; i < iters; ++i) {  // unrolled so loop-counter integer ops don't steal issue slots
        a0 = fmaf(a0, s, 0.5f); a1 = fmaf(a1, s, 0.5f); a2 = fmaf(a2, s, 0.5f); a3 = fmaf(a3, s, 0.5f);
        a4 = fmaf(a4, s, 0.5f); a5 = fmaf(a5, s, 0.5f); a6 = fmaf(a6, s, 0.5f); a7 = fmaf(a7, s, 0.5f);
    }
    out[blockIdx.x * blockDim.x + threadIdx.x] = a0 + a1 + a2 + a3 + a4 + a5 + a6 + a7;
}

// DRAM read bandwidth: grid-stride float4 sum, one atomic per block so nothing is dead code.
__global__ void bw_read(const float4* __restrict__ x, size_t n4, float* out) {
    float s = 0.f;
    for (size_t i = blockIdx.x * (size_t)blockDim.x + threadIdx.x; i < n4; i += (size_t)gridDim.x * blockDim.x) {
        const float4 q = x[i];
        s += q.x + q.y + q.z + q.w;
    }
    for (int o = 16; o > 0; o >>= 1) s += __shfl_down_sync(0xffffffffu, s, o);
    if ((threadIdx.x & 31) == 0) atomicAdd(out, s);
}

// DRAM copy bandwidth (read + write): grid-stride float4 copy.
__global__ void bw_copy(const float4* __restrict__ x, float4* __restrict__ y, size_t n4) {
    for (size_t i = blockIdx.x * (size_t)blockDim.x + threadIdx.x; i < n4; i += (size_t)gridDim.x * blockDim.x)
        y[i] = x[i];
}

}  // extern "C"
