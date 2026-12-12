// bench.cpp - experiment driver for Project A3 (approximate membership filters).
//
//   bin\amf.exe --test                          correctness tests (exit code 1 on failure)
//   bin\amf.exe --topo | --calib | --tsc         topology / core GHz / TSC ticks per ns
//   bin\amf.exe --exp space    --n 1000000 [--neg 10000000]
//   bin\amf.exe --exp lookup   --n 1000000 [--filters ...] [--shares 0,50,90] [--queries 2097152]
//   bin\amf.exe --exp dynamic  --nb 262144 [--fbits 8,12,16] [--kicks 500]
//   bin\amf.exe --exp maxload  --nb 1048576 [--fbits 8,12,16] [--kicks 50,500,5000]
//   bin\amf.exe --exp threads  --n 1000000 [--filters ...] [--threads 1,2,4,...]
//   bin\amf.exe --exp xorbuild [--ns 10000,100000,1000000] [--factors 1.15,1.2,...] [--seeds 5]
//   bin\amf.exe --exp pitfalls
//   bin\amf.exe --exp pcm      --filter xor8 --n 10000000 --share 50 --seconds 6   (uProf helper)
// Common: --run R (seed + run label), --cpu C (pin the main thread; default 2, -1 = off),
//         --header (print the CSV header line first).
// Every experiment prints CSV rows on stdout; progress goes to stderr.
//
// Methodology common to all experiments:
//  * keys and query arrays are generated BEFORE any timed region (common.h: disjoint
//    positive/negative index ranges, so negatives are guaranteed non-members);
//  * throughput = batched loops over a pre-generated, shuffled query array; the sum of the
//    boolean results is returned (checksum) so the work cannot be optimized away;
//  * one warm-up pass, then T timed trials; the median is reported with min/max;
//  * per-query latency uses serialized RDTSC/RDTSCP (common.h); the overhead of an empty
//    timed region is measured in the same process and reported next to the percentiles.
#include <x86intrin.h>

#include <atomic>
#include <map>
#include <thread>

#include "filters.h"

int run_tests();  // tests.cpp

// ------------------------------------------------------------------------------ options
struct Opts {
    std::string exp, filters, filter;
    size_t n = 1000000, neg = 10000000, queries = 1 << 21, nb = 1 << 18;
    std::vector<size_t> nbs, ns;
    std::vector<int> fbits{8, 12, 16}, kicks{500}, threads;
    std::vector<double> shares{0, 25, 50, 75, 90, 100}, factors{1.15, 1.20, 1.22, 1.23, 1.25, 1.30};
    int run = 1, cpu = 2, trials = 5, seeds = 5;
    double share = 50, seconds = 6, load = 0.95;
    bool header = false;
};
static Opts O;

template <class T> static std::vector<T> parse_list(const std::string& s) {
    std::vector<T> v; size_t p = 0;
    while (p <= s.size()) {
        size_t q = s.find(',', p); if (q == std::string::npos) q = s.size();
        std::string t = s.substr(p, q - p);
        if (!t.empty()) v.push_back((T)std::atof(t.c_str()));
        p = q + 1;
    }
    return v;
}
static std::vector<std::string> split(const std::string& s) {
    std::vector<std::string> v; size_t p = 0;
    while (p <= s.size()) {
        size_t q = s.find(',', p); if (q == std::string::npos) q = s.size();
        if (q > p) v.push_back(s.substr(p, q - p));
        p = q + 1;
    }
    return v;
}

// -------------------------------------------------------------------------- CSV output
struct Row {
    std::vector<std::pair<std::string, std::string>> c;
    Row& s(const char* k, const std::string& v) { c.push_back({k, v}); return *this; }
    Row& i(const char* k, long long v) { return s(k, std::to_string(v)); }
    Row& f(const char* k, double v) {
        char b[64]; std::snprintf(b, sizeof b, "%.6g", v); return s(k, b);
    }
};
static bool g_header_done = false;
static void emit(const Row& r) {
    if (O.header && !g_header_done) {
        for (size_t j = 0; j < r.c.size(); ++j) std::printf("%s%s", j ? "," : "", r.c[j].first.c_str());
        std::printf("\n"); g_header_done = true;
    }
    for (size_t j = 0; j < r.c.size(); ++j) std::printf("%s%s", j ? "," : "", r.c[j].second.c_str());
    std::printf("\n"); std::fflush(stdout);
}
static uint64_t g_sink = 0;  // checksum sink

// Query array: round(share * Q) independent negatives and the rest positives drawn
// uniformly (with replacement) from the inserted keys, shuffled together.
static std::vector<uint64_t> make_queries(const std::vector<uint64_t>& pos, size_t Q, double neg_share,
                                          uint64_t seed, uint64_t neg_first, size_t* npos_out) {
    size_t nneg = (size_t)std::llround(neg_share * (double)Q);
    std::vector<uint64_t> q(Q);
    Rng r(seed);
    size_t npos = Q - nneg;
    for (size_t i = 0; i < npos; ++i) q[i] = pos[r.below(pos.size())];
    for (size_t i = 0; i < nneg; ++i) q[npos + i] = make_key(neg_first + i, O.run);
    shuffle_vec(q, seed ^ 0xfeed);
    if (npos_out) *npos_out = npos;
    return q;
}

// ============================================================ 1. space vs accuracy
static void exp_space() {
    std::vector<std::string> specs = split(O.filters.empty()
        ? "bbloom-t5,bbloom-t1,bbloom-t0.1,sbloom-t5,sbloom-t1,sbloom-t0.1,"
          "bbloom-c6,bbloom-c8,bbloom-c10,bbloom-c12,bbloom-c16,bbloom-c20,"
          "sbloom-c6,sbloom-c8,sbloom-c10,sbloom-c12,sbloom-c16,sbloom-c20,"
          "xor8,xor12,xor16,cuckoo8,cuckoo12,cuckoo16" : O.filters);
    const size_t n = O.n;
    auto keys = gen_keys(0, n, O.run);
    auto negs = gen_keys(NEG_BASE, O.neg, O.run);
    std::fprintf(stderr, "space: n=%zu neg=%zu\n", n, O.neg);
    for (auto& name : specs) {
        Spec sp = parse_spec(name);
        with_filter(sp, keys, 1000 + O.run, [&](auto& f, BuildInfo& bi) {
            uint64_t fn = 0;
            for (uint64_t k : keys) fn += !f.contains(k);
            auto t0 = Clock::now();
            uint64_t fp = count_hits(f, negs.data(), negs.size());
            double qs = secs_since(t0);
            Row r;
            r.i("run", O.run).i("n", n).s("filter", name).s("family", sp.family).i("fp_bits", sp.fbits)
             .i("k", bi.k).f("target_fpr", sp.target).f("req_bpk", sp.bpk).i("bytes", bi.bytes)
             .f("bits_per_entry", 8.0 * bi.bytes / n).f("theory_fpr", bi.theory_fpr)
             .f("measured_fpr", (double)fp / negs.size()).i("false_pos", fp).i("neg_count", negs.size())
             .i("false_neg", fn).i("ok", bi.ok).f("build_ms", bi.build_ms)
             .f("build_mops", n / (bi.build_ms * 1e3)).i("retries", bi.retries).i("insert_fail", bi.insert_fail)
             .f("load", bi.load).f("neg_lookup_mops", negs.size() / qs / 1e6);
            emit(r);
            std::fprintf(stderr, "  %-12s bpe %6.2f  fpr %.5f (theory %.5f)  fn %llu  build %.0f ms\n",
                         name.c_str(), 8.0 * bi.bytes / n, (double)fp / negs.size(), bi.theory_fpr,
                         (unsigned long long)fn, bi.build_ms);
        });
    }
}

// ============================================== 2. lookup throughput and tail latency
struct LatResult { double p50, p95, p99, p999, mean; };
static LatResult lat_stats(std::vector<double>& v) {
    std::sort(v.begin(), v.end());
    double s = 0; for (double x : v) s += x;
    return {pct_sorted(v, .5), pct_sorted(v, .95), pct_sorted(v, .99), pct_sorted(v, .999), s / v.size()};
}
// Empty timed region: the same timer pair around a key read, no lookup.
static LatResult timer_overhead(const std::vector<uint64_t>& q, size_t L) {
    std::vector<double> v(L); const double tpn = tsc_per_ns();
    uint64_t acc = 0;
    for (size_t i = 0; i < L; ++i) {
        uint64_t k = q[i];
        uint64_t t0 = tsc_start();
        asm volatile("" : "+r"(k));
        acc += k & 1;
        asm volatile("" : "+r"(acc));
        uint64_t t1 = tsc_stop();
        v[i] = (double)(t1 - t0) / tpn;
    }
    g_sink += acc;
    return lat_stats(v);
}

template <class Filt>
static void lookup_one(const Filt& f, const std::string& name, const Spec& sp, const BuildInfo& bi,
                       const std::vector<uint64_t>& keys, double share, const LatResult& ovh) {
    const size_t Q = O.queries;
    size_t npos = 0;
    auto q = make_queries(keys, Q, share / 100.0, 777 + O.run * 31 + (uint64_t)share, NEG_BASE + (1ULL << 36), &npos);
    // warm-up pass, also sizes the trials to >= 100 ms
    auto w0 = Clock::now();
    uint64_t hits = count_hits(f, q.data(), Q);
    double one = secs_since(w0);
    int passes = std::max(1, (int)std::ceil(0.1 / std::max(one, 1e-6)));
    std::vector<double> nsq;
    for (int t = 0; t < O.trials; ++t) {
        auto a = Clock::now(); uint64_t c = 0;
        for (int p = 0; p < passes; ++p) c += count_hits(f, q.data(), Q);
        nsq.push_back(secs_since(a) * 1e9 / ((double)Q * passes));
        g_sink += c;
    }
    std::vector<double> sorted = nsq; std::sort(sorted.begin(), sorted.end());
    double med = pct_sorted(sorted, 0.5);
    // per-query latency (serialized TSC), first L queries of the same shuffled stream
    const size_t L = std::min<size_t>(Q, 1 << 19);
    const double tpn = tsc_per_ns();
    std::vector<double> lat(L);
    uint64_t acc = 0;
    for (size_t i = 0; i < L; ++i) {
        uint64_t k = q[i];
        uint64_t t0 = tsc_start();
        asm volatile("" : "+r"(k));
        bool r = f.contains(k);
        acc += r;
        asm volatile("" : "+r"(acc));
        uint64_t t1 = tsc_stop();
        lat[i] = (double)(t1 - t0) / tpn;
    }
    g_sink += acc;
    LatResult lr = lat_stats(lat);
    // batches of 16 queries per timer pair (timer cost amortized, misses can overlap)
    std::vector<double> b16(L / 16);
    for (size_t b = 0; b < L / 16; ++b) {
        uint64_t t0 = tsc_start(); uint64_t c = 0;
        for (int j = 0; j < 16; ++j) { uint64_t k = q[b * 16 + j]; asm volatile("" : "+r"(k)); c += f.contains(k); }
        asm volatile("" : "+r"(c));
        uint64_t t1 = tsc_stop();
        b16[b] = (double)(t1 - t0) / tpn / 16.0;
        g_sink += c;
    }
    LatResult lb = lat_stats(b16);
    size_t nneg = Q - npos;
    Row r;
    r.i("run", O.run).i("n", keys.size()).s("filter", name).s("family", sp.family).i("fp_bits", sp.fbits)
     .f("bits_per_entry", 8.0 * bi.bytes / keys.size()).i("bytes", bi.bytes).f("neg_share", share).i("queries", Q)
     .i("passes", passes).f("ns_per_query", med).f("ns_min", sorted.front()).f("ns_max", sorted.back())
     .f("mops", 1e3 / med)
     .f("lat_p50_ns", lr.p50).f("lat_p95_ns", lr.p95).f("lat_p99_ns", lr.p99).f("lat_p999_ns", lr.p999)
     .f("lat_mean_ns", lr.mean).f("timer_p50_ns", ovh.p50).f("timer_p99_ns", ovh.p99)
     .f("b16_p50_ns", lb.p50).f("b16_p99_ns", lb.p99)
     .f("hit_rate", (double)hits / Q).i("fn_ok", hits >= npos)
     .f("fpr_in_stream", nneg ? (double)(hits - std::min<uint64_t>(hits, npos)) / nneg : 0.0);
    emit(r);
    std::fprintf(stderr, "  %-10s neg %3.0f%%  %6.2f ns/q  p50 %6.1f  p99 %6.1f ns (timer %4.1f)\n",
                 name.c_str(), share, med, lr.p50, lr.p99, ovh.p50);
}

static void exp_lookup() {
    std::vector<std::string> specs = split(O.filters.empty()
        ? "bbloom-t1,sbloom-t1,xor8,xor12,xor16,cuckoo8,cuckoo12,cuckoo16" : O.filters);
    auto keys = gen_keys(0, O.n, O.run);
    std::fprintf(stderr, "lookup: n=%zu Q=%zu tsc %.3f ticks/ns\n", O.n, O.queries, tsc_per_ns());
    auto ovq = gen_keys(5, 1 << 20, 9);
    LatResult ovh = timer_overhead(ovq, ovq.size());
    for (auto& name : specs) {
        Spec sp = parse_spec(name);
        with_filter(sp, keys, 2000 + O.run, [&](auto& f, BuildInfo& bi) {
            for (double sh : O.shares) lookup_one(f, name, sp, bi, keys, sh, ovh);
        });
    }
}

// =============================================== 3. dynamic: cuckoo vs load factor
template <int F>
static void dynamic_one(size_t nb, int kicks) {
    CuckooFilter<F> cf(nb, 3000 + O.run, kicks);
    const size_t S = cf.slots();
    auto keys = gen_keys(0, S + S / 10, O.run);
    auto negs = gen_keys(NEG_BASE, 500000, O.run);
    std::vector<double> targets;
    for (int t = 5; t <= 90; t += 5) targets.push_back(t / 100.0);
    for (int t = 91; t <= 100; ++t) targets.push_back(t / 100.0);
    size_t next = 0;                 // keys[0..next) were offered to insert
    std::vector<uint64_t> present;   // keys currently in the filter
    present.resize(S + 16); present.clear();      // touch the pages outside the timed loops
    std::vector<uint32_t> kk; kk.resize(S + 16);   // per-insert kick counts (pre-touched)
    Rng rng(99 + O.run);
    const size_t D = std::max<size_t>(1000, S / 100);  // delete/reinsert sample size
    for (double tgt : targets) {
        size_t want = (size_t)(tgt * S);
        if (want <= cf.size()) continue;
        size_t cnt = want - cf.size();
        kk.clear();
        uint64_t refused0 = cf.stats().refused, stash0 = cf.stats().stash_events;
        auto t0 = Clock::now();
        for (size_t j = 0; j < cnt && next < keys.size(); ++j) {
            uint64_t k = keys[next++];
            if (cf.insert(k)) present.push_back(k);
            kk.push_back(cf.last_kicks());
        }
        double ins_s = secs_since(t0);
        uint64_t refused = cf.stats().refused - refused0, stash = cf.stats().stash_events - stash0;
        std::vector<double> kd(kk.begin(), kk.end()); std::sort(kd.begin(), kd.end());
        double ksum = 0, kicked = 0; for (double x : kd) { ksum += x; kicked += x > 0; }
        double load_now = cf.load();
        // lookups at this load (positives sampled from present keys)
        std::vector<uint64_t> pq(200000);
        for (auto& x : pq) x = present[rng.below(present.size())];
        auto l0 = Clock::now(); uint64_t ph = count_hits(cf, pq.data(), pq.size()); double ps = secs_since(l0);
        l0 = Clock::now(); uint64_t nh = count_hits(cf, negs.data(), negs.size()); double ns = secs_since(l0);
        size_t occ[5]; cf.occupancy(occ);
        // delete a sample of D present keys, then re-insert them
        size_t d = std::min(D, present.size());
        size_t start = rng.below(present.size() - d + 1);
        uint64_t del_fail = 0;
        l0 = Clock::now();
        for (size_t j = 0; j < d; ++j) del_fail += !cf.remove(present[start + j]);
        double ds = secs_since(l0);
        uint64_t kick0 = cf.stats().kicks, rf0 = cf.stats().refused + cf.stats().stash_events;
        l0 = Clock::now();
        uint64_t reins_ok = 0;
        for (size_t j = 0; j < d; ++j) reins_ok += cf.insert(present[start + j]);
        double rs = secs_since(l0);
        uint64_t reins_kicks = cf.stats().kicks - kick0;
        uint64_t reins_fail = cf.stats().refused + cf.stats().stash_events - rf0;
        Row r;
        r.i("run", O.run).i("nb", nb).i("slots", S).i("fp_bits", F).i("max_kicks", kicks).i("pow2", cf.pow2())
         .f("load_target", tgt).f("load", load_now).i("step_inserts", kk.size())
         .f("ins_mops", kk.size() / ins_s / 1e6).i("ins_refused", refused).i("stash_events", stash)
         .f("kicks_per_insert", kd.empty() ? 0 : ksum / kd.size()).f("frac_kicked", kd.empty() ? 0 : kicked / kd.size())
         .f("kick_p99", kd.empty() ? 0 : pct_sorted(kd, .99)).f("kick_max", kd.empty() ? 0 : kd.back())
         .i("del_n", d).f("del_mops", d / ds / 1e6).i("del_fail", del_fail)
         .f("reins_mops", d / rs / 1e6).f("reins_kicks_per", (double)reins_kicks / d).i("reins_fail", reins_fail)
         .f("lookup_pos_mops", pq.size() / ps / 1e6).f("lookup_neg_mops", negs.size() / ns / 1e6)
         .i("pos_missing", pq.size() - ph).f("measured_fpr", (double)nh / negs.size()).f("theory_fpr", cf.theory_fpr())
         .f("occ0", (double)occ[0] / nb).f("occ1", (double)occ[1] / nb).f("occ2", (double)occ[2] / nb)
         .f("occ3", (double)occ[3] / nb).f("occ4", (double)occ[4] / nb).i("full", (stash + refused) > 0)
         .f("bits_per_entry", 8.0 * cf.bytes() / std::max<size_t>(1, cf.size()));
        emit(r);
        g_sink += reins_ok;
        if (stash + refused > 0) {  // first eviction failure in this step
            std::fprintf(stderr, "  f=%d nb=%zu: full at load %.3f\n", F, nb, load_now);
            break;
        }
    }
}
static void exp_dynamic() {
    std::vector<size_t> nbs = O.nbs.empty() ? std::vector<size_t>{O.nb} : O.nbs;
    for (size_t nb : nbs)
        for (int k : O.kicks)
            for (int F : O.fbits) {
                std::fprintf(stderr, "dynamic: nb=%zu f=%d kicks=%d\n", nb, F, k);
                if (F == 8) dynamic_one<8>(nb, k);
                else if (F == 12) dynamic_one<12>(nb, k);
                else dynamic_one<16>(nb, k);
            }
}

// Fill until the first eviction chain fails; report the load reached.
template <int F>
static void maxload_one(size_t nb, int kicks) {
    CuckooFilter<F> cf(nb, 4000 + O.run * 7 + kicks, kicks);
    const size_t S = cf.slots();
    auto keys = gen_keys(0, S + 16, O.run * 1000 + kicks);
    auto t0 = Clock::now();
    size_t i = 0;
    for (; i < keys.size(); ++i) { cf.insert(keys[i]); if (cf.full()) break; }
    double s = secs_since(t0);
    Row r;
    r.i("run", O.run).i("nb", nb).i("slots", S).i("fp_bits", F).i("max_kicks", kicks).i("pow2", cf.pow2())
     .f("load_at_fail", (double)(cf.size() - (cf.full() ? 1 : 0)) / S).i("inserts", i + 1)
     .i("kicks_total", cf.stats().kicks).f("kicks_per_insert", (double)cf.stats().kicks / (i + 1))
     .f("ins_mops", (i + 1) / s / 1e6).i("max_chain", cf.stats().max_chain);
    emit(r);
    std::fprintf(stderr, "  maxload nb=%zu f=%d kicks=%d -> %.4f\n", nb, F, kicks,
                 (double)(cf.size() - (cf.full() ? 1 : 0)) / S);
}
static void exp_maxload() {
    std::vector<size_t> nbs = O.nbs.empty() ? std::vector<size_t>{O.nb} : O.nbs;
    for (size_t nb : nbs)
        for (int k : O.kicks)
            for (int F : O.fbits) {
                if (F == 8) maxload_one<8>(nb, k);
                else if (F == 12) maxload_one<12>(nb, k);
                else maxload_one<16>(nb, k);
            }
}

// =========================================================== 4. read-only thread scaling
static void exp_threads() {
    auto cores = get_topology();
    auto order = thread_cpu_order(cores);
    std::vector<int> tcounts = O.threads;
    if (tcounts.empty()) tcounts = {1, 2, 3, 4, 6, 8, 12, 16, 20, 24};
    int maxT = 0; for (int t : tcounts) maxT = std::max(maxT, t);
    if ((size_t)maxT > order.size()) maxT = (int)order.size();
    std::map<int, int> phys_of;  // logical cpu -> physical core index
    std::map<int, int> l3_of;
    for (size_t c = 0; c < cores.size(); ++c)
        for (int l : cores[c].logical) { phys_of[l] = (int)c; l3_of[l] = cores[c].l3; }
    std::vector<std::string> specs = split(O.filters.empty() ? "bbloom-t1,sbloom-t1,xor8,cuckoo12" : O.filters);
    auto keys = gen_keys(0, O.n, O.run);
    const size_t Qt = 1 << 20;  // queries per thread (own slice, 8 MB)
    std::vector<std::vector<uint64_t>> qs(maxT);
    for (int t = 0; t < maxT; ++t)
        qs[t] = make_queries(keys, Qt, O.share / 100.0, 5000 + t * 13 + O.run, NEG_BASE + ((uint64_t)(t + 1) << 32), nullptr);
    std::fprintf(stderr, "threads: n=%zu, %zu physical cores, order:", O.n, cores.size());
    for (int t = 0; t < maxT; ++t) std::fprintf(stderr, " %d", order[t]);
    std::fprintf(stderr, "\n");
    for (auto& name : specs) {
        Spec sp = parse_spec(name);
        with_filter(sp, keys, 6000 + O.run, [&](auto& f, BuildInfo& bi) {
            // passes per trial: >= ~150 ms for one thread
            auto w0 = Clock::now(); g_sink += count_hits(f, qs[0].data(), Qt);
            int passes = std::max(1, (int)std::ceil(0.15 / std::max(secs_since(w0), 1e-6)));
            for (int T : tcounts) {
                if (T > maxT) continue;
                std::vector<double> agg, perth;
                for (int trial = 0; trial < 3; ++trial) {
                    std::atomic<int> ready{0}; std::atomic<bool> go{false};
                    std::vector<double> t_start(T), t_end(T);
                    std::vector<uint64_t> sums(T * 8);
                    auto origin = Clock::now();
                    std::vector<std::thread> th;
                    for (int t = 0; t < T; ++t)
                        th.emplace_back([&, t] {
                            pin_current_thread(order[t]);
                            ready++;
                            while (!go.load(std::memory_order_acquire)) {}
                            auto a = Clock::now(); uint64_t c = 0;
                            for (int p = 0; p < passes; ++p) c += count_hits(f, qs[t].data(), Qt);
                            auto b = Clock::now();
                            sums[t * 8] = c;
                            t_start[t] = std::chrono::duration<double>(a - origin).count();
                            t_end[t] = std::chrono::duration<double>(b - origin).count();
                        });
                    while (ready.load() < T) {}
                    go.store(true, std::memory_order_release);
                    for (auto& x : th) x.join();
                    double s0 = *std::min_element(t_start.begin(), t_start.end());
                    double s1 = *std::max_element(t_end.begin(), t_end.end());
                    double ops = (double)T * Qt * passes;
                    agg.push_back(ops / (s1 - s0) / 1e6);
                    double pt = 0; for (int t = 0; t < T; ++t) pt += Qt * passes / (t_end[t] - t_start[t]) / 1e6;
                    perth.push_back(pt / T);
                    for (int t = 0; t < T; ++t) g_sink += sums[t * 8];
                }
                std::vector<double> sa = agg; std::sort(sa.begin(), sa.end());
                int smt_threads = 0; std::map<int, int> per_core; std::map<int, int> l3s;
                for (int t = 0; t < T; ++t) { per_core[phys_of[order[t]]]++; l3s[l3_of[order[t]]]++; }
                for (auto& kv : per_core) if (kv.second > 1) smt_threads += kv.second;
                Row r;
                r.i("run", O.run).i("n", O.n).s("filter", name).s("family", sp.family)
                 .f("bits_per_entry", 8.0 * bi.bytes / O.n).i("bytes", bi.bytes).f("neg_share", O.share)
                 .i("threads", T).i("phys_cores", per_core.size()).i("smt_threads", smt_threads).i("ccx_used", l3s.size())
                 .f("mops", pct_sorted(sa, .5)).f("mops_min", sa.front()).f("mops_max", sa.back())
                 .f("per_thread_mops", median_of(perth));
                emit(r);
                std::fprintf(stderr, "  %-10s T=%2d  %8.1f Mops/s\n", name.c_str(), T, pct_sorted(sa, .5));
            }
        });
    }
}

// =================================================== XOR construction: retries vs size
static void exp_xorbuild() {
    std::vector<size_t> ns = O.ns.empty() ? std::vector<size_t>{10000, 100000, 1000000} : O.ns;
    for (size_t n : ns) {
        auto keys = gen_keys(0, n, O.run);
        for (double fac : O.factors)
            for (int s = 0; s < O.seeds; ++s) {
                XorFilter<8> f;
                XorBuildStats st = f.build(keys.data(), n, 7000 + O.run * 100 + s, 10, false, fac);
                Row r;
                r.i("run", O.run).i("n", n).f("factor", fac).i("seed", s).i("ok", st.ok).i("retries", st.retries)
                 .f("build_ms", st.ms).f("bits_per_entry", 8.0 * f.bytes() / n);
                emit(r);
            }
        std::fprintf(stderr, "  xorbuild n=%zu done\n", n);
    }
}

// ======================================================= 5. pitfalls / artifacts
static void prow(const char* cs, const std::string& variant, const char* metric, double v) {
    Row r; r.i("run", O.run).s("case", cs).s("variant", variant).s("metric", metric).f("value", v); emit(r);
}
template <class H>
static void hash_quality_case(KeyPattern pat, const char* patname) {
    const size_t n = 1000000, m = 1000000;
    auto keys = gen_keys(0, n, O.run, pat);
    auto negs = gen_keys(NEG_BASE, m, O.run, pat);
    for (const char* name : {"bbloom-t1", "xor8", "cuckoo12"}) {
        Spec sp = parse_spec(name);
        std::string var = std::string(name) + "/" + H::name() + "/" + patname;
        auto run = [&](auto& f, BuildInfo& bi) {
            uint64_t fn = 0, fp = 0;
            if (bi.ok) { for (uint64_t k : keys) fn += !f.contains(k); fp = count_hits(f, negs.data(), m); }
            prow("hash_quality", var, "build_ok", bi.ok);
            prow("hash_quality", var, "retries", bi.retries);
            prow("hash_quality", var, "insert_fail", (double)bi.insert_fail);
            prow("hash_quality", var, "false_neg", (double)fn);
            prow("hash_quality", var, "measured_fpr", bi.ok ? (double)fp / m : NAN);
            prow("hash_quality", var, "theory_fpr", bi.theory_fpr);
        };
        if (sp.family == "xor") {  // cap retries: a broken hash never peels
            XorFilter<8, H> f; XorBuildStats st = f.build(keys.data(), n, 11, 10);
            BuildInfo bi; bi.ok = st.ok; bi.retries = st.retries; bi.theory_fpr = f.theory_fpr();
            run(f, bi);
        } else {
            with_filter<H>(sp, keys, 11, run);
        }
    }
}
static void exp_pitfalls() {
    // (a) overlapping "negative" set: IDs sampled from a universe that contains the set
    {
        const size_t n = 1000000; const uint64_t G = 100;  // universe [0, 100 n): one member per group of 100
        auto member = [&](uint64_t id) { return id % G == mix64(id / G + O.run) % G; };
        std::vector<uint64_t> keys(n);
        for (uint64_t g = 0; g < n; ++g) keys[g] = g * G + mix64(g + O.run) % G;
        Rng r(321);
        const size_t m = 2000000;
        std::vector<uint64_t> naive(m), clean; clean.reserve(m);
        size_t contaminated = 0;
        for (auto& x : naive) { x = r.below(n * G); contaminated += member(x); }
        while (clean.size() < m) { uint64_t x = r.below(n * G); if (!member(x)) clean.push_back(x); }
        for (const char* name : {"bbloom-t1", "xor8"}) {
            with_filter(parse_spec(name), keys, 12, [&](auto& f, BuildInfo& bi) {
                prow("overlap", name, "contamination", (double)contaminated / m);
                prow("overlap", name, "naive_fpr", (double)count_hits(f, naive.data(), m) / m);
                prow("overlap", name, "true_fpr", (double)count_hits(f, clean.data(), m) / m);
                prow("overlap", name, "theory_fpr", bi.theory_fpr);
            });
        }
        std::fprintf(stderr, "  pitfall overlap done\n");
    }
    // (b) deleting keys that were never inserted from a cuckoo filter
    {
        const size_t n = 1000000;
        auto keys = gen_keys(0, n, O.run);
        auto bogus = gen_keys(NEG_BASE, 1000000, O.run);
        auto one = [&](auto& cf, const char* var) {
            for (uint64_t k : keys) cf.insert(k);
            uint64_t fake_ok = 0;
            for (uint64_t k : bogus) fake_ok += cf.remove(k);
            uint64_t fn = 0; for (uint64_t k : keys) fn += !cf.contains(k);
            prow("bad_delete", var, "load", (double)n / cf.slots());
            prow("bad_delete", var, "bogus_deletes_attempted", (double)bogus.size());
            prow("bad_delete", var, "bogus_deletes_succeeded", (double)fake_ok);
            prow("bad_delete", var, "false_neg_after", (double)fn);
            prow("bad_delete", var, "false_neg_rate", (double)fn / n);
        };
        { CuckooFilter<8> cf(CuckooFilter<8>::buckets_for(n, 0.9), 5); one(cf, "cuckoo8"); }
        { CuckooFilter<16> cf(CuckooFilter<16>::buckets_for(n, 0.9), 5); one(cf, "cuckoo16"); }
        std::fprintf(stderr, "  pitfall bad_delete done\n");
    }
    // (c) duplicate keys: cuckoo stores copies until both buckets are full; XOR never peels
    {
        CuckooFilter<12> cf(1 << 16, 6);
        int copies = 0;
        while (copies < 100 && cf.insert(42)) copies++;  // the last accepted copy lands in the stash
        prow("duplicates", "cuckoo12", "copies_accepted_incl_stash", copies);
        prow("duplicates", "cuckoo12", "slots_per_key_pair", 2 * 4);
        const size_t n = 100000;
        auto keys = gen_keys(0, n, O.run);
        for (size_t i = 0; i < n / 1000; ++i) keys[i * 1000 + 1] = keys[i * 1000];  // 0.1% duplicates
        for (int dd = 0; dd < 2; ++dd) {
            XorFilter<8> xf; XorBuildStats st = xf.build(keys.data(), n, 8, 20, dd == 1);
            std::string v = dd ? "xor8 dedup" : "xor8 no-dedup";
            prow("duplicates", v, "build_ok", st.ok);
            prow("duplicates", v, "retries", st.retries);
            prow("duplicates", v, "build_ms", st.ms);
        }
        std::fprintf(stderr, "  pitfall duplicates done\n");
    }
    // (d) timer overhead and resolution: RDTSC pair vs QueryPerformanceCounter
    {
        auto keys = gen_keys(0, 10000000, O.run);
        auto q = make_queries(keys, 1 << 20, 0.5, 99, NEG_BASE, nullptr);
        LatResult ovh = timer_overhead(q, q.size());
        // TSC granularity: smallest and most common non-zero step between back-to-back reads
        {
            std::vector<uint64_t> d; d.reserve(200000);
            uint64_t prev = __rdtsc();
            while (d.size() < 200000) { uint64_t t = __rdtsc(); if (t != prev) d.push_back(t - prev); prev = t; }
            std::sort(d.begin(), d.end());
            prow("timer", "rdtsc", "tsc_min_step_ticks", (double)d.front());
            prow("timer", "rdtsc", "tsc_median_step_ticks", (double)d[d.size() / 2]);
            prow("timer", "rdtsc", "tsc_ticks_per_ns", tsc_per_ns());
            prow("timer", "rdtsc", "tsc_min_step_ns", d.front() / tsc_per_ns());
        }
        prow("timer", "rdtsc", "empty_p50_ns", ovh.p50);
        prow("timer", "rdtsc", "empty_p99_ns", ovh.p99);
        std::vector<double> e(q.size());
        for (size_t i = 0; i < q.size(); ++i) {
            auto a = Clock::now(); uint64_t k = q[i]; asm volatile("" : "+r"(k)); auto b = Clock::now();
            e[i] = std::chrono::duration<double, std::nano>(b - a).count(); g_sink += k & 1;
        }
        LatResult qo = lat_stats(e);
        prow("timer", "qpc", "empty_p50_ns", qo.p50);
        prow("timer", "qpc", "empty_p99_ns", qo.p99);
        with_filter(parse_spec("bbloom-t1"), keys, 13, [&](auto& f, BuildInfo&) {
            g_sink += count_hits(f, q.data(), q.size());
            auto a = Clock::now(); g_sink += count_hits(f, q.data(), q.size());
            prow("timer", "batched", "ns_per_query", secs_since(a) * 1e9 / q.size());
            std::vector<double> lt(q.size()), lq(q.size());
            const double tpn = tsc_per_ns();
            for (size_t i = 0; i < q.size(); ++i) {
                uint64_t k = q[i]; uint64_t t0 = tsc_start(); asm volatile("" : "+r"(k));
                bool r = f.contains(k); asm volatile("" : "+r"(r)); uint64_t t1 = tsc_stop();
                lt[i] = (t1 - t0) / tpn; g_sink += r;
            }
            for (size_t i = 0; i < q.size(); ++i) {
                uint64_t k = q[i]; auto a2 = Clock::now(); asm volatile("" : "+r"(k));
                bool r = f.contains(k); asm volatile("" : "+r"(r)); auto b2 = Clock::now();
                lq[i] = std::chrono::duration<double, std::nano>(b2 - a2).count(); g_sink += r;
            }
            LatResult a1 = lat_stats(lt), a2 = lat_stats(lq);
            prow("timer", "rdtsc", "lookup_p50_ns", a1.p50); prow("timer", "rdtsc", "lookup_p99_ns", a1.p99);
            prow("timer", "rdtsc", "lookup_mean_ns", a1.mean);
            prow("timer", "qpc", "lookup_p50_ns", a2.p50); prow("timer", "qpc", "lookup_p99_ns", a2.p99);
            prow("timer", "qpc", "lookup_mean_ns", a2.mean);
            // distinct values observed with QPC: shows the 100 ns quantization
            std::sort(lq.begin(), lq.end());
            prow("timer", "qpc", "distinct_values", (double)(std::unique(lq.begin(), lq.end()) - lq.begin()));
        });
        std::fprintf(stderr, "  pitfall timer done\n");
    }
    // (e) hash quality: identity hash (std::hash<uint64_t>) vs mix64, random vs sequential keys
    hash_quality_case<MixHash>(KeyPattern::Random, "random");
    hash_quality_case<MixHash>(KeyPattern::Sequential, "sequential");
    hash_quality_case<IdentityHash>(KeyPattern::Random, "random");
    hash_quality_case<IdentityHash>(KeyPattern::Sequential, "sequential");
    std::fprintf(stderr, "  pitfall hash_quality done\n");
}

// ================================================== uProf helper: steady lookup loop
static void exp_pcm() {
    Spec sp = parse_spec(O.filter.empty() ? "xor8" : O.filter);
    auto keys = gen_keys(0, O.n, O.run);
    size_t npos = 0;
    auto q = make_queries(keys, O.queries, O.share / 100.0, 4242, NEG_BASE, &npos);
    with_filter(sp, keys, 9000, [&](auto& f, BuildInfo& bi) {
        g_sink += count_hits(f, q.data(), q.size());
        std::printf("READY\n"); std::fflush(stdout);
        auto a = Clock::now(); uint64_t passes = 0;
        while (secs_since(a) < O.seconds) { g_sink += count_hits(f, q.data(), q.size()); passes++; }
        double s = secs_since(a);
        std::printf("RESULT,filter,%s,n,%zu,neg_share,%.0f,bits_per_entry,%.4f,ns_per_query,%.4f,queries_total,%llu\n",
                    sp.name.c_str(), O.n, O.share, 8.0 * bi.bytes / O.n, s * 1e9 / (passes * q.size()),
                    (unsigned long long)(passes * q.size()));
    });
}

// ------------------------------------------------------------------------------- main
int main(int argc, char** argv) {
    bool test = false, topo = false, calib = false, tsc = false;
    for (int a = 1; a < argc; ++a) {
        std::string k = argv[a];
        auto v = [&]() -> std::string { if (a + 1 >= argc) { std::fprintf(stderr, "missing value for %s\n", k.c_str()); std::exit(2); } return argv[++a]; };
        if (k == "--test") test = true;
        else if (k == "--topo") topo = true;
        else if (k == "--calib") calib = true;
        else if (k == "--tsc") tsc = true;
        else if (k == "--header") O.header = true;
        else if (k == "--exp") O.exp = v();
        else if (k == "--n") O.n = (size_t)std::atof(v().c_str());
        else if (k == "--neg") O.neg = (size_t)std::atof(v().c_str());
        else if (k == "--queries") O.queries = (size_t)std::atof(v().c_str());
        else if (k == "--nb") O.nbs = parse_list<size_t>(v());
        else if (k == "--ns") O.ns = parse_list<size_t>(v());
        else if (k == "--fbits") O.fbits = parse_list<int>(v());
        else if (k == "--kicks") O.kicks = parse_list<int>(v());
        else if (k == "--threads") O.threads = parse_list<int>(v());
        else if (k == "--shares") O.shares = parse_list<double>(v());
        else if (k == "--factors") O.factors = parse_list<double>(v());
        else if (k == "--filters") O.filters = v();
        else if (k == "--filter") O.filter = v();
        else if (k == "--share") O.share = std::atof(v().c_str());
        else if (k == "--seconds") O.seconds = std::atof(v().c_str());
        else if (k == "--seeds") O.seeds = std::atoi(v().c_str());
        else if (k == "--trials") O.trials = std::atoi(v().c_str());
        else if (k == "--run") O.run = std::atoi(v().c_str());
        else if (k == "--cpu") O.cpu = std::atoi(v().c_str());
        else if (k == "--load") CUCKOO_LOAD = std::atof(v().c_str());
        else { std::fprintf(stderr, "unknown option %s\n", k.c_str()); return 2; }
    }
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    if (O.cpu >= 0 && !pin_current_thread(O.cpu))
        std::fprintf(stderr, "SetThreadAffinityMask(%d) failed, continuing unpinned\n", O.cpu);

    if (topo) {
        auto cores = get_topology();
        std::printf("physical cores: %zu\n", cores.size());
        for (size_t c = 0; c < cores.size(); ++c) {
            std::printf("core %2zu  L3/CCX %d  logical:", c, cores[c].l3);
            for (int l : cores[c].logical) std::printf(" %d", l);
            std::printf("\n");
        }
        std::printf("thread order (physical first, then SMT):");
        for (int l : thread_cpu_order(cores)) std::printf(" %d", l);
        std::printf("\n");
        return 0;
    }
    if (calib) { std::printf("%.4f\n", calibrate_ghz()); return 0; }
    if (tsc) { std::printf("%.4f\n", tsc_per_ns()); return 0; }
    if (test) return run_tests();

    if (O.exp == "space") exp_space();
    else if (O.exp == "lookup") exp_lookup();
    else if (O.exp == "dynamic") exp_dynamic();
    else if (O.exp == "maxload") exp_maxload();
    else if (O.exp == "threads") exp_threads();
    else if (O.exp == "xorbuild") exp_xorbuild();
    else if (O.exp == "pitfalls") exp_pitfalls();
    else if (O.exp == "pcm") exp_pcm();
    else { std::fprintf(stderr, "unknown or missing --exp (space|lookup|dynamic|maxload|threads|xorbuild|pitfalls|pcm)\n"); return 2; }
    if (g_sink == 0x123456789) std::fprintf(stderr, "#");
    return 0;
}
