"""make_gpu_plots.py - figures and key numbers for the A2 optional GPU (CUDA) part.

Usage (from the project folder, after gpu\\run_gpu.ps1):
    py -3.12 plots\\make_gpu_plots.py [--data data/raw] [--plots plots] [--processed data/processed]

Reads data/raw/gpu.csv (GPU runs) and, for the CPU comparison, data/raw/density.csv and
data/raw/convert.csv from the main CPU run. Writes
    data/processed/gpu_summary.csv     median / min / max over runs per GPU configuration
    data/processed/gpu_summary.txt     key numbers: ceilings, crossovers, GPU vs CPU, PCIe cost
    plots/10_gpu_density.png  plots/11_gpu_roofline.png  plots/12_gpu_end_to_end.png
    plots/13_gpu_shape_size.png
Central value = median over fresh-process runs of each run's median trial (same as make_plots.py).
"""
import argparse
import csv
import importlib.util
import math
import os
from collections import defaultdict

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
_spec = importlib.util.spec_from_file_location("mp", os.path.join(HERE, "make_plots.py"))
mp = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(mp)  # style (rcParams, palette) + Agg / crossover / fmt_d helpers
plt = mp.plt
C, INK2, MUTED = mp.C, mp.INK2, mp.MUTED

KCOL = {"csr_warp": C[0], "csr_scalar": C[2], "cusparse": C[6], "csr_rowthread": C[7],
        "gemm_tiled": C[1], "cublas": C[3], "gemm_naive": C[4]}
KLAB = {"csr_warp": "CSR warp-per-row (ours)", "csr_scalar": "CSR thread-per-element (ours)",
        "cusparse": "cuSPARSE SpMM (reference)", "csr_rowthread": "CSR thread-per-row (naive port)",
        "gemm_tiled": "dense tiled GEMM (ours)", "cublas": "cuBLAS SGEMM (reference)",
        "gemm_naive": "dense naive GEMM (ours)"}
SPARSE = ["csr_rowthread", "csr_scalar", "csr_warp", "cusparse"]
DENSEK = ["gemm_naive", "gemm_tiled", "cublas"]
CPUCOL = "#8a8984"
L2_BYTES = 3 * 2**20
P0 = (4096, 4096, 256)


def load_gpu(path):
    rows = []
    if not os.path.exists(path):
        return rows
    with open(path, newline="") as f:
        for r in csv.DictReader(f):
            if r.get("tag") in (None, "tag"):
                continue
            for c in ("density", "density_actual", "nnz", "reps", "trials", "t_med", "t_min", "t_max", "gflops",
                      "gflops_deq", "gbs", "ws_bytes", "err_ratio"):
                r[c] = float(r[c])
            for c in ("M", "K", "N"):
                r[c] = int(r[c])
            r.update(mode=r["exp"], threads=0, tile=-1, sched="-", blk="-")
            rows.append(r)
    return rows


def best_by_density(rows, kernels):
    """{density: (t, kernel)} taking the fastest of `kernels` at each density."""
    out = {}
    for e in rows:
        if e["kernel"] in kernels:
            d = e["density"]
            if d not in out or e["t"] < out[d][0]:
                out[d] = (e["t"], e["kernel"])
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--data", default="data/raw")
    ap.add_argument("--plots", default="plots")
    ap.add_argument("--processed", default="data/processed")
    a = ap.parse_args()
    os.makedirs(a.plots, exist_ok=True)
    os.makedirs(a.processed, exist_ok=True)
    raw = load_gpu(os.path.join(a.data, "gpu.csv"))
    if not raw:
        raise SystemExit("no data/raw/gpu.csv - run gpu\\run_gpu.ps1 first")
    lines = []

    def say(s=""):
        print(s)
        lines.append(s)

    G = mp.Agg(raw, "gpu", a.processed)
    cpu_dn = mp.Agg(mp.load(os.path.join(a.data, "density.csv")), None, a.processed)
    cpu_cv = mp.Agg(mp.load(os.path.join(a.data, "convert.csv")), None, a.processed)
    nruns = len({r["run"] for r in raw})
    say(f"A2 GPU part - key numbers (median over {nruns} fresh-process run(s); see gpu_summary.csv)")
    env = os.path.join(a.data, "gpu_env.txt")
    if os.path.exists(env):
        for l in open(env, encoding="utf-8", errors="replace"):
            if l.startswith(("gpu:", "cuda driver:", "state before", "gpu utilization", "wall time")):
                say("  " + l.rstrip())

    # ---- 1. ceilings ------------------------------------------------------------------
    # Ceilings = BEST run (a ceiling is what the hardware can reach; slower runs were disturbed
    # by display / power-management activity). The median over runs is printed alongside.
    pk = {e["kernel"]: e for e in G.get(mode="peak")}
    best = defaultdict(float)
    for r in raw:
        if r["exp"] == "peak":
            best[r["kernel"]] = max(best[r["kernel"]], r["gflops"] if r["kernel"] == "fma_peak" else r["gbs"])
    peak = best.get("fma_peak", float("nan"))
    bw = best.get("bw_read", float("nan"))
    say()
    say("[1. GPU roofline ceilings: best run (median over runs in brackets)]")
    if "fma_peak" in pk:
        say(f"  FP32 FMA peak {peak:9.1f} GFLOP/s  [{pk['fma_peak']['gf']:.1f}]")
    for k in ("bw_read", "bw_copy", "h2d_pinned", "d2h_pinned"):
        if k in pk:
            say(f"  {k:10s} {best[k]:9.1f} GB/s  [{pk[k]['gbs_med']:.1f}]")
    say(f"  ridge point {peak / bw:.1f} FLOP/byte (FMA peak / DRAM read)")

    # ---- 2. correctness ---------------------------------------------------------------
    chk = [r for r in raw if r["err_ratio"] >= 0]
    bad = [r for r in chk if not (r["err_ratio"] <= 1)]
    say()
    say("[2. correctness: err_ratio = max |C - C_fp64| / (gamma_K * |A||B|), <= 1 is correct]")
    ver = [r for r in raw if r["exp"] == "verify"]
    say(f"  verify cases: {len(ver)} (odd sizes, N=1..300, all structures, d=0..1, every kernel)")
    say(f"  checked rows: {len(chk)}, max err_ratio {max((r['err_ratio'] for r in chk), default=float('nan')):.4g},"
        f" failures: {len(bad)}")
    for r in bad[:10]:
        say(f"    FAIL {r['exp']} {r['kernel']} {r['structure']} M={r['M']} N={r['N']} d={r['density']} "
            f"err={r['err_ratio']}")

    # ---- 3. kernels at P0, d = 1% ------------------------------------------------------
    dn = G.get(mode="density")
    say()
    say(f"[3. kernels at M=K={P0[0]}, N={P0[2]}, uniform, d=1% (GFLOP/s = useful FLOPs; dense = 2MKN)]")
    at = {e["kernel"]: e for e in dn if e["structure"] == "uniform" and e["density"] == 0.01}
    for k in SPARSE + DENSEK:
        if k in at:
            say(f"  {k:14s} {at[k]['t'] * 1e3:9.3f} ms  {at[k]['gf']:9.1f} GFLOP/s  ({at[k]['gdeq']:9.1f} dense-equiv)")
    if "gemm_tiled" in at and "cublas" in at:
        say(f"  our tiled GEMM = {at['cublas']['t'] / at['gemm_tiled']['t'] * 100:.0f}% of cuBLAS speed;"
            f" naive = {at['cublas']['t'] / at['gemm_naive']['t'] * 100:.0f}%")
    if "csr_warp" in at and "cusparse" in at:
        say(f"  our CSR warp kernel = {at['cusparse']['t'] / at['csr_warp']['t'] * 100:.0f}% of cuSPARSE speed")
    t_gd = at["gemm_tiled"]["t"] if "gemm_tiled" in at else None
    t_cb = at["cublas"]["t"] if "cublas" in at else None

    # ---- 4. density sweep: crossovers -------------------------------------------------
    structs = [s for s in mp.STRUCTS if any(e["structure"] == s for e in dn)]
    fig, axs = plt.subplots(2, 3, figsize=(12, 7.2))
    axs = axs.ravel()
    say()
    say(f"[4. break-even density on the GPU vs the CPU (12 threads, simd), M=K={P0[0]}, N={P0[2]}]")
    say("  ours = faster of our CSR kernels vs our tiled GEMM; library = cuSPARSE vs cuBLAS")
    xo = {}
    cpu_dense = cpu_dn.one(tag="simd", kernel="dense_tiled", threads=12)
    for i, st in enumerate(structs):
        ax = axs[i]
        rows = [e for e in dn if e["structure"] == st]
        for k in SPARSE:
            es = sorted([e for e in rows if e["kernel"] == k], key=lambda e: e["density"])
            if es:
                ax.errorbar([e["density"] for e in es], [e["t"] * 1e3 for e in es],
                            yerr=[[(e["t"] - e["tmin"]) * 1e3 for e in es], [(e["tmax"] - e["t"]) * 1e3 for e in es]],
                            color=KCOL[k], marker="o", ls=":" if k == "csr_rowthread" else "-",
                            label=KLAB[k] if i == 0 else None)
        for k, t in (("gemm_tiled", t_gd), ("cublas", t_cb)):
            if t:
                ax.axhline(t * 1e3, color=KCOL[k], ls="--", lw=1.2, label=KLAB[k] if i == 0 else None)
        cs = sorted(cpu_dn.get(tag="simd", kernel="csr", threads=12, structure=st), key=lambda e: e["density"])
        if cs:
            ax.plot([e["density"] for e in cs], [e["t"] * 1e3 for e in cs], color=CPUCOL, lw=1.1, ls="-",
                    marker=".", label="CPU CSR, 12 threads" if i == 0 else None)
        if cpu_dense:
            ax.axhline(cpu_dense["t"] * 1e3, color=CPUCOL, ls="--", lw=1.0,
                       label="CPU tiled GEMM, 12 threads" if i == 0 else None)
        own = best_by_density(rows, ["csr_scalar", "csr_warp"])
        lib = best_by_density(rows, ["cusparse"])
        res = {}
        for name, b, td in (("ours", own, t_gd), ("library", lib, t_cb)):
            if b and td:
                ds = sorted(b)
                x, txt = mp.crossover(ds, [b[d][0] for d in ds], td)
                res[name] = (x, txt)
                if x:
                    ax.plot([x], [td * 1e3], marker="X", ms=9, color=KCOL["gemm_tiled" if name == "ours" else "cublas"],
                            mec="white", zorder=5)
        if cs and cpu_dense:
            x, txt = mp.crossover([e["density"] for e in cs], [e["t"] for e in cs], cpu_dense["t"])
            res["cpu"] = (x, txt)
        xo[st] = res
        for name in ("ours", "library", "cpu"):
            if name in res:
                say(f"  {st:16s} {('GPU ' + name) if name != 'cpu' else 'CPU T=12':12s} crossover {res[name][1]}")
        ax.set_xscale("log")
        ax.set_yscale("log")
        ax.set_title(st)
        ax.set_xlabel("density")
        ax.set_ylabel("time per multiply (ms)")
    ax = axs[5]
    names = [("ours", "GPU: ours", C[0]), ("library", "GPU: cuSPARSE vs cuBLAS", C[6]), ("cpu", "CPU, 12 threads", CPUCOL)]
    w = 0.26
    for j, (n, lab, col) in enumerate(names):
        vals = [xo[s].get(n, (None,))[0] for s in structs]
        ax.bar(np.arange(len(structs)) + (j - 1) * w, [v * 100 if v else 0 for v in vals], w, color=col, label=lab)
    ax.set_xticks(np.arange(len(structs)))
    ax.set_xticklabels([s.replace("_", "\n") for s in structs], fontsize=7.5)
    ax.set_ylabel("break-even density (%)")
    ax.set_title("break-even density (0 = no crossover in range)")
    ax.legend(loc="upper left")
    for j in range(len(structs), 5):
        axs[j].axis("off")
    fig.legend(*axs[0].get_legend_handles_labels(), loc="lower center", ncol=4, bbox_to_anchor=(0.5, -0.04))
    fig.suptitle(f"GPU (RTX 3060 Ti): dense vs CSR SpMM, M=K={P0[0]}, N={P0[2]}; X = crossover; grey = CPU", fontsize=10)
    fig.tight_layout(rect=(0, 0.04, 1, 1))
    mp.save(fig, a.plots, "10_gpu_density.png")

    # ---- 5. roofline ------------------------------------------------------------------
    fig, ax = plt.subplots(figsize=(7.2, 4.8))
    ai = np.logspace(-2, 3, 200)
    ax.plot(ai, np.minimum(peak, ai * bw), color=INK2, lw=1.4)
    ax.text(ai[-1], peak * 1.08, f"FP32 peak {peak / 1000:.1f} TFLOP/s", ha="right", fontsize=7.5, color=INK2)
    ax.text(0.012, 0.012 * bw * 1.4, f"DRAM {bw:.0f} GB/s", fontsize=7.5, color=INK2, rotation=0)
    say()
    say("[5. roofline points (AI_min = FLOPs / compulsory bytes, A + B + C each moved once)]")
    for k in ["csr_scalar", "csr_warp", "cusparse"]:
        es = sorted([e for e in dn if e["kernel"] == k and e["structure"] == "uniform"], key=lambda e: e["density"])
        if not es:
            continue
        x = [e["gflop_call"] * 1e9 / e["ws_bytes"] for e in es]
        y = [e["gf"] for e in es]
        ax.plot(x, y, color=KCOL[k], marker="o", lw=0.8, label=KLAB[k] + " (uniform, d sweep)")
        for e, xx, yy in zip(es, x, y):
            if e["density"] in (0.001, 0.01, 0.1, 1.0):
                ax.annotate(mp.fmt_d(e["density"]), (xx, yy), textcoords="offset points", xytext=(4, -9),
                            fontsize=6.5, color=KCOL[k])
                if k == "csr_warp":
                    say(f"  {k:12s} d={mp.fmt_d(e['density']):6s} AI {xx:7.2f}  {yy:8.1f} GFLOP/s  "
                        f"= {yy / min(peak, xx * bw) * 100:5.1f}% of roof")
    for k in DENSEK:
        if k in at:
            e = at[k]
            xx = 2.0 * P0[0] * P0[1] * P0[2] / e["ws_bytes"]
            ax.plot([xx], [e["gdeq"]], marker="s", ms=7, color=KCOL[k], ls="none", label=KLAB[k])
            say(f"  {k:12s} dense      AI {xx:7.2f}  {e['gdeq']:8.1f} GFLOP/s  = {e['gdeq'] / min(peak, xx * bw) * 100:5.1f}% of roof")
    ax.set_xscale("log")
    ax.set_yscale("log")
    ax.set_xlabel("arithmetic intensity (FLOP / byte, compulsory traffic)")
    ax.set_ylabel("GFLOP/s (useful)")
    ax.set_title(f"GPU roofline, M=K={P0[0]}, N={P0[2]}")
    ax.legend(loc="lower right", fontsize=7)
    mp.save(fig, a.plots, "11_gpu_roofline.png")

    # ---- 6. end to end incl. PCIe vs CPU -----------------------------------------------
    tr = G.get(mode="transfer")
    trk = defaultdict(dict)
    for e in tr:
        trk[e["kernel"]][e["density"]] = e["t"]
    t_B = next(iter(trk["h2d_B"].values()), None)
    t_C = next(iter(trk["d2h_C"].values()), None)
    uni = [e for e in dn if e["structure"] == "uniform"]
    own = best_by_density(uni, ["csr_scalar", "csr_warp"])
    cpu_csr = {e["density"]: e["t"] for e in cpu_dn.get(tag="simd", kernel="csr", threads=12, structure="uniform")}
    ds = sorted(d for d in own if d in trk["h2d_csr"])
    say()
    say("[6. GPU vs CPU (12 threads), uniform, M=K=4096, N=256; 'e2e' adds PCIe: A + B to GPU, C back]")
    fig, axs = plt.subplots(1, 2, figsize=(11, 4.4))
    if ds and t_B and t_C and t_gd:
        g_sp = np.array([own[d][0] for d in ds])
        g_e2e_sp = g_sp + np.array([trk["h2d_csr"][d] for d in ds]) + t_B + t_C
        g_e2e_dn = np.array([t_gd + trk["h2d_dense"][d] for d in ds]) + t_B + t_C
        g_best = np.minimum(g_sp, t_gd)
        g_e2e = np.minimum(g_e2e_sp, g_e2e_dn)
        ax = axs[0]
        ax.plot(ds, g_sp * 1e3, color=C[0], marker="o", label="GPU CSR kernel only (ours, best)")
        ax.axhline(t_gd * 1e3, color=C[1], ls="--", lw=1.2, label="GPU tiled GEMM kernel only")
        ax.plot(ds, g_e2e_sp * 1e3, color=C[0], ls=":", marker="o", mfc="white", label="GPU CSR + PCIe")
        ax.plot(ds, g_e2e_dn * 1e3, color=C[1], ls=":", marker="s", mfc="white", label="GPU dense + PCIe")
        cd = [d for d in ds if d in cpu_csr]
        ax.plot(cd, [cpu_csr[d] * 1e3 for d in cd], color=CPUCOL, marker=".", label="CPU CSR, 12 threads")
        if cpu_dense:
            ax.axhline(cpu_dense["t"] * 1e3, color=CPUCOL, ls="--", lw=1.0, label="CPU tiled GEMM, 12 threads")
        ax.set_xscale("log")
        ax.set_yscale("log")
        ax.set_xlabel("density")
        ax.set_ylabel("time (ms)")
        ax.set_title("one multiply: kernel only vs including PCIe transfers")
        ax.legend(fontsize=7)
        ax = axs[1]
        cpu_best = np.array([min(cpu_csr.get(d, np.inf), cpu_dense["t"] if cpu_dense else np.inf) for d in ds])
        ax.plot(ds, cpu_best / g_best, color=C[0], marker="o", label="kernel only (A, B already on GPU)")
        ax.plot(ds, cpu_best / g_e2e, color=C[0], ls=":", marker="o", mfc="white", label="including PCIe transfers")
        ax.axhline(1, color=MUTED, lw=1)
        ax.set_xscale("log")
        ax.set_yscale("log")
        ax.set_xlabel("density")
        ax.set_ylabel("speedup of GPU over CPU (best format on each)")
        ax.set_title("GPU speedup over 12-thread CPU")
        ax.legend(fontsize=7)
        for d, gb, ge, cb in zip(ds, g_best, g_e2e, cpu_best):
            if d in (0.001, 0.01, 0.1, 0.5, 1.0):
                say(f"  d={mp.fmt_d(d):6s} CPU best {cb * 1e3:8.3f} ms | GPU kernel {gb * 1e3:8.3f} ms ({cb / gb:6.1f}x)"
                    f" | GPU e2e {ge * 1e3:8.3f} ms ({cb / ge:6.2f}x)")
        say(f"  PCIe share of GPU e2e time at d=1%: "
            f"{(1 - g_best[ds.index(0.01)] / g_e2e[ds.index(0.01)]) * 100:.0f}%" if 0.01 in ds else "")
        # how many multiplies with A resident before shipping A pays off vs CPU
        if 0.01 in ds and 0.01 in cpu_csr:
            i = ds.index(0.01)
            once = trk["h2d_csr"][0.01]
            per_g = g_sp[i] + t_B + t_C
            per_c = cpu_csr[0.01]
            if per_c > per_g:
                say(f"  d=1%: A (CSR) shipped once ({once * 1e3:.3f} ms), then each new B costs GPU {per_g * 1e3:.3f} ms "
                    f"vs CPU {per_c * 1e3:.3f} ms -> GPU ahead after {math.ceil(once / (per_c - per_g))} multiplies")
            else:
                say(f"  d=1%: per-multiply GPU cost with B/C transfers ({per_g * 1e3:.3f} ms) >= CPU ({per_c * 1e3:.3f} ms):"
                    f" the GPU only wins if B and C also stay on the GPU")
    fig.tight_layout()
    mp.save(fig, a.plots, "12_gpu_end_to_end.png")

    # transfer / conversion numbers
    say()
    say("[7. PCIe and conversion (uniform, M=K=4096)]")
    for d in (0.001, 0.01, 0.1, 0.5, 1.0):
        if d in trk["h2d_csr"]:
            cpuconv = cpu_cv.one(tag="simd", kernel="dense_to_csr", threads=12, density=d)
            say(f"  d={mp.fmt_d(d):6s} H2D CSR {trk['h2d_csr'][d] * 1e3:7.3f} ms  H2D dense {trk['h2d_dense'][d] * 1e3:7.3f} ms"
                f"  GPU dense->CSR {trk['convert_gpu'][d] * 1e3:7.3f} ms"
                + (f"  (CPU 12T {cpuconv['t'] * 1e3:7.3f} ms)" if cpuconv else ""))
    hd = sorted(trk["h2d_csr"])
    if hd:
        x, txt = mp.crossover(hd, [trk["h2d_csr"][d] for d in hd], np.median(list(trk["h2d_dense"].values())))
        say(f"  CSR transfer = dense transfer at density {txt} (8 bytes per nonzero vs 4 per entry -> ~50% expected)")

    # ---- 8. shape and size ------------------------------------------------------------
    fig, axs = plt.subplots(1, 2, figsize=(11, 4.2))
    sh = G.get(mode="shape")
    ax = axs[0]
    say()
    say("[8. N sweep (d=1%, M=K=4096): GFLOP/s useful]")
    for k in ["csr_scalar", "csr_warp", "cusparse", "gemm_tiled", "cublas"]:
        es = sorted([e for e in sh if e["kernel"] == k], key=lambda e: e["N"])
        if es:
            ax.plot([e["N"] for e in es], [e["gf"] for e in es], color=KCOL[k], marker="o", label=KLAB[k],
                    ls="--" if k in DENSEK else "-")
            say(f"  {k:12s} " + "  ".join(f"N={e['N']}: {e['gf']:.0f}" for e in es))
    ax.set_xscale("log", base=2)
    ax.set_yscale("log")
    ax.set_xlabel("N (columns of B and C)")
    ax.set_ylabel("GFLOP/s (useful; dense = 2MKN)")
    ax.set_title("N sweep: warp-per-row needs N >= 32 to fill a warp")
    ax.legend(fontsize=7)
    sz = G.get(mode="size")
    ax = axs[1]
    say()
    say("[9. working-set sweep (d=1%, N=256, uniform): GFLOP/s useful vs working set]")
    for k in ["csr_warp", "cusparse", "gemm_tiled", "cublas"]:
        es = sorted([e for e in sz if e["kernel"] == k], key=lambda e: e["ws_bytes"])
        if es:
            ax.plot([e["ws_bytes"] for e in es], [e["gf"] for e in es], color=KCOL[k], marker="o", label=KLAB[k],
                    ls="--" if k in DENSEK else "-")
            say(f"  {k:12s} " + "  ".join(f"M={e['M']}({e['ws_bytes'] / 2**20:.1f}MB): {e['gf']:.0f}" for e in es))
    ax.axvline(L2_BYTES, color=MUTED, ls=":", lw=1)
    ax.text(L2_BYTES * 1.1, 0.03, "L2 3 MB", fontsize=7, color=MUTED, transform=ax.get_xaxis_transform())
    ax.set_xscale("log", base=2)
    ax.set_yscale("log")
    ax.set_xlabel("working set (bytes: A + B + C)")
    ax.set_ylabel("GFLOP/s (useful)")
    ax.set_title("working-set sweep: small problems cannot fill 38 SMs")
    ax.legend(fontsize=7)
    fig.tight_layout()
    mp.save(fig, a.plots, "13_gpu_shape_size.png")

    with open(os.path.join(a.processed, "gpu_summary.txt"), "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")
    print("wrote " + os.path.join(a.processed, "gpu_summary.txt"))


if __name__ == "__main__":
    main()
