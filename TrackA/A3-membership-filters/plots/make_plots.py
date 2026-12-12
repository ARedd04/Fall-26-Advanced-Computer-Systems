"""make_plots.py - figures, processed tables and key numbers for Project A3 (membership filters)

Usage (from the A3 folder):
    python plots\\make_plots.py [--data data/raw]

Reads data/raw/*.csv, writes
    data/processed/*.csv      median / min / max / n across runs per configuration
    data/processed/summary.txt  the key numbers quoted in REPORT.md
    plots/*.png               one figure per required experiment

Central value = MEDIAN across runs (fresh processes, different key seeds), error bars =
min..max. Needs only numpy and matplotlib. Missing input files are skipped.
"""
import argparse
import csv
import math
import os
from collections import defaultdict

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np

# Categorical slots in fixed order (same validated palette as project 1); colour follows the filter.
C = ["#2a78d6", "#eb6834", "#1baf7a", "#eda100", "#e87ba4", "#008300", "#6250d6", "#e34948"]
INK, INK2, MUTED, GRID = "#0b0b0b", "#52514e", "#8a8984", "#e4e3df"
FAM_COL = {"bbloom": C[0], "sbloom": C[1], "xor": C[2], "cuckoo": C[3]}
FAM_LABEL = {"bbloom": "blocked Bloom", "sbloom": "standard Bloom", "xor": "XOR", "cuckoo": "cuckoo"}
FILT_COL = {"bbloom-t1": C[0], "sbloom-t1": C[1], "xor8": C[2], "xor12": C[5], "xor16": C[6],
            "cuckoo8": C[3], "cuckoo12": C[7], "cuckoo16": C[4]}
FILT_ORDER = list(FILT_COL)
FB_COL = {8: C[0], 12: C[1], 16: C[2]}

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

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PLOTS = os.path.join(ROOT, "plots")
PROC = os.path.join(ROOT, "data", "processed")
SUMMARY = []


def say(line):
    SUMMARY.append(line)
    print(line)


# ---------------------------------------------------------------------------
# Data helpers
# ---------------------------------------------------------------------------
def num(v):
    try:
        f = float(v)
        return int(f) if f.is_integer() and "." not in v and "e" not in v.lower() else f
    except (TypeError, ValueError):
        return v


def load(raw, name):
    path = os.path.join(raw, name)
    if not os.path.exists(path):
        print(f"skip: {name} not found")
        return None
    with open(path, newline="") as f:
        return [{k: num(v) for k, v in r.items()} for r in csv.DictReader(f)]


def agg(rows, keys, vals, out_name=None):
    """{key_tuple: {val: (median, min, max, n)}} across runs; optionally saved to data/processed."""
    g = defaultdict(lambda: defaultdict(list))
    for r in rows:
        k = tuple(r[c] for c in keys)
        for v in vals:
            x = r.get(v)
            if isinstance(x, (int, float)) and not (isinstance(x, float) and math.isnan(x)):
                g[k][v].append(float(x))
    out = {k: {v: (float(np.median(x)), min(x), max(x), len(x)) for v, x in d.items()} for k, d in g.items()}
    if out_name:
        with open(os.path.join(PROC, out_name), "w", newline="") as f:
            w = csv.writer(f)
            w.writerow(list(keys) + [f"{v}_{s}" for v in vals for s in ("median", "min", "max")] + ["n_runs"])
            for k in sorted(out, key=lambda t: [(0, x, "") if isinstance(x, (int, float)) else (1, 0, x) for x in t]):
                d = out[k]
                n = max((d[v][3] for v in d), default=0)
                w.writerow(list(k) + [f"{d[v][i]:.6g}" if v in d else "" for v in vals for i in range(3)] + [n])
    return out


def med(d, k, v):
    return d[k][v][0] if k in d and v in d[k] else float("nan")


def err(d, keys, v):
    m = np.array([med(d, k, v) for k in keys])
    lo = np.array([d[k][v][1] if k in d and v in d[k] else np.nan for k in keys])
    hi = np.array([d[k][v][2] if k in d and v in d[k] else np.nan for k in keys])
    return m, np.vstack([m - lo, hi - m])


def save(fig, name):
    fig.savefig(os.path.join(PLOTS, name))
    plt.close(fig)
    print(f"wrote plots/{name}")


def fmt_n(n):
    return f"{n / 1e6:g}M" if n >= 1e6 else f"{n / 1e3:g}k"


# ---------------------------------------------------------------------------
# Theory curves
# ---------------------------------------------------------------------------
def blocked_fpr(lam, k, B=512):
    s, p = 0.0, math.exp(-lam)
    q = math.log1p(-1.0 / B)
    for i in range(int(lam + 12 * math.sqrt(lam) + 40) + 1):
        if i > 0:
            p *= lam / i
        s += p * (1 - math.exp(q * i * k)) ** k
    return s


def blocked_best(c):
    return min(blocked_fpr(512 / c, k) for k in range(1, 25))


def std_best(c):
    return min((1 - math.exp(-k / c)) ** k for k in range(1, 25))


# ---------------------------------------------------------------------------
# 1. Space vs accuracy
# ---------------------------------------------------------------------------
def plot_space(rows):
    d = agg(rows, ["n", "filter", "family", "fp_bits", "k", "target_fpr"],
            ["bits_per_entry", "measured_fpr", "theory_fpr", "false_neg", "build_ms", "build_mops", "retries",
             "insert_fail", "load", "neg_lookup_mops"], "space_summary.csv")
    ns = sorted({k[0] for k in d})
    fig, axes = plt.subplots(1, len(ns), figsize=(4.2 * len(ns), 3.6), sharey=True, squeeze=False)
    cs = np.linspace(4, 22, 120)
    for ax, n in zip(axes[0], ns):
        ax.plot(cs, [blocked_best(c) for c in cs], color=FAM_COL["bbloom"], lw=1, ls="--", label="blocked Bloom theory")
        ax.plot(cs, [std_best(c) for c in cs], color=FAM_COL["sbloom"], lw=1, ls="--", label="standard Bloom theory")
        ax.plot(cs, 2.0 ** -cs, color=MUTED, lw=1, ls=":", label="lower bound 2^-bpe")
        for fam, marker in (("bbloom", "o"), ("sbloom", "s"), ("xor", "^"), ("cuckoo", "D")):
            ks = sorted([k for k in d if k[0] == n and k[2] == fam], key=lambda k: med(d, k, "bits_per_entry"))
            if not ks:
                continue
            x = [med(d, k, "bits_per_entry") for k in ks]
            y = [med(d, k, "measured_fpr") for k in ks]
            th = [med(d, k, "theory_fpr") for k in ks]
            ax.scatter(x, y, color=FAM_COL[fam], marker=marker, s=22, zorder=3, label=f"{FAM_LABEL[fam]} measured",
                       edgecolors="white", linewidths=0.6)
            if fam in ("xor", "cuckoo"):
                ax.scatter(x, th, facecolors="none", edgecolors=FAM_COL[fam], marker=marker, s=40, lw=0.8,
                           label=f"{FAM_LABEL[fam]} theory")
                for k, xi, yi in zip(ks, x, y):
                    ax.annotate(f"{k[3]}b", (xi, yi), textcoords="offset points", xytext=(4, 3), fontsize=6.5, color=INK2)
        ax.set_yscale("log")
        ax.set_xlabel("measured bits per entry")
        ax.set_title(f"n = {fmt_n(n)} keys, FPR on independent negatives")
    axes[0][0].set_ylabel("false-positive rate (log)")
    axes[0][-1].legend(loc="upper right", fontsize=6.5)
    save(fig, "01_space_vs_fpr.png")

    # bits/entry needed per target FPR (largest n): bloom sized by formula; xor/cuckoo smallest width meeting it
    n = ns[-1]
    targets = [0.05, 0.01, 0.001]
    fams = ["bbloom", "sbloom", "xor", "cuckoo"]
    need = {}
    for t in targets:
        for fam in fams:
            if fam in ("bbloom", "sbloom"):
                ks = [k for k in d if k[0] == n and k[2] == fam and abs(k[5] - t) < 1e-12]
            else:
                ks = sorted([k for k in d if k[0] == n and k[2] == fam and med(d, k, "measured_fpr") <= t],
                            key=lambda k: med(d, k, "bits_per_entry"))[:1]
            need[(t, fam)] = (med(d, ks[0], "bits_per_entry"), med(d, ks[0], "measured_fpr"), ks[0][1]) if ks else None
    fig, ax = plt.subplots(figsize=(6.4, 3.4))
    w = 0.18
    for j, fam in enumerate(fams):
        xs = np.arange(len(targets)) + (j - 1.5) * w
        ys = [need[(t, fam)][0] if need[(t, fam)] else 0 for t in targets]
        bars = ax.bar(xs, ys, w * 0.92, color=FAM_COL[fam], label=FAM_LABEL[fam])
        for b, t in zip(bars, targets):
            if need[(t, fam)]:
                ax.text(b.get_x() + b.get_width() / 2, b.get_height() + 0.3, need[(t, fam)][2], ha="center",
                        fontsize=5.5, color=INK2, rotation=90)
    ax.plot(np.arange(len(targets)), [math.log2(1 / t) for t in targets], "_", ms=40, color=INK, mew=1.5,
            label="lower bound log2(1/FPR)")
    ax.set_xticks(np.arange(len(targets)), [f"target FPR {t * 100:g}%" for t in targets])
    ax.set_ylabel("bits per entry")
    ax.set_title(f"Space needed to meet a target FPR (n = {fmt_n(n)}; XOR/cuckoo: smallest width 8/12/16 that meets it)")
    ax.legend(ncol=3, fontsize=7)
    ax.set_ylim(0, max(v[0] for v in need.values() if v) * 1.3)
    save(fig, "02_space_at_target.png")

    say(f"[space] n = {fmt_n(n)}")
    for t in targets:
        parts = []
        for fam in fams:
            v = need[(t, fam)]
            parts.append(f"{fam}={v[0]:.2f} bpe ({v[2]}, fpr {v[1]:.5f})" if v else f"{fam}=n/a")
        say(f"  target {t * 100:g}%: " + "; ".join(parts))
    for k in sorted(d, key=lambda k: (k[0], k[1])):
        if k[0] != n:
            continue
        r = d[k]
        if k[2] in ("xor", "cuckoo") or abs(k[5]) > 0:
            say(f"  {k[1]:12s} bpe {med(d, k, 'bits_per_entry'):6.2f}  fpr {med(d, k, 'measured_fpr'):.6f}"
                f"  theory {med(d, k, 'theory_fpr'):.6f}  build {med(d, k, 'build_mops'):.1f} Mkeys/s"
                f"  retries(max) {r.get('retries', (0, 0, 0))[2]:.0f}  insert_fail(max) {r.get('insert_fail', (0, 0, 0))[2]:.0f}")
    fn_total = sum(r["false_neg"] for r in rows)
    say(f"  false negatives over all space rows: {fn_total}")
    for t in targets:
        b, s = need.get((t, "bbloom")), need.get((t, "sbloom"))
        if b and s:
            say(f"  blocked-Bloom penalty at {t * 100:g}%: {b[0] - s[0]:+.2f} bits/entry ({(b[0] / s[0] - 1) * 100:+.1f}%)")


# ---------------------------------------------------------------------------
# 2. Lookup throughput and tail latency
# ---------------------------------------------------------------------------
def plot_lookup(rows):
    vals = ["mops", "ns_per_query", "lat_p50_ns", "lat_p95_ns", "lat_p99_ns", "lat_p999_ns", "lat_mean_ns",
            "timer_p50_ns", "timer_p99_ns", "b16_p50_ns", "b16_p99_ns", "bits_per_entry", "fn_ok"]
    d = agg(rows, ["n", "filter", "neg_share"], vals, "lookup_summary.csv")
    ns = sorted({k[0] for k in d})
    filters = [f for f in FILT_ORDER if any(k[1] == f for k in d)]
    shares = sorted({k[2] for k in d})
    fig, axes = plt.subplots(1, len(ns), figsize=(4.2 * len(ns), 3.5), sharey=True, squeeze=False)
    for ax, n in zip(axes[0], ns):
        for f in filters:
            ks = [(n, f, s) for s in shares]
            m, e = err(d, ks, "mops")
            ax.errorbar(shares, m, yerr=e, marker="o", color=FILT_COL[f], label=f)
        ax.set_title(f"n = {fmt_n(n)}: single-thread lookup throughput")
        ax.set_xlabel("negative-lookup share (%)")
        ax.set_xticks(shares)
    axes[0][0].set_ylabel("million lookups / s (median of runs)")
    axes[0][-1].legend(fontsize=6.5, ncol=2)
    save(fig, "03_lookup_throughput.png")

    fig, axes = plt.subplots(2, len(ns), figsize=(4.2 * len(ns), 6.4), squeeze=False)
    for j, n in enumerate(ns):
        ax = axes[0][j]
        for f in filters:
            ks = [(n, f, s) for s in shares]
            ax.plot(shares, [med(d, k, "lat_p99_ns") for k in ks], marker="o", color=FILT_COL[f], label=f)
        tk = [med(d, (n, filters[0], s), "timer_p50_ns") for s in shares]
        ax.plot(shares, tk, color=MUTED, ls=":", label="empty timer (p50)")
        ax.set_title(f"n = {fmt_n(n)}: p99 per-lookup latency")
        ax.set_xlabel("negative-lookup share (%)")
        ax.set_xticks(shares)
        ax.set_ylabel("ns (RDTSC, timer included)")
        ax = axes[1][j]
        s50 = 50 if 50 in shares else shares[len(shares) // 2]
        pcts = [("lat_p50_ns", "p50"), ("lat_p95_ns", "p95"), ("lat_p99_ns", "p99"), ("lat_p999_ns", "p99.9")]
        x = np.arange(len(filters))
        w = 0.2
        for i, (col, lab) in enumerate(pcts):
            ax.bar(x + (i - 1.5) * w, [med(d, (n, f, s50), col) for f in filters], w * 0.92,
                   color=C[i], label=lab)
        ax.plot(x, [med(d, (n, f, s50), "ns_per_query") for f in filters], "_", ms=14, mew=2, color=INK,
                label="1/throughput (batched)")
        ax.set_xticks(x, filters, rotation=35, fontsize=7)
        ax.set_yscale("log")
        ax.set_title(f"n = {fmt_n(n)}: latency percentiles at {s50:g}% negatives")
        ax.set_ylabel("ns (log)")
    axes[0][-1].legend(fontsize=6.5, ncol=2)
    axes[1][-1].legend(fontsize=6.5, ncol=2)
    fig.tight_layout()
    save(fig, "04_lookup_tail_latency.png")

    say("[lookup] median Mops/s at negative share 0% / 50% / 90%, and p50/p99 ns at 50%")
    for n in ns:
        for f in filters:
            a = [med(d, (n, f, s), "mops") for s in (0, 50, 90)]
            say(f"  n={fmt_n(n):4s} {f:10s} {a[0]:7.1f} / {a[1]:7.1f} / {a[2]:7.1f} Mops/s   "
                f"p50 {med(d, (n, f, 50), 'lat_p50_ns'):6.1f}  p99 {med(d, (n, f, 50), 'lat_p99_ns'):6.1f}  "
                f"p99.9 {med(d, (n, f, 50), 'lat_p999_ns'):6.1f} ns  batched {med(d, (n, f, 50), 'ns_per_query'):6.2f} ns/q")
    say(f"  timer overhead (empty RDTSC pair) p50 {med(d, (ns[0], filters[0], shares[0]), 'timer_p50_ns'):.1f} ns, "
        f"p99 {med(d, (ns[0], filters[0], shares[0]), 'timer_p99_ns'):.1f} ns")
    bad = [r for r in rows if r["fn_ok"] != 1]
    say(f"  rows where a positive query was missed (fn_ok=0): {len(bad)}")


# ---------------------------------------------------------------------------
# 3. Dynamic (cuckoo) vs load factor, max load
# ---------------------------------------------------------------------------
def plot_dynamic(rows):
    vals = ["load", "ins_mops", "kicks_per_insert", "frac_kicked", "kick_p99", "kick_max", "del_mops", "reins_mops",
            "lookup_pos_mops", "lookup_neg_mops", "measured_fpr", "theory_fpr", "occ4", "stash_events", "ins_refused",
            "del_fail", "pos_missing"]
    d = agg(rows, ["nb", "fp_bits", "load_target"], vals, "dynamic_summary.csv")
    nbs = sorted({k[0] for k in d})
    fbs = sorted({k[1] for k in d})
    panels = [("ins_mops", "insert throughput (M/s)", False), ("kicks_per_insert", "evictions per insert", True),
              ("del_mops", "delete throughput (M/s)", False), ("lookup_neg_mops", "negative lookup (M/s)", False),
              ("occ4", "fraction of full buckets", False), ("measured_fpr", "measured FPR", True)]
    fig, axes = plt.subplots(2, 3, figsize=(12, 6.2))
    styles = ["-", "--", ":"]
    for ax, (col, title, logy) in zip(axes.flat, panels):
        for i, nb in enumerate(nbs):
            for F in fbs:
                ks = sorted([k for k in d if k[0] == nb and k[1] == F], key=lambda k: k[2])
                x = [med(d, k, "load") for k in ks]
                y = [med(d, k, col) for k in ks]
                if logy:
                    y = [v if v > 0 else np.nan for v in y]
                ax.plot(x, y, ls=styles[i % 3], marker="o", ms=2.5, color=FB_COL.get(F, C[3]),
                        label=f"{F}-bit fp, {fmt_n(nb * 4)} slots")
        if col == "measured_fpr":
            for F in fbs:
                ks = sorted([k for k in d if k[0] == nbs[0] and k[1] == F], key=lambda k: k[2])
                ax.plot([med(d, k, "load") for k in ks], [med(d, k, "theory_fpr") for k in ks], color=MUTED, lw=0.8)
        if logy:
            ax.set_yscale("log")
        ax.set_title(title)
        ax.set_xlabel("load factor")
    axes[0][0].legend(fontsize=6.5)
    fig.suptitle("Cuckoo filter (4-way buckets, 500 max kicks) vs load factor", fontsize=10)
    fig.tight_layout()
    save(fig, "05_cuckoo_vs_load.png")
    say("[dynamic] cuckoo, per table size and fingerprint width (median of runs)")
    for nb in nbs:
        for F in fbs:
            ks = sorted([k for k in d if k[0] == nb and k[1] == F], key=lambda k: k[2])
            pick = {round(k[2], 2): k for k in ks}
            line = []
            for L in (0.5, 0.9, 0.95):
                if L in pick:
                    k = pick[L]
                    line.append(f"@{L:.2f}: ins {med(d, k, 'ins_mops'):.1f} M/s, kicks/ins {med(d, k, 'kicks_per_insert'):.2f}, "
                                f"del {med(d, k, 'del_mops'):.1f} M/s")
            full = [r["load"] for r in rows if r["nb"] == nb and r["fp_bits"] == F and r["full"] == 1]
            say(f"  {fmt_n(nb * 4)} slots, {F}-bit: " + " | ".join(line) +
                (f" | first failure at load {np.median(full):.4f}" if full else ""))
    say(f"  delete failures (deleting present keys): {sum(r['del_fail'] for r in rows)}; "
        f"positives missing in lookups: {sum(r['pos_missing'] for r in rows)}")


def plot_maxload(rows):
    d = agg(rows, ["nb", "pow2", "fp_bits", "max_kicks"], ["load_at_fail", "kicks_per_insert", "ins_mops"],
            "maxload_summary.csv")
    groups = sorted({(k[0], k[1]) for k in d})
    fig, axes = plt.subplots(1, len(groups), figsize=(3.2 * len(groups), 3.2), sharey=True, squeeze=False)
    for ax, (nb, p2) in zip(axes[0], groups):
        for F in sorted({k[2] for k in d}):
            ks = sorted([k for k in d if k[0] == nb and k[1] == p2 and k[2] == F], key=lambda k: k[3])
            m, e = err(d, ks, "load_at_fail")
            ax.errorbar([k[3] for k in ks], m, yerr=e, marker="o", color=FB_COL.get(F, C[3]), label=f"{F}-bit fp")
        ax.set_xscale("log")
        ax.set_title(f"{fmt_n(nb * 4)} slots ({'power of 2, XOR alt' if p2 else 'non-pow2, (h-i) mod m alt'})", fontsize=8)
        ax.set_xlabel("max kicks per insert")
    axes[0][0].set_ylabel("load at first insert failure")
    axes[0][0].legend()
    save(fig, "06_cuckoo_max_load.png")
    say("[maxload] load at first failure (median), by slots / fp bits / max kicks")
    for k in sorted(d):
        say(f"  {fmt_n(k[0] * 4):>6s} slots pow2={k[1]} f={k[2]:2d} kicks={k[3]:5d}: {med(d, k, 'load_at_fail'):.4f}"
            f"  ({med(d, k, 'kicks_per_insert'):.2f} kicks/insert overall)")


# ---------------------------------------------------------------------------
# 4. Thread scaling
# ---------------------------------------------------------------------------
def plot_threads(rows):
    d = agg(rows, ["n", "filter", "threads"], ["mops", "per_thread_mops", "phys_cores", "smt_threads"],
            "threads_summary.csv")
    ns = sorted({k[0] for k in d})
    filters = [f for f in FILT_ORDER if any(k[1] == f for k in d)]
    fig, axes = plt.subplots(2, len(ns), figsize=(4.4 * len(ns), 6.2), squeeze=False)
    for j, n in enumerate(ns):
        ax, ax2 = axes[0][j], axes[1][j]
        for f in filters:
            ks = sorted([k for k in d if k[0] == n and k[1] == f], key=lambda k: k[2])
            ts = [k[2] for k in ks]
            m, e = err(d, ks, "mops")
            ax.errorbar(ts, m, yerr=e, marker="o", color=FILT_COL[f], label=f)
            base = med(d, ks[0], "mops") if ks and ks[0][2] == 1 else np.nan
            ax2.plot(ts, np.array(m) / base, marker="o", color=FILT_COL[f], label=f)
        tmax = max(k[2] for k in d)
        ax2.plot([1, min(12, tmax)], [1, min(12, tmax)], color=MUTED, ls=":", lw=1, label="linear")
        for a in (ax, ax2):
            a.axvline(12.5, color=MUTED, lw=0.8, ls="--")
            a.set_xlabel("threads (1-12: one per physical core; 13-24: SMT siblings)")
        ax.set_title(f"n = {fmt_n(n)}: read-only lookups, aggregate")
        ax.set_ylabel("million lookups / s")
        ax2.set_title(f"n = {fmt_n(n)}: speedup over 1 thread")
        ax2.set_ylabel("speedup")
    axes[0][-1].legend(fontsize=7)
    fig.tight_layout()
    save(fig, "07_thread_scaling.png")
    say("[threads] aggregate Mops/s at 1 / 12 / max threads (speedup at 12, at max)")
    for n in ns:
        for f in filters:
            ks = sorted([k for k in d if k[0] == n and k[1] == f], key=lambda k: k[2])
            if not ks:
                continue
            one = med(d, ks[0], "mops")
            k12 = [k for k in ks if k[2] == 12]
            m12 = med(d, k12[0], "mops") if k12 else float("nan")
            mx = med(d, ks[-1], "mops")
            say(f"  n={fmt_n(n):4s} {f:10s} {one:8.1f} / {m12:8.1f} / {mx:8.1f} (T={ks[-1][2]})  "
                f"speedup {m12 / one:.2f}x @12, {mx / one:.2f}x @{ks[-1][2]}")


# ---------------------------------------------------------------------------
# XOR build
# ---------------------------------------------------------------------------
def plot_xorbuild(rows):
    d = agg(rows, ["n", "factor"], ["ok", "retries", "build_ms"], "xorbuild_summary.csv")
    g = defaultdict(list)
    for r in rows:
        g[(r["n"], r["factor"])].append(r)
    fig, axes = plt.subplots(1, 2, figsize=(8.4, 3.2))
    for i, n in enumerate(sorted({k[0] for k in g})):
        fs = sorted(f for (nn, f) in g if nn == n)
        succ = [np.mean([r["ok"] for r in g[(n, f)]]) for f in fs]
        att = [np.mean([r["retries"] + 1 for r in g[(n, f)] if r["ok"] == 1]) if any(r["ok"] for r in g[(n, f)]) else np.nan
               for f in fs]
        axes[0].plot(fs, succ, marker="o", color=C[i], label=f"n = {fmt_n(n)}")
        axes[1].plot(fs, att, marker="o", color=C[i], label=f"n = {fmt_n(n)}")
    for ax in axes:
        ax.axvline(1.23, color=MUTED, ls="--", lw=0.8)
        ax.set_xlabel("capacity factor (slots = factor x n + 32)")
    axes[0].set_ylabel("build success within 11 attempts")
    axes[1].set_ylabel("attempts needed (successful builds)")
    axes[0].set_title("XOR filter peeling success")
    axes[1].set_title("XOR filter construction attempts")
    axes[0].legend()
    fig.tight_layout()
    save(fig, "08_xor_build.png")
    say("[xorbuild] success rate by n and capacity factor")
    for (n, f) in sorted(g):
        say(f"  n={fmt_n(n):5s} factor {f:.2f}: success {np.mean([r['ok'] for r in g[(n, f)]]) * 100:5.1f}%  "
            f"mean retries {np.mean([r['retries'] for r in g[(n, f)]]):.2f}")


# ---------------------------------------------------------------------------
# 5. Pitfalls
# ---------------------------------------------------------------------------
def plot_pitfalls(rows):
    d = agg(rows, ["case", "variant", "metric"], ["value"], "pitfalls_summary.csv")
    v = lambda c, var, m: med(d, (c, var, m), "value")
    fig, axes = plt.subplots(1, 3, figsize=(12, 3.4))
    ax = axes[0]
    fl = sorted({k[1] for k in d if k[0] == "overlap"})
    x = np.arange(len(fl))
    ax.bar(x - 0.2, [v("overlap", f, "naive_fpr") * 100 for f in fl], 0.38, color=C[7], label="naive negatives (1% are members)")
    ax.bar(x + 0.2, [v("overlap", f, "true_fpr") * 100 for f in fl], 0.38, color=C[0], label="independent negatives")
    ax.scatter(x + 0.2, [v("overlap", f, "theory_fpr") * 100 for f in fl], color=INK, marker="_", s=200, label="theory")
    ax.set_xticks(x, fl)
    ax.set_ylabel("apparent FPR (%)")
    ax.set_title("(a) overlapping negative set inflates FPR")
    ax.legend(fontsize=6.5)
    ax = axes[1]
    vl = sorted({k[1] for k in d if k[0] == "bad_delete"})
    ax.bar(vl, [v("bad_delete", f, "false_neg_rate") * 100 for f in vl], color=C[3], width=0.5)
    for i, f in enumerate(vl):
        ax.text(i, v("bad_delete", f, "false_neg_rate") * 100, f"{v('bad_delete', f, 'false_neg_after'):.0f} keys lost",
                ha="center", va="bottom", fontsize=7, color=INK2)
    ax.set_ylabel("inserted keys now reported absent (%)")
    ax.set_title("(b) deleting 1M never-inserted keys (load 0.9)")
    ax = axes[2]
    labels = ["empty\np50", "empty\np99", "lookup\np50", "lookup\np99"]
    mets = ["empty_p50_ns", "empty_p99_ns", "lookup_p50_ns", "lookup_p99_ns"]
    x = np.arange(len(labels))
    ax.bar(x - 0.2, [v("timer", "rdtsc", m) for m in mets], 0.38, color=C[2], label="RDTSC (10 ns steps on Zen+)")
    ax.bar(x + 0.2, [v("timer", "qpc", m) for m in mets], 0.38, color=C[6], label="QueryPerformanceCounter (100 ns)")
    ax.axhline(v("timer", "batched", "ns_per_query"), color=INK, ls="--", lw=1, label="batched ns/query")
    ax.set_xticks(x, labels)
    ax.set_ylabel("ns")
    ax.set_title("(c) timer overhead/resolution (bbloom-t1, n=10M)")
    ax.legend(fontsize=6.5)
    fig.tight_layout()
    save(fig, "09_pitfalls.png")
    say("[pitfalls]")
    for f in fl:
        say(f"  overlap {f}: naive FPR {v('overlap', f, 'naive_fpr'):.5f} vs true {v('overlap', f, 'true_fpr'):.5f} "
            f"(contamination {v('overlap', f, 'contamination'):.4f})")
    for f in vl:
        say(f"  bad delete {f}: {v('bad_delete', f, 'bogus_deletes_succeeded'):.0f} of 1M bogus deletes 'succeeded', "
            f"{v('bad_delete', f, 'false_neg_after'):.0f} inserted keys lost ({v('bad_delete', f, 'false_neg_rate') * 100:.3f}%)")
    say(f"  duplicates: cuckoo12 accepts {v('duplicates', 'cuckoo12', 'copies_accepted_incl_stash'):.0f} copies of one key; "
        f"xor8 with 0.1% duplicates build_ok={v('duplicates', 'xor8 no-dedup', 'build_ok'):.0f} "
        f"(retries {v('duplicates', 'xor8 no-dedup', 'retries'):.0f}); with dedup build_ok={v('duplicates', 'xor8 dedup', 'build_ok'):.0f}")
    say(f"  timer: TSC median step {v('timer', 'rdtsc', 'tsc_median_step_ticks'):.0f} ticks = "
        f"{v('timer', 'rdtsc', 'tsc_median_step_ticks') / v('timer', 'rdtsc', 'tsc_ticks_per_ns'):.1f} ns; "
        f"empty RDTSC pair p50 {v('timer', 'rdtsc', 'empty_p50_ns'):.1f} ns; QPC distinct lookup values "
        f"{v('timer', 'qpc', 'distinct_values'):.0f}; lookup p50 rdtsc {v('timer', 'rdtsc', 'lookup_p50_ns'):.1f} / "
        f"qpc {v('timer', 'qpc', 'lookup_p50_ns'):.1f} ns vs batched {v('timer', 'batched', 'ns_per_query'):.1f} ns/query")
    hq = sorted({k[1] for k in d if k[0] == "hash_quality"})
    for var in hq:
        say(f"  hash {var:32s} build_ok {v('hash_quality', var, 'build_ok'):.0f}  fpr {v('hash_quality', var, 'measured_fpr'):.5f}"
            f"  insert_fail {v('hash_quality', var, 'insert_fail'):.0f}  fn {v('hash_quality', var, 'false_neg'):.0f}")


# ---------------------------------------------------------------------------
# Optional hardware counters
# ---------------------------------------------------------------------------
def plot_counters(rows):
    cols = [("l1d_demand_refills_per_lookup", "L1D refills"), ("l2_misses_from_l1d_per_lookup", "L2 misses"),
            ("l1d_refills_from_l3_or_other_ccx_per_lookup", "refills from L3/other CCX"),
            ("l2_dtlb_misses_per_lookup", "L2 DTLB misses")]
    cols = [c for c in cols if c[0] in rows[0]]
    ns = sorted({r["n"] for r in rows})
    fig, axes = plt.subplots(1, len(ns), figsize=(4.6 * len(ns), 3.3), sharey=True, squeeze=False)
    say("[counters] per lookup (uProf PCM, 50% negatives)")
    for ax, n in zip(axes[0], ns):
        rs = [r for r in rows if r["n"] == n]
        x = np.arange(len(rs))
        w = 0.8 / max(1, len(cols))
        for i, (c, lab) in enumerate(cols):
            ax.bar(x + (i - (len(cols) - 1) / 2) * w, [float(r[c]) for r in rs], w * 0.92, color=C[i], label=lab)
        ax.set_xticks(x, [r["filter"] for r in rs], rotation=30, fontsize=7)
        ax.set_title(f"n = {fmt_n(n)}: events per lookup")
        for r in rs:
            say(f"  n={fmt_n(n):4s} {r['filter']:10s} ns/lookup {float(r['ns_per_query']):6.2f}  " +
                "  ".join(f"{lab} {float(r[c]):.3f}" for c, lab in cols) +
                (f"  IPC {float(r['ipc']):.2f}" if "ipc" in r else ""))
    axes[0][0].set_ylabel("events per lookup")
    axes[0][-1].legend(fontsize=7)
    save(fig, "10_counters.png")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--data", default=os.path.join(ROOT, "data", "raw"))
    a = ap.parse_args()
    os.makedirs(PROC, exist_ok=True)
    for name, fn in (("space.csv", plot_space), ("lookup.csv", plot_lookup), ("dynamic.csv", plot_dynamic),
                     ("maxload.csv", plot_maxload), ("threads.csv", plot_threads), ("xorbuild.csv", plot_xorbuild),
                     ("pitfalls.csv", plot_pitfalls), ("counters.csv", plot_counters)):
        rows = load(a.data, name)
        if rows:
            fn(rows)
    envp = os.path.join(a.data, "env.txt")
    if os.path.exists(envp):
        SUMMARY.insert(0, "source: " + os.path.relpath(a.data, ROOT) + " | " +
                       " | ".join(l.strip() for l in open(envp) if l.startswith(("date", "measured core clock", "runs"))))
    with open(os.path.join(PROC, "summary.txt"), "w") as f:
        f.write("\n".join(SUMMARY) + "\n")
    print("wrote data/processed/summary.txt")


if __name__ == "__main__":
    main()
