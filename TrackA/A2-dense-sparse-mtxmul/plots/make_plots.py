"""make_plots.py - figures, processed data and key numbers for Project A2.

Usage (from the project folder):
    py -3.12 plots\\make_plots.py [--data data/raw] [--plots plots] [--processed data/processed]

Reads data/raw/*.csv (written by run_all.ps1), writes
    data/processed/<experiment>_summary.csv  median / min / max of t_med and GFLOP/s across runs
    data/processed/summary.txt               key numbers: crossovers, speedups, roofline, amortization
    data/processed/correctness_flags.csv     rows whose sampled check failed (err_ratio > 1) or pin_ok = 0
    plots/*.png                              one figure per required experiment

Central value = MEDIAN over the R fresh-process runs of each process's median trial time;
error bars = min..max over runs. Needs numpy and matplotlib only.
"""
import argparse
import csv
import math
import os
from collections import defaultdict

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import matplotlib.ticker
import numpy as np

# Categorical slots in fixed order (same validated palette as Project 1).
C = ["#2a78d6", "#eb6834", "#1baf7a", "#eda100", "#e87ba4", "#008300", "#6250d6", "#e34948"]
INK, INK2, MUTED, GRID = "#0b0b0b", "#52514e", "#8a8984", "#e4e3df"
STRUCTS = ["uniform", "banded", "block", "powerlaw", "powerlaw_sorted"]
SCOL = {s: C[i] for i, s in enumerate(STRUCTS)}
SCHED_COL = {"static": C[1], "dynamic": C[3], "nnzbal": C[0]}
BCOL = {"scalar": C[1], "simd": C[0]}
EDGES = [(512 * 1024, "L2 512K"), (8 * 2**20, "L3/CCX 8M"), (32 * 2**20, "L3 total 32M")]

plt.rcParams.update({
    "figure.dpi": 100, "savefig.dpi": 200, "savefig.bbox": "tight",
    "font.size": 9, "axes.titlesize": 9.5, "axes.labelsize": 9,
    "axes.edgecolor": MUTED, "axes.labelcolor": INK2, "axes.titlecolor": INK,
    "xtick.color": INK2, "ytick.color": INK2, "text.color": INK,
    "axes.spines.top": False, "axes.spines.right": False,
    "axes.grid": True, "grid.color": GRID, "grid.linewidth": 0.6,
    "lines.linewidth": 1.6, "lines.markersize": 4.5,
    "legend.frameon": False, "legend.fontsize": 7.5, "errorbar.capsize": 2,
})

KEY = ["tag", "mode", "kernel", "structure", "M", "K", "N", "density", "threads", "tile", "sched", "blk"]
NUM = ["M", "K", "N", "density", "density_actual", "nnz", "threads", "tile", "reps", "trials", "t_med", "t_min",
       "t_max", "gflops", "gflops_deq", "gbs", "ws_bytes", "err_ratio", "pin_ok"]


# ---------------------------------------------------------------------------------------
# Data helpers
# ---------------------------------------------------------------------------------------
def load(path):
    if not os.path.exists(path):
        return []
    with open(path, newline="") as f:
        rows = []
        for r in csv.DictReader(f):
            if r.get("tag") in (None, "tag"):
                continue
            for c in NUM:
                if c in r:
                    try:
                        r[c] = float(r[c])
                    except ValueError:
                        r[c] = float("nan")
            for c in ("M", "K", "N", "threads", "tile"):
                r[c] = int(r[c])
            rows.append(r)
        return rows


class Agg:
    """Median across runs per configuration. Rates are recomputed from the median time."""

    def __init__(self, rows, name, proc):
        g = defaultdict(list)
        for r in rows:
            g[tuple(r[k] for k in KEY)].append(r)
        self.d = {}
        for k, rs in g.items():
            t = np.array([r["t_med"] for r in rs])
            med = float(np.median(t))
            r0 = rs[0]
            flops = r0["gflops"] * r0["t_med"]  # GFLOP per call (same in every run)
            fdeq = r0["gflops_deq"] * r0["t_med"]
            gbytes = r0["gbs"] * r0["t_med"]
            self.d[k] = dict(r0, t=med, tmin=float(t.min()), tmax=float(t.max()), n=len(rs),
                             gf=flops / med if med > 0 else 0, gf_lo=flops / t.max() if t.max() > 0 else 0,
                             gf_hi=flops / t.min() if t.min() > 0 else 0, gdeq=fdeq / med if med > 0 else 0,
                             gbs_med=gbytes / med if med > 0 else 0, gflop_call=flops)
        if name and self.d:
            with open(os.path.join(proc, f"{name}_summary.csv"), "w", newline="") as f:
                w = csv.writer(f)
                w.writerow(KEY + ["nnz", "density_actual", "ws_bytes", "t_median_s", "t_min_s", "t_max_s",
                                  "gflops_useful", "gflops_dense_equiv", "gbs", "n_runs"])
                for k in sorted(self.d, key=lambda x: [str(v) if isinstance(v, str) else f"{v:020.9f}" for v in x]):
                    e = self.d[k]
                    w.writerow(list(k) + [int(e["nnz"]), f'{e["density_actual"]:.6g}', int(e["ws_bytes"]),
                                          f'{e["t"]:.6e}', f'{e["tmin"]:.6e}', f'{e["tmax"]:.6e}', f'{e["gf"]:.4f}',
                                          f'{e["gdeq"]:.4f}', f'{e["gbs_med"]:.4f}', e["n"]])

    def get(self, **kw):
        out = []
        for k, e in self.d.items():
            if all(e[c] == v if not isinstance(v, (list, tuple, set)) else e[c] in v for c, v in kw.items()):
                out.append(e)
        return out

    def one(self, **kw):
        r = self.get(**kw)
        return r[0] if r else None


def save(fig, plots, name):
    fig.savefig(os.path.join(plots, name))
    plt.close(fig)
    print("wrote " + os.path.join(plots, name))


def fmt_d(d):
    return f"{d * 100:.3g}%"


def bar_err(e):
    return [[e["gf"] - e["gf_lo"]], [e["gf_hi"] - e["gf"]]]


# ---------------------------------------------------------------------------------------
# Crossover: first density where sparse time >= dense time, interpolated in log-log
# ---------------------------------------------------------------------------------------
def crossover(ds, ts, t_dense):
    ds, ts = np.asarray(ds, float), np.asarray(ts, float)
    o = np.argsort(ds)
    ds, ts = ds[o], ts[o]
    above = np.nonzero(ts >= t_dense)[0]
    if len(above) == 0:
        return None, f"sparse faster at every density tested (<= {fmt_d(ds[-1])})"
    i = above[0]
    if i == 0:
        return None, f"dense faster already at {fmt_d(ds[0])}"
    r0, r1 = math.log(ts[i - 1] / t_dense), math.log(ts[i] / t_dense)
    l0, l1 = math.log(ds[i - 1]), math.log(ds[i])
    x = math.exp(l0 + (0 - r0) * (l1 - l0) / (r1 - r0))
    return x, f"{fmt_d(x)} (between {fmt_d(ds[i - 1])} and {fmt_d(ds[i])})"


# ---------------------------------------------------------------------------------------
# Roofline ceilings from roof.csv
# ---------------------------------------------------------------------------------------
def ceilings(roof):
    c = {}
    if not roof:
        return c
    a = Agg(roof, None, None)
    for e in a.get(mode="peak"):
        c.setdefault(("peak", e["tag"]), {})[e["threads"]] = e["gf"]
    for e in a.get(mode="stream"):
        lvl = "dram" if e["structure"] == "total" else "l2"
        c.setdefault((lvl, e["kernel"]), {})[e["threads"]] = e["gbs_med"]
    return c


def ceil_at(c, key, T):
    d = c.get(key, {})
    if not d:
        return float("nan")
    if T in d:
        return d[T]
    return d[max(t for t in d if t <= T)] if any(t <= T for t in d) else float("nan")


# ---------------------------------------------------------------------------------------
def main():
    ap = argparse.ArgumentParser()
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    ap.add_argument("--data", default=os.path.join(root, "data", "raw"))
    ap.add_argument("--plots", default=os.path.join(root, "plots"))
    ap.add_argument("--processed", default=os.path.join(root, "data", "processed"))
    a = ap.parse_args()
    raw, plots, proc = a.data, a.plots, a.processed
    os.makedirs(plots, exist_ok=True)
    os.makedirs(proc, exist_ok=True)
    S = []  # summary.txt lines

    def say(s=""):
        S.append(s)

    names = ["roof", "baseline", "threads", "density", "size", "shape", "layout", "convert"]
    R = {n: load(os.path.join(raw, n + ".csv")) for n in names}
    A = {n: Agg(R[n], n, proc) for n in names}
    say(f"Project A2 summary (data: {os.path.relpath(raw, root)})")
    envp = os.path.join(raw, "env.txt")
    if os.path.exists(envp):
        for line in open(envp):
            if line.startswith(("cpu:", "date:", "measured clock", "power plan", "problem P0", "runs:", "placement")):
                say("  " + line.strip())
    say()

    # ---- correctness flags across all experiments
    flags = []
    for n in names:
        for r in R[n]:
            bad_err = r["err_ratio"] > 1 or math.isnan(r["err_ratio"]) or math.isinf(r["err_ratio"])
            if (bad_err and r["mode"] in ("bench", "convert") and r["err_ratio"] != -1) or r["pin_ok"] == 0:
                flags.append([n] + [r[k] for k in KEY] + [r["run"], r["err_ratio"], r["pin_ok"]])
    with open(os.path.join(proc, "correctness_flags.csv"), "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["file"] + KEY + ["run", "err_ratio", "pin_ok"])
        w.writerows(flags)
    nrows = sum(len(R[n]) for n in names)
    checked = [r["err_ratio"] for n in names for r in R[n] if r["mode"] == "bench" and r["err_ratio"] >= 0]
    say("[correctness]")
    say(f"  rows: {nrows}; bench rows checked against the double reference: {len(checked)}; "
        f"flagged (err_ratio>1 or pin_ok=0): {len(flags)}")
    if checked:
        say(f"  max err_ratio (error / fp32 bound gamma_K*sum|a||b|): {max(checked):.3g}")
    for b in ("scalar", "simd"):
        tp = os.path.join(raw, f"test_{b}.txt")
        if os.path.exists(tp):
            last = [l.strip() for l in open(tp) if l.strip()]
            say(f"  test_{b}.txt: {last[-1] if last else '(empty)'}")
    say()

    cl = ceilings(R["roof"])
    P0 = None
    if R["density"]:
        r0 = R["density"][0]
        P0 = (r0["M"], r0["K"], r0["N"])

    # ===================================================================================
    # 05 roofline ceilings first (used by several figures)
    # ===================================================================================
    say("[roofline ceilings, measured in this run]")
    for T in (1, 12):
        say(f"  T={T:2d}: peak simd {ceil_at(cl, ('peak', 'simd'), T):7.1f} GFLOP/s, peak scalar "
            f"{ceil_at(cl, ('peak', 'scalar'), T):6.1f} GFLOP/s, DRAM read {ceil_at(cl, ('dram', 'read'), T):5.1f} GB/s, "
            f"DRAM triad {ceil_at(cl, ('dram', 'triad'), T):5.1f} GB/s, L2 read {ceil_at(cl, ('l2', 'read'), T):6.1f} GB/s")
    if ("peak", "simd") in cl:
        say(f"  SMT (24 threads) peak simd: {ceil_at(cl, ('peak', 'simd'), 24):.1f} GFLOP/s")
    for T in (1, 12):
        pk, bw = ceil_at(cl, ("peak", "simd"), T), ceil_at(cl, ("dram", "read"), T)
        if bw == bw and bw > 0:
            say(f"  ridge point T={T}: {pk / bw:.2f} FLOP/byte (simd peak / DRAM read)")
    say()

    # ===================================================================================
    # 01 baseline: 1 thread, scalar vs simd
    # ===================================================================================
    b = A["baseline"]
    if b.d:
        items = []
        for k in ("dense_naive", "dense_ikj", "dense_tiled"):
            items.append((k, dict(kernel=k)))
        for d in sorted({e["density"] for e in b.get(kernel="csr")}):
            items.append((f"csr tile64 d={fmt_d(d)}", dict(kernel="csr", tile=64, density=d)))
            items.append((f"csr untiled d={fmt_d(d)}", dict(kernel="csr", tile=0, density=d)))
            items.append((f"csc d={fmt_d(d)}", dict(kernel="csc", density=d)))
            items.append((f"csr, B col-major d={fmt_d(d)}", dict(kernel="csr_bcol", density=d)))
        fig, ax = plt.subplots(1, 2, figsize=(10, 4.4), gridspec_kw={"width_ratios": [3, 2]})
        y = np.arange(len(items))
        say("[1. single-thread baseline, useful GFLOP/s: scalar build -> simd build (SIMD-only speedup)]")
        for j, tag in enumerate(("scalar", "simd")):
            vals, errs = [], [[], []]
            for lab, q in items:
                e = b.one(tag=tag, threads=1, **q)
                vals.append(e["gf"] if e else 0)
                er = bar_err(e) if e else [[0], [0]]
                errs[0].append(er[0][0])
                errs[1].append(er[1][0])
            ax[0].barh(y + (0.2 if j == 0 else -0.2), vals, 0.38, xerr=errs, color=BCOL[tag],
                       label=f"{tag} build", edgecolor="white", linewidth=1)
        for lab, q in items:
            es, ev = b.one(tag="scalar", threads=1, **q), b.one(tag="simd", threads=1, **q)
            if es and ev:
                say(f"  {lab:28s} {es['gf']:7.2f} -> {ev['gf']:7.2f}  ({ev['gf'] / es['gf']:.2f}x)")
        ax[0].set_yticks(y, [l for l, _ in items])
        ax[0].invert_yaxis()
        ax[0].set_xlabel("useful GFLOP/s (1 thread)")
        ax[0].set_title("Single-thread baselines (median of runs, min-max bars)")
        ax[0].legend(loc="lower right")
        pk = ceil_at(cl, ("peak", "simd"), 1)
        if pk == pk:
            ax[0].axvline(pk, color=MUTED, ls="--", lw=1)
            ax[0].text(pk, len(items) - 0.5, " simd peak", color=INK2, fontsize=7, va="bottom")
        # right: speedup simd/scalar
        sp = []
        for lab, q in items:
            es, ev = b.one(tag="scalar", threads=1, **q), b.one(tag="simd", threads=1, **q)
            sp.append(ev["gf"] / es["gf"] if es and ev and es["gf"] > 0 else 0)
        ax[1].barh(y, sp, 0.6, color=C[2], edgecolor="white")
        ax[1].axvline(1, color=INK2, lw=1)
        ax[1].axvline(8, color=MUTED, ls="--", lw=1)
        ax[1].text(8, len(items) - 0.5, " 8 lanes", color=INK2, fontsize=7, va="bottom")
        ax[1].set_yticks(y, [""] * len(items))
        ax[1].invert_yaxis()
        ax[1].set_xlabel("SIMD-only speedup (simd / scalar build, 1 thread)")
        for yy, v in zip(y, sp):
            ax[1].text(v, yy, f" {v:.1f}x", va="center", fontsize=7, color=INK2)
        save(fig, plots, "01_baseline.png")
        say()

    # ===================================================================================
    # 02 SIMD-only / MT-only / combined
    # ===================================================================================
    t = A["threads"]
    if t.d:
        cases = [("dense_tiled", dict(kernel="dense_tiled"))]
        for d in sorted({e["density"] for e in t.get(kernel="csr", structure="uniform")}):
            cases.append((f"csr uniform d={fmt_d(d)}", dict(kernel="csr", structure="uniform", density=d, sched="nnzbal")))
        Ts = sorted({e["threads"] for e in t.d.values()})
        Tmax_phys = max([x for x in Ts if x <= 12] or [1])
        fig, ax = plt.subplots(1, 2, figsize=(10, 4))
        say(f"[2. speedup over scalar 1-thread: SIMD-only (simd,1T) / MT-only (scalar,{Tmax_phys}T) / combined (simd,{Tmax_phys}T)]")
        dec = []
        for ci, (lab, q) in enumerate(cases):
            base = t.one(tag="scalar", threads=1, **q)
            if not base:
                continue
            for tag, ls in (("scalar", "--"), ("simd", "-")):
                xs, ys = [], []
                for T in Ts:
                    e = t.one(tag=tag, threads=T, **q)
                    if e:
                        xs.append(T)
                        ys.append(e["gf"] / base["gf"])
                ax[0].plot(xs, ys, ls, marker="o", color=C[ci], label=f"{lab} ({tag})")
            s1 = t.one(tag="simd", threads=1, **q)
            mt = t.one(tag="scalar", threads=Tmax_phys, **q)
            cb = t.one(tag="simd", threads=Tmax_phys, **q)
            if s1 and mt and cb:
                v = (s1["gf"] / base["gf"], mt["gf"] / base["gf"], cb["gf"] / base["gf"])
                dec.append((lab, v))
                say(f"  {lab:24s} SIMD-only {v[0]:5.2f}x  MT-only {v[1]:5.2f}x  combined {v[2]:6.2f}x  "
                    f"(product of parts {v[0] * v[1]:6.2f}x; simd 1T {s1['gf']:.1f}, simd {Tmax_phys}T {cb['gf']:.1f} GFLOP/s)")
        ax[0].set_xlabel("threads (one per physical core; 24 = SMT)")
        ax[0].set_ylabel("speedup over scalar build, 1 thread")
        ax[0].set_yscale("log")
        ax[0].set_xticks(Ts)
        ax[0].axvline(12, color=MUTED, ls=":", lw=1)
        ax[0].set_title("Thread scaling: dashed = scalar build (MT-only), solid = SIMD build")
        ax[0].legend(fontsize=6.5, ncol=1)
        if dec:
            x = np.arange(len(dec))
            for j, (nm, col) in enumerate((("SIMD-only", C[0]), (f"MT-only ({Tmax_phys}T)", C[1]),
                                           (f"SIMD+MT ({Tmax_phys}T)", C[2]))):
                vals = [v[j] for _, v in dec]
                ax[1].bar(x + (j - 1) * 0.27, vals, 0.25, color=col, label=nm, edgecolor="white")
                for xx, vv in zip(x, vals):
                    ax[1].text(xx + (j - 1) * 0.27, vv, f"{vv:.1f}", ha="center", va="bottom", fontsize=6.5, color=INK2)
            ax[1].set_xticks(x, [l for l, _ in dec], fontsize=7)
            ax[1].set_yscale("log")
            ax[1].yaxis.set_major_formatter(matplotlib.ticker.ScalarFormatter())
            ax[1].yaxis.set_minor_formatter(matplotlib.ticker.NullFormatter())
            ax[1].set_ylabel("speedup over scalar 1 thread")
            ax[1].set_title("Decomposition at the full core count")
            ax[1].legend()
        save(fig, plots, "02_speedup_decomposition.png")
        say()

        # 07 load balance
        fig, ax = plt.subplots(1, 2, figsize=(10, 3.8), sharey=True)
        say("[7. load balance: simd build, csr d=1%, GFLOP/s at 12 threads by schedule]")
        for i, st in enumerate(("powerlaw", "powerlaw_sorted")):
            for sc in ("static", "dynamic", "nnzbal"):
                es = sorted(t.get(tag="simd", kernel="csr", structure=st, sched=sc), key=lambda e: e["threads"])
                if es:
                    ax[i].errorbar([e["threads"] for e in es], [e["gf"] for e in es],
                                   yerr=[[e["gf"] - e["gf_lo"] for e in es], [e["gf_hi"] - e["gf"] for e in es]],
                                   marker="o", color=SCHED_COL[sc], label=sc)
                    e12 = [e for e in es if e["threads"] == 12]
                    if e12:
                        say(f"  {st:16s} {sc:8s} {e12[0]['gf']:7.1f} GFLOP/s")
            eu = sorted(t.get(tag="simd", kernel="csr", structure="uniform", sched="nnzbal",
                              density=0.01), key=lambda e: e["threads"])
            if eu:
                ax[i].plot([e["threads"] for e in eu], [e["gf"] for e in eu], ":", color=MUTED, label="uniform (nnzbal)")
            ax[i].set_title(f"{st}: rows {'heaviest first' if st.endswith('sorted') else 'in random order'}")
            ax[i].set_xlabel("threads")
            ax[i].legend()
        ax[0].set_ylabel("useful GFLOP/s (simd build)")
        save(fig, plots, "07_load_balance.png")
        say()

    # ===================================================================================
    # 03 density break-even
    # ===================================================================================
    dn = A["density"]
    xover = {}
    if dn.d:
        fig, axs = plt.subplots(2, 2, figsize=(11, 8), sharex=True)
        say("[3. break-even density (CSR SpMM time = dense tiled GEMM time), P0 = %s]" % (P0,))
        for ax, (tag, T) in zip(axs.flat, (("simd", 1), ("simd", 12), ("scalar", 1), ("scalar", 12))):
            ed = dn.one(tag=tag, kernel="dense_tiled", threads=T)
            if not ed:
                ax.set_visible(False)
                continue
            ax.axhline(ed["t"], color=INK, lw=1.4)
            ax.text(ax.get_xlim()[0] if False else 1.1e-3, ed["t"], f"dense tiled GEMM {ed['t'] * 1e3:.3g} ms",
                    va="bottom", fontsize=7, color=INK)
            for st in STRUCTS:
                es = sorted(dn.get(tag=tag, kernel="csr", threads=T, structure=st), key=lambda e: e["density"])
                if not es:
                    continue
                ds = [e["density_actual"] for e in es]
                ts = [e["t"] for e in es]
                ax.errorbar(ds, ts, yerr=[[e["t"] - e["tmin"] for e in es], [e["tmax"] - e["t"] for e in es]],
                            marker="o", color=SCOL[st], label=st, ms=3.5)
                x, txt = crossover(ds, ts, ed["t"])
                xover[(tag, T, st)] = (x, txt)
                say(f"  {tag:6s} T={T:2d} {st:16s} crossover {txt}")
                if x:
                    ax.plot([x], [ed["t"]], marker="X", ms=10, color=SCOL[st], mec="white", mew=1.2, zorder=5)
            ax.set_xscale("log")
            ax.set_yscale("log")
            ax.set_title(f"{tag} build, {T} thread{'s' if T > 1 else ''}  (X = crossover)")
            ax.set_ylabel("time per multiply (s)")
            ax.legend(fontsize=6.5, loc="lower right")
        for ax in axs[1]:
            ax.set_xlabel("density of A (nnz / (M*K), log)")
        fig.suptitle(f"Dense vs CSR SpMM, M=K={P0[0]}, N={P0[2]}: sparse wins below the crossover", fontsize=10)
        save(fig, plots, "03_breakeven.png")
        # rate model: d* = R_sparse(d*) / R_dense
        for tag, T in (("simd", 1), ("simd", 12)):
            ed = dn.one(tag=tag, kernel="dense_tiled", threads=T)
            es = sorted(dn.get(tag=tag, kernel="csr", threads=T, structure="uniform"), key=lambda e: e["density"])
            if ed and es:
                say(f"  rate model {tag} T={T}: dense {ed['gf']:.1f} GFLOP/s; CSR uniform useful GFLOP/s by density: " +
                    ", ".join(f"{fmt_d(e['density'])}:{e['gf']:.1f}" for e in es))
        say()

    # ===================================================================================
    # 04 working set
    # ===================================================================================
    sz = A["size"]
    if sz.d:
        fig, ax = plt.subplots(1, 2, figsize=(11, 4), sharey=False)
        say("[4. working-set sweep (simd build): useful GFLOP/s by working set (A + B + C bytes)]")
        for i, T in enumerate((1, 12)):
            series = [("csr", "uniform", C[0]), ("csr", "banded", C[1])]
            for k, st, col in series:
                es = sorted(sz.get(kernel=k, structure=st, threads=T), key=lambda e: e["ws_bytes"])
                if es:
                    ax[i].errorbar([e["ws_bytes"] for e in es], [e["gf"] for e in es],
                                   yerr=[[e["gf"] - e["gf_lo"] for e in es], [e["gf_hi"] - e["gf"] for e in es]],
                                   marker="o", color=col, label=f"CSR d=1% {st}")
                    say(f"  T={T:2d} csr {st:8s}: " + ", ".join(f"M=K={e['M']}:{e['gf']:.1f}" for e in es))
            es = sorted(sz.get(kernel="dense_tiled", threads=T), key=lambda e: e["ws_bytes"])
            if es:
                ax[i].errorbar([e["ws_bytes"] for e in es], [e["gf"] for e in es], marker="s", color=C[2],
                               label="dense tiled GEMM")
                say(f"  T={T:2d} dense tiled : " + ", ".join(f"M=K={e['M']}:{e['gf']:.1f}" for e in es))
            for x, lab in EDGES:
                ax[i].axvline(x, color=MUTED, ls="--", lw=0.8)
                ax[i].text(x, ax[i].get_ylim()[1] if False else 0, " " + lab, rotation=90, fontsize=6.5,
                           color=INK2, va="bottom", transform=ax[i].get_xaxis_transform())
            ax[i].set_xscale("log", base=2)
            ax[i].set_yscale("log")
            ax[i].set_xlabel("working set: A (as stored) + B + C, bytes")
            ax[i].set_ylabel("useful GFLOP/s")
            ax[i].set_title(f"{T} thread{'s' if T > 1 else ''}, N=256, M=K swept")
            ax[i].legend(fontsize=7)
        save(fig, plots, "04_working_set.png")
        say()

    # ===================================================================================
    # 05 roofline
    # ===================================================================================
    if cl and (dn.d or sz.d):
        fig, axs = plt.subplots(1, 2, figsize=(11, 4.6))
        say("[5. roofline points (simd build): AI_min = FLOPs / compulsory bytes (each of A, B, C moved once);"
            " AI_noreuse = B row re-read for every nonzero]")
        for ax, T in zip(axs, (1, 12)):
            pk = ceil_at(cl, ("peak", "simd"), T)
            pks = ceil_at(cl, ("peak", "scalar"), T)
            bw = ceil_at(cl, ("dram", "read"), T)
            l2 = ceil_at(cl, ("l2", "read"), T)
            ai = np.logspace(-2, 3, 200)
            ax.plot(ai, np.minimum(pk, bw * ai), color=INK, lw=1.6, label=f"DRAM read {bw:.0f} GB/s / simd peak {pk:.0f}")
            if l2 == l2:
                ax.plot(ai, np.minimum(pk, l2 * ai), color=MUTED, lw=1, ls="--", label=f"L2 read {l2:.0f} GB/s")
            if pks == pks:
                ax.axhline(pks, color=MUTED, lw=1, ls=":", label=f"scalar peak {pks:.0f}")
            pts = []
            ed = dn.one(tag="simd", kernel="dense_tiled", threads=T) if dn.d else None
            if ed:
                pts.append(("dense tiled", ed["gflop_call"] * 1e9 / ed["ws_bytes"], None, ed["gf"], C[2], "s"))
            for st, col in (("uniform", C[0]), ("banded", C[1]), ("powerlaw_sorted", C[4])):
                for e in sorted(dn.get(tag="simd", kernel="csr", threads=T, structure=st), key=lambda e: e["density"]):
                    if e["density"] not in (0.001, 0.01, 0.1, 0.5, 1.0):
                        continue
                    nnz, N, M = e["nnz"], e["N"], e["M"]
                    fl = 2 * nnz * N
                    abytes = e["ws_bytes"] - 4 * e["K"] * N - 4 * M * N
                    ai_min = fl / e["ws_bytes"]
                    ai_nr = fl / (abytes + 4 * nnz * N + 4 * M * N)
                    pts.append((f"csr {st} {fmt_d(e['density'])}", ai_min, ai_nr, e["gf"], col, "o"))
            for lab, a1, a2, g, col, mk in pts:
                if a2:
                    ax.plot([a2, a1], [g, g], color=col, lw=0.8, alpha=0.6)
                    ax.plot([a2], [g], marker=mk, mfc="white", mec=col, ms=5)
                ax.plot([a1], [g], marker=mk, color=col, ms=6, mec="white", mew=0.8)
                roof = min(pk, bw * a1)
                say(f"  T={T:2d} {lab:26s} AI_min {a1:8.2f}" + (f"  AI_noreuse {a2:5.3f}" if a2 else " " * 19) +
                    f"  achieved {g:7.1f} GFLOP/s = {100 * g / roof:5.1f}% of DRAM roof at AI_min"
                    f" (implied traffic at AI_min {g / a1:6.1f} GB/s; >100% = data served from cache)")
                if lab.startswith("csr uniform") and lab.endswith(("0.1%", "1%", "10%", "100%")):
                    ax.annotate(lab.replace("csr ", ""), (a1, g), fontsize=6, color=INK2, xytext=(4, -8),
                                textcoords="offset points")
            ax.set_xscale("log")
            ax.set_yscale("log")
            ax.set_xlabel("arithmetic intensity (FLOP/byte)")
            ax.set_ylabel("GFLOP/s")
            ax.set_title(f"Roofline, {T} thread{'s' if T > 1 else ''} (filled: AI_min; open: AI_noreuse)")
            present = {p_[0].split(" ")[1] for p_ in pts if p_[0].startswith("csr")}
            hs = [plt.Line2D([], [], marker="s", color=C[2], ls="", label="dense tiled GEMM")] + \
                 [plt.Line2D([], [], marker="o", color=c_, ls="", label=f"CSR {s_}") for s_, c_ in
                  (("uniform", C[0]), ("banded", C[1]), ("powerlaw_sorted", C[4])) if s_ in present]
            h0, l0 = ax.get_legend_handles_labels()
            ax.legend(h0 + hs, l0 + [h.get_label() for h in hs], fontsize=6.5, loc="upper center",
                      bbox_to_anchor=(0.5, -0.16), ncol=3)
        save(fig, plots, "05_roofline.png")
        say()

    # ===================================================================================
    # 06 layout / tiling knobs
    # ===================================================================================
    ly = A["layout"]
    if ly.d:
        fig, ax = plt.subplots(1, 3, figsize=(15, 4.6), gridspec_kw={"width_ratios": [1.1, 1, 1]})
        fig.subplots_adjust(wspace=0.55)
        say("[6. layout / tiling (P0)]")
        tiles = sorted({e["tile"] for e in ly.get(kernel="csr")})
        tpos = {tl: i for i, tl in enumerate(tiles)}
        ax[0].set_xticks(range(len(tiles)), ["untiled" if tl == 0 else str(tl) for tl in tiles])
        for i, (tag, T, d) in enumerate((("simd", 1, 0.01), ("simd", 12, 0.01), ("simd", 1, 0.1), ("simd", 12, 0.1),
                                          ("scalar", 1, 0.01), ("scalar", 1, 0.1))):
            es = sorted(ly.get(kernel="csr", tag=tag, threads=T, density=d), key=lambda e: e["tile"])
            if es:
                ax[0].plot([tpos[e["tile"]] for e in es], [e["gf"] for e in es], marker="o", color=C[i],
                           ls="-" if tag == "simd" else "--", label=f"{tag} {T}T d={fmt_d(d)}")
                best = max(es, key=lambda e: e["gf"])
                say(f"  csr tile sweep {tag} T={T} d={fmt_d(d)}: " + ", ".join(f"{e['tile']}:{e['gf']:.1f}" for e in es) +
                    f"  -> best tile {best['tile']}")
        ax[0].set_yscale("log")
        ax[0].set_xlabel("CSR register-tile width (columns of B/C)")
        ax[0].set_ylabel("useful GFLOP/s")
        ax[0].set_title("SpMM inner-loop tile width")
        ax[0].legend(fontsize=6.5)
        # kernels / layout
        labs, vals, cols = [], [], []
        for d in (0.01, 0.1):
            for T in (1, 12):
                for k, q, col in (("CSR, B row-major", dict(kernel="csr", tile=64), C[0]),
                                  ("CSR, B col-major", dict(kernel="csr_bcol"), C[1]),
                                  ("CSC (scatter)", dict(kernel="csc"), C[2])):
                    e = ly.one(tag="simd", threads=T, density=d, **q)
                    if e:
                        labs.append(f"{k}\n{T}T d={fmt_d(d)}")
                        vals.append(e["gf"])
                        cols.append(col)
                ref = ly.one(tag="simd", threads=T, density=d, kernel="csr", tile=64)
                for k, q in (("csr_bcol", dict(kernel="csr_bcol")), ("csc", dict(kernel="csc"))):
                    e = ly.one(tag="simd", threads=T, density=d, **q)
                    if e and ref:
                        say(f"  {k:8s} T={T:2d} d={fmt_d(d):5s}: {e['gf']:7.1f} GFLOP/s = {e['gf'] / ref['gf']:.2f}x CSR(B row-major)")
        y = np.arange(len(labs))
        ax[1].barh(y, vals, color=cols, edgecolor="white")
        ax[1].set_yticks(y, labs, fontsize=5.5)
        ax[1].invert_yaxis()
        ax[1].set_xscale("log")
        ax[1].set_xlabel("useful GFLOP/s (simd build)")
        ax[1].set_title("Sparse format / B layout")
        # dense blocking
        labs, vals, cols = [], [], []
        for T in (1, 12):
            e = ly.one(tag="simd", threads=T, kernel="dense_ikj")
            if e:
                labs.append(f"ikj (no blocking) {T}T")
                vals.append(e["gf"])
                cols.append(C[1])
            for e in sorted(ly.get(tag="simd", threads=T, kernel="dense_tiled"), key=lambda e: e["blk"]):
                labs.append(f"tiled {e['blk']} {T}T")
                vals.append(e["gf"])
                cols.append(C[0] if e["blk"] == "48:256:4096" else C[6])
            say(f"  dense T={T:2d}: " + ", ".join(f"{l.split(' ')[1] if l.startswith('tiled') else 'ikj'}:{v:.1f}"
                                                   for l, v in zip(labs, vals) if l.endswith(f" {T}T")))
        y = np.arange(len(labs))
        ax[2].barh(y, vals, color=cols, edgecolor="white")
        ax[2].set_yticks(y, labs, fontsize=6)
        ax[2].invert_yaxis()
        ax[2].set_xlabel("GFLOP/s (simd build)")
        ax[2].set_title("Dense GEMM blocking mc:kc:nc (blue = default)")
        save(fig, plots, "06_layout_tiling.png")
        say()

    # ===================================================================================
    # 08 conversion cost and amortization
    # ===================================================================================
    cv = A["convert"]
    if cv.d:
        fig, ax = plt.subplots(1, 2, figsize=(11, 4))
        say("[8. conversion cost (uniform, P0) and amortization: n* = t_convert / (t_dense - t_csr)]")
        for k, T, col, ls in (("dense_to_csr", 1, C[0], "-"), ("dense_to_csr", 12, C[0], "--"),
                              ("gen_csr", 1, C[3], "-"), ("csr_to_csc", 1, C[2], "-"), ("csr_to_dense", 1, C[4], "-")):
            es = sorted(cv.get(kernel=k, threads=T), key=lambda e: e["density"])
            if es:
                ax[0].plot([e["density"] for e in es], [e["t"] for e in es], ls, marker="o", color=col,
                           label=f"{k} ({T}T)")
        for T, ls in ((1, "-"), (12, "--")):
            ed = dn.one(tag="simd", kernel="dense_tiled", threads=T) if dn.d else None
            if ed:
                ax[0].axhline(ed["t"], color=INK, lw=1, ls=ls)
                ax[0].text(1.1e-3, ed["t"], f"one dense GEMM ({T}T)", fontsize=6.5, va="bottom")
            es = sorted(dn.get(tag="simd", kernel="csr", structure="uniform", threads=T), key=lambda e: e["density"]) if dn.d else []
            if es:
                ax[0].plot([e["density"] for e in es], [e["t"] for e in es], ls, color=MUTED, label=f"one CSR SpMM ({T}T)")
        ax[0].set_xscale("log")
        ax[0].set_yscale("log")
        ax[0].set_xlabel("density")
        ax[0].set_ylabel("time (s)")
        ax[0].set_title("Conversion vs one multiply (simd build)")
        ax[0].legend(fontsize=6.5)
        for T, col in ((1, C[0]), (12, C[1])):
            ed = dn.one(tag="simd", kernel="dense_tiled", threads=T) if dn.d else None
            if not ed:
                continue
            xs, ns = [], []
            for e in sorted(cv.get(kernel="dense_to_csr", threads=T), key=lambda e: e["density"]):
                es = dn.one(tag="simd", kernel="csr", structure="uniform", threads=T, density=e["density"])
                if not es:
                    continue
                gain = ed["t"] - es["t"]
                if gain > 0:
                    n = e["t"] / gain
                    xs.append(e["density"])
                    ns.append(n)
                    say(f"  T={T:2d} d={fmt_d(e['density']):6s} convert {e['t'] * 1e3:8.3f} ms, dense {ed['t'] * 1e3:8.3f} ms, "
                        f"csr {es['t'] * 1e3:8.3f} ms -> break-even after {n:6.2f} multiplies "
                        f"(conversion = {e['t'] / es['t']:.1f} sparse multiplies)")
                else:
                    say(f"  T={T:2d} d={fmt_d(e['density']):6s} convert {e['t'] * 1e3:8.3f} ms; CSR not faster than dense -> never amortized")
            if xs:
                ax[1].plot(xs, ns, marker="o", color=col, label=f"{T} thread{'s' if T > 1 else ''}")
        ax[1].axhline(1, color=INK2, lw=1)
        ax[1].set_xscale("log")
        ax[1].set_yscale("log")
        ax[1].yaxis.set_major_formatter(matplotlib.ticker.ScalarFormatter())
        ax[1].yaxis.set_minor_formatter(matplotlib.ticker.NullFormatter())
        ax[1].set_xlabel("density")
        ax[1].set_ylabel("multiplies with the same A to repay dense->CSR")
        ax[1].set_title("Amortization point (missing = sparse never faster)")
        ax[1].legend()
        save(fig, plots, "08_conversion.png")
        say()

    # ===================================================================================
    # 09 shape / N sweep
    # ===================================================================================
    sh = A["shape"]
    if sh.d:
        fig, ax = plt.subplots(1, 2, figsize=(11, 4))
        say("[9. shapes (simd build): useful GFLOP/s]")
        Msq = max(e["M"] for e in sh.d.values() if e["M"] == e["K"])
        for T, ls in ((1, "-"), (12, "--")):
            for k, col in (("csr", C[0]), ("dense_tiled", C[2])):
                es = sorted(sh.get(kernel=k, threads=T, M=Msq, K=Msq), key=lambda e: e["N"])
                if es:
                    ax[0].plot([e["N"] for e in es], [e["gf"] for e in es], ls, marker="o", color=col, label=f"{k} {T}T")
                    say(f"  N sweep {k:11s} T={T:2d}: " + ", ".join(f"N={e['N']}:{e['gf']:.1f}" for e in es))
                    if k == "csr":
                        ai = [2 * e["nnz"] * e["N"] / e["ws_bytes"] for e in es]
                        ax[1].plot([e["N"] for e in es], ai, marker="o", color=C[0]) if T == 1 else None
        ax[0].set_xscale("log", base=2)
        ax[0].set_yscale("log")
        ax[0].set_xlabel("N (columns of B and C)")
        ax[0].set_ylabel("useful GFLOP/s")
        ax[0].set_title(f"N sweep, M=K={Msq}, d=1%")
        ax[0].legend(fontsize=7)
        ax[1].set_xscale("log", base=2)
        ax[1].set_yscale("log")
        ax[1].set_xlabel("N")
        ax[1].set_ylabel("CSR AI_min (FLOP/byte)")
        ax[1].set_title("Arithmetic intensity of CSR SpMM grows with N")
        for e in sorted(sh.d.values(), key=lambda e: (e["M"], e["K"], e["kernel"], e["density"], e["threads"])):
            if e["M"] != e["K"]:
                say(f"  rect M={e['M']} K={e['K']} N={e['N']} {e['kernel']:11s} d={fmt_d(e['density']):5s} "
                    f"T={e['threads']:2d}: {e['gf']:7.1f} GFLOP/s useful, {e['t'] * 1e3:8.3f} ms")
        save(fig, plots, "09_shape.png")
        say()

    with open(os.path.join(proc, "summary.txt"), "w") as f:
        f.write("\n".join(S) + "\n")
    print("wrote " + os.path.join(proc, "summary.txt"))


if __name__ == "__main__":
    main()
