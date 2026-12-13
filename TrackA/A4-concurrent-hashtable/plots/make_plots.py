"""make_plots.py - figures, processed data and key numbers for Project A4

Usage (from the A4 folder):
    py -3.12 plots\\make_plots.py [--data data/raw] [--out-plots plots] [--out-proc data/processed]

Reads data/raw/*.csv (whatever exists; missing experiments are skipped), writes
    data/processed/*_summary.csv   median / min / max / n across the repeated runs
    data/processed/fits.csv        Amdahl serial fraction + USL (sigma, kappa) per curve
    data/processed/summary.txt     the key numbers quoted in REPORT.md
    plots/*.png                    one figure per experiment

Central value = MEDIAN over runs (fresh processes); error bars = min..max over runs.
Each run's own value is already the median of its trials. Needs numpy + matplotlib.
"""
import argparse
import csv
import os
from collections import defaultdict

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np

# Validated categorical palette (same as Project 1), fixed order; colour follows the entity.
C = ["#2a78d6", "#eb6834", "#1baf7a", "#eda100", "#e87ba4", "#008300", "#6250d6", "#e34948"]
INK, INK2, MUTED, GRID = "#0b0b0b", "#52514e", "#8a8984", "#e4e3df"
MARK = ["o", "s", "^", "D", "v", "P", "X", "*"]  # secondary encoding: identity never colour-only
STRATS = ["coarse", "striped", "rw"]
SLABEL = {"coarse": "coarse (1 global lock)", "striped": "striped (1024 locks)", "rw": "striped RW (1024 SRW shared/excl)"}
SCOL = {s: C[i] for i, s in enumerate(STRATS)}
SMARK = {s: MARK[i] for i, s in enumerate(STRATS)}
PHYS = 12  # physical cores; more threads = SMT

plt.rcParams.update({
    "figure.dpi": 100, "savefig.dpi": 170, "savefig.bbox": "tight",
    "font.size": 9, "axes.titlesize": 9.5, "axes.labelsize": 9,
    "axes.edgecolor": MUTED, "axes.labelcolor": INK2, "axes.titlecolor": INK,
    "xtick.color": INK2, "ytick.color": INK2, "text.color": INK,
    "axes.spines.top": False, "axes.spines.right": False,
    "axes.grid": True, "grid.color": GRID, "grid.linewidth": 0.6,
    "lines.linewidth": 1.6, "lines.markersize": 5,
    "legend.frameon": False, "legend.fontsize": 7.5, "errorbar.capsize": 2,
})

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SUMMARY = []


def say(s=""):
    SUMMARY.append(s)


# ---------------------------------------------------------------------------
# Data helpers
# ---------------------------------------------------------------------------
def num(v):
    try:
        f = float(v)
        return int(f) if f.is_integer() and "." not in v and "e" not in v.lower() else f
    except (TypeError, ValueError):
        return v


def load(name):
    p = os.path.join(ARGS.data, name)
    if not os.path.exists(p):
        return None
    with open(p, newline="") as f:
        rows = [{k: num(v) for k, v in r.items()} for r in csv.DictReader(f)]
    return [r for r in rows if r.get("exp") not in (None, "exp")]


def agg(rows, keys, vals, out_name=None):
    """{key_tuple: {val: (median, min, max, n)}} across runs; optionally saved to data/processed."""
    g = defaultdict(lambda: defaultdict(list))
    for r in rows:
        k = tuple(r[c] for c in keys)
        for v in vals:
            g[k][v].append(float(r[v]))
    out = {k: {v: (float(np.median(x)), min(x), max(x), len(x)) for v, x in d.items()} for k, d in g.items()}
    if out_name:
        with open(os.path.join(ARGS.proc, out_name), "w", newline="") as f:
            w = csv.writer(f)
            w.writerow(list(keys) + [f"{v}_{s}" for v in vals for s in ("median", "min", "max")] + ["n_runs"])
            for k in sorted(out, key=lambda t: [(0, x, "") if isinstance(x, (int, float)) else (1, 0, str(x)) for x in t]):
                w.writerow(list(k) + [f"{out[k][v][i]:.6g}" for v in vals for i in range(3)] + [out[k][vals[0]][3]])
    return out


def series(s, match, xi, val="mops"):
    """Points of summary s whose key matches {index: value}: sorted x, median, err-low, err-high."""
    pts = sorted((k[xi], d[val]) for k, d in s.items() if all(k[i] == v for i, v in match.items()))
    if not pts:
        return [], [], [], []
    x = [p[0] for p in pts]
    m = np.array([p[1][0] for p in pts])
    lo = m - np.array([p[1][1] for p in pts])
    hi = np.array([p[1][2] for p in pts]) - m
    return x, m, lo, hi


def get(s, key, val="mops"):
    d = s.get(tuple(key))
    return d[val][0] if d else float("nan")


def save(fig, name):
    fig.savefig(os.path.join(ARGS.plots, name))
    plt.close(fig)
    print("wrote plots/" + name)


def thread_axis(ax, ts):
    """Evenly spaced categorical thread positions; SMT region shaded."""
    ax.set_xticks(range(len(ts)))
    ax.set_xticklabels([str(t) for t in ts])
    smt = [i for i, t in enumerate(ts) if t > PHYS]
    if smt:
        ax.axvspan(smt[0] - 0.5, len(ts) - 0.5, color=GRID, alpha=0.5, lw=0)
        ax.text(smt[0] - 0.4, ax.get_ylim()[1], "SMT", va="top", fontsize=7, color=INK2)
    ax.set_xlabel("threads")


def eline(ax, xs, m, lo, hi, color, label, marker="o", **kw):
    ax.errorbar(xs, m, yerr=[lo, hi], color=color, label=label, marker=marker, **kw)


def check_rows(rows, name):
    bad = [r for r in rows if not str(r.get("check", "ok")).startswith("ok") or "unpinned" in str(r.get("check", ""))]
    if bad:
        say(f"  {name}: {len(bad)} rows with a failed check, e.g. {bad[0].get('check')}")
    return len(bad)


# ---------------------------------------------------------------------------
# Scaling-law fits
# ---------------------------------------------------------------------------
def fit_amdahl(t, s):
    """Least-squares serial fraction f in S(T) = 1 / (f + (1 - f) / T), f in [0, 1]."""
    t, s = np.asarray(t, float), np.asarray(s, float)
    fs = np.linspace(0, 1, 10001)
    err = [np.sum((s - 1 / (f + (1 - f) / t)) ** 2) for f in fs]
    i = int(np.argmin(err))
    pred = 1 / (fs[i] + (1 - fs[i]) / t)
    r2 = 1 - np.sum((s - pred) ** 2) / max(np.sum((s - s.mean()) ** 2), 1e-12)
    return float(fs[i]), float(r2)


def fit_usl(t, s):
    """Universal Scalability Law S(T) = T / (1 + sigma (T-1) + kappa T (T-1)).
    T/S - 1 = sigma (T-1) + kappa T(T-1): linear least squares, both >= 0."""
    t, s = np.asarray(t, float), np.asarray(s, float)
    y = t / s - 1
    A = np.column_stack([t - 1, t * (t - 1)])
    best = None
    for mask in ([1, 1], [1, 0], [0, 1]):  # non-negative least squares by enumeration
        cols = [i for i in range(2) if mask[i]]
        coef = np.zeros(2)
        sol, *_ = np.linalg.lstsq(A[:, cols], y, rcond=None)
        coef[cols] = sol
        if np.any(coef < 0):
            continue
        e = np.sum((A @ coef - y) ** 2)
        if best is None or e < best[0]:
            best = (e, coef)
    sig, kap = (best[1] if best else (0.0, 0.0))
    pred = t / (1 + sig * (t - 1) + kap * t * (t - 1))
    r2 = 1 - np.sum((s - pred) ** 2) / max(np.sum((s - s.mean()) ** 2), 1e-12)
    peak = np.sqrt((1 - sig) / kap) if kap > 0 and sig < 1 else float("inf")
    return float(sig), float(kap), float(r2), float(peak)


# ---------------------------------------------------------------------------
# Figures
# ---------------------------------------------------------------------------
def fig_scaling(rows):
    check_rows(rows, "scaling.csv")
    K = ["strategy", "workload", "dist", "threads"]
    s = agg(rows, K, ["mops", "lat_p50_ns", "lat_p95_ns", "lat_p99_ns", "fair_min_max", "succ_rate"], "scaling_summary.csv")
    ts = sorted({r["threads"] for r in rows})
    panels = [(w, d) for w in ("lookup", "insert", "update", "erase", "mixed") for d in ("uniform", "zipf")
              if not (w == "insert" and d == "zipf")]
    fig, axes = plt.subplots(3, 3, figsize=(12, 9.5))
    for ax, (w, d) in zip(axes.flat, panels):
        for st in STRATS:
            x, m, lo, hi = series(s, {0: st, 1: w, 2: d}, 3)
            if x:
                eline(ax, [ts.index(v) for v in x], m, lo, hi, SCOL[st], SLABEL[st], SMARK[st])
        ax.set_title(f"{w}, {d}" + (" (theta 0.99)" if d == "zipf" else ""))
        ax.set_ylabel("Mops/s (all threads)")
        ax.set_ylim(bottom=0)
        thread_axis(ax, ts)
    axes.flat[0].legend(loc="upper left")
    fig.suptitle("Throughput vs threads, N = 1e6 keys (median of runs, bars = min..max; shaded = SMT siblings)", y=1.0)
    fig.tight_layout()
    save(fig, "01_scaling.png")

    # ---- speedup + Amdahl / USL fits ----
    fits = []
    say("== Scaling (N = 1e6; Mops/s, median over runs) ==")
    for w, d in panels:
        for st in STRATS:
            m1 = get(s, (st, w, d, 1))
            mt = {t: get(s, (st, w, d, t)) for t in ts}
            if np.isnan(m1):
                continue
            phys = [t for t in ts if t <= PHYS and not np.isnan(mt[t])]
            sp = [mt[t] / m1 for t in phys]
            f, r2a = fit_amdahl(phys, sp)
            sig, kap, r2u, peak = fit_usl(phys, sp)
            best_t = max(mt, key=lambda t: -1 if np.isnan(mt[t]) else mt[t])
            fits.append([st, w, d, m1, mt.get(12, np.nan), mt.get(24, np.nan), mt.get(12, np.nan) / m1, best_t, f, r2a, sig, kap, r2u, peak])
            say(f"  {w:7s} {d:7s} {st:8s} T1 {m1:7.2f}  T12 {mt.get(12, np.nan):7.2f}  T24 {mt.get(24, np.nan):7.2f}  "
                f"speedup12 {mt.get(12, np.nan) / m1:5.2f}  best T={best_t:<2d}  Amdahl f={f:.3f} (R2 {r2a:.2f})  "
                f"USL sigma={sig:.3f} kappa={kap:.4f} (R2 {r2u:.2f}, peak T~{peak:.1f})")
        c1, s12, c12 = get(s, ("coarse", w, d, 1)), get(s, ("striped", w, d, 12)), get(s, ("coarse", w, d, 12))
        s1 = get(s, ("striped", w, d, 1))
        say(f"  {w:7s} {d:7s} striped/coarse at T1 {s1 / c1:5.2f}x, at T12 {s12 / c12:5.2f}x; "
            f"rw/striped at T12 {get(s, ('rw', w, d, 12)) / s12:5.2f}x")
    with open(os.path.join(ARGS.proc, "fits.csv"), "w", newline="") as fh:
        wr = csv.writer(fh)
        wr.writerow(["strategy", "workload", "dist", "mops_T1", "mops_T12", "mops_T24", "speedup_T12", "best_threads",
                     "amdahl_f", "amdahl_r2", "usl_sigma", "usl_kappa", "usl_r2", "usl_peak_threads"])
        for r in fits:
            wr.writerow([f"{v:.5g}" if isinstance(v, float) else v for v in r])

    sel = [("mixed", "uniform"), ("mixed", "zipf"), ("update", "uniform"), ("lookup", "uniform")]
    fig, axes = plt.subplots(1, 4, figsize=(14, 3.8), sharey=True)
    phys_ts = [t for t in ts if t <= PHYS]
    tt = np.linspace(1, PHYS, 100)
    for ax, (w, d) in zip(axes, sel):
        ax.plot(tt, tt, color=MUTED, lw=1, ls=":", label="ideal (linear)")
        for st in STRATS:
            m1 = get(s, (st, w, d, 1))
            x, m, lo, hi = series(s, {0: st, 1: w, 2: d}, 3)
            pts = [(xi, mi / m1, l / m1, h / m1) for xi, mi, l, h in zip(x, m, lo, hi) if xi <= PHYS]
            if not pts:
                continue
            ax.errorbar([p[0] for p in pts], [p[1] for p in pts], yerr=[[p[2] for p in pts], [p[3] for p in pts]],
                        color=SCOL[st], marker=SMARK[st], ls="none", label=SLABEL[st])
            f, _ = fit_amdahl([p[0] for p in pts], [p[1] for p in pts])
            sig, kap, _, _ = fit_usl([p[0] for p in pts], [p[1] for p in pts])
            ax.plot(tt, 1 / (f + (1 - f) / tt), color=SCOL[st], lw=1.2, ls="--")
            ax.plot(tt, tt / (1 + sig * (tt - 1) + kap * tt * (tt - 1)), color=SCOL[st], lw=1, ls=":")
            ax.annotate(f"f={f:.2f}", (PHYS, 1 / (f + (1 - f) / PHYS)), fontsize=7, color=INK2,
                        xytext=(3, 0), textcoords="offset points", va="center")
        ax.set_title(f"{w}, {d}")
        ax.set_xticks(phys_ts)
        ax.set_xlabel("threads (physical cores)")
        ax.set_ylim(0, None)
        ax.set_xlim(0.5, PHYS + 2.5)
    axes[0].set_ylabel("speedup over the same strategy at 1 thread")
    axes[0].legend(loc="upper left")
    fig.suptitle("Speedup with Amdahl fit (dashed, serial fraction f) and USL fit (dotted)", y=1.02)
    fig.tight_layout()
    save(fig, "02_speedup_amdahl.png")

    # ---- latency ----
    fig, axes = plt.subplots(2, 3, figsize=(12, 6.5), sharex=True)
    for i, d in enumerate(("uniform", "zipf")):
        for j, (p, lab) in enumerate((("lat_p50_ns", "p50"), ("lat_p95_ns", "p95"), ("lat_p99_ns", "p99"))):
            ax = axes[i][j]
            for st in STRATS:
                x, m, lo, hi = series(s, {0: st, 1: "mixed", 2: d}, 3, p)
                if x:
                    eline(ax, [ts.index(v) for v in x], m, lo, hi, SCOL[st], SLABEL[st], SMARK[st])
            ax.set_yscale("log")
            ax.set_title(f"mixed 70/30, {d}: {lab} latency")
            ax.set_ylabel("ns per operation")
            thread_axis(ax, ts)
    axes[0][0].legend(loc="upper left")
    fig.suptitle("Sampled per-operation latency (every 64th op, lfence+rdtsc; includes lock wait)", y=1.0)
    fig.tight_layout()
    save(fig, "03_latency.png")
    say("  p50 / p95 / p99 latency (ns), mixed, T12:")
    for d in ("uniform", "zipf"):
        for st in STRATS:
            k = (st, "mixed", d, 12)
            say(f"    {d:7s} {st:8s} {get(s, k, 'lat_p50_ns'):8.0f} {get(s, k, 'lat_p95_ns'):8.0f} {get(s, k, 'lat_p99_ns'):9.0f}"
                f"   fairness min/max ops per thread {get(s, k, 'fair_min_max'):.2f}")


def fig_stripes(rows):
    check_rows(rows, "stripes.csv")
    s = agg(rows, ["stripes", "dist", "threads"], ["mops", "lat_p99_ns"], "stripes_summary.csv")
    fig, axes = plt.subplots(1, 2, figsize=(10, 3.8), sharey=False)
    say("== Stripe-count sweep (striped, mixed, N = 1e6) ==")
    for ax, d in zip(axes, ("uniform", "zipf")):
        for i, t in enumerate(sorted({r["threads"] for r in rows})):
            x, m, lo, hi = series(s, {1: d, 2: t}, 0)
            if not x:
                continue
            eline(ax, x, m, lo, hi, C[i], f"{t} threads", MARK[i])
            best = max(m)
            knee = next((xi for xi, mi in zip(x, m) if mi >= 0.9 * best), None)
            say(f"  {d:7s} T{t:<2d}: " + "  ".join(f"S{xi}={mi:.1f}" for xi, mi in zip(x, m)) + f"   -> 90% of best at S={knee}")
        ax.set_xscale("log", base=2)
        ax.set_xlabel("stripes S (locks; bucket b uses lock b % S)")
        ax.set_ylabel("Mops/s")
        ax.set_title(f"mixed 70/30, {d}")
        ax.set_ylim(bottom=0)
    axes[0].legend()
    fig.suptitle("Lock-striping design knob: S = 1 is the coarse lock", y=1.02)
    fig.tight_layout()
    save(fig, "04_stripes.png")


def fig_size(rows):
    check_rows(rows, "size.csv")
    s = agg(rows, ["strategy", "keys", "threads"], ["mops"], "size_summary.csv")
    ns = sorted({r["keys"] for r in rows})
    ts = sorted({r["threads"] for r in rows})
    fig, axes = plt.subplots(1, 3, figsize=(12, 3.8), sharey=True)
    say("== Dataset size (mixed, uniform) ==")
    for ax, st in zip(axes, STRATS):
        for i, n in enumerate(ns):
            x, m, lo, hi = series(s, {0: st, 1: n}, 2)
            if x:
                eline(ax, x, m, lo, hi, C[i], f"N = {n:.0e}".replace("+0", ""), MARK[i])
                say(f"  {st:8s} N={n:<8d} T1 {m[0]:7.2f}  T{x[-1]} {m[-1]:7.2f}  speedup {m[-1] / m[0]:5.2f}")
        ax.set_title(SLABEL[st])
        ax.set_xticks(ts)
        ax.set_xlabel("threads")
        ax.set_ylim(bottom=0)
    axes[0].set_ylabel("Mops/s")
    axes[0].legend()
    fig.suptitle("Dataset size: 1e4 keys fit in L2, 1e6 keys (8 MB buckets + 32 MB nodes) spill past the 8 MB CCX L3", y=1.02)
    fig.tight_layout()
    save(fig, "05_dataset_size.png")


def fig_skew(rows):
    check_rows(rows, "skew.csv")
    s = agg(rows, ["strategy", "workload", "theta"], ["mops", "lat_p99_ns"], "skew_summary.csv")
    fig, axes = plt.subplots(1, 2, figsize=(10, 3.8))
    say("== Skew (Zipf theta), T12, N = 1e6 ==")
    for ax, w in zip(axes, ("mixed", "update")):
        for st in STRATS:
            x, m, lo, hi = series(s, {0: st, 1: w}, 2)
            if x:
                eline(ax, x, m, lo, hi, SCOL[st], SLABEL[st], SMARK[st])
                say(f"  {w:6s} {st:8s} " + "  ".join(f"theta{xi}={mi:.1f}" for xi, mi in zip(x, m)))
        ax.set_xlabel("Zipf theta (0 = uniform; 0.99 = hottest key gets ~7% of ops)")
        ax.set_ylabel("Mops/s at 12 threads")
        ax.set_title(w)
        ax.set_ylim(bottom=0)
    axes[0].legend()
    fig.suptitle("Contention knob: skew concentrates operations on a few keys -> a few stripes", y=1.02)
    fig.tight_layout()
    save(fig, "06_skew.png")


FSLAB = {("packed", "store"): "packed (8 B apart, 8 per line)", ("pad64", "store"): "padded 64 B",
         ("pad128", "store"): "padded 128 B", ("pad64", "rmw"): "padded 64 B, lock xadd",
         ("shared", "rmw"): "one shared counter, lock xadd"}


def fig_fs(rows):
    check_rows(rows, "fs.csv")
    main = [r for r in rows if r["exp"] == "fs"]
    place = [r for r in rows if r["exp"] == "fs_placement"]
    s = agg(main, ["layout", "op", "threads"], ["minc_s", "ns_per_inc_per_thread"], "fs_summary.csv")
    ts = sorted({r["threads"] for r in main})
    ncol = 3 if place else 2
    fig, axes = plt.subplots(1, ncol, figsize=(5 * ncol, 3.9))
    say("== False sharing: per-thread counters ==")
    for i, key in enumerate(FSLAB):
        x, m, lo, hi = series(s, {0: key[0], 1: key[1]}, 2, "minc_s")
        if not x:
            continue
        eline(axes[0], [ts.index(v) for v in x], m, lo, hi, C[i], FSLAB[key], MARK[i])
        x2, m2, lo2, hi2 = series(s, {0: key[0], 1: key[1]}, 2, "ns_per_inc_per_thread")
        eline(axes[1], [ts.index(v) for v in x2], m2, lo2, hi2, C[i], FSLAB[key], MARK[i])
    for ax, yl, t in ((axes[0], "M increments/s (all threads)", "Aggregate rate"),
                      (axes[1], "ns per increment, per thread", "Cost of one increment")):
        ax.set_yscale("log")
        ax.set_ylabel(yl)
        ax.set_title(t)
        thread_axis(ax, ts)
    axes[0].legend(fontsize=7)
    for t in ts:
        p, q, r128 = (get(s, ("packed", "store", t), "minc_s"), get(s, ("pad64", "store", t), "minc_s"),
                      get(s, ("pad128", "store", t), "minc_s"))
        sh = get(s, ("shared", "rmw", t), "minc_s")
        say(f"  T{t:<2d} packed {p:9.1f}  pad64 {q:9.1f}  pad128 {r128:9.1f}  shared-rmw {sh:8.1f} M/s   pad64/packed {q / p:6.1f}x  pad128/pad64 {r128 / q:5.2f}x")
    if place:
        sp = agg(place, ["layout", "threads", "placement"], ["minc_s"], "fs_placement_summary.csv")
        ax = axes[2]
        pls = ["compact", "spread", "smtpack"]
        tp = sorted({r["threads"] for r in place})
        w = 0.13
        for li, lay in enumerate(("packed", "shared")):
            for pi, pl in enumerate(pls):
                vals = [get(sp, (lay, t, pl), "minc_s") for t in tp]
                ax.bar(np.arange(len(tp)) + (li * 3 + pi - 2.5) * w, vals, w * 0.9, color=C[pi],
                       hatch="//" if lay == "shared" else None, edgecolor="white",
                       label=f"{'packed store' if lay == 'packed' else 'shared lock xadd'}, {pl}")
        ax.set_xticks(range(len(tp)))
        ax.set_xticklabels([f"{t} threads" for t in tp])
        ax.set_yscale("log")
        ax.set_ylabel("M increments/s")
        ax.set_title("Placement: one CCX vs spread over dies vs SMT pairs")
        ax.legend(fontsize=6.5, ncol=2)
        for t in tp:
            for lay in ("packed", "shared"):
                say(f"  placement {lay:6s} T{t}: " + "  ".join(f"{pl} {get(sp, (lay, t, pl), 'minc_s'):8.1f}" for pl in pls))
    fig.suptitle("False sharing microbenchmark: each thread increments its own counter", y=1.02)
    fig.tight_layout()
    save(fig, "07_false_sharing.png")


def fig_fstable(rows):
    check_rows(rows, "fstable.csv")
    s = agg(rows, ["pad", "stripes", "workload", "threads"], ["mops"], "fstable_summary.csv")
    PL = {0: "packed stripes (16 B: 4 per line)", 64: "padded 64 B", 128: "padded 128 B"}
    fig, axes = plt.subplots(1, 3, figsize=(14, 3.8))
    say("== False sharing inside the table (striped, SRW, N = 1e4) ==")
    for ax, w in zip(axes[:2], ("update", "lookup")):
        for i, p in enumerate((0, 64, 128)):
            x, m, lo, hi = series(s, {0: p, 1: 64, 2: w}, 3)
            if x:
                eline(ax, x, m, lo, hi, C[i], PL[p], MARK[i])
        ax.set_title(f"S = 64 stripes, {w}")
        ax.set_xlabel("threads")
        ax.set_ylabel("Mops/s")
        ax.set_xticks(sorted({r["threads"] for r in rows}))
        ax.set_ylim(bottom=0)
        say(f"  S64 {w:6s} T12: packed {get(s, (0, 64, w, 12)):6.1f}  pad64 {get(s, (64, 64, w, 12)):6.1f}  "
            f"pad128 {get(s, (128, 64, w, 12)):6.1f}   pad64/packed {get(s, (64, 64, w, 12)) / get(s, (0, 64, w, 12)):5.2f}x")
    axes[0].legend()
    ax = axes[2]
    Ss = sorted({k[1] for k in s if k[2] == "update" and k[3] == 12})
    w = 0.26
    for i, p in enumerate((0, 64, 128)):
        vals = [get(s, (p, S, "update", 12)) for S in Ss]
        ax.bar(np.arange(len(Ss)) + (i - 1) * w, vals, w * 0.92, color=C[i], label=PL[p], edgecolor="white")
    for S in Ss:
        say(f"  S{S:<5d} update T12: packed {get(s, (0, S, 'update', 12)):6.1f}  pad64 {get(s, (64, S, 'update', 12)):6.1f}  "
            f"pad128 {get(s, (128, S, 'update', 12)):6.1f}")
    ax.set_xticks(range(len(Ss)))
    ax.set_xticklabels([f"S={S}" for S in Ss])
    ax.set_ylabel("Mops/s at 12 threads")
    ax.set_title("update, 12 threads, by stripe count")
    fig.suptitle("Stripe {SRWLOCK, count} packed vs padded: false sharing between DIFFERENT locks", y=1.02)
    fig.tight_layout()
    save(fig, "08_fs_table.png")


def fig_hotspot(rows):
    check_rows(rows, "hotspot.csv")
    s = agg(rows, ["sizectr", "keys", "threads"], ["mops", "lat_p99_ns"], "hotspot_summary.csv")
    fig, axes = plt.subplots(1, 2, figsize=(10, 3.8))
    say("== Coherence hot spot: global std::atomic size counter (striped, erase-heavy) ==")
    LAB = {"stripe": "per-stripe counts (under the stripe lock)", "atomic": "+ global std::atomic<int64> size"}
    for ax, n in zip(axes, sorted({r["keys"] for r in rows})):
        for i, c in enumerate(("stripe", "atomic")):
            x, m, lo, hi = series(s, {0: c, 1: n}, 2)
            if x:
                eline(ax, x, m, lo, hi, C[i], LAB[c], MARK[i])
        ax.set_title(f"N = {n:.0e}".replace("+0", ""))
        ax.set_xlabel("threads")
        ax.set_ylabel("Mops/s")
        ax.set_xticks(sorted({r["threads"] for r in rows}))
        ax.set_ylim(bottom=0)
        for t in sorted({r["threads"] for r in rows}):
            a, b = get(s, ("atomic", n, t)), get(s, ("stripe", n, t))
            say(f"  N={n:<8d} T{t:<2d} per-stripe {b:7.2f}  atomic {a:7.2f}  atomic/per-stripe {a / b:5.2f}x")
    axes[0].legend()
    fig.suptitle("One shared counter line written by every insert/erase caps scaling", y=1.02)
    fig.tight_layout()
    save(fig, "09_hotspot.png")


def fig_placement(rows):
    check_rows(rows, "placement.csv")
    s = agg(rows, ["tag", "threads", "placement"], ["mops"], "placement_summary.csv")
    tags = sorted({r["tag"] for r in rows})
    tp = sorted({r["threads"] for r in rows})
    pls = ["compact", "spread", "smtpack"]
    PLAB = {"compact": "compact (fill one CCX first)", "spread": "spread (alternate dies/CCXs)", "smtpack": "SMT siblings first"}
    fig, axes = plt.subplots(1, len(tags), figsize=(4.6 * len(tags), 3.8))
    axes = np.atleast_1d(axes)
    say("== Placement (Mops/s) ==")
    for ax, tg in zip(axes, tags):
        w = 0.26
        for i, pl in enumerate(pls):
            vals = [get(s, (tg, t, pl)) for t in tp]
            ax.bar(np.arange(len(tp)) + (i - 1) * w, vals, w * 0.92, color=C[i], label=PLAB[pl], edgecolor="white")
        ax.set_xticks(range(len(tp)))
        ax.set_xticklabels([f"{t} threads" for t in tp])
        ax.set_title(tg.replace("_", " "))
        ax.set_ylabel("Mops/s")
        for t in tp:
            c, sp, sm = (get(s, (tg, t, p)) for p in pls)
            say(f"  {tg:28s} T{t}: compact {c:7.2f}  spread {sp:7.2f}  smtpack {sm:7.2f}   compact/spread {c / sp:5.2f}x")
    axes[0].legend(fontsize=7)
    fig.suptitle("Same thread count, different cores: intra-CCX vs cross-die coherence", y=1.02)
    fig.tight_layout()
    save(fig, "10_placement.png")


def fig_lockkind(rows):
    check_rows(rows, "lockkind.csv")
    s = agg(rows, ["strategy", "lock", "threads"], ["mops"], "lockkind_summary.csv")
    fig, ax = plt.subplots(figsize=(6.5, 4))
    say("== Lock implementation (mixed, uniform, N = 1e6) ==")
    lname = {"srw": "SRWLOCK", "std": "std::mutex / std::shared_mutex"}
    for st in STRATS:
        for lk, ls in (("srw", "-"), ("std", "--")):
            x, m, lo, hi = series(s, {0: st, 1: lk}, 2)
            if x:
                eline(ax, x, m, lo, hi, SCOL[st], f"{st}, {lname[lk]}", SMARK[st], ls=ls)
        say(f"  {st:8s} T12: srw {get(s, (st, 'srw', 12)):7.2f}  std {get(s, (st, 'std', 12)):7.2f}  "
            f"T1: srw {get(s, (st, 'srw', 1)):6.2f}  std {get(s, (st, 'std', 1)):6.2f}")
    ax.set_yscale("log")
    ax.set_xlabel("threads")
    ax.set_ylabel("Mops/s (log)")
    ax.set_xticks(sorted({r["threads"] for r in rows}))
    ax.legend(fontsize=7)
    ax.set_title("SRWLOCK vs libstdc++/winpthreads locks (dashed)")
    fig.tight_layout()
    save(fig, "11_lockkind.png")


def fig_counters(path):
    with open(path, newline="") as f:
        rows = [{k: num(v) for k, v in r.items()} for r in csv.DictReader(f)]
    s = agg(rows, ["tag"], ["rate_m_per_s", "cycles_per_op", "fills_local_ccx_per_op", "fills_remote_ccx_per_op",
                            "fills_dram_per_op", "llc_miss_per_op", "ipc"], "counters_summary.csv")
    tags = [r["tag"] for r in rows if r["run"] == 1] or sorted(s)
    say("== Hardware counters (per op, summed over threads) ==")
    for t in tags:
        d = s[(t,)]
        say(f"  {t:30s} {d['rate_m_per_s'][0]:9.2f} M/s  cycles/op {d['cycles_per_op'][0]:9.1f}  IPC {d['ipc'][0]:.2f}  "
            f"own-CCX fills/op {d['fills_local_ccx_per_op'][0]:.3f}  remote-CCX fills/op {d['fills_remote_ccx_per_op'][0]:.3f}  "
            f"DRAM fills/op {d['fills_dram_per_op'][0]:.3f}")
    fig, axes = plt.subplots(1, 2, figsize=(13, 0.32 * len(tags) + 1.5), sharey=True)
    y = np.arange(len(tags))
    axes[0].barh(y, [s[(t,)]["cycles_per_op"][0] for t in tags], color=C[0], height=0.7)
    axes[0].set_xscale("log")
    axes[0].set_xlabel("core cycles per operation (all cores, log)")
    left = np.zeros(len(tags))
    for i, (k, lab) in enumerate((("fills_local_ccx_per_op", "own CCX (L3 / sibling L2)"),
                                  ("fills_remote_ccx_per_op", "another CCX's cache (coherence)"),
                                  ("fills_dram_per_op", "DRAM"))):
        v = np.array([s[(t,)][k][0] for t in tags])
        axes[1].barh(y, v, left=left, color=C[i + 1], height=0.7, label=lab, edgecolor="white")
        left += v
    axes[1].set_xlabel("L1D demand fills per operation, by source")
    axes[1].legend(fontsize=7)
    axes[0].set_yticks(y)
    axes[0].set_yticklabels(tags, fontsize=7)
    axes[0].invert_yaxis()
    fig.suptitle("AMDuProfPcm counters during the timed loop", y=1.0)
    fig.tight_layout()
    save(fig, "12_counters.png")


def stress_summary():
    p = os.path.join(ARGS.data, "stress.txt")
    if os.path.exists(p):
        say("== Stress tests (stress.txt) ==")
        # Windows PowerShell 5.1's Tee-Object writes UTF-16 LE with a BOM.
        raw = open(p, "rb").read()
        enc = "utf-16" if raw[:2] in (b"\xff\xfe", b"\xfe\xff") else "utf-8-sig"
        for line in raw.decode(enc, errors="replace").splitlines():
            if line.startswith(("FAIL", "CAUGHT", "MISSED", "TIMEOUT", "summary", "stress:")):
                say("  " + line.rstrip())
    p = os.path.join(ARGS.data, "race", "race_summary.txt")
    if os.path.exists(p):
        say("== Race / memory tools (race/race_summary.txt) ==")
        with open(p) as f:
            for line in f:
                say("  " + line.rstrip())


def main():
    global ARGS
    ap = argparse.ArgumentParser()
    ap.add_argument("--data", default=os.path.join(ROOT, "data", "raw"))
    ap.add_argument("--out-plots", dest="plots", default=os.path.join(ROOT, "plots"))
    ap.add_argument("--out-proc", dest="proc", default=os.path.join(ROOT, "data", "processed"))
    ARGS = ap.parse_args()
    os.makedirs(ARGS.plots, exist_ok=True)
    os.makedirs(ARGS.proc, exist_ok=True)
    envp = os.path.join(ARGS.data, "env.txt")
    if os.path.exists(envp):
        say("== Environment (env.txt) ==")
        with open(envp) as f:
            for line in f:
                if line.split(":")[0] in ("date", "cpu", "power plan", "hypervisor present", "cpu load before start (%)",
                                          "measured core clock at start", "measured core clock at end", "repetitions",
                                          "wall time"):
                    say("  " + line.rstrip())
    for name, fn in (("scaling.csv", fig_scaling), ("stripes.csv", fig_stripes), ("size.csv", fig_size),
                     ("skew.csv", fig_skew), ("fs.csv", fig_fs), ("fstable.csv", fig_fstable),
                     ("hotspot.csv", fig_hotspot), ("placement.csv", fig_placement), ("lockkind.csv", fig_lockkind)):
        rows = load(name)
        if not rows:
            print(f"skip {name} (missing)")
            continue
        fn(rows)
        say()
    cp = os.path.join(ARGS.data, "counters.csv")
    if os.path.exists(cp):
        fig_counters(cp)
        say()
    stress_summary()
    with open(os.path.join(ARGS.proc, "summary.txt"), "w") as f:
        f.write("\n".join(SUMMARY) + "\n")
    print("wrote data/processed/summary.txt")


ARGS = None
if __name__ == "__main__":
    main()
