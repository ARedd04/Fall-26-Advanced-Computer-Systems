"""vec_summary.py - static FP instruction mix per kernel function, from the disassembly.

Usage: py -3.12 tools\\vec_summary.py --objdump C:\\msys64\\ucrt64\\bin\\objdump.exe
           --out reports\\vector_summary.csv bin\\spmm_scalar.exe bin\\spmm_simd.exe

Counts only floating-point ARITHMETIC (add/sub/mul/fma/max/min/div), split into packed
256-bit (ymm), packed 128-bit (xmm, *ps/*pd) and scalar (*ss/*sd), because moves and
scalar FP code both use xmm registers and say nothing about SIMD. Functions are matched
by (demangled) name prefix, so inlined helpers count towards their caller.

Exit code 1 if the scalar build has any packed FP arithmetic in a kernel function, or the
simd build has no 256-bit FMA in gemm_tiled / spmm_csr (the two intrinsic kernels).
"""
import argparse
import csv
import re
import subprocess
import sys

KERNELS = ["gemm_naive", "gemm_ikj", "gemm_tiled", "spmm_csr_bcol", "spmm_csr", "spmm_csc",
           "dense_to_csr", "peak_flops_kernel", "stream_read", "stream_triad"]
# non-inlined static helpers, attributed to the kernel that calls them
HELPERS = {"micro": "gemm_tiled", "pack_A": "gemm_tiled", "pack_B_sliver": "gemm_tiled",
           "csr_rows": "spmm_csr", "row_tile": "spmm_csr", "row_tiled": "spmm_csr", "row_tail": "spmm_csr"}
ARITH = re.compile(r"^v?(add|sub|mul|div|max|min|fmadd\d*|fnmadd\d*|fmsub\d*|fnmsub\d*)(ps|pd|ss|sd)$")


def kernel_of(func):
    # match the longest kernel name that the function name starts with (spmm_csr_bcol vs spmm_csr)
    base = func.split("(")[0].strip()
    if base.startswith("void "):  # template helpers are printed with their return type
        base = base[5:]
    base = base.split("<")[0]
    if base in HELPERS:
        return HELPERS[base]
    best = None
    for k in KERNELS:
        if base == k or base.startswith(k + "."):  # GCC clones: gemm_tiled._omp_fn.0
            if best is None or len(k) > len(best):
                best = k
    return best


def analyse(objdump, exe):
    out = subprocess.run([objdump, "-d", "-C", "--no-show-raw-insn", "-M", "intel", exe],
                         capture_output=True, text=True, check=True).stdout
    counts = {}
    cur = None
    for line in out.splitlines():
        m = re.match(r"^[0-9a-f]+ <(.+)>:$", line)
        if m:
            cur = kernel_of(m.group(1))
            continue
        if cur is None or "\t" not in line:
            continue
        parts = line.split("\t")
        ins = parts[-1].strip().split()
        if not ins:
            continue
        mnem, ops = ins[0], " ".join(ins[1:])
        a = ARITH.match(mnem)
        if not a:
            continue
        c = counts.setdefault(cur, {"packed256": 0, "packed128": 0, "scalar": 0, "fma": 0})
        if a.group(2) in ("ss", "sd"):
            c["scalar"] += 1
        elif "ymm" in ops:
            c["packed256"] += 1
        else:
            c["packed128"] += 1
        if "fma" in a.group(1) or "fnma" in a.group(1) or "fms" in a.group(1):
            c["fma"] += 1
    return counts


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--objdump", default="objdump")
    ap.add_argument("--out", required=True)
    ap.add_argument("exes", nargs="+")
    a = ap.parse_args()
    ok = True
    rows = []
    for exe in a.exes:
        build = "scalar" if "scalar" in exe else "simd"
        counts = analyse(a.objdump, exe)
        for k in KERNELS:
            c = counts.get(k, {"packed256": 0, "packed128": 0, "scalar": 0, "fma": 0})
            rows.append([build, k, c["packed256"], c["packed128"], c["scalar"], c["fma"]])
            if build == "scalar" and c["packed256"] + c["packed128"] > 0:
                print(f"FAIL: scalar build has packed FP arithmetic in {k}: {c}")
                ok = False
            if build == "simd" and k in ("gemm_tiled", "spmm_csr") and c["fma"] == 0:
                print(f"FAIL: simd build has no FMA in {k}: {c}")
                ok = False
    with open(a.out, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["build", "kernel", "packed256", "packed128", "scalar", "fma"])
        w.writerows(rows)
    for r in rows:
        print("{:7s} {:18s} ymm={:4d} xmm-packed={:4d} scalar={:4d} fma={:4d}".format(*r))
    print("vectorization check:", "OK" if ok else "FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
