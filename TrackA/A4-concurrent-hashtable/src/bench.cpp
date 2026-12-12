// bench.cpp - throughput / latency benchmark for the concurrent hash table (Windows).
//
//   bench topo                         topology + placements (data/raw/topology.txt)
//   bench calib [--cpu N]              core clock in GHz (dependent add chain, 1 add/cycle)
//   bench table [options] [--header]   one CSV row: one configuration, `trials` trials
//   bench fs    [options] [--header]   false-sharing counter microbenchmark, one CSV row
//
// table options (defaults in brackets):
//   --strategy coarse|striped|rw [striped]  coarse = one global lock (stripes forced to 1)
//   --lock srw|std [srw]       srw = Win32 SRWLOCK; std = std::mutex / std::shared_mutex
//   --stripes S [1024]         power of two; stripe = bucket % S
//   --pad 0|64|128 [64]        stripe alignment (0 = packed, srw only)
//   --sizectr stripe|atomic [stripe]  atomic = extra global std::atomic size counter (srw)
//   --workload lookup|insert|update|erase|mixed [mixed]
//        lookup  100% find, table prefilled with all N keys (all hits)
//        insert  100% insert of unique keys: each trial clears the table and the threads
//                insert N fresh keys (disjoint slices); fixed work, time to finish
//        update  100% update of existing keys (prefilled with all N)
//        erase   50% erase / 50% insert over N keys, prefilled with N/2 (erase-heavy)
//                (insert vs erase is drawn at run time; see OP_WRITE)
//        mixed   70% find / 15% insert / 15% erase over N keys, prefilled with N/2
//   --dist uniform|zipf [uniform]  --theta T [0.99]  key popularity (zipf: rank 0 hottest)
//   --keys N [1000000]   key universe / dataset size; buckets = next pow2 >= N (load <= 1)
//   --threads T [1]      --placement compact|spread|smtpack [compact]
//   --trials K [3]       --ms D [200] per trial   --warm-ms W [100]
//   --sample P [64]      time every P-th op with rdtsc (P = 64 fixed block; 0 = off)
//   --stream L [262144]  pre-generated ops per thread (power of two, replayed cyclically)
//   --ready              print READY before the timed trials (hardware-counter scripts)
//   --verbose            phase timings on stderr
//   --exp/--tag/--run    labels copied into the CSV row
//
// fs options: --layout packed|pad64|pad128|shared  --op store|rmw  --threads --placement
//             --trials --ms --warm-ms --ready
//
// Method: threads are pinned (SetThreadAffinityMask) to logical processors chosen from the
// real topology (topology.h); process priority HIGH. Op streams are generated before
// timing; every trial starts all threads from one barrier and stops at a common TSC
// deadline (checked every 64 ops). Throughput = total ops / (last thread end - start).
// The row reports the median trial and min/max over trials; repetitions across fresh
// processes are done by run_all.ps1. Per-thread counters live in 64 B-aligned slots.
#include <cinttypes>
#include <memory>

#include "common.h"
#include "hashtable.h"
#include "topology.h"

using namespace ht;

namespace {

// OP_WRITE = insert or erase, chosen 50/50 at run time with the thread's RNG. If the choice
// were stored in the stream, replaying the stream would make every insert meet the key it
// inserted itself one pass earlier (and fail), turning a write-heavy mix read-mostly.
enum Op : uint32_t { OP_FIND = 0, OP_INSERT = 1, OP_WRITE = 2, OP_UPDATE = 3 };
constexpr uint32_t kRankMask = (1u << 30) - 1;
inline uint64_t key_of(uint32_t rank) { return mix64(uint64_t(rank) + 1); }

struct Cfg {
    std::string mode, strategy = "striped", lock = "srw", sizectr = "stripe", workload = "mixed", dist = "uniform",
                       placement = "compact", exp = "adhoc", tag = "", layout = "pad64", fsop = "store";
    long long stripes = 1024, pad = 64, keys = 1000000, threads = 1, trials = 3, ms = 200, warm_ms = 100,
              sample = 64, stream = 262144, run = 1;
    double theta = 0.99;
    uint64_t seed = 42;
    bool header = false, ready = false, verbose = false;
};

struct alignas(64) WorkerOut {
    uint64_t ops = 0, succ = 0, end_tsc = 0, sink = 0;
    double t_started = 0, t_pinned = 0, t_ready = 0;  // ms since process setup (--verbose)
    std::vector<uint32_t> lat;  // sampled op latency in TSC ticks
};

std::string join_lps(const std::vector<int>& v) {
    std::string s;
    for (size_t i = 0; i < v.size(); ++i) s += (i ? ";" : "") + std::to_string(v[i]);
    return s;
}

struct PlaceInfo {
    std::vector<int> lps;
    int smt = 0, ccx_used = 0;
};
PlaceInfo placement(const Topology& topo, int threads, const std::string& policy) {
    PlaceInfo p;
    p.lps = topo.place(threads, policy);
    if (p.lps.empty()) return p;
    std::vector<int> core_cnt(topo.ncores(), 0), ccx_cnt(std::max(1, topo.nccx), 0);
    for (int lp : p.lps) {
        int c = topo.core_of_lp(lp);
        if (c < 0) continue;
        if (++core_cnt[c] > 1) p.smt = 1;
        ccx_cnt[topo.core_ccx[c]]++;
    }
    for (int x : ccx_cnt) p.ccx_used += x > 0;
    return p;
}

// HIGH process class; the (unpinned) main thread gets the workers' HIGHEST level too, so
// it is not starved for seconds when the workers occupy every logical CPU (24 threads).
void set_priority() {
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
}

// Main thread: sleep through most of a trial instead of polling the barrier, so it
// rarely preempts a worker.
void sleep_until_tsc(uint64_t t, double tpn) {
    uint64_t now = rdtsc_now();
    if (t > now) {
        double ms = double(t - now) / tpn / 1e6;
        if (ms > 20) std::this_thread::sleep_for(std::chrono::milliseconds(int64_t(ms) - 16));
    }
}

// ---------------------------------------------------------------------------------------
// Table benchmark
// ---------------------------------------------------------------------------------------
template <class Tab>
int run_table(const Cfg& c, const Topology& topo) {
    const int T = int(c.threads);
    PlaceInfo pl = placement(topo, T, c.placement);
    if (pl.lps.empty()) {
        std::fprintf(stderr, "placement %s cannot fit %d threads\n", c.placement.c_str(), T);
        return 2;
    }
    const uint32_t N = uint32_t(c.keys);
    const bool is_insert = c.workload == "insert";
    const size_t stripes = c.strategy == "coarse" ? 1 : size_t(c.stripes);
    const auto t_begin = std::chrono::steady_clock::now();
    auto phase = [&](const char* what) {
        if (c.verbose)
            std::fprintf(stderr, "[%8.1f ms] %s\n",
                         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_begin).count(), what);
    };
    Tab tab(N, stripes, T + 1);
    const double tpn = tsc_per_ns();
    phase("table + tsc calibration");

    // ---- op streams (outside timing) ----
    std::vector<std::vector<uint32_t>> streams(T);
    Zipf zipf(N, c.dist == "zipf" ? c.theta : 0.0);
    for (int t = 0; t < T; ++t) {
        auto& s = streams[t];
        if (is_insert) {
            for (uint32_t r = uint32_t(t); r < N; r += uint32_t(T)) s.push_back((OP_INSERT << 30) | r);
            continue;
        }
        Rng g(c.seed * 1000003 + t);
        s.resize(size_t(c.stream));
        for (auto& e : s) {
            uint32_t r = uint32_t(zipf.sample(g));
            uint32_t pct = uint32_t(g.below(100)), op;
            if (c.workload == "lookup") op = OP_FIND;
            else if (c.workload == "update") op = OP_UPDATE;
            else if (c.workload == "erase") op = OP_WRITE;               // 50% erase / 50% insert
            else op = pct < 70 ? OP_FIND : OP_WRITE;                       // mixed: 70 / 15 / 15
            e = (op << 30) | r;
        }
    }

    // ---- prefill (main thread, pool T) and per-thread node reserves ----
    if (!is_insert) {
        const bool half = c.workload == "erase" || c.workload == "mixed";
        for (uint32_t r = 0; r < N; ++r)
            if (!half || (r & 1) == 0) tab.insert(key_of(r), Value{r, 0}, T);
        for (int t = 0; t < T; ++t) tab.pool(t).reserve(16384);
    } else {
        for (int t = 0; t < T; ++t) tab.pool(t).reserve(N / T + 64);
    }
    const int64_t prefill = tab.size();
    phase("streams + prefill");

    // ---- workers ----
    std::vector<WorkerOut> out(T);
    SpinBarrier bar(T + 1);
    std::atomic<uint64_t> deadline{0};
    std::atomic<int> measuring{0}, quit{0}, pinned_ok{0};
    std::vector<std::thread> th;
    for (int t = 0; t < T; ++t) {
        th.emplace_back([&, t] {
            auto ms_now = [&] { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_begin).count(); };
            out[t].t_started = ms_now();
            // Raise priority BEFORE pinning: a thread moved to a CPU that another
            // high-priority thread occupies would otherwise wait for Windows' starvation
            // boost (~4 s) before it can even raise its own priority.
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
            if (pin_this_thread(pl.lps[t])) pinned_ok.fetch_add(1);
            out[t].t_pinned = ms_now();
            WorkerOut& o = out[t];
            o.lat.reserve(1 << 20);
            o.t_ready = ms_now();
            const auto& s = streams[t];
            const size_t mask = s.size() - 1;  // cyclic streams have power-of-two length
            size_t pos = 0;
            uint64_t sink = 0;
            Rng wr(c.seed * 7919 + t);
            auto do_op = [&](uint32_t e, uint64_t i) -> bool {
                const uint32_t r = e & kRankMask;
                const uint64_t key = key_of(r);
                switch (e >> 30) {
                    case OP_FIND: {
                        Value v{0, 0};
                        bool h = tab.find(key, &v);
                        sink += v.a;
                        return h;
                    }
                    case OP_INSERT: return tab.insert(key, Value{r, i}, t);
                    case OP_WRITE:
                        if (wr.next() & 1) return tab.insert(key, Value{r, i}, t);
                        return tab.erase(key, t);
                    default: return tab.update(key, Value{r, i});
                }
            };
            for (;;) {
                bar.wait();  // trial start
                if (quit.load()) break;
                const bool rec = measuring.load() != 0;
                if (!rec) o.lat.clear();
                uint64_t ops = 0, succ = 0;
                const bool samp = c.sample > 0;
                if (is_insert) {
                    for (size_t i = 0; i < s.size(); ++i) {
                        if (samp && (i & 63) == 0) {
                            uint64_t t0 = rdtsc_now();
                            succ += do_op(s[i], i);
                            uint64_t dt = rdtsc_now() - t0;
                            if (o.lat.size() < o.lat.capacity()) o.lat.push_back(uint32_t(std::min<uint64_t>(dt, 0xffffffffu)));
                        } else {
                            succ += do_op(s[i], i);
                        }
                    }
                    ops = s.size();
                } else {
                    const uint64_t dl = deadline.load();
                    for (;;) {
                        {
                            uint64_t t0 = samp ? rdtsc_now() : 0;
                            succ += do_op(s[pos], ops);
                            if (samp) {
                                uint64_t dt = rdtsc_now() - t0;
                                if (o.lat.size() < o.lat.capacity()) o.lat.push_back(uint32_t(std::min<uint64_t>(dt, 0xffffffffu)));
                            }
                            pos = (pos + 1) & mask;
                        }
                        for (int k = 1; k < 64; ++k) {
                            succ += do_op(s[pos], ops + k);
                            pos = (pos + 1) & mask;
                        }
                        ops += 64;
                        if (rdtsc_now() >= dl) break;
                    }
                }
                o.end_tsc = rdtsc_now();
                o.ops = ops;
                o.succ = succ;
                o.sink += sink;
                bar.wait();  // trial end
            }
        });
    }

    std::vector<double> mops, fair;
    uint64_t total_ops = 0, total_succ = 0;
    const int ntr = int(c.trials);
    phase("threads created");
    for (int trial = -1; trial < ntr; ++trial) {
        phase("trial start");
        if (trial == 0 && c.ready) {
            std::printf("READY\n");
            std::fflush(stdout);
        }
        measuring = trial >= 0;
        if (is_insert) {
            tab.clear(T);
            for (int t = 0; t < T; ++t) tab.move_free_nodes(T, t, N / T + 64);
        }
        const uint64_t dur = uint64_t((trial < 0 ? c.warm_ms : c.ms) * 1e6 * tpn);
        const uint64_t start = rdtsc_now();
        deadline = start + dur;
        bar.wait(true);  // release workers
        phase("  workers released");
        if (!is_insert) sleep_until_tsc(start + dur, tpn);
        bar.wait(true);  // wait for them to finish
        if (trial < 0) continue;
        uint64_t ops = 0, succ = 0, end = start, mn = ~0ull, mx = 0;
        for (auto& o : out) {
            ops += o.ops;
            succ += o.succ;
            end = std::max(end, o.end_tsc);
            mn = std::min(mn, o.ops);
            mx = std::max(mx, o.ops);
        }
        double ns = double(end - start) / tpn;
        mops.push_back(double(ops) / ns * 1e3);
        fair.push_back(mx ? double(mn) / double(mx) : 0);
        total_ops += ops;
        total_succ += succ;
    }
    phase("trials done");
    quit = 1;
    bar.wait(true);
    for (auto& x : th) x.join();
    phase("threads joined");

    // ---- latency percentiles over every sampled op of the measured trials ----
    std::vector<uint64_t> lat;
    for (auto& o : out) lat.insert(lat.end(), o.lat.begin(), o.lat.end());
    const size_t nsamp = lat.size();
    double p50 = percentile(lat, 50) / tpn, p95 = percentile(lat, 95) / tpn, p99 = percentile(lat, 99) / tpn,
           p999 = percentile(lat, 99.9) / tpn;

    // ---- end-of-run sanity checks ----
    phase("percentiles");
    if (c.verbose)
        for (int t = 0; t < T; ++t)
            std::fprintf(stderr, "  worker %2d cpu %2d: started %.1f pinned %.1f ready %.1f ms\n", t, pl.lps[t], out[t].t_started,
                         out[t].t_pinned, out[t].t_ready);
    std::string err, check = "ok";
    int64_t fin = tab.check_invariants(&err);
    phase("invariants checked");
    if (fin < 0) check = "FAIL:" + err;
    else if ((c.workload == "lookup" || c.workload == "update" || is_insert) && fin != int64_t(N))
        check = "FAIL:size " + std::to_string(fin) + " != " + std::to_string(N);
    double succ_rate = total_ops ? double(total_succ) / double(total_ops) : 0;
    if ((c.workload == "lookup" || c.workload == "update" || is_insert) && succ_rate != 1.0) check = "FAIL:success rate";
    if (pinned_ok.load() != T) check += "|unpinned";
    uint64_t sink = 0;
    for (auto& o : out) sink += o.sink;

    if (c.header)
        std::printf("exp,tag,run,strategy,lock,stripes,pad,sizectr,stripe_bytes,buckets,workload,dist,theta,keys,threads,"
                    "placement,smt,ccx_used,cpus,trials,ms,mops,mops_min,mops_max,ops_total,succ_rate,fair_min_max,"
                    "lat_p50_ns,lat_p95_ns,lat_p99_ns,lat_p999_ns,lat_samples,prefill,final_size,check,tsc_ghz,sink\n");
    std::printf("%s,%s,%lld,%s,%s,%zu,%lld,%s,%zu,%zu,%s,%s,%.3g,%u,%d,%s,%d,%d,%s,%d,%lld,%.4f,%.4f,%.4f,%" PRIu64
                ",%.4f,%.3f,%.1f,%.1f,%.1f,%.1f,%zu,%lld,%lld,%s,%.4f,%" PRIu64 "\n",
                c.exp.c_str(), c.tag.c_str(), c.run, c.strategy.c_str(), Tab::lock_name(), tab.stripes(), c.pad,
                c.sizectr.c_str(), Tab::stripe_bytes(), tab.buckets(), c.workload.c_str(), c.dist.c_str(),
                c.dist == "zipf" ? c.theta : 0.0, N, T, c.placement.c_str(), pl.smt, pl.ccx_used,
                join_lps(pl.lps).c_str(), ntr, is_insert ? 0LL : c.ms, median(mops),
                *std::min_element(mops.begin(), mops.end()), *std::max_element(mops.begin(), mops.end()), total_ops,
                succ_rate, median(fair), p50, p95, p99, p999, nsamp, (long long)prefill, (long long)fin, check.c_str(),
                tpn, sink & 1);
    return check.rfind("FAIL", 0) == 0 ? 1 : 0;
}

int dispatch_table(const Cfg& c, const Topology& topo) {
    const bool rw = c.strategy == "rw";
    if (c.strategy != "coarse" && c.strategy != "striped" && c.strategy != "rw") {
        std::fprintf(stderr, "unknown strategy %s\n", c.strategy.c_str());
        return 2;
    }
    if (c.lock == "std") {
        if (c.pad != 64 || c.sizectr != "stripe") { std::fprintf(stderr, "lock std supports pad 64, sizectr stripe only\n"); return 2; }
        return rw ? run_table<Table<LockStdRW, true, 64>>(c, topo) : run_table<Table<LockStd, false, 64>>(c, topo);
    }
    if (c.lock != "srw") { std::fprintf(stderr, "unknown lock %s\n", c.lock.c_str()); return 2; }
    if (c.sizectr == "atomic") {
        if (rw || c.pad != 64) { std::fprintf(stderr, "sizectr atomic: exclusive, pad 64 only\n"); return 2; }
        return run_table<Table<LockSrw, false, 64, Variant::AtomicSize>>(c, topo);
    }
    if (rw) {
        if (c.pad != 64) { std::fprintf(stderr, "rw: pad 64 only\n"); return 2; }
        return run_table<Table<LockSrw, true, 64>>(c, topo);
    }
    switch (c.pad) {
        case 0: return run_table<Table<LockSrw, false, 0>>(c, topo);
        case 64: return run_table<Table<LockSrw, false, 64>>(c, topo);
        case 128: return run_table<Table<LockSrw, false, 128>>(c, topo);
    }
    std::fprintf(stderr, "pad must be 0, 64 or 128\n");
    return 2;
}

// ---------------------------------------------------------------------------------------
// False-sharing microbenchmark: each thread increments its OWN counter.
//   packed  counters 8 B apart (8 per cache line)     pad64  one per 64 B line
//   pad128  one per 128 B (adjacent-line prefetcher pairs lines)
//   shared  all threads increment ONE counter (true sharing; needs --op rmw)
//   --op store: c.store(c.load()+1) (plain mov, no lock prefix); rmw: fetch_add (lock xadd)
// ---------------------------------------------------------------------------------------
int run_fs(const Cfg& c, const Topology& topo) {
    const int T = int(c.threads);
    PlaceInfo pl = placement(topo, T, c.placement);
    if (pl.lps.empty()) { std::fprintf(stderr, "placement cannot fit\n"); return 2; }
    size_t stride;
    if (c.layout == "packed") stride = 8;
    else if (c.layout == "pad64") stride = 64;
    else if (c.layout == "pad128") stride = 128;
    else if (c.layout == "shared") stride = 0;
    else { std::fprintf(stderr, "unknown layout\n"); return 2; }
    const bool rmw = c.fsop == "rmw";
    if (stride == 0 && !rmw) { std::fprintf(stderr, "shared layout needs --op rmw\n"); return 2; }
    void* mem = _aligned_malloc(128 * 64 + 128, 128);
    std::memset(mem, 0, 128 * 64 + 128);
    auto ctr = [&](int t) { return reinterpret_cast<std::atomic<uint64_t>*>(static_cast<char*>(mem) + stride * t); };
    const double tpn = tsc_per_ns();
    std::vector<WorkerOut> out(T);
    SpinBarrier bar(T + 1);
    std::atomic<uint64_t> deadline{0};
    std::atomic<int> quit{0}, pinned_ok{0};
    std::vector<std::thread> th;
    for (int t = 0; t < T; ++t)
        th.emplace_back([&, t] {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);  // before pinning (see run_table)
            if (pin_this_thread(pl.lps[t])) pinned_ok.fetch_add(1);
            std::atomic<uint64_t>* x = ctr(t);
            for (;;) {
                bar.wait();
                if (quit.load()) break;
                const uint64_t dl = deadline.load();
                uint64_t n = 0;
                do {
                    if (rmw)
                        for (int k = 0; k < 256; ++k) x->fetch_add(1, std::memory_order_relaxed);
                    else
                        for (int k = 0; k < 256; ++k) x->store(x->load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
                    n += 256;
                } while (rdtsc_now() < dl);
                out[t].end_tsc = rdtsc_now();
                out[t].ops += n;  // cumulative over trials (for the sanity check)
                out[t].succ = n;  // this trial
                bar.wait();
            }
        });
    std::vector<double> rate;
    for (int trial = -1; trial < int(c.trials); ++trial) {
        if (trial == 0 && c.ready) {
            std::printf("READY\n");
            std::fflush(stdout);
        }
        const uint64_t start = rdtsc_now();
        deadline = start + uint64_t((trial < 0 ? c.warm_ms : c.ms) * 1e6 * tpn);
        bar.wait(true);
        sleep_until_tsc(deadline.load(), tpn);
        bar.wait(true);
        if (trial < 0) continue;
        uint64_t n = 0, end = start;
        for (auto& o : out) n += o.succ, end = std::max(end, o.end_tsc);
        rate.push_back(double(n) / (double(end - start) / tpn) * 1e3);  // M increments / s
    }
    quit = 1;
    bar.wait(true);
    for (auto& x : th) x.join();
    // sanity: counters must equal the increments performed (all trials incl. warm-up)
    uint64_t want = 0, have = 0;
    for (auto& o : out) want += o.ops;
    if (stride == 0) have = ctr(0)->load();
    else for (int t = 0; t < T; ++t) have += ctr(t)->load();
    std::string check = want == have ? "ok" : "FAIL:counter mismatch";
    if (pinned_ok.load() != T) check += "|unpinned";
    _aligned_free(mem);
    double med = median(rate);
    if (c.header)
        std::printf("exp,tag,run,layout,op,threads,placement,smt,ccx_used,cpus,trials,ms,minc_s,minc_s_min,minc_s_max,"
                    "ns_per_inc_per_thread,check,tsc_ghz\n");
    std::printf("%s,%s,%lld,%s,%s,%d,%s,%d,%d,%s,%lld,%lld,%.3f,%.3f,%.3f,%.3f,%s,%.4f\n", c.exp.c_str(), c.tag.c_str(),
                c.run, c.layout.c_str(), c.fsop.c_str(), T, c.placement.c_str(), pl.smt, pl.ccx_used,
                join_lps(pl.lps).c_str(), c.trials, c.ms, med, *std::min_element(rate.begin(), rate.end()),
                *std::max_element(rate.begin(), rate.end()), med > 0 ? 1e3 * T / med : 0, check.c_str(), tpn);
    return check == "ok" ? 0 : 1;
}

double calib_ghz(int cpu) {
    pin_this_thread(cpu);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    double best = 0;
    for (int rep = 0; rep < 5; ++rep) {
        uint64_t x = 0, n = 200000000;
        auto t0 = std::chrono::steady_clock::now();
        asm volatile("1:\n\tadd $1, %0\n\tsub $1, %1\n\tjnz 1b" : "+r"(x), "+r"(n));
        double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        best = std::max(best, 200000000.0 / s / 1e9);
    }
    return best;
}

}  // namespace

int main(int argc, char** argv) {
    Args a(argc, argv);
    if (a.v.empty()) {
        std::fprintf(stderr, "usage: bench topo | calib [--cpu N] | table [opts] | fs [opts]  (see bench.cpp header)\n");
        return 2;
    }
    Cfg c;
    c.mode = a.v[0];
    c.strategy = a.str("--strategy", c.strategy);
    c.lock = a.str("--lock", c.lock);
    c.stripes = a.num("--stripes", c.stripes);
    c.pad = a.num("--pad", c.pad);
    c.sizectr = a.str("--sizectr", c.sizectr);
    c.workload = a.str("--workload", c.workload);
    c.dist = a.str("--dist", c.dist);
    c.theta = a.dbl("--theta", c.theta);
    c.keys = a.num("--keys", c.keys);
    c.threads = a.num("--threads", c.threads);
    c.placement = a.str("--placement", c.placement);
    c.trials = a.num("--trials", c.trials);
    c.ms = a.num("--ms", c.ms);
    c.warm_ms = a.num("--warm-ms", c.warm_ms);
    c.sample = a.num("--sample", c.sample);
    c.stream = a.num("--stream", c.stream);
    c.seed = (uint64_t)a.num("--seed", 42);
    c.exp = a.str("--exp", c.exp);
    c.tag = a.str("--tag", c.tag);
    c.run = a.num("--run", 1);
    c.layout = a.str("--layout", c.layout);
    c.fsop = a.str("--op", c.fsop);
    c.header = a.has("--header");
    c.ready = a.has("--ready");
    c.verbose = a.has("--verbose");
    if (c.stream & (c.stream - 1)) { std::fprintf(stderr, "--stream must be a power of two\n"); return 2; }
    if (c.stripes < 1 || (c.stripes & (c.stripes - 1))) { std::fprintf(stderr, "--stripes must be a power of two\n"); return 2; }
    if (c.keys < 2 || c.keys > (long long)kRankMask) { std::fprintf(stderr, "--keys out of range\n"); return 2; }
    if (c.trials < 1) c.trials = 1;

    Topology topo = Topology::detect();
    if (c.mode == "topo") {
        std::printf("%s", topo.describe().c_str());
        for (const char* p : {"compact", "spread", "smtpack"})
            for (int t : {1, 2, 3, 4, 6, 8, 12, 16, 24}) {
                PlaceInfo pl = placement(topo, t, p);
                if (!pl.lps.empty())
                    std::printf("placement %-8s threads %2d -> cpus %s (ccx used %d, smt %d)\n", p, t, join_lps(pl.lps).c_str(),
                                pl.ccx_used, pl.smt);
            }
        return 0;
    }
    if (c.mode == "calib") {
        std::printf("%.3f\n", calib_ghz(int(a.num("--cpu", 2))));
        return 0;
    }
    set_priority();
    if (c.mode == "table") return dispatch_table(c, topo);
    if (c.mode == "fs") return run_fs(c, topo);
    std::fprintf(stderr, "unknown mode %s\n", c.mode.c_str());
    return 2;
}
