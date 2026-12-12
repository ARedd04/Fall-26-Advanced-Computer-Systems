// common.h - RNG, Zipf sampler, TSC timing, spin barrier, small CLI helpers (portable).
#pragma once
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>
#if defined(__x86_64__) || defined(_M_X64)
#include <x86intrin.h>
#define HT_HAVE_TSC 1
#endif

namespace ht {

// splitmix64 generator: tiny, fast, good enough for workload generation.
struct Rng {
    uint64_t s;
    explicit Rng(uint64_t seed) : s(seed * 0x9E3779B97F4A7C15ULL + 0x632BE59BD9B4E019ULL) {}
    uint64_t next() {
        uint64_t z = (s += 0x9E3779B97F4A7C15ULL);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31);
    }
    uint64_t below(uint64_t n) { return (uint64_t)(((unsigned __int128)next() * n) >> 64); }
    double uniform01() { return (next() >> 11) * (1.0 / 9007199254740992.0); }
};

// Zipf(theta) over ranks [0, n): P(r) ~ 1/(r+1)^theta. theta = 0 is uniform.
// Inverse-CDF table + binary search (built once, outside timed regions).
struct Zipf {
    std::vector<double> cdf;
    uint64_t n;
    double theta;
    Zipf(uint64_t n_, double theta_) : n(n_), theta(theta_) {
        if (theta <= 0) return;
        cdf.resize(n);
        double sum = 0;
        for (uint64_t r = 0; r < n; ++r) {
            sum += 1.0 / std::pow(double(r + 1), theta);
            cdf[r] = sum;
        }
        for (auto& c : cdf) c /= sum;
    }
    uint64_t sample(Rng& g) const {
        if (theta <= 0) return g.below(n);
        double u = g.uniform01();
        auto it = std::lower_bound(cdf.begin(), cdf.end(), u);
        uint64_t r = uint64_t(it - cdf.begin());
        return r < n ? r : n - 1;
    }
    double top_share(uint64_t k) const {  // probability mass of the k hottest ranks
        if (theta <= 0) return double(k) / double(n);
        return cdf[std::min<uint64_t>(k, n) - 1];
    }
};

inline uint64_t rdtsc_now() {
#ifdef HT_HAVE_TSC
    _mm_lfence();
    uint64_t t = __rdtsc();
    _mm_lfence();
    return t;
#else
    return (uint64_t)std::chrono::steady_clock::now().time_since_epoch().count();
#endif
}

// TSC ticks per nanosecond, measured against steady_clock over ~ms milliseconds.
inline double tsc_per_ns(int ms = 50) {
    auto t0 = std::chrono::steady_clock::now();
    uint64_t c0 = rdtsc_now();
    while (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(ms)) {
    }
    auto t1 = std::chrono::steady_clock::now();
    uint64_t c1 = rdtsc_now();
    double ns = std::chrono::duration<double, std::nano>(t1 - t0).count();
    return double(c1 - c0) / ns;
}

inline void cpu_relax() {
#ifdef HT_HAVE_TSC
    _mm_pause();
#else
    std::this_thread::yield();
#endif
}

// Sense-reversing spin barrier for n participants. `sleepy` participants (the main
// thread) poll with yield instead of pause so they don't compete for a core.
class SpinBarrier {
    alignas(64) std::atomic<int> count_;
    alignas(64) std::atomic<int> gen_{0};
    int n_;

public:
    explicit SpinBarrier(int n) : count_(n), n_(n) {}
    void wait(bool sleepy = false) {
        int g = gen_.load(std::memory_order_acquire);
        if (count_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            count_.store(n_, std::memory_order_relaxed);
            gen_.fetch_add(1, std::memory_order_acq_rel);
            return;
        }
        // Spinners fall back to yielding after ~20k pauses: when every logical CPU runs a
        // pinned worker, the thread that must release the barrier (main) needs a CPU.
        for (unsigned spins = 0; gen_.load(std::memory_order_acquire) == g; ++spins) {
            if (sleepy) std::this_thread::sleep_for(std::chrono::microseconds(200));
            else if (spins < 20000) cpu_relax();
            else std::this_thread::yield();
        }
    }
};

// ---- tiny argv parser: --key value / --flag ----------------------------------------
struct Args {
    std::vector<std::string> v;
    Args(int argc, char** argv) : v(argv + 1, argv + argc) {}
    bool has(const char* k) const {
        for (auto& s : v)
            if (s == k) return true;
        return false;
    }
    std::string str(const char* k, const std::string& def) const {
        for (size_t i = 0; i + 1 < v.size(); ++i)
            if (v[i] == k) return v[i + 1];
        return def;
    }
    long long num(const char* k, long long def) const {
        std::string s = str(k, "");
        return s.empty() ? def : std::strtoll(s.c_str(), nullptr, 10);
    }
    double dbl(const char* k, double def) const {
        std::string s = str(k, "");
        return s.empty() ? def : std::strtod(s.c_str(), nullptr);
    }
};

inline double percentile(std::vector<uint64_t>& v, double p) {  // v gets partially sorted
    if (v.empty()) return 0;
    size_t i = std::min(v.size() - 1, size_t(p / 100.0 * double(v.size())));
    std::nth_element(v.begin(), v.begin() + i, v.end());
    return double(v[i]);
}

inline double median(std::vector<double> v) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    size_t n = v.size();
    return n % 2 ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

}  // namespace ht
