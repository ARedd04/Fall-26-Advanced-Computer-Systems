// kernels.h - dense GEMM, CSR/CSC SpMM, format conversion and roofline microbenchmarks.
//
// Conventions (all kernels):
//   C (M x N) = A (M x K) * B (K x N), fp32, OVERWRITE semantics (C is not read first).
//   Dense matrices are row-major with leading dimension = number of columns, unless the
//   name says otherwise (spmm_csr_bcol takes B column-major, ldb = K).
//   'threads' is the OpenMP team size; pinning is done by the caller (bench.cpp).
//
// The same source is compiled twice (see build.ps1):
//   BUILD_SCALAR : no vectorizer, no `omp simd`, no intrinsics -> scalar baseline
//   default      : AVX2+FMA intrinsics in the hot kernels + `omp simd` elsewhere
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <vector>

#ifdef _WIN32
#include <malloc.h>
inline float* falloc(size_t n) { return (float*)_aligned_malloc((n ? n : 1) * sizeof(float), 64); }
inline void ffree(float* p) { _aligned_free(p); }
#else
inline float* falloc(size_t n) {
    size_t b = ((n ? n : 1) * sizeof(float) + 63) / 64 * 64;
    return (float*)std::aligned_alloc(64, b);
}
inline void ffree(float* p) { std::free(p); }
#endif

// Compressed sparse row: row i owns col/val[rowptr[i] .. rowptr[i+1]), columns sorted.
struct CSR {
    int M = 0, K = 0;
    std::vector<int> rowptr, col;
    std::vector<float> val;
    size_t nnz() const { return val.size(); }
    size_t bytes() const { return rowptr.size() * 4 + col.size() * 4 + val.size() * 4; }
};
// Compressed sparse column: column k owns row/val[colptr[k] .. colptr[k+1]), rows sorted.
struct CSC {
    int M = 0, K = 0;
    std::vector<int> colptr, row;
    std::vector<float> val;
    size_t nnz() const { return val.size(); }
};

enum class Sched { Static, Dynamic, NnzBalanced };

struct GemmBlocking {
    int mc = 48;    // rows of A per packed block   (A block mc x kc  -> L2)
    int kc = 256;   // depth of a packed panel      (B micro-panel kc x NR -> L1)
    int nc = 4096;  // columns of B per packed panel (B panel kc x nc -> L3)
};

const char* kernel_build_name();   // "simd(avx2+fma)" or "scalar"
int gemm_mr();                     // register-tile rows of the micro-kernel
int gemm_nr();                     // register-tile columns of the micro-kernel

// ---- dense GEMM ---------------------------------------------------------------------
void gemm_naive(int M, int N, int K, const float* A, const float* B, float* C, int threads);
void gemm_ikj(int M, int N, int K, const float* A, const float* B, float* C, int threads);
void gemm_tiled(int M, int N, int K, const float* A, const float* B, float* C,
                GemmBlocking blk, int threads);

// ---- sparse A x dense B ---------------------------------------------------------------
// tile = width (columns of B/C) of the register-resident accumulator tile:
//   0 = untiled (axpy over the whole C row for every nonzero), 8/16/32/64/128 = tiled.
void spmm_csr(const CSR& A, int N, const float* B, float* C, int tile, Sched s, int threads);
// B stored column-major (ldb = K): C[i,j] = sum_p val[p] * Bc[j*K + col[p]] (a gather)
void spmm_csr_bcol(const CSR& A, int N, const float* Bc, float* C, int threads);
// CSC A: scatter into C rows; parallel over column chunks of C (race-free)
void spmm_csc(const CSC& A, int N, const float* B, float* C, int threads);

// ---- format conversion ------------------------------------------------------------
void dense_to_csr(int M, int K, const float* A, CSR& out, int threads);  // two-pass, parallel
void csr_to_dense(const CSR& A, float* out);                             // out M x K, zeroed here
void csr_to_csc(const CSR& A, CSC& out);                                 // counting-sort transpose

// ---- roofline microbenchmarks -------------------------------------------------------
// Each thread runs 'iters' iterations of independent FMA chains; returns FLOPs per thread.
double peak_flops_kernel(long iters, float seed);
extern volatile double g_kernel_sink;
// 'reps' passes over each thread's chunk inside ONE parallel region, so cache-sized
// arrays are not dominated by fork/join overhead.
double stream_read(const float* a, size_t n, int threads, int reps);                       // sum(a)
void stream_triad(float* a, const float* b, const float* c, float s, size_t n, int threads, int reps);
