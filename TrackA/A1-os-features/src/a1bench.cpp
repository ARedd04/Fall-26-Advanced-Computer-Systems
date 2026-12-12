// a1bench.cpp - Project A1: thread placement / SMT interference, large pages / TLB reach,
// and their interaction, on Windows (AMD Threadripper 2920X, Zen+).
//
// Usage (every mode appends CSV rows to --out; progress goes to stderr):
//   a1bench topo                              topology, chosen placements, large-page status
//   a1bench calib                             measured core clock (GHz)
//   a1bench c2c     --out f --run r           core-to-core cache-line ping-pong, all CPU pairs
//   a1bench place   --out f --run r           Mechanism 1: victim x aggressor x placement
//   a1bench pages   --out f --run r           Mechanism 2: 4K vs 2M pages, span sweep
//   a1bench inter   --out f --run r           Interaction: page size x SMT-sibling aggressor
//   a1bench pitfall --out f --run r           AI-resilience checkpoint: first-touch timing
//   a1bench one --span-mb S --page 4k|2m --aggr A --place P --seconds N
//                                             one interaction config for run_counters.ps1
//                                             (prints READY, then a RESULT line)
// Common options:
//   --trials N      timed trials per configuration (default 9)
//   --target-ms T   length of one trial (default 30)
//   --victim-cpu C  victim logical CPU (default: first CPU of core 1)
//   --quick         fewer sizes/configurations (smoke test)
//
// Design notes
//   * Victim = main thread, pinned (SetThreadGroupAffinity) at HIGH priority class.
//     Aggressor = second thread pinned to the CPU of the chosen placement, started
//     before and stopped after the victim's timed window; its own throughput is
//     recorded so slowdowns can be checked from both sides.
//   * Configurations inside one process run in a seeded random order (changes per
//     run) so slow drifts (temperature, background tasks) do not line up with one
//     configuration. Each run is a fresh process with fresh buffers and chains.
//   * Every chain is verified to be one cycle through all nodes before timing. Each
//     2M buffer is checked with QueryWorkingSetEx (large_frac must be ~1; 4K must be 0).
//   * OS statistics per row: victim cpu_share (QueryThreadCycleTime / wall time),
//     page faults in the timed window, CPUs the victim ran on, and how often the
//     aggressor was on the victim's core.
#include "common.h"

using namespace a1;
using std::string;
using std::vector;

// ------------------------------------------------------------------ arguments
struct Args {
    std::map<string, string> kv;
    std::set<string> flags;
    string mode;
    Args(int argc, char** argv) {
        if (argc > 1) mode = argv[1];
        for (int i = 2; i < argc; i++) {
            string a = argv[i];
            if (a.rfind("--", 0) != 0) die("bad argument " + a);
            a = a.substr(2);
            if (i + 1 < argc && string(argv[i + 1]).rfind("--", 0) != 0) kv[a] = argv[++i];
            else flags.insert(a);
        }
    }
    string s(const string& k, const string& d = "") const { auto it = kv.find(k); return it == kv.end() ? d : it->second; }
    double d(const string& k, double def) const { auto it = kv.find(k); return it == kv.end() ? def : atof(it->second.c_str()); }
    int i(const string& k, int def) const { return (int)d(k, def); }
    bool has(const string& k) const { return flags.count(k) > 0; }
};

struct Ctx {
    Topology T;
    int vcpu = 2;
    std::map<string, int> partners;
    bool lp = false;
    string lp_reason;
    double ghz = 0;
    int run = 1;
    uint64_t seed = 0;
    int trials = 9;
    double target_ms = 30;
    bool quick = false;
    string out;
};

static Ctx setup(const Args& a, bool need_out = true) {
    Ctx c;
    c.T = discover_topology();
    int vcore = std::min<int>(1, (int)c.T.core_cpus.size() - 1);
    c.vcpu = a.i("victim-cpu", first_cpu_of_core(c.T, vcore));
    if (c.vcpu < 0 || c.vcpu >= (int)c.T.cpu.size()) die("bad --victim-cpu");
    c.partners = partner_cpus(c.T, c.vcpu);
    c.lp = enable_large_pages(&c.lp_reason);
    c.run = a.i("run", 1);
    c.seed = 12345 + 1000ull * c.run;
    c.trials = a.i("trials", 9);
    c.target_ms = a.d("target-ms", 30);
    c.quick = a.has("quick");
    c.out = a.s("out");
    if (need_out && c.out.empty()) die("--out is required");
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    pin_self(c.T, c.vcpu);
    c.ghz = calibrate_ghz();
    fprintf(stderr, "[%s run %d] victim CPU %d, clock %.3f GHz, large pages: %s\n", a.mode.c_str(), c.run, c.vcpu,
            c.ghz, c.lp ? "yes" : c.lp_reason.c_str());
    return c;
}

template <class V> static void shuffle_seeded(V& v, uint64_t seed) {
    std::mt19937_64 rng(seed);
    std::shuffle(v.begin(), v.end(), rng);
}

// Hops per chunk so one chunk lasts roughly 0.3-1 ms at the expected latency
static size_t chunk_hops(size_t cache_footprint) {
    if (cache_footprint <= 32 * KiB) return 1 << 19;
    if (cache_footprint <= 512 * KiB) return 1 << 17;
    if (cache_footprint <= 8 * MiB) return 1 << 15;
    return 1 << 12;
}

// Re-measures when the pinned victim or aggressor did not have its CPU to itself
// (cpu_share or aggr_share < 0.9: some other process ran there during the window). Up to 2 retries; the
// number of retries is written to the row and make_plots.py drops rows that are still
// contaminated. Not applied to the "same" and "os" placements, where sharing is the
// point of the measurement.
static VictimResult measure_guarded(const Ctx& c, const std::function<uint64_t()>& chunk, const Aggressor* ag,
                                    bool guard, int& retries) {
    retries = 0;
    VictimResult r = measure_victim(c.T, chunk, c.trials, c.target_ms, ag);
    auto shared = [&] { return r.cpu_share < 0.9 || (r.aggr_share >= 0 && r.aggr_share < 0.9); };
    while (guard && shared() && retries < 2) {
        retries++;
        fprintf(stderr, "    CPU shared with another process (victim %.2f, aggressor %.2f) - re-measuring (%d/2)\n",
                r.cpu_share, r.aggr_share, retries);
        Sleep(50);
        r = measure_victim(c.T, chunk, c.trials, c.target_ms, ag);
    }
    return r;
}

static string fmt_place_cpu(int cpu) { return cpu < 0 ? "any" : std::to_string(cpu); }

// ------------------------------------------------------------------ topo
static int mode_topo(const Args& a) {
    Ctx c = setup(a, false);
    printf("%s", describe(c.T).c_str());
    printf("victim CPU: %d (core %d, L3 group %d, die %d)\n", c.vcpu, c.T.cpu[c.vcpu].core, c.T.cpu[c.vcpu].l3,
           c.T.cpu[c.vcpu].die);
    for (auto& kv : c.partners)
        printf("placement %-5s -> aggressor CPU %d (core %d, L3 group %d, die %d)\n", kv.first.c_str(), kv.second,
               c.T.cpu[kv.second].core, c.T.cpu[kv.second].l3, c.T.cpu[kv.second].die);
    printf("placement os    -> victim and aggressor unpinned (Windows scheduler decides)\n");
    printf("large page minimum: %zu KB\n", (size_t)GetLargePageMinimum() / 1024);
    printf("large pages usable: %s (%s)\n", c.lp ? "yes" : "NO", c.lp_reason.c_str());
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof ms;
    GlobalMemoryStatusEx(&ms);
    printf("physical memory: %llu MB total, %llu MB available\n", ms.ullTotalPhys >> 20, ms.ullAvailPhys >> 20);
    printf("TSC rate: %.4f GHz (unit of QueryThreadCycleTime)\n", tsc_hz() / 1e9);
    printf("measured core clock on victim CPU: %.3f GHz\n", c.ghz);
    return 0;
}

// ------------------------------------------------------------------ c2c
// One-way cache-line transfer latency between two logical CPUs: thread A writes an
// odd value, B waits for it and writes the next even value, A waits for that.
// One round trip = two transfers of the line.
static double pingpong_ns(const Topology& T, int ca, int cb, int iters) {
    alignas(64) static std::atomic<int64_t> flag;
    flag.store(0);
    std::atomic<bool> go{false};
    std::thread b([&] {
        pin_thread(T, GetCurrentThread(), cb);
        SwitchToThread();
        while (!go.load()) _mm_pause();
        for (int64_t i = 0; i < iters; i++) {
            while (flag.load(std::memory_order_acquire) != 2 * i + 1) _mm_pause();
            flag.store(2 * i + 2, std::memory_order_release);
        }
    });
    pin_thread(T, GetCurrentThread(), ca);
    SwitchToThread();
    go.store(true);
    // short warm-up round trips are included in the loop; time the second half only
    Clock::time_point s;
    for (int64_t i = 0; i < iters; i++) {
        if (i == iters / 2) s = Clock::now();
        flag.store(2 * i + 1, std::memory_order_release);
        while (flag.load(std::memory_order_acquire) != 2 * i + 2) _mm_pause();
    }
    double ns = std::chrono::duration<double, std::nano>(Clock::now() - s).count();
    b.join();
    return ns / (iters - iters / 2) / 2;
}

static int mode_c2c(const Args& a) {
    Ctx c = setup(a);
    Csv csv(c.out, "run,cpu_a,cpu_b,core_a,core_b,l3_a,l3_b,die_a,die_b,relation,ns_oneway,ns_min,ns_max");
    int iters = c.quick ? 2000 : 10000, reps = c.quick ? 3 : 5;
    int n = (int)c.T.cpu.size();
    for (int i = 0; i < n; i++) {
        for (int j = i + 1; j < n; j++) {
            vector<double> v;
            for (int r = 0; r < reps; r++) v.push_back(pingpong_ns(c.T, i, j, iters));
            Stats s = stats(v);
            auto &A = c.T.cpu[i], &B = c.T.cpu[j];
            csv.row("%d,%d,%d,%d,%d,%d,%d,%d,%d,%s,%.3f,%.3f,%.3f", c.run, i, j, A.core, B.core, A.l3, B.l3, A.die,
                    B.die, relation(c.T, i, j).c_str(), s.median, s.min, s.max);
        }
        fprintf(stderr, "  c2c row %d/%d\n", i + 1, n);
    }
    pin_self(c.T, c.vcpu);
    return 0;
}

// ------------------------------------------------------------------ aggressor library
struct AggrBuffers {
    Buffer l2, l3, dram, cache4k, tlb4k, tlb2m;
    AggrSpec spec(const string& name) const {
        AggrSpec s;
        s.name = name;
        if (name == "none") return s;
        if (name == "alu") { s.kind = AggrSpec::ALU; return s; }
        auto seq = [&](const Buffer& b, size_t bytes) {
            s.kind = AggrSpec::SEQ; s.base = b.data(); s.lines = bytes / LINE; s.page = b.page_name();
        };
        if (name == "l2") { seq(l2, 384 * KiB); return s; }
        if (name == "l3") { seq(l3, 6 * MiB); return s; }
        if (name == "dram") { seq(dram, 256 * MiB); return s; }
        auto ch = [&](const Buffer& b, void* st) { s.kind = AggrSpec::CHASE; s.start = st; s.page = b.page_name(); };
        if (name == "cache") { ch(cache4k, cache_start); return s; }
        if (name == "tlb4k") { ch(tlb4k, tlb4k_start); return s; }
        if (name == "tlb2m") { ch(tlb2m, tlb2m_start); return s; }
        die("unknown aggressor " + name);
    }
    void* cache_start = nullptr;
    void* tlb4k_start = nullptr;
    void* tlb2m_start = nullptr;
};

// The three chase aggressors have the SAME cache footprint (16384 lines = 1 MB) and the
// same random visit order structure; only how many pages the lines are spread over
// differs:
//   cache : 1 MB dense (256 x 4 KB pages; fits the L2 DTLB)
//   tlb4k : 1 line per 4 KB page over 64 MB (16384 pages; far beyond the L2 DTLB)
//   tlb2m : the tlb4k layout on 2 MB pages (32 pages; fits the L1 DTLB)
static void build_chase_aggressors(AggrBuffers& ab, const Ctx& c) {
    ab.cache4k = Buffer(1 * MiB, false);
    ab.cache_start = link_chain(ab.cache4k.data(), line_offsets(1 * MiB, c.seed + 7));
    auto off = page_offsets(64 * MiB, c.seed + 8);
    ab.tlb4k = Buffer(64 * MiB, false);
    ab.tlb4k_start = link_chain(ab.tlb4k.data(), off);
    if (!chain_ok(ab.cache_start, 16384) || !chain_ok(ab.tlb4k_start, 16384)) die("aggressor chain check failed");
    if (c.lp) {
        ab.tlb2m = Buffer(64 * MiB, true);
        if (ab.tlb2m) {
            ab.tlb2m_start = link_chain(ab.tlb2m.data(), off);
            if (!chain_ok(ab.tlb2m_start, 16384)) die("aggressor chain check failed");
        }
    }
}

// ------------------------------------------------------------------ place (Mechanism 1)
static int mode_place(const Args& a) {
    Ctx c = setup(a);
    Csv csv(c.out,
            "run,victim,ws_kb,page,large_frac,aggr,place,victim_cpu,aggr_cpu,metric,median,min,max,trials,ghz,"
            "cycles_per_hop,cpu_share,faults,cpus_seen,same_core_frac,aggr_rate_M,chain_ok,retries,aggr_share");
    AggrBuffers ab;
    ab.l2 = Buffer(384 * KiB, false);
    ab.l3 = Buffer(6 * MiB, false);
    ab.dram = Buffer(256 * MiB, false);
    for (auto* b : {&ab.l2, &ab.l3, &ab.dram}) for (size_t i = 0; i < b->size(); i += 8) *(uint64_t*)(b->data() + i) = i;

    struct Victim { string kind; size_t bytes; };
    vector<Victim> victims = {{"chase", 16 * KiB}, {"chase", 256 * KiB}, {"chase", 4 * MiB}, {"chase", 256 * MiB},
                              {"bw", 256 * KiB},   {"bw", 4 * MiB},      {"bw", 256 * MiB}};
    vector<string> aggrs = {"alu", "l2", "l3", "dram"};
    vector<string> places = {"same", "smt", "ccx", "xccx", "xdie", "os"};
    if (c.quick) {
        victims = {{"chase", 256 * KiB}, {"chase", 4 * MiB}, {"bw", 4 * MiB}};
        aggrs = {"alu", "l2", "dram"};
        places = {"same", "smt", "ccx", "xdie", "os"};
    }
    // Victim buffers on 2 MB pages when possible so translation stays out of Mechanism 1
    bool vlarge = c.lp;

    for (auto& vic : victims) {
        Buffer buf(std::max(vic.bytes, 2 * MiB), vlarge);
        if (!buf && vlarge) buf = Buffer(vic.bytes, false);
        if (!buf) die("victim allocation failed");
        double lf = buf.large_fraction();
        void* start = nullptr;
        bool ok = true;
        size_t nodes = vic.bytes / LINE;
        if (vic.kind == "chase") {
            start = link_chain(buf.data(), line_offsets(vic.bytes, c.seed + vic.bytes));
            ok = chain_ok(start, nodes);
            if (!ok) die("victim chain check failed");
        } else {
            for (size_t i = 0; i < vic.bytes; i += 8) *(uint64_t*)(buf.data() + i) = i * 2654435761u;
        }
        void* p = start;
        uint64_t sum = 0;
        size_t hops = chunk_hops(vic.bytes);
        size_t passes = std::max<size_t>(1, 4 * MiB / vic.bytes);
        std::function<uint64_t()> chunk;
        if (vic.kind == "chase") chunk = [&] { p = chase(p, hops); return (uint64_t)hops; };
        else chunk = [&] { for (size_t k = 0; k < passes; k++) sum += read_lines(buf.data(), nodes); return (uint64_t)(passes * nodes); };

        vector<std::pair<string, string>> configs = {{"none", "-"}};
        for (auto& ag : aggrs) for (auto& pl : places) if (pl == "os" || c.partners.count(pl)) configs.push_back({ag, pl});
        shuffle_seeded(configs, c.seed + vic.bytes + (vic.kind == "bw"));

        for (auto& cfg : configs) {
            const string &ag = cfg.first, &pl = cfg.second;
            int acpu = (pl == "os") ? -1 : (pl == "-" ? -1 : c.partners[pl]);
            pin_self(c.T, pl == "os" ? -1 : c.vcpu);
            VictimResult r;
            int retries = 0;
            {
                Aggressor agg(c.T, ab.spec(ag), acpu);
                r = measure_guarded(c, chunk, &agg, pl != "same" && pl != "os", retries);
            }
            pin_self(c.T, c.vcpu);
            double med = r.per_unit_ns.median, mn = r.per_unit_ns.min, mx = r.per_unit_ns.max;
            string metric = "ns_per_hop";
            if (vic.kind == "bw") {   // ns per line -> GB/s (1e9 bytes); min time = max bandwidth
                metric = "GBps";
                med = LINE / med; double lo = LINE / mx, hi = LINE / mn; mn = lo; mx = hi;
            }
            csv.row("%d,%s,%zu,%s,%.3f,%s,%s,%s,%s,%s,%.4f,%.4f,%.4f,%d,%.4f,%.3f,%.4f,%ld,%d,%.3f,%.2f,%d,%d,%.3f", c.run,
                    vic.kind.c_str(), vic.bytes / KiB, buf.page_name(), lf, ag.c_str(), pl.c_str(),
                    pl == "os" ? "any" : std::to_string(c.vcpu).c_str(), pl == "-" ? "-" : fmt_place_cpu(acpu).c_str(),
                    metric.c_str(), med, mn, mx, c.trials, c.ghz,
                    vic.kind == "chase" ? r.per_unit_ns.median * c.ghz : 0.0, r.cpu_share, r.faults, r.cpus_seen,
                    r.same_core_frac, r.aggr_rate / 1e6, ok ? 1 : 0, retries, r.aggr_share);
        }
        keep(sum); keep(p);
        fprintf(stderr, "  place: %s %zu KB done (%zu configs)\n", vic.kind.c_str(), vic.bytes / KiB, configs.size());
    }
    return 0;
}

// ------------------------------------------------------------------ pages (Mechanism 2)
static int mode_pages(const Args& a) {
    Ctx c = setup(a);
    Csv csv(c.out,
            "run,layout,span_kb,nodes,page,status,large_frac,alloc_ms,median_ns,min_ns,max_ns,cycles,ghz,cpu_share,faults,retries");
    vector<size_t> line_mb = {1, 2, 4, 8, 16, 32, 64, 128, 256, 512};
    vector<size_t> page_mb = {1, 2, 4, 8, 16, 32, 64, 128, 256, 512, 1024, 2048, 4096};
    if (a.kv.count("max-mb")) {
        size_t m = (size_t)a.d("max-mb", 4096);
        page_mb.erase(std::remove_if(page_mb.begin(), page_mb.end(), [&](size_t x) { return x > m; }), page_mb.end());
        line_mb.erase(std::remove_if(line_mb.begin(), line_mb.end(), [&](size_t x) { return x > m; }), line_mb.end());
    }
    if (c.quick) { line_mb = {1, 16, 128}; page_mb = {1, 16, 128, 1024}; }
    vector<bool> kinds = {false};
    if (c.lp) kinds.push_back(true);
    if (c.run % 2 == 0) std::reverse(kinds.begin(), kinds.end());   // alternate which page size goes first

    for (string layout : {"line", "page"}) {
        for (size_t mb : (layout == "line" ? line_mb : page_mb)) {
            size_t bytes = mb * MiB;
            auto off = layout == "line" ? line_offsets(bytes, c.seed + mb) : page_offsets(bytes, c.seed + mb);
            size_t nodes = off.size();
            size_t foot = layout == "line" ? bytes : nodes * LINE;
            for (bool large : kinds) {
                Buffer buf(bytes, large);
                if (!buf) {
                    csv.row("%d,%s,%zu,%zu,%s,alloc_failed_%lu,0,0,,,,,%.4f,,,0", c.run, layout.c_str(), bytes / KiB, nodes,
                            large ? "2M" : "4K", buf.error(), c.ghz);
                    fprintf(stderr, "  pages: %s %zu MB %s allocation FAILED (error %lu)\n", layout.c_str(), mb,
                            large ? "2M" : "4K", buf.error());
                    continue;
                }
                double lf = buf.large_fraction();
                void* p = link_chain(buf.data(), off);
                if (!chain_ok(p, nodes)) die("chain check failed");
                size_t hops = chunk_hops(foot);
                int retries = 0;
                VictimResult r = measure_guarded(c, [&] { p = chase(p, hops); return (uint64_t)hops; }, nullptr, true, retries);
                string status = (large && lf < 0.99) || (!large && lf > 0.01) ? "page_size_mismatch" : "ok";
                csv.row("%d,%s,%zu,%zu,%s,%s,%.3f,%.1f,%.4f,%.4f,%.4f,%.3f,%.4f,%.4f,%ld,%d", c.run, layout.c_str(),
                        bytes / KiB, nodes, buf.page_name(), status.c_str(), lf, buf.alloc_ms(), r.per_unit_ns.median,
                        r.per_unit_ns.min, r.per_unit_ns.max, r.per_unit_ns.median * c.ghz, c.ghz, r.cpu_share, r.faults, retries);
                keep(p);
            }
            fprintf(stderr, "  pages: %s %zu MB done\n", layout.c_str(), mb);
        }
    }
    if (!c.lp) fprintf(stderr, "  NOTE: large pages unavailable (%s); only 4K rows written\n", c.lp_reason.c_str());
    return 0;
}

// ------------------------------------------------------------------ inter (interaction)
static const vector<std::pair<string, string>> INTER_STATES = {
    {"none", "-"},    {"alu", "smt"},   {"cache", "smt"}, {"tlb4k", "smt"},
    {"tlb2m", "smt"}, {"cache", "ccx"}, {"tlb4k", "ccx"}};

static int mode_inter(const Args& a) {
    Ctx c = setup(a);
    Csv csv(c.out,
            "run,span_kb,nodes,page,large_frac,aggr,aggr_page,place,aggr_cpu,median_ns,min_ns,max_ns,cycles,ghz,cpu_share,"
            "faults,same_core_frac,aggr_rate_M,retries,aggr_share");
    AggrBuffers ab;
    build_chase_aggressors(ab, c);
    vector<size_t> spans_mb = {2, 16, 128, 1024};
    if (c.quick) spans_mb = {16, 128};
    vector<std::pair<string, string>> states;
    for (auto& s : INTER_STATES) if (s.first != "tlb2m" || ab.tlb2m) if (s.second == "-" || c.partners.count(s.second)) states.push_back(s);

    for (size_t mb : spans_mb) {
        size_t bytes = mb * MiB;
        auto off = page_offsets(bytes, c.seed + mb);
        size_t nodes = off.size();
        Buffer b4(bytes, false), b2;
        if (c.lp) b2 = Buffer(bytes, true);
        struct V { Buffer* b; void* p; double lf; };
        vector<V> vb;
        for (Buffer* b : {&b4, &b2}) {
            if (!*b) continue;
            void* p = link_chain(b->data(), off);
            if (!chain_ok(p, nodes)) die("chain check failed");
            vb.push_back({b, p, b->large_fraction()});
        }
        vector<std::pair<size_t, size_t>> configs;   // (victim buffer index, state index)
        for (size_t i = 0; i < vb.size(); i++) for (size_t s = 0; s < states.size(); s++) configs.push_back({i, s});
        shuffle_seeded(configs, c.seed + 31 * mb);
        size_t hops = chunk_hops(nodes * LINE);
        for (auto& cfg : configs) {
            V& v = vb[cfg.first];
            auto& st = states[cfg.second];
            int acpu = st.second == "-" ? -1 : c.partners[st.second];
            AggrSpec spec = ab.spec(st.first);
            VictimResult r;
            int retries = 0;
            {
                Aggressor agg(c.T, spec, acpu);
                r = measure_guarded(c, [&] { v.p = chase(v.p, hops); return (uint64_t)hops; }, &agg, true, retries);
            }
            csv.row("%d,%zu,%zu,%s,%.3f,%s,%s,%s,%s,%.4f,%.4f,%.4f,%.3f,%.4f,%.4f,%ld,%.3f,%.2f,%d,%.3f", c.run, bytes / KiB, nodes,
                    v.b->page_name(), v.lf, st.first.c_str(), spec.page.c_str(), st.second.c_str(),
                    st.second == "-" ? "-" : std::to_string(acpu).c_str(), r.per_unit_ns.median, r.per_unit_ns.min,
                    r.per_unit_ns.max, r.per_unit_ns.median * c.ghz, c.ghz, r.cpu_share, r.faults, r.same_core_frac,
                    r.aggr_rate / 1e6, retries, r.aggr_share);
        }
        for (auto& v : vb) keep(v.p);
        fprintf(stderr, "  inter: span %zu MB done (%zu configs)\n", mb, configs.size());
    }
    if (!c.lp) fprintf(stderr, "  NOTE: large pages unavailable (%s); interaction needs both page sizes\n", c.lp_reason.c_str());
    return 0;
}

// ------------------------------------------------------------------ pitfall
// Kernel: one 8-byte read-modify-write per 4 KB page, pages in random order
// (independent accesses, so it measures throughput incl. translation).
//   flawed   : fresh VirtualAlloc, then ONE timed pass. On 4 KB pages the first touch
//              of every page is a demand-zero page fault inside the timed region; 2 MB
//              pages were committed and zeroed by VirtualAlloc (outside the timer).
//   corrected: pre-touched buffer, one untimed warm-up pass, median of N timed
//              passes, and the page-fault count inside the window must be 0.
__attribute__((noinline)) static void touch_pages(char* base, const vector<size_t>& off) {
    for (size_t o : off) { volatile uint64_t* q = (volatile uint64_t*)(base + o); *q = *q + 1; }
}

static int mode_pitfall(const Args& a) {
    Ctx c = setup(a);
    Csv csv(c.out, "run,span_kb,page,mode,status,large_frac,alloc_ms,median_ns,min_ns,max_ns,passes,faults,faults_per_access");
    vector<size_t> spans_mb = {64, 1024};
    if (c.quick) spans_mb = {64};
    vector<bool> kinds = {false};
    if (c.lp) kinds.push_back(true);
    for (size_t mb : spans_mb) {
        size_t bytes = mb * MiB;
        auto off = page_offsets(bytes, c.seed + mb);
        for (bool large : kinds) {
            for (string mode : {"flawed", "corrected"}) {
                Buffer buf(bytes, large, mode == "corrected");
                if (!buf) { csv.row("%d,%zu,%s,%s,alloc_failed,0,0,,,,0,0,0", c.run, bytes / KiB, large ? "2M" : "4K", mode.c_str()); continue; }
                vector<double> v;
                long faults = 0;
                int passes = mode == "flawed" ? 1 : c.trials;
                if (mode == "corrected") touch_pages(buf.data(), off);   // warm-up
                OsSnap s0 = os_snap();
                for (int t = 0; t < passes; t++) {
                    auto s = Clock::now();
                    touch_pages(buf.data(), off);
                    v.push_back(std::chrono::duration<double, std::nano>(Clock::now() - s).count() / off.size());
                }
                faults = os_delta(s0, os_snap()).faults;
                double lf = buf.large_fraction();   // after the passes (4K pages are resident by now)
                Stats st = stats(v);
                string status = (mode == "corrected" && faults != 0) ? "faults_in_window" : "ok";
                csv.row("%d,%zu,%s,%s,%s,%.3f,%.1f,%.3f,%.3f,%.3f,%d,%ld,%.4f", c.run, bytes / KiB, buf.page_name(),
                        mode.c_str(), status.c_str(), lf, buf.alloc_ms(), st.median, st.min, st.max, passes, faults,
                        (double)faults / (passes * off.size()));
            }
        }
        fprintf(stderr, "  pitfall: %zu MB done\n", mb);
    }
    return 0;
}

// ------------------------------------------------------------------ one (for counters)
static int mode_one(const Args& a) {
    Ctx c = setup(a, false);
    size_t bytes = (size_t)a.d("span-mb", 16) * MiB;
    bool large = a.s("page", "4k") == "2m";
    string ag = a.s("aggr", "none"), pl = a.s("place", "-");
    double seconds = a.d("seconds", 6);
    if (large && !c.lp) { fprintf(stderr, "large pages unavailable: %s\n", c.lp_reason.c_str()); return 1; }
    if (pl != "-" && !c.partners.count(pl)) { fprintf(stderr, "unknown placement %s\n", pl.c_str()); return 1; }
    AggrBuffers ab;
    build_chase_aggressors(ab, c);
    AggrSpec spec = ab.spec(ag);
    if (spec.kind == AggrSpec::CHASE && !spec.start) { fprintf(stderr, "aggressor %s unavailable\n", ag.c_str()); return 1; }
    auto off = page_offsets(bytes, c.seed + bytes / MiB);
    Buffer buf(bytes, large);
    if (!buf) { fprintf(stderr, "allocation failed\n"); return 1; }
    void* p = link_chain(buf.data(), off);
    if (!chain_ok(p, off.size())) die("chain check failed");
    Aggressor agg(c.T, spec, pl == "-" ? -1 : c.partners[pl]);
    p = chase(p, 2 * off.size());
    printf("READY\n");
    fflush(stdout);
    size_t hops = 0;
    uint64_t w0 = agg.work();
    OsSnap s0 = os_snap();
    auto t0 = Clock::now();
    while (secs(t0, Clock::now()) < seconds) { p = chase(p, 1 << 16); hops += 1 << 16; }
    double sec = secs(t0, Clock::now());
    double share = os_delta(s0, os_snap()).cpu_share;
    uint64_t w1 = agg.work();
    keep(p);
    printf("RESULT,page,%s,span_kb,%zu,aggr,%s,place,%s,victim_cpu,%d,aggr_cpu,%d,hops,%zu,ns_per_hop,%.4f,aggr_rate_M,%.3f,large_frac,%.3f,ghz,%.4f,cpu_share,%.3f\n",
           buf.page_name(), bytes / KiB, ag.c_str(), pl.c_str(), c.vcpu, pl == "-" ? -1 : c.partners[pl], hops,
           sec * 1e9 / hops, (w1 - w0) / sec / 1e6, buf.large_fraction(), c.ghz, share);
    return 0;
}

int main(int argc, char** argv) {
    Args a(argc, argv);
    if (a.mode == "topo") return mode_topo(a);
    if (a.mode == "calib") {
        Topology T = discover_topology();
        int cpu = a.i("victim-cpu", first_cpu_of_core(T, std::min<int>(1, (int)T.core_cpus.size() - 1)));
        SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
        pin_self(T, cpu);
        printf("%.3f\n", calibrate_ghz());
        return 0;
    }
    if (a.mode == "c2c") return mode_c2c(a);
    if (a.mode == "place") return mode_place(a);
    if (a.mode == "pages") return mode_pages(a);
    if (a.mode == "inter") return mode_inter(a);
    if (a.mode == "pitfall") return mode_pitfall(a);
    if (a.mode == "one") return mode_one(a);
    fprintf(stderr, "usage: a1bench topo|calib|c2c|place|pages|inter|pitfall|one [options] (see source header)\n");
    return 1;
}
