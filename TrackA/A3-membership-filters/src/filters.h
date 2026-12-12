// filters.h - filter specs ("bbloom-t1", "xor8", "cuckoo12", ...) and a dispatcher that
// builds the requested filter over a key set and hands it to a generic callback, so every
// experiment runs the same code on every filter with the lookup fully inlined.
//
// Spec names:
//   bbloom-t<P>   blocked Bloom sized for target FPR P percent (e.g. bbloom-t1 = 1%)
//   bbloom-c<C>   blocked Bloom with C bits/key and the best k for that C
//   sbloom-t<P>   standard Bloom sized for P percent;  sbloom-c<C> as above
//   xor8 / xor12 / xor16           XOR filter with that fingerprint width
//   cuckoo8 / cuckoo12 / cuckoo16  cuckoo filter, table sized for load 0.95 (CUCKOO_LOAD)
#pragma once
#include "bloom.h"
#include "cuckoo.h"
#include "xor_filter.h"

static double CUCKOO_LOAD = 0.95;

struct Spec {
    std::string name, family;  // family: bbloom, sbloom, xor, cuckoo
    int fbits = 0;             // fingerprint bits (xor/cuckoo)
    double target = 0;         // target FPR (bloom -t specs), else 0
    double bpk = 0;            // requested bits/key (bloom)
    int k = 0;                 // bloom hash count
};
static Spec parse_spec(const std::string& s) {
    Spec p; p.name = s;
    auto starts = [&](const char* pre) { return s.rfind(pre, 0) == 0; };
    if (starts("bbloom-") || starts("sbloom-")) {
        p.family = s.substr(0, 6);
        bool blocked = p.family == "bbloom";
        double v = std::atof(s.c_str() + 8);
        if (s[7] == 't') {
            p.target = v / 100.0;
            BloomParams bp = blocked ? blocked_params(p.target) : std_params(p.target);
            p.bpk = bp.bits_per_key; p.k = bp.k;
        } else {
            p.bpk = v;
            p.k = blocked ? best_blocked_k(v) : std::max(1, (int)std::lround(v * std::log(2.0)));
        }
    } else if (starts("xor")) { p.family = "xor"; p.fbits = std::atoi(s.c_str() + 3); }
    else if (starts("cuckoo")) { p.family = "cuckoo"; p.fbits = std::atoi(s.c_str() + 6); }
    else { std::fprintf(stderr, "unknown filter spec '%s'\n", s.c_str()); std::exit(2); }
    if ((p.family == "xor" || p.family == "cuckoo") && p.fbits != 8 && p.fbits != 12 && p.fbits != 16) {
        std::fprintf(stderr, "fingerprint bits must be 8, 12 or 16 (%s)\n", s.c_str()); std::exit(2);
    }
    return p;
}

struct BuildInfo {
    bool ok = true;
    size_t bytes = 0, inserted = 0;
    int k = 0, retries = 0;
    double theory_fpr = 0, build_ms = 0, load = 0;
    uint64_t insert_fail = 0;  // cuckoo: refused inserts + stash events
};

// Builds the filter described by `sp` over keys and calls fn(filter, info).
template <class H = MixHash, class Fn>
static void with_filter(const Spec& sp, const std::vector<uint64_t>& keys, uint64_t seed, Fn&& fn) {
    BuildInfo bi;
    const size_t n = keys.size();
    if (sp.family == "bbloom" || sp.family == "sbloom") {
        auto run = [&](auto& f) {
            auto t0 = Clock::now();
            for (uint64_t k : keys) f.insert(k);
            bi.build_ms = secs_since(t0) * 1e3;
            bi.bytes = f.bytes(); bi.k = f.k(); bi.theory_fpr = f.theory_fpr(n); bi.inserted = n;
            fn(f, bi);
        };
        if (sp.family == "bbloom") { BlockedBloom<H> f(n, sp.bpk, sp.k, seed); run(f); }
        else { StdBloom<H> f(n, sp.bpk, sp.k, seed); run(f); }
    } else if (sp.family == "xor") {
        auto run = [&](auto& f) {
            XorBuildStats st = f.build(keys.data(), n, seed);
            bi.ok = st.ok; bi.retries = st.retries; bi.build_ms = st.ms;
            bi.bytes = f.bytes(); bi.theory_fpr = f.theory_fpr(); bi.inserted = st.ok ? n : 0;
            bi.load = (double)n / (double)f.capacity();
            fn(f, bi);
        };
        if (sp.fbits == 8) { XorFilter<8, H> f; run(f); }
        else if (sp.fbits == 12) { XorFilter<12, H> f; run(f); }
        else { XorFilter<16, H> f; run(f); }
    } else {
        size_t nb = std::max<size_t>(1, (size_t)std::ceil((double)n / (4 * CUCKOO_LOAD)));
        auto run = [&](auto& f) {
            auto t0 = Clock::now();
            size_t ins = 0;
            for (uint64_t k : keys) ins += f.insert(k);
            bi.build_ms = secs_since(t0) * 1e3;
            bi.bytes = f.bytes(); bi.theory_fpr = f.theory_fpr(); bi.inserted = ins; bi.load = f.load();
            bi.insert_fail = f.stats().refused + f.stats().stash_events;
            fn(f, bi);
        };
        if (sp.fbits == 8) { CuckooFilter<8, H> f(nb, seed); run(f); }
        else if (sp.fbits == 12) { CuckooFilter<12, H> f(nb, seed); run(f); }
        else { CuckooFilter<16, H> f(nb, seed); run(f); }
    }
}

// Hit count over a query array; kept out of line so the timed loop is one function and
// the result (a checksum) is always consumed.
// noipa, NOT just noinline: with noinline alone GCC's IPA pure/const analysis proved the
// function pure, so a loop calling it P times over the same array was folded into ONE
// call - an XOR filter "ran" at 0.25 ns per query (see REPORT, pitfalls). The empty asm
// with a memory clobber is a second guard against the same folding.
template <class Filt>
__attribute__((noipa)) static uint64_t count_hits(const Filt& f, const uint64_t* q, size_t n) {
    uint64_t c = 0;
    for (size_t i = 0; i < n; ++i) c += f.contains(q[i]);
    asm volatile("" : "+r"(c) : : "memory");
    return c;
}
