// kernels.cpp - all timed kernels, in their own translation unit and marked noinline so
// they cannot be folded into the timing loop and are easy to find in the disassembly.
//
// SIMD vs scalar is decided at compile time (build.ps1):
//   BUILD_SCALAR defined -> plain C++ loops; the build also passes -fno-tree-vectorize
//                           -fno-tree-slp-vectorize, and SIMD_LOOP expands to nothing, so
//                           no packed arithmetic is generated (checked by build.ps1 -Verify).
//   otherwise            -> AVX2+FMA intrinsics for the two hot kernels (dense micro-kernel,
//                           CSR register tile) and `omp simd` on the remaining inner loops.
// Both builds use -march=native, so the scalar build still has scalar FMA (vfmadd...ss):
// the SIMD-vs-scalar difference is vector width only, not ISA features.
#include "kernels.h"

#include <omp.h>

#include <algorithm>
#include <cstring>

#if defined(__AVX2__) && defined(__FMA__) && !defined(BUILD_SCALAR)
#include <immintrin.h>
#define KSIMD 1
#else
#define KSIMD 0
#endif

#ifdef BUILD_SCALAR
#define SIMD_LOOP
#define SIMD_REDUCE_S
#else
#define SIMD_LOOP _Pragma("omp simd")
#define SIMD_REDUCE_S _Pragma("omp simd reduction(+ : s)")
#endif

#define NOINLINE __attribute__((noinline))

volatile double g_kernel_sink = 0;

const char* kernel_build_name() { return KSIMD ? "simd(avx2+fma)" : "scalar"; }

// Register tile of the dense micro-kernel. AVX2: 6 rows x 16 cols = 12 ymm accumulators
// + 2 B vectors + 1 broadcast = 15 of 16 ymm registers. Scalar: 4 x 4 = 16 accumulators.
#if KSIMD
static constexpr int MR = 6, NR = 16;
#else
static constexpr int MR = 4, NR = 4;
#endif
int gemm_mr() { return MR; }
int gemm_nr() { return NR; }

static inline int round_up(int x, int m) { return (x + m - 1) / m * m; }

// =====================================================================================
// Dense GEMM
// =====================================================================================

// Textbook i-j-k: inner loop is a strict-order dot product with B accessed with stride N.
// Not vectorizable without reassociation, so both builds run it scalar.
NOINLINE void gemm_naive(int M, int N, int K, const float* A, const float* B, float* C, int threads) {
#pragma omp parallel for num_threads(threads) schedule(static)
    for (int i = 0; i < M; ++i)
        for (int j = 0; j < N; ++j) {
            float s = 0.0f;
            for (int k = 0; k < K; ++k) s += A[(size_t)i * K + k] * B[(size_t)k * N + j];
            C[(size_t)i * N + j] = s;
        }
}

// i-k-j: inner loop is an axpy over a contiguous C row (unit stride, vectorizable).
// No blocking: for large N the C row and B stream through cache once per k.
NOINLINE void gemm_ikj(int M, int N, int K, const float* A, const float* B, float* C, int threads) {
#pragma omp parallel for num_threads(threads) schedule(static)
    for (int i = 0; i < M; ++i) {
        float* c = C + (size_t)i * N;
        for (int j = 0; j < N; ++j) c[j] = 0.0f;
        for (int k = 0; k < K; ++k) {
            const float a = A[(size_t)i * K + k];
            const float* b = B + (size_t)k * N;
            SIMD_LOOP
            for (int j = 0; j < N; ++j) c[j] += a * b[j];
        }
    }
}

// Pack an mc x kc block of A into MR-row slivers: sliver r holds, for p = 0..kc-1, the MR
// values A[r*MR + 0..MR-1][p] contiguously (zero-padded past mc).
static void pack_A(int mc, int kc, const float* A, int lda, float* Ap) {
    for (int ir = 0; ir < mc; ir += MR) {
        const int mr = std::min(MR, mc - ir);
        for (int p = 0; p < kc; ++p)
            for (int i = 0; i < MR; ++i) *Ap++ = i < mr ? A[(size_t)(ir + i) * lda + p] : 0.0f;
    }
}

// Pack NR-column sliver q of a kc x nc panel of B: for p, NR values contiguous (zero-padded).
static void pack_B_sliver(int kc, int nc, int q, const float* B, int ldb, float* Bp) {
    const int j0 = q * NR, nr = std::min(NR, nc - j0);
    float* dst = Bp + (size_t)q * kc * NR;
    for (int p = 0; p < kc; ++p) {
        const float* src = B + (size_t)p * ldb + j0;
        for (int j = 0; j < NR; ++j) dst[(size_t)p * NR + j] = j < nr ? src[j] : 0.0f;
    }
}

// MR x NR register-tile micro-kernel: C[0:mr, 0:nr] (+)= Ap-sliver * Bp-sliver over kc.
#if KSIMD
static inline void micro(int kc, const float* Ap, const float* Bp, float* C, int ldc, int mr, int nr,
                         bool accum) {
    // 12 NAMED accumulators: with an array `__m256 c[6][2]` GCC 13 kept the array on the
    // stack and stored all 12 accumulators every iteration (24 store uops per 12 FMAs on a
    // 1-store/cycle core), which capped this kernel at ~45% of peak (see REPORT.md, pitfalls).
    __m256 c00 = _mm256_setzero_ps(), c01 = c00, c10 = c00, c11 = c00, c20 = c00, c21 = c00;
    __m256 c30 = c00, c31 = c00, c40 = c00, c41 = c00, c50 = c00, c51 = c00;
    for (int p = 0; p < kc; ++p) {
        const __m256 b0 = _mm256_load_ps(Bp), b1 = _mm256_load_ps(Bp + 8);
        __m256 a;
#define MK_ROW(i)                                   \
    a = _mm256_broadcast_ss(Ap + i);                \
    c##i##0 = _mm256_fmadd_ps(a, b0, c##i##0);      \
    c##i##1 = _mm256_fmadd_ps(a, b1, c##i##1);
        MK_ROW(0) MK_ROW(1) MK_ROW(2) MK_ROW(3) MK_ROW(4) MK_ROW(5)
#undef MK_ROW
        Ap += MR;
        Bp += NR;
    }
    const __m256 c[MR][2] = {{c00, c01}, {c10, c11}, {c20, c21}, {c30, c31}, {c40, c41}, {c50, c51}};
    if (mr == MR && nr == NR) {
#pragma GCC unroll 6
        for (int i = 0; i < MR; ++i) {
            float* cr = C + (size_t)i * ldc;
            __m256 v0 = c[i][0], v1 = c[i][1];
            if (accum) {
                v0 = _mm256_add_ps(v0, _mm256_loadu_ps(cr));
                v1 = _mm256_add_ps(v1, _mm256_loadu_ps(cr + 8));
            }
            _mm256_storeu_ps(cr, v0);
            _mm256_storeu_ps(cr + 8, v1);
        }
    } else {  // edge tile: spill to a buffer, copy the valid part
        alignas(32) float t[MR][NR];
        for (int i = 0; i < MR; ++i) {
            _mm256_store_ps(t[i], c[i][0]);
            _mm256_store_ps(t[i] + 8, c[i][1]);
        }
        for (int i = 0; i < mr; ++i) {
            float* cr = C + (size_t)i * ldc;
            for (int j = 0; j < nr; ++j) cr[j] = (accum ? cr[j] : 0.0f) + t[i][j];
        }
    }
}
#else
static inline void micro(int kc, const float* Ap, const float* Bp, float* C, int ldc, int mr, int nr,
                         bool accum) {
    float c[MR][NR] = {};
    for (int p = 0; p < kc; ++p) {
#pragma GCC unroll 4
        for (int i = 0; i < MR; ++i) {
            const float a = Ap[i];
#pragma GCC unroll 4
            for (int j = 0; j < NR; ++j) c[i][j] += a * Bp[j];
        }
        Ap += MR;
        Bp += NR;
    }
    for (int i = 0; i < mr; ++i) {
        float* cr = C + (size_t)i * ldc;
        for (int j = 0; j < nr; ++j) cr[j] = (accum ? cr[j] : 0.0f) + c[i][j];
    }
}
#endif

// Blocked, packed GEMM (BLIS-style loop nest jc -> pc -> ic -> jr -> ir -> micro-kernel).
// One parallel region: the B panel is packed cooperatively (omp for), then threads take
// mc-row blocks of A dynamically, pack them privately and run the micro-kernels.
NOINLINE void gemm_tiled(int M, int N, int K, const float* A, const float* B, float* C,
                         GemmBlocking bl, int threads) {
    if (M <= 0 || N <= 0) return;
    if (K <= 0) {
        std::memset(C, 0, sizeof(float) * (size_t)M * N);
        return;
    }
    const int mc = round_up(std::max(bl.mc, MR), MR);
    const int kc = std::max(bl.kc, 1);
    const int nc = round_up(std::max(bl.nc, NR), NR);
    const int ncmax = std::min(nc, round_up(N, NR));
    const int kcmax = std::min(kc, K);
    float* Bp = falloc((size_t)kcmax * ncmax);
    std::vector<float*> Aps(threads);
    for (auto& p : Aps) p = falloc((size_t)mc * kcmax);
    const int nblk = (M + mc - 1) / mc;

#pragma omp parallel num_threads(threads)
    {
        float* Ap = Aps[omp_get_thread_num()];
        for (int jc = 0; jc < N; jc += nc) {
            const int ncb = std::min(nc, N - jc), npan = (ncb + NR - 1) / NR;
            for (int pc = 0; pc < K; pc += kc) {
                const int kcb = std::min(kc, K - pc);
#pragma omp for schedule(static)
                for (int q = 0; q < npan; ++q) pack_B_sliver(kcb, ncb, q, B + (size_t)pc * N + jc, N, Bp);
                // implicit barrier: Bp complete
#pragma omp for schedule(dynamic, 1)
                for (int ib = 0; ib < nblk; ++ib) {
                    const int ic = ib * mc, mcb = std::min(mc, M - ic);
                    pack_A(mcb, kcb, A + (size_t)ic * K + pc, K, Ap);
                    for (int q = 0; q < npan; ++q) {
                        const int jr = q * NR, nr = std::min(NR, ncb - jr);
                        const float* bs = Bp + (size_t)q * kcb * NR;
                        for (int ir = 0; ir < mcb; ir += MR)
                            micro(kcb, Ap + (size_t)ir * kcb, bs, C + (size_t)(ic + ir) * N + jc + jr, N,
                                  std::min(MR, mcb - ir), nr, pc > 0);
                    }
                }
                // implicit barrier: nobody still reads Bp before it is repacked
            }
        }
    }
    for (auto p : Aps) ffree(p);
    ffree(Bp);
}

// =====================================================================================
// CSR SpMM
// =====================================================================================

// One row, one W-wide column tile: acc[0:W] = sum_p val[p] * B[col[p], 0:W], kept in
// registers for the whole row, then stored once. B points at the tile's first column.
#if KSIMD
template <int W>
static inline void row_tile(const int* cp, const float* vp, int len, const float* B, int ldb, float* c) {
    constexpr int NV = W / 8;
    __m256 acc[NV];
#pragma GCC unroll 16
    for (int v = 0; v < NV; ++v) acc[v] = _mm256_setzero_ps();
    for (int p = 0; p < len; ++p) {
        const __m256 a = _mm256_set1_ps(vp[p]);
        const float* b = B + (size_t)cp[p] * ldb;
#pragma GCC unroll 16
        for (int v = 0; v < NV; ++v) acc[v] = _mm256_fmadd_ps(a, _mm256_loadu_ps(b + 8 * v), acc[v]);
    }
#pragma GCC unroll 16
    for (int v = 0; v < NV; ++v) _mm256_storeu_ps(c + 8 * v, acc[v]);
}
#else
// Scalar: 8 scalar accumulators (registers) per pass; a W-wide tile is W/8 passes over
// the row's nonzeros (col/val re-read from L1). A single `float acc[W]` array would live
// in memory and cost a load+store per FMA, making the scalar baseline artificially slow.
template <int W>
static inline void row_tile(const int* cp, const float* vp, int len, const float* B, int ldb, float* c) {
    for (int jj = 0; jj < W; jj += 8) {
        float a0 = 0, a1 = 0, a2 = 0, a3 = 0, a4 = 0, a5 = 0, a6 = 0, a7 = 0;
        for (int p = 0; p < len; ++p) {
            const float x = vp[p];
            const float* b = B + (size_t)cp[p] * ldb + jj;
            a0 += x * b[0];
            a1 += x * b[1];
            a2 += x * b[2];
            a3 += x * b[3];
            a4 += x * b[4];
            a5 += x * b[5];
            a6 += x * b[6];
            a7 += x * b[7];
        }
        c[jj + 0] = a0;
        c[jj + 1] = a1;
        c[jj + 2] = a2;
        c[jj + 3] = a3;
        c[jj + 4] = a4;
        c[jj + 5] = a5;
        c[jj + 6] = a6;
        c[jj + 7] = a7;
    }
}
#endif

// Fewer than 8 leftover columns: small accumulator array, plain loops.
static inline void row_tail(const int* cp, const float* vp, int len, const float* B, int ldb, float* c,
                            int w) {
    float acc[8] = {};
    for (int p = 0; p < len; ++p) {
        const float a = vp[p];
        const float* b = B + (size_t)cp[p] * ldb;
        for (int j = 0; j < w; ++j) acc[j] += a * b[j];
    }
    for (int j = 0; j < w; ++j) c[j] = acc[j];
}

template <int W>
static inline void row_tiled(const int* cp, const float* vp, int len, const float* B, int N, float* c) {
    int j0 = 0;
    for (; j0 + W <= N; j0 += W) row_tile<W>(cp, vp, len, B + j0, N, c + j0);
    for (; j0 + 8 <= N; j0 += 8) row_tile<8>(cp, vp, len, B + j0, N, c + j0);
    if (j0 < N) row_tail(cp, vp, len, B + j0, N, c + j0, N - j0);
}

static void csr_rows(const CSR& A, int N, const float* B, float* C, int r0, int r1, int tile) {
    const int* rp = A.rowptr.data();
    const int* col = A.col.data();
    const float* val = A.val.data();
    for (int i = r0; i < r1; ++i) {
        const int s = rp[i], len = rp[i + 1] - s;
        const int* cp = col + s;
        const float* vp = val + s;
        float* c = C + (size_t)i * N;
        switch (tile) {
            case 8: row_tiled<8>(cp, vp, len, B, N, c); break;
            case 16: row_tiled<16>(cp, vp, len, B, N, c); break;
            case 32: row_tiled<32>(cp, vp, len, B, N, c); break;
            case 64: row_tiled<64>(cp, vp, len, B, N, c); break;
            case 128: row_tiled<128>(cp, vp, len, B, N, c); break;
            default: {  // untiled: C row is re-read and re-written for every nonzero
                for (int j = 0; j < N; ++j) c[j] = 0.0f;
                for (int p = 0; p < len; ++p) {
                    const float a = vp[p];
                    const float* b = B + (size_t)cp[p] * N;
                    SIMD_LOOP
                    for (int j = 0; j < N; ++j) c[j] += a * b[j];
                }
            }
        }
    }
}

// First row of thread t's range so that every thread gets ~equal (nnz + rows): the +1
// per row accounts for the per-row overhead (and keeps empty rows from piling up).
static int nnz_split(const CSR& A, int t, int nt) {
    const long long total = (long long)A.nnz() + A.M;
    const long long target = total * t / nt;
    int lo = 0, hi = A.M;  // smallest r with rowptr[r] + r >= target
    while (lo < hi) {
        const int mid = (lo + hi) / 2;
        if ((long long)A.rowptr[mid] + mid >= target) hi = mid;
        else lo = mid + 1;
    }
    return lo;
}

NOINLINE void spmm_csr(const CSR& A, int N, const float* B, float* C, int tile, Sched s, int threads) {
    const int M = A.M;
    if (s == Sched::Dynamic) {
        constexpr int CH = 16;
        const int nch = (M + CH - 1) / CH;
#pragma omp parallel for num_threads(threads) schedule(dynamic, 1)
        for (int ch = 0; ch < nch; ++ch) csr_rows(A, N, B, C, ch * CH, std::min(M, (ch + 1) * CH), tile);
        return;
    }
#pragma omp parallel num_threads(threads)
    {
        const int t = omp_get_thread_num(), nt = omp_get_num_threads();
        int r0, r1;
        if (s == Sched::Static) {  // equal row counts, contiguous (= schedule(static))
            r0 = (int)((long long)M * t / nt);
            r1 = (int)((long long)M * (t + 1) / nt);
        } else {
            r0 = nnz_split(A, t, nt);
            r1 = t + 1 == nt ? M : nnz_split(A, t + 1, nt);
        }
        csr_rows(A, N, B, C, r0, r1, tile);
    }
}

// B column-major: every output element is a sparse dot product that gathers B[col[p], j]
// from column j (stride-free inside a column, but random rows). Row ranges nnz-balanced.
NOINLINE void spmm_csr_bcol(const CSR& A, int N, const float* Bc, float* C, int threads) {
    const int K = A.K;
#pragma omp parallel num_threads(threads)
    {
        const int t = omp_get_thread_num(), nt = omp_get_num_threads();
        const int r0 = nnz_split(A, t, nt), r1 = t + 1 == nt ? A.M : nnz_split(A, t + 1, nt);
        for (int i = r0; i < r1; ++i) {
            const int b = A.rowptr[i], len = A.rowptr[i + 1] - b;
            const int* cp = A.col.data() + b;
            const float* vp = A.val.data() + b;
            for (int j = 0; j < N; ++j) {
                const float* bc = Bc + (size_t)j * K;
                float s = 0.0f;
                SIMD_REDUCE_S
                for (int p = 0; p < len; ++p) s += vp[p] * bc[cp[p]];
                C[(size_t)i * N + j] = s;
            }
        }
    }
}

// CSC: for every column k of A, scatter val * B[k, j0:j0+w] into the C rows it touches.
// Writes to arbitrary C rows, so threads split the COLUMNS of C instead of the rows of A;
// each thread then walks all of A. Chunk width = N / threads rounded up to 16 floats
// (64 B), so chunk edges fall on cache-line boundaries (C is 64 B aligned) and two
// threads never write the same line (rounding to 8 gave 96 B chunks: false sharing).
NOINLINE void spmm_csc(const CSC& A, int N, const float* B, float* C, int threads) {
    const int M = A.M, K = A.K;
    const int cw = std::min(N, round_up((N + threads - 1) / threads, 16));
    const int nch = cw > 0 ? (N + cw - 1) / cw : 0;
#pragma omp parallel for num_threads(threads) schedule(dynamic, 1)
    for (int ch = 0; ch < nch; ++ch) {
        const int j0 = ch * cw, w = std::min(cw, N - j0);
        for (int i = 0; i < M; ++i) std::memset(C + (size_t)i * N + j0, 0, sizeof(float) * w);
        for (int k = 0; k < K; ++k) {
            const float* b = B + (size_t)k * N + j0;
            for (int p = A.colptr[k]; p < A.colptr[k + 1]; ++p) {
                const float a = A.val[p];
                float* c = C + (size_t)A.row[p] * N + j0;
                SIMD_LOOP
                for (int j = 0; j < w; ++j) c[j] += a * b[j];
            }
        }
    }
}

// =====================================================================================
// Conversion
// =====================================================================================

// Pass 1 counts nonzeros per row (parallel), prefix sum (serial, O(M)), pass 2 fills
// (parallel). Reads the whole M x K dense array twice: memory-bound, cost ~ 8*M*K bytes.
NOINLINE void dense_to_csr(int M, int K, const float* A, CSR& out, int threads) {
    out.M = M;
    out.K = K;
    out.rowptr.assign((size_t)M + 1, 0);
    int* rp = out.rowptr.data();
#pragma omp parallel for num_threads(threads) schedule(static)
    for (int i = 0; i < M; ++i) {
        const float* a = A + (size_t)i * K;
        int n = 0;
        for (int k = 0; k < K; ++k) n += a[k] != 0.0f;
        rp[i + 1] = n;
    }
    for (int i = 0; i < M; ++i) rp[i + 1] += rp[i];
    out.col.resize(rp[M]);
    out.val.resize(rp[M]);
    int* col = out.col.data();
    float* val = out.val.data();
#pragma omp parallel for num_threads(threads) schedule(static)
    for (int i = 0; i < M; ++i) {
        const float* a = A + (size_t)i * K;
        int q = rp[i];
        for (int k = 0; k < K; ++k)
            if (a[k] != 0.0f) {
                col[q] = k;
                val[q] = a[k];
                ++q;
            }
    }
}

NOINLINE void csr_to_dense(const CSR& A, float* out) {
    std::memset(out, 0, sizeof(float) * (size_t)A.M * A.K);
    for (int i = 0; i < A.M; ++i)
        for (int p = A.rowptr[i]; p < A.rowptr[i + 1]; ++p) out[(size_t)i * A.K + A.col[p]] = A.val[p];
}

NOINLINE void csr_to_csc(const CSR& A, CSC& out) {
    out.M = A.M;
    out.K = A.K;
    out.colptr.assign((size_t)A.K + 1, 0);
    for (int c : A.col) out.colptr[c + 1]++;
    for (int k = 0; k < A.K; ++k) out.colptr[k + 1] += out.colptr[k];
    out.row.resize(A.nnz());
    out.val.resize(A.nnz());
    std::vector<int> next(out.colptr.begin(), out.colptr.end() - 1);
    for (int i = 0; i < A.M; ++i)  // rows visited in order -> rows sorted within each column
        for (int p = A.rowptr[i]; p < A.rowptr[i + 1]; ++p) {
            const int q = next[A.col[p]]++;
            out.row[q] = i;
            out.val[q] = A.val[p];
        }
}

// =====================================================================================
// Roofline microbenchmarks
// =====================================================================================

// Independent FMA chains: Zen+ has 2 FMA pipes x 128 bit with 5-cycle latency, so >= 10
// independent 128-bit chains (= 5 ymm) are needed to saturate; 10 ymm chains are used.
NOINLINE double peak_flops_kernel(long iters, float seed) {
#if KSIMD
    constexpr int NC = 10;
    __m256 x[NC];
    const __m256 m = _mm256_set1_ps(0.999999f), c = _mm256_set1_ps(1e-6f);
    for (int i = 0; i < NC; ++i) x[i] = _mm256_set1_ps(seed + i);
    for (long it = 0; it < iters; ++it) {
#pragma GCC unroll 10
        for (int i = 0; i < NC; ++i) x[i] = _mm256_fmadd_ps(x[i], m, c);
    }
    __m256 s = x[0];
    for (int i = 1; i < NC; ++i) s = _mm256_add_ps(s, x[i]);
    alignas(32) float t[8];
    _mm256_store_ps(t, s);
    g_kernel_sink = g_kernel_sink + t[0] + t[7];
    return 2.0 * 8 * NC * (double)iters;
#else
    constexpr int NC = 10;  // scalar: same chain count, one lane, scalar FMA (contracted)
    float x[NC];
    const float m = 0.999999f, c = 1e-6f;
    for (int i = 0; i < NC; ++i) x[i] = seed + i;
    for (long it = 0; it < iters; ++it) {
#pragma GCC unroll 10
        for (int i = 0; i < NC; ++i) x[i] = x[i] * m + c;
    }
    float s = 0;
    for (int i = 0; i < NC; ++i) s += x[i];
    g_kernel_sink = g_kernel_sink + s;
    return 2.0 * NC * (double)iters;
#endif
}

NOINLINE double stream_read(const float* a, size_t n, int threads, int reps) {
    double total = 0;
#pragma omp parallel num_threads(threads) reduction(+ : total)
    {
        const int t = omp_get_thread_num(), nt = omp_get_num_threads();
        const size_t b = n * t / nt, e = n * (t + 1) / nt;
        for (int r = 0; r < reps; ++r) {
        // 4 independent accumulator chains so add latency (3 cycles) does not cap the rate
#if KSIMD
        __m256 s0 = _mm256_setzero_ps(), s1 = s0, s2 = s0, s3 = s0;
        size_t i = b;
        for (; i + 32 <= e; i += 32) {
            s0 = _mm256_add_ps(s0, _mm256_loadu_ps(a + i));
            s1 = _mm256_add_ps(s1, _mm256_loadu_ps(a + i + 8));
            s2 = _mm256_add_ps(s2, _mm256_loadu_ps(a + i + 16));
            s3 = _mm256_add_ps(s3, _mm256_loadu_ps(a + i + 24));
        }
        alignas(32) float t8[8];
        _mm256_store_ps(t8, _mm256_add_ps(_mm256_add_ps(s0, s1), _mm256_add_ps(s2, s3)));
        float s = t8[0] + t8[1] + t8[2] + t8[3] + t8[4] + t8[5] + t8[6] + t8[7];
        for (; i < e; ++i) s += a[i];
#else
        float s0 = 0, s1 = 0, s2 = 0, s3 = 0;
        size_t i = b;
        for (; i + 4 <= e; i += 4) {
            s0 += a[i];
            s1 += a[i + 1];
            s2 += a[i + 2];
            s3 += a[i + 3];
        }
        float s = s0 + s1 + s2 + s3;
        for (; i < e; ++i) s += a[i];
#endif
        total += s;
        }
    }
    return total;
}

NOINLINE void stream_triad(float* a, const float* b, const float* c, float s, size_t n, int threads, int reps) {
#pragma omp parallel num_threads(threads)
    {
        const int t = omp_get_thread_num(), nt = omp_get_num_threads();
        const size_t lo = n * t / nt, hi = n * (t + 1) / nt;
        for (int r = 0; r < reps; ++r) {
            SIMD_LOOP
            for (size_t i = lo; i < hi; ++i) a[i] = b[i] + s * c[i];
            asm volatile("" ::: "memory");  // keep every pass
        }
    }
}
