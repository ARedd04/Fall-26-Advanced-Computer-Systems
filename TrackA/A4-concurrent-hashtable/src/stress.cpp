// stress.cpp - correctness, stress and race tests for every table variant (portable C++17).
//
//   stress [--threads T] [--ops N] [--quick] [--only SUBSTR] [--skip SUBSTR] [--no-bugs] [--bugs-only]
//          [--seed S] [--csv FILE] [--timeout-s S]
//
// Tests (each on every correct variant):
//   seq       1 thread vs std::unordered_map: every return value and value checked, final
//             state compared, invariants checked every 20k ops.
//   disjoint  T threads, thread t owns keys r*T+t, so each thread's results are fully
//             deterministic: it checks every return value against its own sequential
//             reference map; afterwards the table must equal the union of the references.
//   hot       T threads hammer 16 shared keys (max contention). Final state isn't
//             deterministic, but per-key conservation is: for each key,
//             (#successful inserts - #successful erases) summed over threads must be 0 or 1
//             and equal its final presence; size() must equal the sum. Every value read is
//             checked for integrity (b == a ^ check(key)) to catch torn/misplaced writes.
//   race      all threads leave a barrier together and insert (then erase) the same 64
//             fresh keys: exactly one insert and one erase per key may succeed, per round.
//   snapshot  T-1 writers mutate while 1 thread repeatedly runs check_invariants(), size()
//             and for_each() (the all-stripe, ascending-order lock path). Each snapshot must
//             satisfy I1-I4 -> every operation is atomic w.r.t. the stripe locks; a
//             watchdog turns a deadlock into a reported failure.
// Deliberately buggy variants (bug_racy_size, bug_check_then_act) run hot and race and
// are EXPECTED to fail; the program reports whether the bug was detected.
// Exit code: 0 if every correct variant passes all tests, 1 otherwise, 3 on timeout.
#include <cinttypes>
#include <unordered_map>

#include "common.h"
#include "hashtable.h"

using namespace ht;

namespace {

struct Cfg {
    int threads = 8;
    long long ops = 200000;  // per thread
    uint64_t seed = 12345;
    std::string only, skip;
    bool bugs = true, correct = true;
    FILE* csv = nullptr;
    int timeout_s = 120;
};

std::atomic<long long> g_deadline_ms{0};
std::string g_current;
long long now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
void watchdog() {
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        long long d = g_deadline_ms.load();
        if (d > 0 && now_ms() > d) {
            std::printf("TIMEOUT  %s exceeded its time limit: possible DEADLOCK or livelock\n", g_current.c_str());
            std::fflush(stdout);
            std::_Exit(3);
        }
    }
}

inline uint64_t check_of(uint64_t key) { return mix64(key ^ 0xA5A5A5A5DEADBEEFULL); }
inline Value make_val(Rng& g, uint64_t key) {
    Value v;
    v.a = g.next();
    v.b = v.a ^ check_of(key);
    return v;
}
inline bool val_ok(const Value& v, uint64_t key) { return v.b == (v.a ^ check_of(key)); }
inline bool same(const Value& x, const Value& y) { return x.a == y.a && x.b == y.b; }

struct alignas(64) Slot {
    long long errors = 0;
    std::string first_error;
    void err(const std::string& m) {
        if (errors++ == 0) first_error = m;
    }
};

struct Outcome {
    bool ok = true;
    std::string msg;
    long long ops = 0;
};

template <class F>
void run_threads(int n, F&& f) {
    SpinBarrier bar(n);
    std::vector<std::thread> th;
    for (int t = 0; t < n; ++t)
        th.emplace_back([&, t] {
            bar.wait();
            f(t);
        });
    for (auto& x : th) x.join();
}

// ---------------------------------------------------------------------------------------
template <class Tab>
Outcome test_seq(const Cfg& c, size_t stripes) {
    Outcome o;
    Tab t(512, stripes, 1);
    std::unordered_map<uint64_t, Value> ref;
    Rng g(c.seed);
    const long long n = c.ops * 2;
    for (long long i = 0; i < n; ++i) {
        uint64_t key = g.below(4096) * 7;  // small raw keys: relies on the table's hash
        int op = int(g.below(100));
        Value v = make_val(g, key), out{};
        bool r, e;
        if (op < 30) {
            r = t.insert(key, v, 0);
            e = ref.emplace(key, v).second;
        } else if (op < 50) {
            r = t.erase(key, 0);
            e = ref.erase(key) > 0;
        } else if (op < 70) {
            r = t.update(key, v);
            auto it = ref.find(key);
            e = it != ref.end();
            if (e) it->second = v;
        } else {
            r = t.find(key, &out);
            auto it = ref.find(key);
            e = it != ref.end();
            if (r && e && !same(out, it->second)) return {false, "find returned a wrong value at op " + std::to_string(i), i};
        }
        if (r != e) return {false, "op " + std::to_string(op) + " returned " + std::to_string(r) + " expected " + std::to_string(e) + " at op " + std::to_string(i), i};
        if (i % 20000 == 0) {
            std::string err;
            if (t.check_invariants(&err) < 0) return {false, err, i};
        }
    }
    std::string err;
    int64_t cnt = t.check_invariants(&err);
    if (cnt < 0) return {false, err, n};
    if (cnt != (int64_t)ref.size()) return {false, "final size mismatch", n};
    long long bad = 0;
    t.for_each([&](uint64_t k, const Value& v) {
        auto it = ref.find(k);
        if (it == ref.end() || !same(it->second, v)) ++bad;
    });
    if (bad) return {false, std::to_string(bad) + " elements differ from the reference", n};
    o.ops = n;
    return o;
}

// ---------------------------------------------------------------------------------------
template <class Tab>
Outcome test_disjoint(const Cfg& c, size_t stripes) {
    const int T = c.threads;
    const uint64_t K = 2048;  // keys per thread
    Tab t(1024, stripes, T);
    std::vector<std::unordered_map<uint64_t, Value>> refs(T);
    std::vector<Slot> slots(T);
    run_threads(T, [&](int tid) {
        Rng g(c.seed * 31 + tid);
        auto& ref = refs[tid];
        Slot& s = slots[tid];
        for (long long i = 0; i < c.ops; ++i) {
            uint64_t key = g.below(K) * T + tid;
            int op = int(g.below(100));
            Value v = make_val(g, key), out{};
            bool r, e;
            if (op < 30) {
                r = t.insert(key, v, tid);
                e = ref.emplace(key, v).second;
            } else if (op < 50) {
                r = t.erase(key, tid);
                e = ref.erase(key) > 0;
            } else if (op < 70) {
                r = t.update(key, v);
                auto it = ref.find(key);
                e = it != ref.end();
                if (e) it->second = v;
            } else {
                r = t.find(key, &out);
                auto it = ref.find(key);
                e = it != ref.end();
                if (r && e && !same(out, it->second)) s.err("thread " + std::to_string(tid) + ": find saw a value it never wrote");
            }
            if (r != e) s.err("thread " + std::to_string(tid) + ": op " + std::to_string(op) + " returned " + std::to_string(r));
        }
    });
    Outcome o;
    o.ops = c.ops * T;
    for (auto& s : slots)
        if (s.errors) return {false, std::to_string(s.errors) + " wrong results; first: " + s.first_error, o.ops};
    std::string err;
    int64_t cnt = t.check_invariants(&err);
    if (cnt < 0) return {false, err, o.ops};
    size_t expect = 0;
    for (auto& r : refs) expect += r.size();
    if ((size_t)cnt != expect) return {false, "final size " + std::to_string(cnt) + " != reference " + std::to_string(expect), o.ops};
    long long bad = 0;
    t.for_each([&](uint64_t k, const Value& v) {
        auto& ref = refs[k % T];
        auto it = ref.find(k);
        if (it == ref.end() || !same(it->second, v)) ++bad;
    });
    if (bad) return {false, std::to_string(bad) + " elements differ from the reference", o.ops};
    return o;
}

// ---------------------------------------------------------------------------------------
template <class Tab>
Outcome test_hot(const Cfg& c, size_t stripes) {
    const int T = c.threads;
    const int K = 16;
    Tab t(64, stripes, T);
    struct alignas(64) Counts {
        long long ins[K] = {}, er[K] = {};
    };
    std::vector<Counts> cnt(T);
    std::vector<Slot> slots(T);
    std::vector<uint64_t> keys(K);
    for (int k = 0; k < K; ++k) keys[k] = mix64(1000 + k);
    run_threads(T, [&](int tid) {
        Rng g(c.seed * 77 + tid);
        Counts& my = cnt[tid];
        for (long long i = 0; i < c.ops; ++i) {
            int k = int(g.below(K));
            uint64_t key = keys[k];
            int op = int(g.below(100));
            Value v = make_val(g, key), out{};
            if (op < 35) {
                if (t.insert(key, v, tid)) ++my.ins[k];
            } else if (op < 70) {
                if (t.erase(key, tid)) ++my.er[k];
            } else if (op < 85) {
                t.update(key, v);
            } else {
                if (t.find(key, &out) && !val_ok(out, key)) slots[tid].err("torn or misplaced value read for key " + std::to_string(k));
            }
        }
    });
    Outcome o;
    o.ops = c.ops * T;
    for (auto& s : slots)
        if (s.errors) return {false, std::to_string(s.errors) + " integrity errors; first: " + s.first_error, o.ops};
    long long viol = 0, sum = 0;
    std::string first;
    for (int k = 0; k < K; ++k) {
        long long net = 0;
        for (int i = 0; i < T; ++i) net += cnt[i].ins[k] - cnt[i].er[k];
        bool present = t.find(keys[k], nullptr);
        sum += net;
        if (net != (present ? 1 : 0)) {
            if (!viol) first = "key " + std::to_string(k) + ": inserts-erases = " + std::to_string(net) + " but present = " + std::to_string(present);
            ++viol;
        }
    }
    if (viol) return {false, std::to_string(viol) + " keys violate insert/erase conservation; first: " + first, o.ops};
    std::string err;
    int64_t n = t.check_invariants(&err);
    if (n < 0) return {false, err, o.ops};
    if (n != sum) return {false, "table holds " + std::to_string(n) + " but conservation says " + std::to_string(sum), o.ops};
    return o;
}

// ---------------------------------------------------------------------------------------
// Exactly-once race: in every round all threads leave a barrier together and try to
// insert the SAME 64 fresh keys in the same order; exactly one insert per key may succeed.
// Then they all erase the same keys; exactly one erase per key may succeed. This lines
// threads up on the check-then-act window, where the "hot" test only meets it by chance.
template <class Tab>
Outcome test_race(const Cfg& c, size_t stripes) {
    const int T = std::max(2, c.threads);
    const int K = 64;
    const long long rounds = std::max<long long>(50, c.ops / 100);
    Tab t(256, stripes, T);
    std::vector<std::atomic<int>> ins_wins(K), er_wins(K);
    std::atomic<long long> bad_ins{0}, bad_er{0}, bad_size{0};
    SpinBarrier bar(T);
    std::vector<std::thread> th;
    for (int tid = 0; tid < T; ++tid)
        th.emplace_back([&, tid] {
            Rng g(c.seed + tid);
            for (long long r = 0; r < rounds; ++r) {
                const uint64_t base = uint64_t(r) * K;
                bar.wait();
                for (int k = 0; k < K; ++k)
                    if (t.insert(mix64(base + k), make_val(g, mix64(base + k)), tid)) ins_wins[k].fetch_add(1);
                bar.wait();
                if (tid == 0) {
                    for (int k = 0; k < K; ++k)
                        if (ins_wins[k].exchange(0) != 1) bad_ins.fetch_add(1);
                    if (t.size() != K) bad_size.fetch_add(1);
                }
                bar.wait();
                for (int k = 0; k < K; ++k)
                    if (t.erase(mix64(base + k), tid)) er_wins[k].fetch_add(1);
                bar.wait();
                if (tid == 0) {
                    for (int k = 0; k < K; ++k)
                        if (er_wins[k].exchange(0) != 1) bad_er.fetch_add(1);
                    if (t.size() != 0) bad_size.fetch_add(1);
                }
            }
        });
    for (auto& x : th) x.join();
    Outcome o;
    o.ops = rounds * K * 2 * T;
    if (bad_ins || bad_er || bad_size)
        return {false, std::to_string(bad_ins.load()) + " keys inserted != once, " + std::to_string(bad_er.load()) +
                           " erased != once, " + std::to_string(bad_size.load()) + " wrong size() checks",
                o.ops};
    std::string err;
    if (t.check_invariants(&err) < 0) return {false, err, o.ops};
    o.msg = std::to_string(rounds) + " rounds";
    return o;
}

// ---------------------------------------------------------------------------------------
template <class Tab>
Outcome test_snapshot(const Cfg& c, size_t stripes) {
    const int T = std::max(2, c.threads);
    Tab t(1024, stripes, T);
    std::atomic<int> writers_left{T - 1};
    std::vector<Slot> slots(T);
    std::atomic<long long> snaps{0};
    run_threads(T, [&](int tid) {
        if (tid == T - 1) {  // checker
            while (writers_left.load(std::memory_order_acquire) > 0) {
                std::string err;
                int64_t n = t.check_invariants(&err);
                if (n < 0) { slots[tid].err("snapshot: " + err); break; }
                int64_t s = t.size();
                if (s < 0 || s > 4096) slots[tid].err("size() out of range: " + std::to_string(s));
                long long seen = 0;
                t.for_each([&](uint64_t, const Value&) { ++seen; });
                if (seen > 4096) slots[tid].err("for_each saw too many elements");
                snaps.fetch_add(1);
                // Holding every stripe back-to-back would starve the writers (SRW is not
                // fair); pause ~300 us so writers make progress between snapshots. (A
                // sub-millisecond sleep_for doesn't reliably sleep on Windows, so yield.)
                auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(300);
                while (std::chrono::steady_clock::now() < until) std::this_thread::yield();
            }
            return;
        }
        Rng g(c.seed * 13 + tid);
        for (long long i = 0; i < c.ops; ++i) {
            uint64_t key = mix64(g.below(4096));
            int op = int(g.below(100));
            Value v = make_val(g, key), out{};
            if (op < 40) t.insert(key, v, tid);
            else if (op < 80) t.erase(key, tid);
            else if (t.find(key, &out) && !val_ok(out, key)) slots[tid].err("torn value");
        }
        writers_left.fetch_sub(1, std::memory_order_acq_rel);
    });
    Outcome o;
    o.ops = c.ops * (T - 1);
    for (auto& s : slots)
        if (s.errors) return {false, std::to_string(s.errors) + " errors; first: " + s.first_error, o.ops};
    std::string err;
    if (t.check_invariants(&err) < 0) return {false, err, o.ops};
    o.msg = std::to_string(snaps.load()) + " concurrent snapshots";
    return o;
}

// ---------------------------------------------------------------------------------------
int g_fail = 0, g_pass = 0;

bool selected(const Cfg& c, const std::string& name) {
    if (!c.only.empty() && name.find(c.only) == std::string::npos) return false;
    if (!c.skip.empty() && name.find(c.skip) != std::string::npos) return false;
    return true;
}

void report(const Cfg& c, const std::string& variant, const char* test, const Outcome& o, double secs, bool expect_fail) {
    const char* tag;
    if (expect_fail) tag = o.ok ? "MISSED " : "CAUGHT ";
    else tag = o.ok ? "PASS   " : "FAIL   ";
    if (!expect_fail) (o.ok ? g_pass : g_fail)++;
    std::printf("%s %-24s %-9s T=%-2d ops=%-9lld %6.2f s  %s\n", tag, variant.c_str(), test, c.threads, o.ops, secs,
                o.msg.c_str());
    std::fflush(stdout);
    if (c.csv)
        std::fprintf(c.csv, "%s,%s,%d,%lld,%.3f,%s,%s,\"%s\"\n", variant.c_str(), test, c.threads, o.ops, secs,
                     expect_fail ? "bug" : "correct", o.ok ? "pass" : "fail", o.msg.c_str());
}

template <class Tab>
void run_one(const Cfg& c, const std::string& variant, const char* test, Outcome (*fn)(const Cfg&, size_t), size_t stripes,
             bool expect_fail) {
    g_current = variant + "/" + test;
    g_deadline_ms = now_ms() + 1000LL * c.timeout_s;
    auto t0 = std::chrono::steady_clock::now();
    Outcome o;
    try {
        o = fn(c, stripes);
    } catch (const std::exception& e) {
        o = {false, std::string("exception: ") + e.what(), 0};
    }
    g_deadline_ms = 0;
    double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    report(c, variant, test, o, s, expect_fail);
}

template <class Tab>
void suite(const Cfg& c, const std::string& name, size_t stripes) {
    if (!c.correct) return;
    if (!selected(c, name)) return;
    run_one<Tab>(c, name, "seq", &test_seq<Tab>, stripes, false);
    run_one<Tab>(c, name, "disjoint", &test_disjoint<Tab>, stripes, false);
    run_one<Tab>(c, name, "hot", &test_hot<Tab>, stripes, false);
    run_one<Tab>(c, name, "race", &test_race<Tab>, stripes, false);
    run_one<Tab>(c, name, "snapshot", &test_snapshot<Tab>, stripes, false);
}

// A bug is probabilistic: run the hot and race tests up to 5 times each and report
// whether the bug was caught.
template <class Tab>
void bug(const Cfg& c, const std::string& name, size_t stripes) {
    if (!c.bugs) return;
    if (!selected(c, name)) return;
    const char* names[2] = {"hot", "race"};
    Outcome (*fns[2])(const Cfg&, size_t) = {&test_hot<Tab>, &test_race<Tab>};
    for (int f = 0; f < 2; ++f)
        for (int attempt = 1; attempt <= 5; ++attempt) {
            Cfg cc = c;
            cc.seed = c.seed + attempt;
            g_current = name + "/" + names[f];
            g_deadline_ms = now_ms() + 1000LL * c.timeout_s;
            auto t0 = std::chrono::steady_clock::now();
            Outcome o = fns[f](cc, stripes);
            g_deadline_ms = 0;
            double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            if (!o.ok || attempt == 5) {
                o.msg = "(attempt " + std::to_string(attempt) + ") " + o.msg;
                report(c, name, names[f], o, s, true);
                break;
            }
        }
}

}  // namespace

int main(int argc, char** argv) {
    Args a(argc, argv);
    Cfg c;
    unsigned hw = std::thread::hardware_concurrency();
    c.threads = int(a.num("--threads", std::min<unsigned>(hw ? hw : 8, 16)));
    c.ops = a.num("--ops", a.has("--quick") ? 20000 : 200000);
    c.seed = (uint64_t)a.num("--seed", 12345);
    c.only = a.str("--only", "");
    c.skip = a.str("--skip", "");
    c.timeout_s = int(a.num("--timeout-s", 120));
    if (a.has("--no-bugs")) c.bugs = false;
    if (a.has("--bugs-only")) c.correct = false;
    std::string csv = a.str("--csv", "");
    if (!csv.empty()) {
        c.csv = std::fopen(csv.c_str(), "w");
        if (c.csv) std::fprintf(c.csv, "variant,test,threads,ops,seconds,kind,result,detail\n");
    }
    std::thread(watchdog).detach();
    std::printf("stress: threads=%d ops/thread=%lld seed=%llu  (srw lock = %s)\n", c.threads, c.ops,
                (unsigned long long)c.seed, LockSrw::name);

    using V = Variant;
    suite<Table<LockStd, false, 64>>(c, "coarse-std", 1);
    suite<Table<LockStd, false, 64>>(c, "striped-std-S16", 16);
    suite<Table<LockStdRW, true, 64>>(c, "rw-std-S16", 16);
    suite<Table<LockSrw, false, 64>>(c, "coarse-srw", 1);
    suite<Table<LockSrw, false, 64>>(c, "striped-srw-S16", 16);
    suite<Table<LockSrw, false, 64>>(c, "striped-srw-S1024", 1024);
    suite<Table<LockSrw, false, 0>>(c, "striped-srw-packed-S16", 16);
    suite<Table<LockSrw, false, 128>>(c, "striped-srw-pad128-S16", 16);
    suite<Table<LockSrw, true, 64>>(c, "rw-srw-S16", 16);
    suite<Table<LockSrw, true, 64>>(c, "rw-srw-S1", 1);
    suite<Table<LockSrw, false, 64, V::AtomicSize>>(c, "atomic-size-S16", 16);

    bug<Table<LockSrw, false, 64, V::BugRacySize>>(c, "bug_racy_size-S16", 16);
    bug<Table<LockSrw, false, 64, V::BugCheckThenAct>>(c, "bug_check_then_act-S16", 16);

    std::printf("summary: %d passed, %d failed (correct variants); CAUGHT = deliberate bug detected\n", g_pass, g_fail);
    if (c.csv) std::fclose(c.csv);
    return g_fail ? 1 : 0;
}
