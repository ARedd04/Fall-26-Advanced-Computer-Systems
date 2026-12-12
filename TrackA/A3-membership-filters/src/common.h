// common.h - hashing, key generation, timers, statistics and Windows topology/pinning
// shared by all filters and by the benchmark/test driver.
//
// Hashing: every filter hashes a 64-bit key with   h = mix64(key ^ seedmix)
// where mix64 is the SplitMix64 / Stafford "variant 13" finalizer (a bijection on 64-bit
// values with full avalanche) and seedmix = mix64(seed + const) is fixed per filter
// instance. Filters derive all positions/fingerprints from h (see each filter header).
// IdentityHash (h = key ^ seed, what libstdc++'s std::hash<uint64_t> gives you) exists
// only for the hash-quality pitfall experiment.
#pragma once
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using Clock = std::chrono::steady_clock;  // QueryPerformanceCounter on Windows (10 MHz)

// ---------------------------------------------------------------------------- hashing
static inline uint64_t mix64(uint64_t x) {
    x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27; x *= 0x94d049bb133111ebULL;
    x ^= x >> 31;
    return x;
}
static inline uint64_t rotl64(uint64_t x, int r) { return (x << r) | (x >> (64 - r)); }
// Lemire's fast range reduction: maps a uniform 32/64-bit value to [0, n) without division.
static inline uint32_t fastrange32(uint32_t h, uint32_t n) { return (uint32_t)(((uint64_t)h * n) >> 32); }
static inline uint64_t fastrange64(uint64_t h, uint64_t n) {
    return (uint64_t)(((unsigned __int128)h * n) >> 64);
}

struct MixHash {        // default: strong 64-bit mixer
    static const char* name() { return "mix64"; }
    static inline uint64_t prep(uint64_t seed) { return mix64(seed + 0x9e3779b97f4a7c15ULL); }
    static inline uint64_t h(uint64_t key, uint64_t seedmix) { return mix64(key ^ seedmix); }
};
struct IdentityHash {   // pitfall only: like std::hash<uint64_t> in libstdc++ (identity)
    static const char* name() { return "identity"; }
    static inline uint64_t prep(uint64_t seed) { return seed; }
    static inline uint64_t h(uint64_t key, uint64_t seedmix) { return key ^ seedmix; }
};

// --------------------------------------------------------------------- key generation
// Keys are mix64(i * GOLDEN + runseed): a bijection of the index i, so distinct indices
// always give distinct keys. Positive (inserted) keys use indices [0, n); independent
// negative keys use indices starting at NEG_BASE, so the two sets are disjoint BY
// CONSTRUCTION (no membership check or dedup needed). The "sequential" pattern uses the
// raw indices as keys (0, 1, 2, ...; negatives NEG_BASE + i) for the hash-quality pitfall.
static constexpr uint64_t GOLDEN = 0x9e3779b97f4a7c15ULL;
static constexpr uint64_t NEG_BASE = 1ULL << 40;
enum class KeyPattern { Random, Sequential };
static inline uint64_t make_key(uint64_t index, uint64_t runseed, KeyPattern p = KeyPattern::Random) {
    if (p == KeyPattern::Sequential) return index;
    return mix64(index * GOLDEN + runseed * 0xd1b54a32d192ed03ULL);
}
static inline std::vector<uint64_t> gen_keys(uint64_t first_index, size_t count, uint64_t runseed,
                                             KeyPattern p = KeyPattern::Random) {
    std::vector<uint64_t> v(count);
    for (size_t i = 0; i < count; ++i) v[i] = make_key(first_index + i, runseed, p);
    return v;
}

struct Rng {  // xoshiro-style small PRNG (splitmix64 stream); deterministic per seed
    uint64_t s;
    explicit Rng(uint64_t seed) : s(seed * 0x2545f4914f6cdd1dULL + 1) {}
    inline uint64_t next() { s += GOLDEN; return mix64(s); }
    inline uint64_t below(uint64_t n) { return fastrange64(next(), n); }
};
template <class T> static void shuffle_vec(std::vector<T>& v, uint64_t seed) {
    Rng r(seed);
    for (size_t i = v.size(); i > 1; --i) std::swap(v[i - 1], v[r.below(i)]);
}

// ------------------------------------------------------------------------- memory
static inline void* aligned_zalloc(size_t bytes, size_t align = 64) {
    size_t sz = (bytes + align - 1) / align * align;
    void* p = _aligned_malloc(sz ? sz : align, align);
    if (!p) { std::fprintf(stderr, "out of memory (%zu bytes)\n", bytes); std::exit(3); }
    std::memset(p, 0, sz ? sz : align);
    return p;
}
static inline void aligned_free(void* p) { if (p) _aligned_free(p); }

// --------------------------------------------------------------------------- timers
static inline double secs_since(Clock::time_point a) {
    return std::chrono::duration<double>(Clock::now() - a).count();
}
// Serialized TSC reads for per-operation timing: LFENCE before RDTSC keeps earlier work
// from leaking past the start; RDTSCP at the end waits for all earlier instructions
// (including the lookup's loads) to execute; the trailing LFENCE keeps later work out.
static inline uint64_t tsc_start() {
    unsigned lo, hi;
    asm volatile("lfence\n\trdtsc\n\tlfence" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}
static inline uint64_t tsc_stop() {
    unsigned lo, hi, aux;
    asm volatile("rdtscp\n\tlfence" : "=a"(lo), "=d"(hi), "=c"(aux) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}
// TSC ticks per ns, measured against QueryPerformanceCounter over ~200 ms.
static inline double tsc_per_ns() {
    static double cached = 0;
    if (cached > 0) return cached;
    auto a = Clock::now(); uint64_t t0 = tsc_start();
    while (secs_since(a) < 0.2) {}
    uint64_t t1 = tsc_stop(); double ns = secs_since(a) * 1e9;
    cached = (double)(t1 - t0) / ns;
    return cached;
}

// ------------------------------------------------------------------------- statistics
static inline double pct_sorted(const std::vector<double>& s, double p) {  // s sorted
    if (s.empty()) return NAN;
    double idx = p * (double)(s.size() - 1);
    size_t lo = (size_t)idx; size_t hi = std::min(lo + 1, s.size() - 1);
    double f = idx - (double)lo;
    return s[lo] * (1 - f) + s[hi] * f;
}
static inline double median_of(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return pct_sorted(v, 0.5);
}

// -------------------------------------------------------------------- topology/pinning
struct CoreInfo { std::vector<int> logical; int l3 = -1; };
// Physical cores of processor group 0 in OS enumeration order, each with its logical
// processors (SMT siblings) and the index of the L3 (CCX) it belongs to. Queried with
// GetLogicalProcessorInformationEx instead of assuming that siblings are 2k / 2k+1.
static inline std::vector<CoreInfo> get_topology() {
    std::vector<CoreInfo> cores;
    std::vector<KAFFINITY> l3masks;
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationAll, nullptr, &len);
    std::vector<char> buf(len);
    auto* base = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data());
    if (!GetLogicalProcessorInformationEx(RelationAll, base, &len)) return cores;
    for (DWORD off = 0; off < len;) {
        auto* e = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data() + off);
        if (e->Relationship == RelationProcessorCore && e->Processor.GroupMask[0].Group == 0) {
            CoreInfo c;
            KAFFINITY m = e->Processor.GroupMask[0].Mask;
            for (int b = 0; b < 64; ++b) if (m & ((KAFFINITY)1 << b)) c.logical.push_back(b);
            cores.push_back(c);
        } else if (e->Relationship == RelationCache && e->Cache.Level == 3 && e->Cache.GroupMask.Group == 0) {
            l3masks.push_back(e->Cache.GroupMask.Mask);
        }
        off += e->Size;
    }
    for (auto& c : cores)
        for (size_t i = 0; i < l3masks.size(); ++i)
            if (!c.logical.empty() && (l3masks[i] & ((KAFFINITY)1 << c.logical[0]))) c.l3 = (int)i;
    return cores;
}
// Logical CPU order for N threads: first one logical CPU on every physical core (in
// enumeration order, so CCX by CCX), then the SMT siblings in the same order.
static inline std::vector<int> thread_cpu_order(const std::vector<CoreInfo>& cores) {
    std::vector<int> order;
    size_t maxsmt = 0;
    for (auto& c : cores) maxsmt = std::max(maxsmt, c.logical.size());
    for (size_t s = 0; s < maxsmt; ++s)
        for (auto& c : cores) if (s < c.logical.size()) order.push_back(c.logical[s]);
    return order;
}
static inline bool pin_current_thread(int cpu) {
    if (cpu < 0) return true;
    return SetThreadAffinityMask(GetCurrentThread(), (DWORD_PTR)1 << cpu) != 0;
}
// Core clock from a chain of dependent adds (1 cycle each), as in project 1.
static inline double calibrate_ghz() {
    std::vector<double> g;
    for (int t = 0; t < 5; ++t) {
        uint64_t x = 0; const long iters = 50000000;
        auto a = Clock::now();
        for (long i = 0; i < iters; ++i) {
#define DEP_ADD x += 1; asm volatile("" : "+r"(x));
            DEP_ADD DEP_ADD DEP_ADD DEP_ADD DEP_ADD DEP_ADD DEP_ADD DEP_ADD
#undef DEP_ADD
        }
        double ns = secs_since(a) * 1e9;
        if (x == 1) std::printf(" ");
        g.push_back(8.0 * iters / ns);
    }
    return median_of(g);
}
