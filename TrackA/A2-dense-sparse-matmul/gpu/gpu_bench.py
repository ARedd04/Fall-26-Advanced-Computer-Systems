"""gpu_bench.py - A2 optional GPU part (CUDA): dense GEMM vs CSR SpMM on the GPU.

Our own kernels are in gpu/kernels.cu (CUDA C, compiled at run time by NVRTC via CuPy).
cuBLAS SGEMM and cuSPARSE SpMM are measured as reference points only.

One invocation = one fresh process = one "run". Rows are appended to --out (CSV with the
same core columns as the CPU bench: t_med/t_min/t_max, gflops, gflops_deq, gbs, err_ratio).

Experiments (--exp, comma list):
  peak      GPU roofline ceilings: FP32 FMA peak, DRAM read / copy bandwidth, PCIe H2D / D2H (pinned)
  verify    every kernel on small odd-sized problems vs an fp64 reference (error / fp32 bound)
  density   M=K=4096, N=256: all structures x density sweep, own kernels + cuSPARSE; dense once
  size      working set: M=K sweep, d=0.01 uniform, N=256 (L2 = 3 MB on the RTX 3060 Ti)
  shape     N sweep (1 .. 1024) at M=K=4096, d=0.01: arithmetic intensity and lane utilisation
  transfer  PCIe cost of moving A (CSR vs dense), B and C, plus dense->CSR conversion on the GPU

Timing: CUDA events around `reps` back-to-back launches (reps chosen so a trial is >= 30 ms),
`trials` trials, after one warm-up call; the row stores the median / min / max trial.
"""
import argparse
import csv
import math
import os
import sys
import time

import numpy as np
import cupy as cp
import cupyx
import cupyx.scipy.sparse as cps
from cupy.cuda import device as cudevice
from cupy_backends.cuda.libs import cusparse as cs

HERE = os.path.dirname(os.path.abspath(__file__))
FIELDS = ("tag,run,exp,kernel,structure,M,K,N,density,density_actual,nnz,reps,trials,"
          "t_med,t_min,t_max,gflops,gflops_deq,gbs,ws_bytes,err_ratio").split(",")
STRUCTS = ["uniform", "banded", "block", "powerlaw", "powerlaw_sorted"]
DENS = [0.001, 0.002, 0.005, 0.01, 0.02, 0.05, 0.1, 0.2, 0.3, 0.5, 0.7, 1.0]  # same list as the CPU run


# ---------------------------------------------------------------------------------------
# Matrix generation: same structures and value distribution as src/bench.cpp gen_csr
# (magnitude in [0.5, 1.5) with random sign), but a different RNG stream (numpy PCG64).
# ---------------------------------------------------------------------------------------
def rand_vals(rng, n):
    v = (0.5 + rng.random(n)).astype(np.float32)
    v[rng.random(n) < 0.5] *= -1
    return v


def gen_csr(M, K, d, st, seed):
    rng = np.random.default_rng(seed)
    d = min(1.0, max(0.0, d))
    if st == "uniform":
        rows, cols = [], []
        chunk = max(1, (1 << 24) // K)  # ~16M Bernoulli draws per chunk
        for r0 in range(0, M, chunk):
            r1 = min(M, r0 + chunk)
            mask = rng.random((r1 - r0, K), dtype=np.float32) < d if d < 1.0 else np.ones((r1 - r0, K), bool)
            rr, cc = np.nonzero(mask)
            rows.append(rr + r0)
            cols.append(cc)
        rows, cols = np.concatenate(rows), np.concatenate(cols)
    elif st == "banded":
        w = min(K, int(round(d * K)))
        centre = (np.arange(M, dtype=np.int64) * K) // max(M, 1)
        start = np.clip(centre - w // 2, 0, K - w)
        rows = np.repeat(np.arange(M), w)
        cols = (start[:, None] + np.arange(w)[None, :]).ravel()
    elif st == "block":
        bs = 32
        nbr, nbc = -(-M // bs), -(-K // bs)
        bmask = rng.random((nbr, nbc)) < d if d < 1.0 else np.ones((nbr, nbc), bool)
        mask = np.kron(bmask, np.ones((bs, bs), bool))[:M, :K]
        rows, cols = np.nonzero(mask)
    elif st in ("powerlaw", "powerlaw_sorted"):
        target = d * M * K
        ranks = np.arange(M, dtype=np.float64) + 1
        lo, hi = 0.0, float(K) * M + 1
        for _ in range(200):
            mid = 0.5 * (lo + hi)
            if np.minimum(K, mid / ranks).sum() < target:
                lo = mid
            else:
                hi = mid
        c = hi if d >= 1.0 else 0.5 * (lo + hi)
        rank = np.arange(M)
        if st == "powerlaw":
            rank = rng.permutation(M)
        x = np.minimum(float(K), c / (rank + 1))
        ln = np.floor(x).astype(np.int64)
        ln += rng.random(M) < (x - ln)  # stochastic rounding keeps the expected total
        ln = np.minimum(ln, K)
        rows = np.repeat(np.arange(M), ln)
        cols = np.concatenate([np.sort(rng.choice(K, int(l), replace=False)) if l < K else np.arange(K)
                               for l in ln]) if ln.sum() else np.zeros(0, np.int64)
    else:
        raise SystemExit(f"unknown structure {st}")
    rp = np.zeros(M + 1, np.int64)
    rp[1:] = np.bincount(rows, minlength=M)  # rows are generated in order, so cols are row-sorted
    rp = np.cumsum(rp).astype(np.int32)
    return rp, cols.astype(np.int32), rand_vals(rng, len(cols))


def gen_dense_b(K, N, seed):
    rng = np.random.default_rng(seed + 7919)
    return rand_vals(rng, K * N).reshape(K, N)


# ---------------------------------------------------------------------------------------
# Kernels
# ---------------------------------------------------------------------------------------
with open(os.path.join(HERE, "kernels.cu")) as f:
    MOD = cp.RawModule(code=f.read(), options=("-std=c++17", "-lineinfo"))
K_ = {n: MOD.get_function(n) for n in
      ("gemm_naive", "gemm_tiled", "spmm_csr_rowthread", "spmm_csr_scalar", "spmm_csr_warp",
       "fma_peak", "bw_read", "bw_copy")}


def cdiv(a, b):
    return (a + b - 1) // b


def run_dense(kernel, A, B, C):
    M, K = A.shape
    N = B.shape[1]
    if kernel == "gemm_naive":
        K_["gemm_naive"]((cdiv(N, 32), cdiv(M, 8)), (32, 8), (np.int32(M), np.int32(N), np.int32(K), A, B, C))
    elif kernel == "gemm_tiled":
        K_["gemm_tiled"]((cdiv(N, 64), cdiv(M, 64)), (256,), (np.int32(M), np.int32(N), np.int32(K), A, B, C))
    elif kernel == "cublas":
        cp.matmul(A, B, out=C)
    else:
        raise ValueError(kernel)


class CuSparseSpMM:
    """cuSPARSE generic SpMM (cusparseSpMM, CUSPARSE_SPMM_ALG_DEFAULT) called directly with ROW-major
    dense descriptors, so B and C are used in place. (CuPy's own spmm / `csr @ B` only supports
    column-major and transposes B and C on every call, which made cuSPARSE look ~5x slower.)
    Descriptors and the work buffer are created once per (A, B, C) and reused across timed calls."""
    CUDA_R_32F = 0

    def __init__(self, rp, ci, v, M, K):
        self.M, self.K = M, K
        self.h = cudevice.get_cusparse_handle()
        self.A = cs.createCsr(M, K, int(v.size), rp.data.ptr, ci.data.ptr, v.data.ptr, cs.CUSPARSE_INDEX_32I,
                              cs.CUSPARSE_INDEX_32I, cs.CUSPARSE_INDEX_BASE_ZERO, self.CUDA_R_32F)
        self.alpha, self.beta = np.array(1, np.float32), np.array(0, np.float32)
        self.cache = {}

    def __call__(self, B, C):
        key = (B.data.ptr, C.data.ptr, B.shape[1])
        if key not in self.cache:
            for k in list(self.cache):
                self._drop(k)
            N = B.shape[1]
            dB = cs.createDnMat(self.K, N, N, B.data.ptr, self.CUDA_R_32F, cs.CUSPARSE_ORDER_ROW)
            dC = cs.createDnMat(self.M, N, N, C.data.ptr, self.CUDA_R_32F, cs.CUSPARSE_ORDER_ROW)
            n = cs.spMM_bufferSize(self.h, 0, 0, self.alpha.ctypes.data, self.A, dB, self.beta.ctypes.data, dC,
                                   self.CUDA_R_32F, 0)
            self.cache[key] = (dB, dC, cp.empty(max(int(n), 1), cp.int8))
        dB, dC, buf = self.cache[key]
        cs.spMM(self.h, 0, 0, self.alpha.ctypes.data, self.A, dB, self.beta.ctypes.data, dC, self.CUDA_R_32F, 0,
                buf.data.ptr)

    def _drop(self, k):
        dB, dC, _ = self.cache.pop(k)
        cs.destroyDnMat(dB)
        cs.destroyDnMat(dC)

    def close(self):
        for k in list(self.cache):
            self._drop(k)
        cs.destroySpMat(self.A)


def run_sparse(kernel, S, B, C):
    """S = (rp, ci, v, M, K, cupy csr_matrix, CuSparseSpMM)."""
    rp, ci, v, M, K, Smat, spmm = S
    N = B.shape[1]
    m, n = np.int32(M), np.int32(N)
    if kernel == "csr_rowthread":
        K_["spmm_csr_rowthread"]((cdiv(M, 128),), (128,), (m, n, rp, ci, v, B, C))
    elif kernel == "csr_scalar":
        K_["spmm_csr_scalar"]((cdiv(N, 32), cdiv(M, 8)), (32, 8), (m, n, rp, ci, v, B, C))
    elif kernel == "csr_warp":
        K_["spmm_csr_warp"]((cdiv(M, 8),), (256,), (m, n, rp, ci, v, B, C))
    elif kernel == "cusparse":
        if Smat.nnz == 0:
            C.fill(0)
        else:
            spmm(B, C)
    else:
        raise ValueError(kernel)


def gpu_time(fn, trials, min_trial_s=0.03, max_reps=1000):
    """Median/min/max seconds per call, CUDA-event timed, after a warm-up call."""
    fn()
    cp.cuda.Device().synchronize()
    s, e = cp.cuda.Event(), cp.cuda.Event()
    s.record()
    fn()
    e.record()
    e.synchronize()
    t1 = max(cp.cuda.get_elapsed_time(s, e) * 1e-3, 1e-6)
    reps = int(min(max_reps, max(1, math.ceil(min_trial_s / t1))))
    ts = []
    for _ in range(trials):
        s.record()
        for _ in range(reps):
            fn()
        e.record()
        e.synchronize()
        ts.append(cp.cuda.get_elapsed_time(s, e) * 1e-3 / reps)
    return float(np.median(ts)), float(min(ts)), float(max(ts)), reps


def gpu_warmup(fn, seconds=2.0):
    """Run `fn` back to back for ~`seconds` so clocks leave the idle state (GPU Boost)."""
    t0 = time.time()
    while time.time() - t0 < seconds:
        for _ in range(10):
            fn()
        cp.cuda.Device().synchronize()


# Error check identical in spirit to the CPU's err_ratio_rows: |C - C_exact| <= gamma_K * (|A||B|),
# reference and bound in fp64 on the GPU. Returns max(|err| / bound); <= 1 is correct.
def make_ref(Ad32, Bd32):
    A64, B64 = Ad32.astype(cp.float64), Bd32.astype(cp.float64)
    ref = A64 @ B64
    K = Ad32.shape[1]
    u = 2.0 ** -24
    gamma = K * u / (1 - K * u)
    bound = gamma * (cp.abs(A64) @ cp.abs(B64))
    del A64, B64
    return ref, bound


def err_ratio(C, ref, bound):
    err = cp.abs(C.astype(cp.float64) - ref)
    zero = bound == 0
    if bool(cp.any(err[zero] != 0)):
        return float("inf")
    r = cp.where(zero, 0.0, err / cp.where(zero, 1.0, bound))
    return float(r.max())


# ---------------------------------------------------------------------------------------
class Out:
    def __init__(self, path, tag, run):
        self.path, self.tag, self.run = path, tag, run
        new = not os.path.exists(path) or os.path.getsize(path) == 0
        self.f = open(path, "a", newline="")
        self.w = csv.DictWriter(self.f, FIELDS)
        if new:
            self.w.writeheader()

    def row(self, **kw):
        r = {k: "" for k in FIELDS}
        r.update(tag=self.tag, run=self.run, structure="-", M=0, K=0, N=0, density=0, density_actual=0,
                 nnz=0, gflops=0, gflops_deq=0, gbs=0, ws_bytes=0, err_ratio=-1)
        r.update(kw)
        for k in ("t_med", "t_min", "t_max"):
            r[k] = f"{r[k]:.6e}"
        for k in ("gflops", "gflops_deq", "gbs"):
            r[k] = f"{float(r[k]):.4f}"
        if isinstance(r["err_ratio"], float):
            r["err_ratio"] = f"{r['err_ratio']:.4g}"
        if isinstance(r["density_actual"], float):
            r["density_actual"] = f"{r['density_actual']:.6g}"
        self.w.writerow(r)
        self.f.flush()


def log(msg):
    print(msg, flush=True)


def to_device_csr(rp, ci, v, M, K):
    d_rp, d_ci, d_v = cp.asarray(rp), cp.asarray(ci), cp.asarray(v)
    Smat = cps.csr_matrix((d_v, d_ci, d_rp), shape=(M, K))
    return (d_rp, d_ci, d_v, M, K, Smat, CuSparseSpMM(d_rp, d_ci, d_v, M, K) if len(v) else None)


def bench_problem(out, exp, M, K, N, d, st, seed, sparse_kernels, dense_kernels, trials, check=True):
    rp, ci, v = gen_csr(M, K, d, st, seed)
    nnz = len(v)
    S = to_device_csr(rp, ci, v, M, K)
    B = cp.asarray(gen_dense_b(K, N, seed))
    C = cp.empty((M, N), cp.float32)
    ref = bound = None
    Ad = None
    if check or dense_kernels:
        Ad = S[5].toarray()
    if check:
        ref, bound = make_ref(Ad, B)
    da = nnz / (M * K)
    flops_deq = 2.0 * M * K * N
    csr_bytes = 4.0 * (M + 1) + 8.0 * nnz
    for kname in sparse_kernels:
        if kname == "csr_rowthread" and nnz * N > 2.5e9:  # one heavy row on one thread: skip hopeless cases
            continue
        fn = lambda: run_sparse(kname, S, B, C)
        tm, tmin, tmax, reps = gpu_time(fn, trials)
        e = -1.0
        if check:
            C.fill(cp.nan)
            run_sparse(kname, S, B, C)
            e = err_ratio(C, ref, bound)
        ws = csr_bytes + 4.0 * K * N + 4.0 * M * N
        out.row(exp=exp, kernel=kname, structure=st, M=M, K=K, N=N, density=d, density_actual=da, nnz=nnz,
                reps=reps, trials=trials, t_med=tm, t_min=tmin, t_max=tmax, gflops=2.0 * nnz * N / tm * 1e-9,
                gflops_deq=flops_deq / tm * 1e-9, gbs=ws / tm * 1e-9, ws_bytes=int(ws), err_ratio=e)
        log(f"  {exp:8s} {kname:14s} {st:16s} M={M:5d} N={N:4d} d={d:<6g} {tm * 1e3:9.3f} ms  err {e:.3g}")
    for kname in dense_kernels:
        fn = lambda: run_dense(kname, Ad, B, C)
        tm, tmin, tmax, reps = gpu_time(fn, trials)
        e = -1.0
        if check:
            C.fill(cp.nan)
            run_dense(kname, Ad, B, C)
            e = err_ratio(C, ref, bound)
        ws = 4.0 * M * K + 4.0 * K * N + 4.0 * M * N
        out.row(exp=exp, kernel=kname, structure=st, M=M, K=K, N=N, density=d, density_actual=da, nnz=nnz,
                reps=reps, trials=trials, t_med=tm, t_min=tmin, t_max=tmax, gflops=flops_deq / tm * 1e-9,
                gflops_deq=flops_deq / tm * 1e-9, gbs=ws / tm * 1e-9, ws_bytes=int(ws), err_ratio=e)
        log(f"  {exp:8s} {kname:14s} {st:16s} M={M:5d} N={N:4d} dense   {tm * 1e3:9.3f} ms  err {e:.3g}")
    if S[6] is not None:
        S[6].close()
    del S, B, C, Ad, ref, bound
    cp.get_default_memory_pool().free_all_blocks()


# ---------------------------------------------------------------------------------------
def exp_peak(out, trials):
    props = cp.cuda.runtime.getDeviceProperties(0)
    sms = props["multiProcessorCount"]
    o = cp.zeros(sms * 32 * 256, cp.float32)
    iters = 1 << 16
    fn = lambda: K_["fma_peak"]((sms * 32,), (256,), (o, np.int32(iters), np.float32(0.9999)))
    gpu_warmup(fn)  # let the GPU reach its boost clock before the first measurement
    tm, tmin, tmax, reps = gpu_time(fn, trials, min_trial_s=0.3)
    fl = 2.0 * 8 * iters * sms * 32 * 256
    out.row(exp="peak", kernel="fma_peak", reps=reps, trials=trials, t_med=tm, t_min=tmin, t_max=tmax,
            gflops=fl / tm * 1e-9)
    log(f"  peak FP32 {fl / tm * 1e-9:9.1f} GFLOP/s")

    n = 1 << 28  # 1 GiB of floats, far beyond the 3 MB L2
    x = cp.ones(n, cp.float32)
    y = cp.empty(n, cp.float32)
    acc = cp.zeros(1, cp.float32)
    grid = sms * 16
    n4 = np.uint64(n // 4)
    for kname, fn, by in (
            ("bw_read", lambda: K_["bw_read"]((grid,), (256,), (x, n4, acc)), 4.0 * n),
            ("bw_copy", lambda: K_["bw_copy"]((grid,), (256,), (x, y, n4)), 8.0 * n)):
        tm, tmin, tmax, reps = gpu_time(fn, trials, min_trial_s=0.3)
        out.row(exp="peak", kernel=kname, reps=reps, trials=trials, t_med=tm, t_min=tmin, t_max=tmax,
                gbs=by / tm * 1e-9, ws_bytes=int(by))
        log(f"  {kname} {by / tm * 1e-9:9.1f} GB/s")
    del x, y
    cp.get_default_memory_pool().free_all_blocks()

    # PCIe, pinned host memory, 256 MB
    nb = 1 << 26
    hp = cupyx.empty_pinned((nb,), np.float32)
    hp[:] = 1
    d = cp.empty(nb, cp.float32)
    rt = cp.cuda.runtime
    hptr = hp.ctypes.data
    for kname, fn in (("h2d_pinned", lambda: rt.memcpy(d.data.ptr, hptr, 4 * nb, rt.memcpyHostToDevice)),
                      ("d2h_pinned", lambda: rt.memcpy(hptr, d.data.ptr, 4 * nb, rt.memcpyDeviceToHost))):
        tm, tmin, tmax, reps = gpu_time(fn, trials, min_trial_s=0.1)
        out.row(exp="peak", kernel=kname, reps=reps, trials=trials, t_med=tm, t_min=tmin, t_max=tmax,
                gbs=4.0 * nb / tm * 1e-9, ws_bytes=4 * nb)
        log(f"  {kname} {4.0 * nb / tm * 1e-9:9.1f} GB/s")
    del d, hp
    cp.get_default_memory_pool().free_all_blocks()


def exp_verify(out, trials):
    sk = ["csr_rowthread", "csr_scalar", "csr_warp", "cusparse"]
    dk = ["gemm_naive", "gemm_tiled", "cublas"]
    # odd sizes exercise every bounds guard; N > 256 exercises the multi-pass warp kernel
    for (M, K, N) in ((257, 301, 1), (257, 301, 37), (513, 129, 300), (1000, 999, 257)):
        for st in STRUCTS:
            for d in (0.0, 0.01, 0.3, 1.0):
                bench_problem(out, "verify", M, K, N, d, st, 1000 + M + N, sk, dk if d == 0.3 else [], trials=1)


def exp_density(out, trials, quick):
    M = K = 4096
    N = 256
    dens = [0.001, 0.01, 0.05, 0.2, 0.5, 1.0] if quick else DENS
    structs = ["uniform", "powerlaw_sorted"] if quick else STRUCTS
    for st in structs:
        for d in dens:
            sk = ["csr_scalar", "csr_warp", "cusparse"]
            if d <= 0.01:
                sk = ["csr_rowthread"] + sk  # negative case only where it finishes in reasonable time
            dk = ["gemm_naive", "gemm_tiled", "cublas"] if (st == "uniform" and d == 0.01) else []
            bench_problem(out, "density", M, K, N, d, st, 42, sk, dk, trials, check=True)


def exp_size(out, trials, quick):
    N = 256
    sizes = [256, 1024, 4096, 16384] if quick else [256, 512, 1024, 2048, 4096, 8192, 16384]
    for n in sizes:
        dk = ["gemm_tiled", "cublas"] if n <= 8192 else []
        bench_problem(out, "size", n, n, N, 0.01, "uniform", 7, ["csr_warp", "cusparse"], dk, trials,
                      check=n <= 4096)


def exp_shape(out, trials, quick):
    M = K = 4096
    Ns = [1, 16, 256, 1024] if quick else [1, 4, 16, 64, 256, 1024]
    for n in Ns:
        bench_problem(out, "shape", M, K, n, 0.01, "uniform", 11, ["csr_scalar", "csr_warp", "cusparse"],
                      ["gemm_tiled", "cublas"], trials, check=True)


def exp_transfer(out, trials, quick):
    M = K = 4096
    N = 256
    dens = [0.001, 0.01, 0.05, 0.2, 0.5, 1.0] if quick else DENS
    Bh = cupyx.empty_pinned((K, N), np.float32)
    Bh[:] = gen_dense_b(K, N, 5)
    Ch = cupyx.empty_pinned((M, N), np.float32)
    Bd = cp.empty((K, N), cp.float32)
    Cd = cp.empty((M, N), cp.float32)
    common = dict(exp="transfer", structure="uniform", M=M, K=K, N=N, trials=trials)
    rt = cp.cuda.runtime
    for kname, fn, by in (("h2d_B", lambda: rt.memcpy(Bd.data.ptr, Bh.ctypes.data, Bd.nbytes, rt.memcpyHostToDevice), 4.0 * K * N),
                          ("d2h_C", lambda: rt.memcpy(Ch.ctypes.data, Cd.data.ptr, Cd.nbytes, rt.memcpyDeviceToHost), 4.0 * M * N)):
        tm, tmin, tmax, reps = gpu_time(fn, trials)
        out.row(kernel=kname, reps=reps, t_med=tm, t_min=tmin, t_max=tmax, gbs=by / tm * 1e-9, ws_bytes=int(by),
                **common)
    for d in dens:
        rp, ci, v = gen_csr(M, K, d, "uniform", 42)
        nnz = len(v)
        h = [cupyx.empty_pinned(a.shape, a.dtype) for a in (rp, ci, v)]
        for hh, a in zip(h, (rp, ci, v)):
            hh[:] = a
        dd = [cp.empty(a.shape, a.dtype) for a in (rp, ci, v)]

        def h2d_csr():
            for x, y in zip(dd, h):
                rt.memcpy(x.data.ptr, y.ctypes.data, x.nbytes, rt.memcpyHostToDevice)
        h2d_csr()
        S = cps.csr_matrix((dd[2], dd[1], dd[0]), shape=(M, K))
        Ad = S.toarray()
        Adh = cupyx.empty_pinned((M, K), np.float32)
        Adh[:] = cp.asnumpy(Ad)
        by_csr, by_dense = 4.0 * (M + 1) + 8.0 * nnz, 4.0 * M * K
        rowc = dict(density=d, density_actual=nnz / (M * K), nnz=nnz, **common)
        for kname, fn, by in (("h2d_csr", h2d_csr, by_csr), ("h2d_dense", lambda: rt.memcpy(Ad.data.ptr, Adh.ctypes.data, Ad.nbytes, rt.memcpyHostToDevice), by_dense)):
            tm, tmin, tmax, reps = gpu_time(fn, trials)
            out.row(kernel=kname, reps=reps, t_med=tm, t_min=tmin, t_max=tmax, gbs=by / tm * 1e-9,
                    ws_bytes=int(by), **rowc)
        # dense -> CSR on the GPU (CuPy: cuSPARSE dense2csr path), output allocation included
        fn = lambda: cps.csr_matrix(Ad)
        tm, tmin, tmax, reps = gpu_time(fn, trials, max_reps=50)
        out.row(kernel="convert_gpu", reps=reps, t_med=tm, t_min=tmin, t_max=tmax,
                gbs=(by_dense + by_csr) / tm * 1e-9, ws_bytes=int(by_dense + by_csr), **rowc)
        log(f"  transfer d={d:<6g} csr {by_csr / 1e6:8.1f} MB  dense {by_dense / 1e6:6.1f} MB")
        del S, Ad, Adh, dd, h
        cp.get_default_memory_pool().free_all_blocks()
        cp.get_default_pinned_memory_pool().free_all_blocks()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--exp", default="peak,verify,density,size,shape,transfer")
    ap.add_argument("--out", default=os.path.join(HERE, "..", "data", "raw", "gpu.csv"))
    ap.add_argument("--run", type=int, default=1)
    ap.add_argument("--trials", type=int, default=5)
    ap.add_argument("--tag", default="gpu")
    ap.add_argument("--quick", action="store_true")
    ap.add_argument("--env", action="store_true", help="print device / library info and exit")
    a = ap.parse_args()
    if a.env:
        p = cp.cuda.runtime.getDeviceProperties(0)
        print(f"gpu: {p['name'].decode()}, {p['multiProcessorCount']} SMs, compute {p['major']}.{p['minor']}, "
              f"{p['totalGlobalMem'] / 2**30:.1f} GiB, L2 {p['l2CacheSize'] / 2**20:.1f} MiB, "
              f"smem/block {p['sharedMemPerBlock'] // 1024} KiB, bus {p['memoryBusWidth']} bit")
        print(f"cuda driver: {cp.cuda.runtime.driverGetVersion()}, runtime (CuPy): {cp.cuda.runtime.runtimeGetVersion()}, "
              f"nvrtc: {'.'.join(map(str, cp.cuda.nvrtc.getVersion()))}")
        print(f"cupy {cp.__version__}, numpy {np.__version__}, python {sys.version.split()[0]}")
        print("compile: NVRTC via cupy.RawModule, options -std=c++17 -lineinfo (no fast-math)")
        return
    os.makedirs(os.path.dirname(os.path.abspath(a.out)), exist_ok=True)
    out = Out(a.out, a.tag, a.run)
    t0 = time.time()
    wo = cp.zeros(1 << 16, cp.float32)
    gpu_warmup(lambda: K_["fma_peak"]((256,), (256,), (wo, np.int32(1 << 14), np.float32(0.9999))))
    for e in a.exp.split(","):
        log(f"== gpu run {a.run}: {e}")
        if e == "peak":
            exp_peak(out, a.trials)
        elif e == "verify":
            exp_verify(out, a.trials)
        elif e == "density":
            exp_density(out, a.trials, a.quick)
        elif e == "size":
            exp_size(out, a.trials, a.quick)
        elif e == "shape":
            exp_shape(out, a.trials, a.quick)
        elif e == "transfer":
            exp_transfer(out, a.trials, a.quick)
        else:
            raise SystemExit(f"unknown experiment {e}")
    log(f"== gpu run {a.run} done in {time.time() - t0:.1f} s")


if __name__ == "__main__":
    main()
