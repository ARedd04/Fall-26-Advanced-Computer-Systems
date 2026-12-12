// tests.cpp - correctness tests (bin\amf.exe --test). Every check prints PASS/FAIL;
// the process exits with code 1 if any check fails.
//
//  1. no false negatives: every inserted key is found (all filters, all widths, both
//     cuckoo alternate-bucket forms)
//  2. FPR on an independent negative set lies within a statistical bound of theory:
//     |measured - theory| <= 5 sigma + 10% of theory (15% for cuckoo, whose formula
//     uses the average bucket occupancy)
//  3. blocked Bloom has a higher FPR than standard Bloom at the same bits/key
//  4. bit-packed 12-bit array round-trips random values
//  5. cuckoo: delete half, the other half is still present; deleted keys mostly gone
//  6. cuckoo: 300k random insert/delete/query operations on a small key universe (many
//     duplicates) against a std::unordered_multiset reference; after every 1000 ops all
//     keys in the reference must be found; inserting the same key repeatedly fills
//     exactly 2 buckets x 4 slots + the stash
//  7. XOR: same seed -> identical fingerprint array; different seed -> different;
//     capacity 1.0 n fails after the retry limit and reports its retries; duplicate keys
//     fail without dedup and succeed with dedup
#include <unordered_map>
#include <unordered_set>

#include "filters.h"

static int g_fail = 0, g_pass = 0;
static void check(bool ok, const char* what, const std::string& detail = "") {
    std::printf("%s  %s%s%s\n", ok ? "PASS" : "FAIL", what, detail.empty() ? "" : "  ", detail.c_str());
    std::fflush(stdout);
    (ok ? g_pass : g_fail)++;
}
static std::string fmt(const char* f, double a, double b = 0, double c = 0) {
    char buf[256]; std::snprintf(buf, sizeof buf, f, a, b, c); return buf;
}

static void test_no_fn_and_fpr() {
    const size_t n = 200000, m = 2000000;
    auto keys = gen_keys(0, n, 77);
    auto negs = gen_keys(NEG_BASE, m, 77);
    const char* specs[] = {"bbloom-t5", "bbloom-t1", "bbloom-t0.1", "bbloom-c10", "sbloom-t1", "sbloom-t0.1",
                           "xor8", "xor12", "xor16", "cuckoo8", "cuckoo12", "cuckoo16"};
    for (const char* name : specs) {
        Spec sp = parse_spec(name);
        with_filter(sp, keys, 1234, [&](auto& f, BuildInfo& bi) {
            uint64_t fn = 0;
            for (uint64_t k : keys) fn += !f.contains(k);
            check(bi.ok && fn == 0 && bi.insert_fail == 0, (std::string(name) + ": no false negatives").c_str(),
                  fmt("fn=%.0f insert_fail=%.0f retries=%.0f", (double)fn, (double)bi.insert_fail, bi.retries));
            double fp = (double)count_hits(f, negs.data(), m) / m;
            double th = bi.theory_fpr, sigma = std::sqrt(th * (1 - th) / m);
            double tol = 5 * sigma + (sp.family == "cuckoo" ? 0.15 : 0.10) * th;
            check(std::fabs(fp - th) <= tol, (std::string(name) + ": FPR within bound of theory").c_str(),
                  fmt("measured=%.6f theory=%.6f tol=%.6f", fp, th, tol));
        });
    }
}

static void test_blocked_penalty() {
    const size_t n = 200000, m = 2000000;
    auto keys = gen_keys(0, n, 5);
    auto negs = gen_keys(NEG_BASE, m, 5);
    double fb = 0, fs = 0;
    with_filter(parse_spec("bbloom-c10"), keys, 1, [&](auto& f, BuildInfo&) { fb = (double)count_hits(f, negs.data(), m) / m; });
    with_filter(parse_spec("sbloom-c10"), keys, 1, [&](auto& f, BuildInfo&) { fs = (double)count_hits(f, negs.data(), m) / m; });
    check(fb > fs, "blocked Bloom FPR > standard Bloom FPR at 10 bits/key", fmt("blocked=%.5f standard=%.5f", fb, fs));
    BloomParams b = blocked_params(0.01), s = std_params(0.01);
    check(b.bits_per_key > s.bits_per_key, "blocked Bloom needs more bits/key for 1% FPR",
          fmt("blocked=%.2f (k=%.0f) standard=%.2f", b.bits_per_key, b.k, s.bits_per_key));
}

static void test_packed() {
    const size_t n = 100001;
    std::vector<uint8_t> buf(Packed<12>::bytes_for(n), 0);
    std::vector<uint32_t> ref(n);
    Rng r(3);
    for (size_t i = 0; i < n; ++i) { ref[i] = (uint32_t)(r.next() & 0xfff); Packed<12>::set(buf.data(), i, ref[i]); }
    for (int pass = 0; pass < 3; ++pass)  // overwrite random positions
        for (size_t j = 0; j < n / 2; ++j) { size_t i = r.below(n); ref[i] = (uint32_t)(r.next() & 0xfff); Packed<12>::set(buf.data(), i, ref[i]); }
    size_t bad = 0;
    for (size_t i = 0; i < n; ++i) bad += Packed<12>::get(buf.data(), i) != ref[i];
    check(bad == 0, "12-bit packed array round trip", fmt("mismatches=%.0f", (double)bad));
}

template <int F>
static void test_cuckoo_delete(size_t nb, const char* label) {
    const size_t n = (size_t)(nb * 4 * 0.9);
    CuckooFilter<F> cf(nb, 42);
    auto keys = gen_keys(0, n, 9);
    for (uint64_t k : keys) cf.insert(k);
    size_t delfail = 0;
    for (size_t i = 0; i < n; i += 2) delfail += !cf.remove(keys[i]);
    size_t fn = 0, still = 0;
    for (size_t i = 1; i < n; i += 2) fn += !cf.contains(keys[i]);
    for (size_t i = 0; i < n; i += 2) still += cf.contains(keys[i]);
    double still_rate = (double)still / (n / 2);
    check(delfail == 0 && fn == 0 && cf.size() == n - (n + 1) / 2,
          (std::string(label) + ": delete half, other half still present").c_str(),
          fmt("delete_fail=%.0f fn=%.0f size=%.0f", (double)delfail, (double)fn, (double)cf.size()));
    check(still_rate < 3 * cf.theory_fpr() + 0.002, (std::string(label) + ": deleted keys report absent (up to FPR)").c_str(),
          fmt("still_present_rate=%.5f theory_fpr_now=%.5f", still_rate, cf.theory_fpr()));
}

template <int F>
static void test_cuckoo_interleaved(size_t nb, const char* label) {
    CuckooFilter<F> cf(nb, 1717);
    std::unordered_multiset<uint64_t> ref;
    std::vector<uint64_t> universe = gen_keys(0, nb * 2, 55);  // ~half the slot count -> many duplicates
    Rng r(8);
    size_t refused = 0, bad = 0, checks = 0, deletes = 0;
    for (size_t op = 1; op <= 300000; ++op) {
        uint64_t u = r.next() % 100;
        if (u < 55) {                      // insert (possibly a duplicate)
            uint64_t k = universe[r.below(universe.size())];
            if (cf.insert(k)) ref.insert(k); else refused++;
        } else if (u < 90) {               // delete a key that IS present (per the reference)
            if (!ref.empty()) {
                uint64_t k = universe[r.below(universe.size())];
                auto it = ref.find(k);
                if (it != ref.end()) { bad += !cf.remove(k); ref.erase(it); deletes++; }
            }
        } else {                           // query
            uint64_t k = universe[r.below(universe.size())];
            if (ref.count(k) && !cf.contains(k)) bad++;
        }
        if (op % 1000 == 0) {
            for (uint64_t k : ref) bad += !cf.contains(k);
            bad += cf.size() != ref.size();
            checks++;
        }
    }
    check(bad == 0, (std::string(label) + ": 300k interleaved ops vs unordered_multiset").c_str(),
          fmt("errors=%.0f deletes=%.0f final_load=%.3f", (double)bad, (double)deletes, cf.load()));
    (void)refused; (void)checks;
}

static void test_cuckoo_duplicates() {
    CuckooFilter<16> cf(1 << 12, 3);
    int stored = 0;
    while (stored < 50 && cf.insert(99)) stored++;
    // 2 buckets x 4 slots = 8 copies, the 9th goes to the stash, the 10th is refused
    check(stored == 9 && cf.full(), "cuckoo: same key inserted 9 times fills both buckets + stash",
          fmt("stored=%.0f", stored));
    int removed = 0;
    while (cf.remove(99)) removed++;
    check(removed == 9 && !cf.contains(99) && cf.size() == 0, "cuckoo: all 9 copies can be deleted again",
          fmt("removed=%.0f", removed));
}

static void test_xor_build() {
    const size_t n = 100000;
    auto keys = gen_keys(0, n, 31);
    XorFilter<8> a, b, c;
    auto sa = a.build(keys.data(), n, 5), sb = b.build(keys.data(), n, 5), sc = c.build(keys.data(), n, 6);
    check(sa.ok && sb.ok && a.digest() == b.digest(), "xor8: same seed -> identical filter");
    check(sc.ok && a.digest() != c.digest(), "xor8: different seed -> different filter");
    XorFilter<8> d;
    auto sd = d.build(keys.data(), n, 5, 4, false, 1.0, 0);
    check(!sd.ok && sd.retries == 5, "xor8: capacity 1.0n fails, retries counted", fmt("retries=%.0f", sd.retries));
    auto dup = keys; dup[10] = dup[11];
    XorFilter<8> e, g;
    auto se = e.build(dup.data(), n, 5, 5, false);
    auto sg = g.build(dup.data(), n, 5, 5, true);
    size_t fn = 0; for (uint64_t k : dup) fn += !g.contains(k);
    check(!se.ok, "xor8: one duplicate key -> build fails without dedup", fmt("retries=%.0f", se.retries));
    check(sg.ok && fn == 0 && sg.keys == n - 1, "xor8: dedup -> build succeeds, no false negatives");
    // retry statistics near the threshold: at 1.23n + 32 small builds usually succeed first time
    int total_retries = 0;
    for (int s = 0; s < 20; ++s) { XorFilter<8> h; total_retries += h.build(keys.data(), 10000, 100 + s).retries; }
    check(total_retries < 20, "xor8: n=10k builds at 1.23n+32 rarely retry", fmt("retries over 20 builds=%.0f", total_retries));
}

int run_tests() {
    auto t0 = Clock::now();
    test_packed();
    test_no_fn_and_fpr();
    test_blocked_penalty();
    test_cuckoo_delete<8>(1 << 16, "cuckoo8 pow2");
    test_cuckoo_delete<12>(1 << 16, "cuckoo12 pow2");
    test_cuckoo_delete<16>(1 << 16, "cuckoo16 pow2");
    test_cuckoo_delete<12>(50021, "cuckoo12 non-pow2");
    test_cuckoo_interleaved<16>(1 << 14, "cuckoo16 pow2");
    test_cuckoo_interleaved<12>(10007, "cuckoo12 non-pow2");
    test_cuckoo_interleaved<8>(1 << 14, "cuckoo8 pow2");
    test_cuckoo_duplicates();
    test_xor_build();
    std::printf("%d passed, %d failed (%.1f s)\n", g_pass, g_fail, secs_since(t0));
    return g_fail ? 1 : 0;
}
