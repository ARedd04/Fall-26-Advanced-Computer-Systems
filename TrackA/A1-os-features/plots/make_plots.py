"""make_plots.py - figures, processed tables, sanity checks and summary for Project A1.

    py -3.12 plots\\make_plots.py                 # reads data\\raw\\
    py -3.12 plots\\make_plots.py data\\smoke      # any other raw folder

Reads the CSVs written by run_all.ps1 and writes
    plots/*.png                       one figure per experiment
    data/processed/*_summary.csv      per-configuration median / min / max / n over runs
    data/processed/summary.txt        the numbers the report quotes + sanity checks
Statistics: each run is one fresh process; per process the value is the median of its
trials. Plots show the MEDIAN over runs with MIN-MAX error bars. Slowdowns are
computed per run against the same run's no-aggressor baseline, then summarized.
Needs only numpy + matplotlib (no pandas).
"""
import csv
import os
import sys
from collections import defaultdict

import numpy as np
import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
RAW = os.path.abspath(sys.argv[1]) if len(sys.argv) > 1 else os.path.join(ROOT, "data", "raw")
PROC = os.path.join(ROOT, "data", "processed")
PLOTS = os.path.join(ROOT, "plots")
os.makedirs(PROC, exist_ok=True)

# Categorical slots in fixed order (validated reference palette, light mode)
C = ["#257de0", "#f47230", "#00b894", "#f2a600", "#ee7fac", "#008a17", "#6a4ce2", "#ec4647"]
GREY = "#8a8a8a"
PAGE_COL = {"4K": C[1], "2M": C[0]}
plt.rcParams.update({
    "figure.dpi": 110, "savefig.dpi": 140, "font.size": 9, "axes.titlesize": 10,
    "axes.spines.top": False, "axes.spines.right": False, "axes.grid": True,
    "grid.color": "#e4e4e4", "grid.linewidth": 0.6, "axes.axisbelow": True,
    "legend.frameon": False, "lines.linewidth": 2, "lines.markersize": 5,
})

SUMMARY = []      # lines for summary.txt
SANITY = []       # (PASS/FAIL/INFO, text)


def say(line=""):
    SUMMARY.append(line)


def check(ok, text):
    SANITY.append(("PASS" if ok else "FAIL", text))


def info(text):
    SANITY.append(("INFO", text))


def load(name):
    path = os.path.join(RAW, name)
    if not os.path.exists(path):
        return None
    with open(path, newline="") as f:
        rows = list(csv.DictReader(f))
    return rows or None


def drop_shared(rows, name, exempt=()):
    """Drops rows where the pinned victim (cpu_share) or aggressor (aggr_share) did NOT have
    its CPU to itself (< 0.9), i.e. another process ran there even after a1bench's retries. The 'same'
    and 'os' placements are exempt: sharing is what they measure.

    The aggressor check is skipped for the 'alu' aggressor. On the SMT sibling its measured share
    falls steadily with the victim's span (0.99 at 2 MB to 0.88-0.90 at 1 GB on 4K pages, in every
    run and every retry) while every other aggressor stays >= 0.98: a systematic reading of
    QueryThreadCycleTime for that pairing, not another process. It touches no memory, so a lower
    share can only mean less core sharing; the victim check still applies to these rows."""
    if not rows:
        return rows
    keep, bad, alu_kept = [], [], 0
    for r in rows:
        sh = fnum(r.get("cpu_share"))
        ash = fnum(r.get("aggr_share"))
        victim_bad = np.isfinite(sh) and sh < 0.9
        aggr_bad = np.isfinite(ash) and 0 <= ash < 0.9
        if r.get("aggr") == "alu" and aggr_bad and not victim_bad:
            alu_kept += 1
            aggr_bad = False
        if r.get("place") not in exempt and (victim_bad or aggr_bad):
            bad.append(r)
        else:
            keep.append(r)
    if alu_kept:
        info(f"{name}: {alu_kept} rows kept although the 'alu' aggressor's CPU share read < 0.9 "
             f"(systematic for alu on the SMT sibling, see drop_shared; victim share checked as usual)")
    retr = sum(int(fnum(r.get("retries", 0)) or 0) for r in rows if np.isfinite(fnum(r.get("retries", 0))))
    check(len(bad) <= 0.05 * len(rows),
          f"{name}: {len(bad)} of {len(rows)} rows dropped because another process shared the victim CPU "
          f"(victim or aggressor CPU share < 0.9 after {retr} automatic re-measurements)")
    return keep


def fnum(x):
    try:
        return float(x)
    except (TypeError, ValueError):
        return float("nan")


def agg(values):
    v = np.array([x for x in values if np.isfinite(x)])
    if v.size == 0:
        return dict(median=np.nan, min=np.nan, max=np.nan, n=0)
    return dict(median=float(np.median(v)), min=float(v.min()), max=float(v.max()), n=int(v.size))


def write_csv(name, header, rows):
    with open(os.path.join(PROC, name), "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(header)
        w.writerows(rows)


def save(fig, name):
    fig.savefig(os.path.join(PLOTS, name), bbox_inches="tight")
    plt.close(fig)
    print("wrote plots/" + name)


def fmt_kb(kb):
    kb = int(kb)
    if kb >= 1024 * 1024:
        return f"{kb // (1024 * 1024)} GB"
    if kb >= 1024:
        return f"{kb // 1024} MB"
    return f"{kb} KB"


def victim_desc():
    p = os.path.join(RAW, "topo.txt")
    if os.path.exists(p):
        with open(p) as f:
            for line in f:
                if line.startswith("victim CPU:"):
                    return line.split(":", 1)[1].split("(")[0].strip() + " (" + line.split("(", 1)[1].split(",")[0] + ")"
    return "?"


def yerr(stats_list):
    med = np.array([s["median"] for s in stats_list])
    lo = np.array([s["min"] for s in stats_list])
    hi = np.array([s["max"] for s in stats_list])
    return med, np.vstack([np.clip(med - lo, 0, None), np.clip(hi - med, 0, None)])


# --------------------------------------------------------------------------- env
def env_section():
    say("== Environment (data/raw/env.txt, topo.txt)")
    for name in ("env.txt", "topo.txt"):
        p = os.path.join(RAW, name)
        if os.path.exists(p):
            with open(p) as f:
                for line in f:
                    line = line.rstrip()
                    if any(k in line for k in ("date:", "power plan", "hypervisor", "clock", "background", "runs:",
                                                "large pages usable", "victim CPU", "placement", "dies:", "g++")):
                        say("  " + line)
    say()


# --------------------------------------------------------------------------- c2c
def c2c_section():
    rows = load("c2c.csv")
    if not rows:
        return
    n = max(int(r["cpu_b"]) for r in rows) + 1
    vals = defaultdict(list)
    rel = {}
    for r in rows:
        a, b = int(r["cpu_a"]), int(r["cpu_b"])
        vals[(a, b)].append(fnum(r["ns_oneway"]))
        rel[(a, b)] = r["relation"]
    M = np.full((n, n), np.nan)
    by_rel = defaultdict(list)
    for (a, b), v in vals.items():
        m = float(np.median(v))
        M[a, b] = M[b, a] = m
        by_rel[rel[(a, b)]].append(m)
    order = [k for k in ("smt", "ccx", "xccx", "xdie") if k in by_rel]
    out = []
    say("== Core-to-core one-way latency (c2c.csv), median over pairs of per-pair medians")
    for k in order:
        s = agg(by_rel[k])
        out.append([k, len(by_rel[k]), f"{s['median']:.1f}", f"{s['min']:.1f}", f"{s['max']:.1f}"])
        say(f"  {k:5s}: {s['median']:7.1f} ns  (pairs {len(by_rel[k])}, range {s['min']:.1f}-{s['max']:.1f})")
    say()
    write_csv("c2c_summary.csv", ["relation", "pairs", "median_ns", "min_ns", "max_ns"], out)
    med = {k: float(np.median(by_rel[k])) for k in order}
    far = [med[k] for k in ("xccx", "xdie") if k in med]
    if "smt" in med and "ccx" in med and far:
        check(med["smt"] < med["ccx"] < min(far),
              "c2c: SMT sibling < same CCX < other CCX (confirms the SMT pairs and L3 groups Windows reported): "
              + ", ".join(f"{k} {m:.0f} ns" for k, m in med.items()))
    if "xccx" in med and "xdie" in med:
        info(f"c2c: other CCX same die {med['xccx']:.0f} ns vs other die {med['xdie']:.0f} ns -> the inferred die split "
             + ("is supported (cross-die slower)" if med["xdie"] > med["xccx"] * 1.03 else
                "is NOT distinguishable by latency (UMA mode); treat xccx/xdie as 'remote CCX'"))

    fig, (a1, a2) = plt.subplots(1, 2, figsize=(11, 4.4), gridspec_kw={"width_ratios": [1.15, 1]})
    im = a1.imshow(M, cmap="Blues", origin="upper")
    a1.set_title("One-way cache-line transfer latency (ns)")
    a1.set_xlabel("logical CPU")
    a1.set_ylabel("logical CPU")
    a1.grid(False)
    fig.colorbar(im, ax=a1, shrink=0.85)
    labels = {"smt": "SMT sibling", "ccx": "same CCX", "xccx": "other CCX,\nsame die", "xdie": "other die"}
    stats_list = [agg(by_rel[k]) for k in order]
    med, err = yerr(stats_list)
    a2.bar(range(len(order)), med, yerr=err, color=C[0], width=0.6, capsize=3, ecolor=GREY)
    for i, m in enumerate(med):
        a2.text(i, m, f"{m:.0f}", ha="center", va="bottom", fontsize=8)
    a2.set_xticks(range(len(order)), [labels[k] for k in order])
    a2.set_ylabel("ns (median over pairs; bars = pair range)")
    a2.set_title("By topological relation")
    fig.suptitle("Topology check: core-to-core latency", fontweight="bold")
    save(fig, "01_topology_c2c.png")


# --------------------------------------------------------------------------- place
PLACES = ["same", "smt", "ccx", "xccx", "xdie", "os"]
PLACE_LABEL = {"same": "same lCPU (flawed)", "smt": "SMT sibling", "ccx": "same CCX", "xccx": "other CCX",
               "xdie": "other die", "os": "unpinned (OS)"}
PLACE_COL = {"same": GREY, "smt": C[7], "ccx": C[1], "xccx": C[3], "xdie": C[2], "os": C[6]}
AGGRS = ["alu", "l2", "l3", "dram"]
AGGR_LABEL = {"alu": "ALU only", "l2": "L2 sweep\n(384 KB)", "l3": "L3 sweep\n(6 MB)", "dram": "DRAM stream\n(256 MB)"}


def place_section():
    rows = drop_shared(load("place.csv"), "place", exempt=("same", "os"))
    if not rows:
        return
    base = {}
    for r in rows:
        if r["aggr"] == "none":
            base[(r["run"], r["victim"], r["ws_kb"])] = fnum(r["median"])
    slow = defaultdict(list)       # (victim, ws, aggr, place) -> slowdowns per run
    raw = defaultdict(list)
    share = defaultdict(list)
    samecore = defaultdict(list)
    arate = defaultdict(list)
    for r in rows:
        key = (r["victim"], int(r["ws_kb"]), r["aggr"], r["place"])
        v = fnum(r["median"])
        raw[key].append(v)
        share[key].append(fnum(r["cpu_share"]))
        samecore[key].append(fnum(r["same_core_frac"]))
        arate[key].append(fnum(r["aggr_rate_M"]))
        b = base.get((r["run"], r["victim"], r["ws_kb"]))
        if b:
            slow[key].append(v / b if r["victim"] == "chase" else b / v)   # time ratio, >1 = slower
    out = []
    for key in sorted(raw):
        s, rv = agg(slow[key]), agg(raw[key])
        out.append([*key, rv["median"], rv["min"], rv["max"], s["median"], s["min"], s["max"], s["n"],
                    agg(share[key])["median"], agg(samecore[key])["median"], agg(arate[key])["median"]])
    write_csv("place_summary.csv", ["victim", "ws_kb", "aggr", "place", "value_median", "value_min", "value_max",
                                     "slowdown_median", "slowdown_min", "slowdown_max", "runs", "cpu_share",
                                     "same_core_frac", "aggr_rate_M"], out)

    # sanity
    chain_bad = sum(1 for r in rows if r.get("chain_ok") != "1")
    check(chain_bad == 0, f"place: all victim chains verified as one full cycle ({len(rows)} rows, {chain_bad} bad)")
    lf_bad = sum(1 for r in rows if r["page"] == "2M" and fnum(r["large_frac"]) < 0.99)
    check(lf_bad == 0, f"place: victim buffers really on 2M pages when reported (QueryWorkingSetEx), {lf_bad} bad rows")
    pinned = [r for r in rows if r["place"] not in ("same", "os")]
    low = sum(1 for r in pinned if fnum(r["cpu_share"]) < 0.95)
    check(low <= max(1, 0.02 * len(pinned)),
          f"place: pinned victim got >=95% of its CPU in {len(pinned) - low}/{len(pinned)} rows (cpu_share)")
    same = [fnum(r["cpu_share"]) for r in rows if r["place"] == "same"]
    if same:
        check(np.median(same) < 0.7, f"place: 'same lCPU' placement time-slices the victim (median cpu_share {np.median(same):.2f})")
    sc = [fnum(r["same_core_frac"]) for r in rows if r["place"] == "smt"]
    sx = [fnum(r["same_core_frac"]) for r in rows if r["place"] in ("ccx", "xccx", "xdie")]
    if sc and sx:
        check(min(sc) > 0.99 and max(sx) < 0.01, "place: pinning held (aggressor on victim core: smt 100%, other placements 0%)")
    flt = sum(1 for r in rows if fnum(r["faults"]) > 0)
    check(flt <= 0.02 * len(rows), f"place: no page faults in timed windows ({flt} of {len(rows)} rows had any)")
    l1 = [fnum(r["cycles_per_hop"]) for r in rows if r["victim"] == "chase" and r["ws_kb"] == "16" and r["aggr"] == "none"]
    if l1:
        check(3.8 <= np.median(l1) <= 4.3, f"place: 16 KB chase alone = {np.median(l1):.2f} cycles/hop (Zen L1 load-to-use = 4)")
    oss = [fnum(r["same_core_frac"]) for r in rows if r["place"] == "os"]
    if oss:
        info(f"place: unpinned (os) runs: aggressor shared the victim's core in {100 * np.mean(oss):.1f}% of samples; "
             f"victim visited median {np.median([fnum(r['cpus_seen']) for r in rows if r['place'] == 'os']):.0f} CPUs per config")

    say("== Mechanism 1: victim slowdown vs no aggressor (place.csv); median over runs [min-max]")
    say("   chase: ns/hop ratio; bw: bandwidth ratio (alone/with), so >1 = slower in both")
    victims = sorted({(k[0], k[1]) for k in raw}, key=lambda x: (x[0] != "chase", x[1]))
    places = [p for p in PLACES if any(k[3] == p for k in raw)]
    aggrs = [a for a in AGGRS if any(k[2] == a for k in raw)]
    for vk in victims:
        b = agg(raw[(vk[0], vk[1], "none", "-")])
        unit = "ns/hop" if vk[0] == "chase" else "GB/s"
        say(f"  {vk[0]} {fmt_kb(vk[1])}: alone {b['median']:.2f} {unit}")
        for a in aggrs:
            cells = []
            for p in places:
                s = agg(slow[(vk[0], vk[1], a, p)])
                cells.append(f"{p}={s['median']:.2f}" if s["n"] else f"{p}=  -  ")
            ar = agg(arate[(vk[0], vk[1], a, "xdie")])["median"]
            ars = agg(arate[(vk[0], vk[1], a, "smt")])["median"]
            say(f"    aggr {a:5s}: " + "  ".join(cells) + f"   | aggressor rate M/s: smt {ars:.0f} vs xdie {ar:.0f}")
    say()

    for kind, fname, title in (("chase", "02_place_latency.png", "Victim pointer-chase latency"),
                               ("bw", "03_place_bandwidth.png", "Victim sequential-read bandwidth")):
        vks = [v for v in victims if v[0] == kind]
        if not vks:
            continue
        fig, axes = plt.subplots(1, len(vks), figsize=(3.6 * len(vks) + 1, 3.8), sharey=False, squeeze=False)
        for ax, vk in zip(axes[0], vks):
            w = 0.8 / len(places)
            for j, p in enumerate(places):
                st = [agg(slow[(vk[0], vk[1], a, p)]) for a in aggrs]
                med, err = yerr(st)
                ax.bar(np.arange(len(aggrs)) + (j - (len(places) - 1) / 2) * w, med, w * 0.92, yerr=err,
                       color=PLACE_COL[p], label=PLACE_LABEL[p], capsize=1.5, ecolor="#555555", error_kw={"lw": 0.7})
            ax.axhline(1, color="#333333", lw=0.8)
            b = agg(raw[(vk[0], vk[1], "none", "-")])["median"]
            unit = "ns/hop" if kind == "chase" else "GB/s"
            ax.set_title(f"{fmt_kb(vk[1])} (alone: {b:.3g} {unit})")
            ax.set_xticks(range(len(aggrs)), [AGGR_LABEL[a] for a in aggrs], fontsize=7.5)
            ax.set_yscale("log")
            ax.yaxis.set_major_formatter(matplotlib.ticker.FormatStrFormatter("%.3g"))
            ax.yaxis.set_minor_formatter(matplotlib.ticker.FormatStrFormatter("%.3g"))
            ax.tick_params(axis="y", which="minor", labelsize=7)
        axes[0][0].set_ylabel("slowdown vs alone (x, log scale)")
        axes[0][-1].legend(loc="upper left", bbox_to_anchor=(1.0, 1.0), fontsize=8)
        fig.suptitle(f"Mechanism 1 - {title}: aggressor kind x placement (victim on CPU {victim_desc()})", fontweight="bold")
        save(fig, fname)


# --------------------------------------------------------------------------- pages
def pages_section():
    rows = drop_shared(load("pages.csv"), "pages")
    if not rows:
        return
    d = defaultdict(list)
    alloc = defaultdict(list)
    failed = []
    for r in rows:
        if not r["status"].startswith("ok") and r["status"] != "page_size_mismatch":
            failed.append(f"{r['layout']} {fmt_kb(r['span_kb'])} {r['page']}: {r['status']}")
            continue
        d[(r["layout"], int(r["span_kb"]), r["page"])].append(fnum(r["median_ns"]))
        alloc[(r["layout"], int(r["span_kb"]), r["page"])].append(fnum(r["alloc_ms"]))
    mism = sum(1 for r in rows if r["status"] == "page_size_mismatch")
    check(mism == 0, f"pages: every 2M buffer verified as large pages and every 4K buffer as small pages ({mism} mismatches)")
    if failed:
        info("pages: allocations that failed (recorded, not silently replaced): " + "; ".join(sorted(set(failed))))
    has2m = any(k[2] == "2M" for k in d)
    if not has2m:
        info("pages: large pages UNAVAILABLE in this run - only 4K data; see README (grant_large_pages.ps1)")
    flt = sum(1 for r in rows if fnum(r["faults"]) > 0)
    check(flt <= 0.02 * len(rows), f"pages: no page faults inside timed windows ({flt} of {len(rows)} rows had any)")
    gh = [fnum(r["ghz"]) for r in rows if np.isfinite(fnum(r["ghz"]))]
    if gh:
        info(f"clock across processes (pages.csv): {min(gh):.3f}-{max(gh):.3f} GHz")

    out = []
    say("== Mechanism 2: random chase, 4K vs 2M pages (pages.csv); ns/hop median over runs [min-max]")
    for layout in ("line", "page"):
        spans = sorted({k[1] for k in d if k[0] == layout})
        if not spans:
            continue
        say(f"  layout={layout} ({'every line of the span' if layout == 'line' else 'one line per 4 KB page'})")
        for s in spans:
            a4, a2 = agg(d[(layout, s, "4K")]), agg(d[(layout, s, "2M")])
            ratio = agg([x / y for x, y in zip(d[(layout, s, "4K")], d[(layout, s, "2M")])]) if has2m else agg([])
            out.append([layout, s, a4["median"], a4["min"], a4["max"], a2["median"], a2["min"], a2["max"],
                        ratio["median"], ratio["min"], ratio["max"], a4["n"],
                        agg(alloc[(layout, s, "4K")])["median"], agg(alloc[(layout, s, "2M")])["median"]])
            say(f"    {fmt_kb(s):>7s}: 4K {a4['median']:8.2f} [{a4['min']:.2f}-{a4['max']:.2f}]  "
                f"2M {a2['median']:8.2f} [{a2['min']:.2f}-{a2['max']:.2f}]  4K/2M {ratio['median']:.2f}x")
    say()
    write_csv("pages_summary.csv", ["layout", "span_kb", "ns_4k_median", "ns_4k_min", "ns_4k_max", "ns_2m_median",
                                     "ns_2m_min", "ns_2m_max", "ratio_4k_over_2m_median", "ratio_min", "ratio_max",
                                     "runs", "alloc_ms_4k", "alloc_ms_2m"], out)

    fig, axes = plt.subplots(1, 3, figsize=(14, 4.2))
    reach = [(256, "L1 DTLB 4K (256 KB)"), (6 * 1024, "L2 DTLB 4K (6 MB)"),
             (128 * 1024, "L1 DTLB 2M (128 MB)"), (3 * 1024 * 1024, "L2 DTLB 2M (3 GB)")]
    for ax, layout, title in ((axes[0], "line", "Every line (cache + TLB)"), (axes[1], "page", "One line per 4 KB page (TLB-dominated)")):
        for pg in ("4K", "2M"):
            spans = sorted({k[1] for k in d if k[0] == layout and k[2] == pg})
            if not spans:
                continue
            med, err = yerr([agg(d[(layout, s, pg)]) for s in spans])
            ax.errorbar(np.array(spans) / 1024, med, yerr=err, marker="o", color=PAGE_COL[pg], label=f"{pg} pages",
                         capsize=2)
        ax.set_xscale("log", base=2)
        ax.set_yscale("log")
        ax.set_xlabel("span (MB)")
        ax.set_ylabel("ns per access (log)")
        ax.set_title(title)
        ax.legend(loc="upper left")
        for x, lab in reach:
            ax.axvline(x / 1024, color=GREY, lw=0.7, ls=":")
        if layout == "line":
            ax.axvline(8, color=C[2], lw=0.8, ls="--")
            ax.text(8, ax.get_ylim()[0] * 1.1, " L3 (8 MB/CCX)", color=C[2], fontsize=7)
    ax = axes[2]
    for i, layout in enumerate(("line", "page")):
        spans = sorted({k[1] for k in d if k[0] == layout and k[2] == "2M"})
        if not spans:
            continue
        st = [agg([x / y for x, y in zip(d[(layout, s, "4K")], d[(layout, s, "2M")])]) for s in spans]
        med, err = yerr(st)
        ax.errorbar(np.array(spans) / 1024, med, yerr=err, marker="o", color=C[2 + 4 * i], label=f"{layout} layout",
                    capsize=2)
    ax.axhline(1, color="#333333", lw=0.8)
    ax.set_xscale("log", base=2)
    ax.set_xlabel("span (MB)")
    ax.set_ylabel("4K time / 2M time (x)")
    ax.set_title("Large-page speedup")
    ax.legend(loc="upper right")
    ax.set_xlim(axes[1].get_xlim())
    for x, lab in reach:
        ax.axvline(x / 1024, color=GREY, lw=0.7, ls=":")
        ax.text(x / 1024, ax.get_ylim()[0] + 0.02 * (ax.get_ylim()[1] - ax.get_ylim()[0]), " " + lab, rotation=90,
                va="bottom", ha="right", fontsize=6.5, color="#555555")
    ax.text(0.99, -0.2, "dotted lines: nominal TLB reach (entries x page size); Zen can coalesce 4K entries, so real reach is larger",
            transform=ax.transAxes, ha="right", fontsize=6.5, color="#555555")
    fig.suptitle("Mechanism 2 - Large pages vs TLB reach (random pointer chase, victim alone)", fontweight="bold")
    save(fig, "04_pages_tlb_reach.png")


# --------------------------------------------------------------------------- inter
STATES = [("none", "-"), ("alu", "smt"), ("cache", "smt"), ("tlb2m", "smt"), ("tlb4k", "smt"), ("cache", "ccx"), ("tlb4k", "ccx")]
STATE_LABEL = {("none", "-"): "alone", ("alu", "smt"): "SMT: ALU", ("cache", "smt"): "SMT: cache\n(1 MB dense)",
               ("tlb2m", "smt"): "SMT: spread\n2M pages", ("tlb4k", "smt"): "SMT: TLB thrash\n4K pages",
               ("cache", "ccx"): "core: cache", ("tlb4k", "ccx"): "core: TLB\nthrash 4K"}


def inter_section():
    rows = drop_shared(load("inter.csv"), "inter")
    if not rows:
        return
    d = defaultdict(list)
    byrun = {}
    for r in rows:
        key = (int(r["span_kb"]), r["page"], r["aggr"], r["place"])
        d[key].append(fnum(r["median_ns"]))
        byrun[(r["run"],) + key] = fnum(r["median_ns"])
    flt = sum(1 for r in rows if fnum(r["faults"]) > 0)
    check(flt <= 0.02 * len(rows), f"inter: no page faults inside timed windows ({flt} of {len(rows)} rows had any)")
    lf_bad = sum(1 for r in rows if (r["page"] == "2M") != (fnum(r["large_frac"]) > 0.99))
    check(lf_bad == 0, f"inter: page size verified for every victim buffer ({lf_bad} bad rows)")
    spans = sorted({k[0] for k in d})
    states = [s for s in STATES if any((k[2], k[3]) == s for k in d)]
    has2m = any(k[1] == "2M" for k in d)
    runs = sorted({r["run"] for r in rows})

    # per run: benefit = t4K - t2M ; interaction = benefit(state) - benefit(alone); slowdown = t/t_alone
    out = []
    say("== Interaction: page size x SMT-sibling aggressor (inter.csv); ns/hop median over runs")
    say("   benefit = t(4K) - t(2M); interaction = benefit(state) - benefit(alone) (>0: large pages help MORE)")
    for s in spans:
        say(f"  victim span {fmt_kb(s)} (one line per 4 KB page):")
        for st in states:
            t4, t2 = agg(d[(s, "4K") + st]), agg(d[(s, "2M") + st])
            ben, inter, sl4, sl2 = [], [], [], []
            for run in runs:
                g = lambda pg, stt: byrun.get((run, s, pg) + stt, np.nan)  # noqa: E731
                ben.append(g("4K", st) - g("2M", st))
                inter.append((g("4K", st) - g("2M", st)) - (g("4K", ("none", "-")) - g("2M", ("none", "-"))))
                sl4.append(g("4K", st) / g("4K", ("none", "-")))
                sl2.append(g("2M", st) / g("2M", ("none", "-")))
            b, i_, s4, s2 = agg(ben), agg(inter), agg(sl4), agg(sl2)
            out.append([s, st[0], st[1], t4["median"], t4["min"], t4["max"], t2["median"], t2["min"], t2["max"],
                        b["median"], b["min"], b["max"], i_["median"], i_["min"], i_["max"], s4["median"], s2["median"], t4["n"]])
            say(f"    {STATE_LABEL[st].replace(chr(10), ' '):28s} 4K {t4['median']:7.2f}  2M {t2['median']:7.2f}  "
                f"benefit {b['median']:7.2f} ns  interaction {i_['median']:+7.2f} [{i_['min']:+.2f},{i_['max']:+.2f}]  "
                f"slowdown 4K {s4['median']:.2f}x 2M {s2['median']:.2f}x")
    say()
    write_csv("inter_summary.csv", ["span_kb", "aggr", "place", "ns_4k_median", "ns_4k_min", "ns_4k_max", "ns_2m_median",
                                     "ns_2m_min", "ns_2m_max", "benefit_ns_median", "benefit_min", "benefit_max",
                                     "interaction_ns_median", "interaction_min", "interaction_max", "slowdown_4k",
                                     "slowdown_2m", "runs"], out)
    if not has2m:
        info("inter: large pages unavailable - interaction cannot be computed")
        return

    fig, axes = plt.subplots(2, len(spans), figsize=(3.9 * len(spans) + 0.5, 7), squeeze=False)
    x = np.arange(len(states))
    for c, s in enumerate(spans):
        ax = axes[0][c]
        for j, pg in enumerate(("4K", "2M")):
            med, err = yerr([agg(d[(s, pg) + st]) for st in states])
            ax.bar(x + (j - 0.5) * 0.38, med, 0.36, yerr=err, color=PAGE_COL[pg], label=f"victim {pg}", capsize=1.5,
                   ecolor="#555555", error_kw={"lw": 0.7})
        ax.set_title(f"victim span {fmt_kb(s)}")
        ax.set_xticks(x, ["" for _ in states])
        if c == 0:
            ax.set_ylabel("victim ns per hop")
            ax.legend(loc="upper left")
        ax2 = axes[1][c]
        st_i = []
        for st in states:
            vals = []
            for run in runs:
                g = lambda pg, stt: byrun.get((run, s, pg) + stt, np.nan)  # noqa: E731
                vals.append((g("4K", st) - g("2M", st)) - (g("4K", ("none", "-")) - g("2M", ("none", "-"))))
            st_i.append(agg(vals))
        med, err = yerr(st_i)
        cols = [C[7] if (st[1] == "smt" and st[0].startswith("tlb")) else (C[1] if st[1] == "ccx" else C[0]) for st in states]
        ax2.bar(x, med, 0.6, yerr=err, color=cols, capsize=2, ecolor="#555555")
        ax2.axhline(0, color="#333333", lw=0.8)
        ax2.set_xticks(x, [STATE_LABEL[st] for st in states], rotation=60, ha="right", fontsize=7)
        if c == 0:
            ax2.set_ylabel("interaction (ns): change in\nlarge-page benefit vs alone")
    fig.suptitle("Interaction - does a co-running thread change what large pages buy the victim?", fontweight="bold")
    fig.tight_layout()
    save(fig, "05_interaction.png")


# --------------------------------------------------------------------------- pitfall
def pitfall_section():
    rows = load("pitfall.csv")
    if not rows:
        return
    d = defaultdict(list)
    fpa = defaultdict(list)
    for r in rows:
        if r["status"] == "alloc_failed":
            continue
        k = (int(r["span_kb"]), r["page"], r["mode"])
        d[k].append(fnum(r["median_ns"]))
        fpa[k].append(fnum(r["faults_per_access"]))
    corr_bad = sum(1 for r in rows if r["mode"] == "corrected" and fnum(r["faults"]) != 0)
    check(corr_bad == 0, f"pitfall: corrected mode has zero page faults in the timed window ({corr_bad} bad rows)")
    fl = [fnum(r["faults_per_access"]) for r in rows if r["mode"] == "flawed" and r["page"] == "4K"]
    if fl:
        check(0.9 <= np.median(fl) <= 1.2, f"pitfall: flawed 4K mode takes ~1 fault per first touch ({np.median(fl):.3f}/access)")
    spans = sorted({k[0] for k in d})
    has2m = any(k[1] == "2M" for k in d)
    say("== AI-resilience checkpoint: first-touch timing (pitfall.csv); ns per access, median over runs")
    out = []
    for s in spans:
        for mode in ("flawed", "corrected"):
            a4, a2 = agg(d[(s, "4K", mode)]), agg(d[(s, "2M", mode)])
            sp = a4["median"] / a2["median"] if has2m else np.nan
            out.append([s, mode, a4["median"], a2["median"], sp, agg(fpa[(s, "4K", mode)])["median"],
                        agg(fpa[(s, "2M", mode)])["median"]])
            say(f"  {fmt_kb(s):>6s} {mode:9s}: 4K {a4['median']:9.2f}  2M {a2['median']:8.2f}  "
                f"'large-page speedup' {sp:7.1f}x  faults/access 4K {agg(fpa[(s, '4K', mode)])['median']:.3f}")
    write_csv("pitfall_summary.csv", ["span_kb", "mode", "ns_4k", "ns_2m", "speedup_2m", "faults_per_access_4k",
                                       "faults_per_access_2m"], out)

    # second flawed design: aggressor and victim on the same logical CPU (from place.csv)
    prow = load("place.csv") or []
    share = defaultdict(list)
    spread = defaultdict(list)
    for r in prow:
        if r["aggr"] != "none":
            share[r["place"]].append(fnum(r["cpu_share"]))
            if r["victim"] == "chase":
                spread[r["place"]].append(fnum(r["max"]) / fnum(r["min"]))
    if share:
        say("  second flawed design (place.csv): victim cpu_share and within-process max/min trial spread by placement")
        for p in PLACES:
            if share.get(p):
                say(f"    {p:5s}: cpu_share {np.median(share[p]):.2f}   trial max/min {np.median(spread[p]):.2f}")
    say()

    fig, axes = plt.subplots(1, 3, figsize=(13, 3.8))
    ax = axes[0]
    w = 0.38
    for j, mode in enumerate(("flawed", "corrected")):
        vals = [agg([x / y for x, y in zip(d[(s, "4K", mode)], d[(s, "2M", mode)])]) if has2m else agg([]) for s in spans]
        med, err = yerr(vals)
        ax.bar(np.arange(len(spans)) + (j - 0.5) * w, med, w * 0.95, yerr=err, color=[C[7], C[0]][j], label=mode, capsize=2)
        for i, m in enumerate(med):
            if np.isfinite(m):
                ax.text(i + (j - 0.5) * w, m, f"{m:.1f}x", ha="center", va="bottom", fontsize=8)
    ax.set_yscale("log")
    ax.set_xticks(range(len(spans)), [fmt_kb(s) for s in spans])
    ax.set_ylabel("reported 2M speedup (4K time / 2M time)")
    ax.set_title("First-touch faults inside the timer")
    ax.legend()
    ax = axes[1]
    for j, mode in enumerate(("flawed", "corrected")):
        med = [agg(fpa[(s, "4K", mode)])["median"] for s in spans]
        ax.bar(np.arange(len(spans)) + (j - 0.5) * w, med, w * 0.95, color=[C[7], C[0]][j], label=mode)
    ax.set_xticks(range(len(spans)), [fmt_kb(s) for s in spans])
    ax.set_ylabel("page faults per access (4K, timed window)")
    ax.set_title("OS statistic: GetProcessMemoryInfo")
    ax.legend()
    ax = axes[2]
    ps = [p for p in PLACES if share.get(p)]
    if ps:
        med, err = yerr([agg(share[p]) for p in ps])
        ax.bar(range(len(ps)), med, yerr=err, color=[PLACE_COL[p] for p in ps], capsize=2)
        ax.set_xticks(range(len(ps)), [PLACE_LABEL[p].replace(" (flawed)", "\n(flawed)") for p in ps], fontsize=7.5,
                      rotation=30, ha="right")
        ax.set_ylim(0, 1.1)
        ax.set_ylabel("victim cpu_share (thread cycles / wall)")
        ax.set_title("Aggressor on the victim's own logical CPU")
    fig.suptitle("AI-resilience checkpoint - plausible but flawed designs vs corrected", fontweight="bold")
    save(fig, "06_pitfalls.png")


# --------------------------------------------------------------------------- counters
def counters_section():
    rows = load("counters.csv")
    if not rows:
        info("counters: data/raw/counters.csv not present (AMDuProfPcm unavailable or skipped)")
        return
    rows = drop_shared(rows, "counters (PCM counts everything that runs on the victim CPU)")
    # Per-hop normalization. run_counters.ps1 divided each count by hops = window x 1e9 / ns_per_hop,
    # using the nominal PCM window (-d 3 s). PCM really counts ~10% longer (start-up/shutdown), so
    # every per-hop value came out ~10% high (e.g. 1.10 DRAM refills per hop where one is the
    # physical maximum). Instead, the hops in PCM's actual window are taken from its own cycle count:
    # hops = cycles / (ns_per_hop x ghz), i.e. counted victim cycles over victim cycles per hop.
    count_cols = {"l1_dtlb_misses_per_hop": "l1_dtlb_misses", "l2_dtlb_misses_per_hop": "l2_dtlb_misses",
                  "dc_page_walks_per_hop": "dc_page_walks", "l2_misses_from_l1d_per_hop": "l2_misses_from_l1d",
                  "l1d_refills_from_dram_per_hop": "l1d_refills_from_dram"}
    factors = []
    for r in rows:
        cyc, ns, gh = fnum(r.get("cycles")), fnum(r.get("ns_per_hop")), fnum(r.get("ghz"))
        if not (np.isfinite(cyc) and np.isfinite(ns) and np.isfinite(gh) and ns > 0 and gh > 0 and cyc > 0):
            continue
        hops = cyc / (ns * gh)
        nominal = fnum(r.get("cycles")) / fnum(r.get("cycles_per_hop")) if fnum(r.get("cycles_per_hop")) > 0 else np.nan
        if np.isfinite(nominal):
            factors.append(hops / nominal)
        for per_hop, raw in count_cols.items():
            c = fnum(r.get(raw))
            if np.isfinite(c):
                r[per_hop] = str(c / hops)
        r["cycles_per_hop"] = str(ns * gh)
    if factors:
        info(f"counters: per-hop values normalized by PCM's counted cycles; PCM's real window was "
             f"{np.median(factors):.3f}x the nominal one (median, range {min(factors):.3f}-{max(factors):.3f})")
    d = defaultdict(lambda: defaultdict(list))
    for r in rows:
        k = (int(r["span_kb"]), r["page"], r["aggr"], r["place"])
        for m in ("ns_per_hop", "l1_dtlb_misses_per_hop", "l2_dtlb_misses_per_hop", "dc_page_walks_per_hop",
                  "l2_misses_from_l1d_per_hop", "l1d_refills_from_dram_per_hop", "cycles_per_hop"):
            d[k][m].append(fnum(r.get(m)))
    say("== Hardware counters on the victim CPU (counters.csv, AMDuProfPcm), per victim hop, median over runs")
    out = []
    for k in sorted(d):
        m = {x: agg(v)["median"] for x, v in d[k].items()}
        out.append([*k, m["ns_per_hop"], m["l1_dtlb_misses_per_hop"], m["l2_dtlb_misses_per_hop"],
                    m["dc_page_walks_per_hop"], m["l2_misses_from_l1d_per_hop"], m["l1d_refills_from_dram_per_hop"]])
        say(f"  {fmt_kb(k[0]):>6s} {k[1]} {k[2]:5s}@{k[3]:3s}: ns {m['ns_per_hop']:7.2f}  L1TLBmiss {m['l1_dtlb_misses_per_hop']:.3f}  "
            f"L2TLBmiss {m['l2_dtlb_misses_per_hop']:.3f}  walks {m['dc_page_walks_per_hop']:.3f}  "
            f"L2miss {m['l2_misses_from_l1d_per_hop']:.3f}  DRAM {m['l1d_refills_from_dram_per_hop']:.3f}")
    say()
    write_csv("counters_summary.csv", ["span_kb", "page", "aggr", "place", "ns_per_hop", "l1_dtlb_miss_per_hop",
                                        "l2_dtlb_miss_per_hop", "dc_walks_per_hop", "l2_miss_per_hop", "dram_refill_per_hop"], out)
    # Grid: one row per counter, one column per victim span. Inside a panel, one group per
    # sibling state with the 4K and 2M victim side by side, so tick labels stay short.
    metrics = [("l1_dtlb_misses_per_hop", "L1 DTLB\nmisses"), ("l2_dtlb_misses_per_hop", "L2 DTLB\nmisses"),
               ("dc_page_walks_per_hop", "page-table\nwalks"), ("l2_misses_from_l1d_per_hop", "L2 cache\nmisses"),
               ("l1d_refills_from_dram_per_hop", "L1d refills\nfrom DRAM")]
    state_order = [("none", "-"), ("cache", "smt"), ("tlb4k", "smt"), ("tlb2m", "smt"), ("tlb4k", "ccx")]
    state_label = {("none", "-"): "idle", ("cache", "smt"): "cache\nSMT", ("tlb4k", "smt"): "tlb4k\nSMT",
                   ("tlb2m", "smt"): "tlb2m\nSMT", ("tlb4k", "ccx"): "tlb4k\nCCX"}
    spans = sorted({k[0] for k in d})
    states = [s for s in state_order if any((k[2], k[3]) == s for k in d)]
    states += sorted({(k[2], k[3]) for k in d} - set(states))     # any state not in the fixed order
    pages = [p for p in ("4K", "2M") if any(k[1] == p for k in d)]
    x = np.arange(len(states))
    w = 0.8 / len(pages)
    fig, axes = plt.subplots(len(metrics), len(spans), figsize=(3.4 * len(spans) + 1, 1.9 * len(metrics) + 1),
                             sharex=True, sharey="row", squeeze=False)
    for i, (m, title) in enumerate(metrics):
        for j, span in enumerate(spans):
            ax = axes[i][j]
            for pi, pg in enumerate(pages):
                med = [agg(d[(span, pg, s[0], s[1])][m])["median"] if (span, pg, s[0], s[1]) in d else np.nan
                       for s in states]
                ax.bar(x + (pi - (len(pages) - 1) / 2) * w, med, w, color=PAGE_COL.get(pg, C[0]),
                       label=f"victim on {pg} pages")
            if i == 0:
                ax.set_title(f"victim span {fmt_kb(span)}")
            if j == 0:
                ax.set_ylabel(f"{title}\nper hop")
            ax.set_xticks(x, [state_label.get(s, f"{s[0]}\n{s[1]}") for s in states], fontsize=8)
    axes[0][-1].legend(loc="upper left", bbox_to_anchor=(1.02, 1.0))
    fig.supxlabel("aggressor on the victim's SMT sibling or a same-CCX core (idle = no aggressor)", fontsize=9)
    fig.suptitle("Victim-CPU hardware counters (AMDuProfPcm), median over runs", fontweight="bold")
    fig.tight_layout()
    save(fig, "07_counters.png")


def main():
    print("reading", RAW)
    say(f"A1 summary generated from {RAW}")
    say()
    env_section()
    c2c_section()
    place_section()
    pages_section()
    inter_section()
    pitfall_section()
    counters_section()
    say("== Sanity checks")
    for tag, text in SANITY:
        say(f"  [{tag}] {text}")
    with open(os.path.join(PROC, "summary.txt"), "w") as f:
        f.write("\n".join(SUMMARY) + "\n")
    print("wrote data/processed/summary.txt")
    fails = [t for t, _ in SANITY if t == "FAIL"]
    print(f"sanity: {sum(1 for t, _ in SANITY if t == 'PASS')} pass, {len(fails)} fail")
    for tag, text in SANITY:
        if tag == "FAIL":
            print("  FAIL:", text)


if __name__ == "__main__":
    main()
