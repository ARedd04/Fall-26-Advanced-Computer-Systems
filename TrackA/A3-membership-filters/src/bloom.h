// bloom.h - blocked Bloom filter (baseline) and a standard Bloom filter (reference).
//
// BlockedBloom: the bit array is split into 512-bit (64-byte, one cache line) blocks.
//   h      = hash(key)
//   block  = fastrange64(h, nblocks)                      -> exactly ONE cache line per key
//   bits   = k indices of 9 bits each, taken from g = mix64(h ^ C), re-mixing g every
//            7 indices, so the in-block positions are independent of the block choice
// insert sets the k bits; contains() tests all k bits with no early exit, so positive and
// negative lookups do the same work (one cache-line access, no data-dependent branches).
// (A first version built a 512-bit mask in a stack array and compared it with the block;
// the data-dependent array stores cost ~50 cycles per lookup in cache - 4x slower.)
// Space: m = 512 * ceil(n * c / 512) bits for c bits/key.
// FPR (theory): keys per block ~ Poisson(lambda = 512 / c), and a block holding i keys has
//   FPR_i = (1 - (1 - 1/512)^(i k))^k;   FPR = sum_i Pois(i; lambda) * FPR_i.
// Because crowded blocks contribute disproportionately, a blocked filter needs MORE bits
// per key than a standard one for the same FPR; blocked_params() finds the smallest c
// (and best k) that meets a target FPR under this formula.
//
// StdBloom: classic Bloom filter over one m-bit array, k positions by Kirsch-Mitzenmacher
// double hashing (h1 + i*h2), early exit on the first zero bit. FPR = (1 - e^{-kn/m})^k,
// optimal c = -ln(eps) / ln(2)^2, k = c ln 2. Up to k cache misses per positive lookup.
#pragma once
#include "common.h"

struct BloomParams { double bits_per_key; int k; double theory_fpr; };

// Expected FPR of a blocked Bloom filter with B-bit blocks, lambda keys per block, k bits.
static inline double blocked_fpr(double lambda, int k, int B = 512) {
    double sum = 0, p = std::exp(-lambda);       // Pois(0)
    const double q = std::log1p(-1.0 / B);
    const int imax = (int)(lambda + 12 * std::sqrt(lambda) + 40);
    for (int i = 0; i <= imax; ++i) {
        if (i > 0) p *= lambda / i;
        double fill = 1.0 - std::exp(q * (double)i * k);
        sum += p * std::pow(fill, k);
    }
    return sum;
}
static inline double std_bloom_fpr(double bits_per_key, int k) {
    return std::pow(1.0 - std::exp(-(double)k / bits_per_key), k);
}
// Smallest bits/key (step 0.05) and its best k that reach the target FPR.
static inline BloomParams blocked_params(double target) {
    for (double c = 1.0; c < 80; c += 0.05) {
        int bestk = 1; double best = 1;
        for (int k = 1; k <= 24; ++k) {
            double f = blocked_fpr(512.0 / c, k);
            if (f < best) { best = f; bestk = k; }
        }
        if (best <= target) return {c, bestk, best};
    }
    return {80, 16, 0};
}
static inline BloomParams std_params(double target) {
    double c = -std::log(target) / (std::log(2.0) * std::log(2.0));
    int k = std::max(1, (int)std::lround(c * std::log(2.0)));
    return {c, k, std_bloom_fpr(c, k)};
}
static inline int best_blocked_k(double c) {
    int bestk = 1; double best = 1;
    for (int k = 1; k <= 24; ++k) { double f = blocked_fpr(512.0 / c, k); if (f < best) { best = f; bestk = k; } }
    return bestk;
}

template <class H = MixHash>
class BlockedBloom {
public:
    BlockedBloom(size_t n, double bits_per_key, int k, uint64_t seed)
        : k_(k), seed_(H::prep(seed)) {
        nblocks_ = std::max<size_t>(1, (size_t)std::ceil((double)n * bits_per_key / 512.0));
        blocks_ = static_cast<uint64_t*>(aligned_zalloc(nblocks_ * 64, 64));
    }
    ~BlockedBloom() { aligned_free(blocks_); }
    BlockedBloom(const BlockedBloom&) = delete;
    BlockedBloom& operator=(const BlockedBloom&) = delete;

    inline void insert(uint64_t key) {
        uint64_t h = H::h(key, seed_);
        uint64_t* b = blocks_ + 8 * fastrange64(h, nblocks_);
        BitGen g(h);
        for (int i = 0; i < k_; ++i) { unsigned idx = g.next(); b[idx >> 6] |= 1ULL << (idx & 63); }
    }
    // Branch-free: all k bits are tested (no early exit), so a negative costs the same as
    // a positive. All k reads hit the same 64-byte line -> one cache miss at most.
    inline bool contains(uint64_t key) const {
        uint64_t h = H::h(key, seed_);
        const uint64_t* b = blocks_ + 8 * fastrange64(h, nblocks_);
        BitGen g(h);
        uint64_t ok = 1;
        for (int i = 0; i < k_; ++i) { unsigned idx = g.next(); ok &= b[idx >> 6] >> (idx & 63); }
        return ok & 1;
    }
    size_t bytes() const { return nblocks_ * 64; }
    size_t nblocks() const { return nblocks_; }
    int k() const { return k_; }
    double theory_fpr(size_t n) const { return blocked_fpr((double)n / (double)nblocks_, k_); }

private:
    // In-block bit indices: 9 bits at a time from a mixer state independent of the block
    // choice, re-mixing the saved state every 7 indices. NOTE: re-mix from the saved state
    // s, not from the shifted-out g (which has 1 bit left after 7 indices) - that bug made
    // every key share bits 8..k and was caught by the FPR test (see REPORT).
    struct BitGen {
        uint64_t s, g; int avail = 64;
        explicit BitGen(uint64_t h) : s(mix64(h ^ 0x6a09e667f3bcc909ULL)), g(s) {}
        inline unsigned next() {
            if (avail < 9) { s = mix64(s + GOLDEN); g = s; avail = 64; }
            unsigned idx = (unsigned)(g & 511); g >>= 9; avail -= 9;
            return idx;
        }
    };
    int k_;
    uint64_t seed_;
    size_t nblocks_ = 0;
    uint64_t* blocks_ = nullptr;
};

template <class H = MixHash>
class StdBloom {
public:
    StdBloom(size_t n, double bits_per_key, int k, uint64_t seed) : k_(k), seed_(H::prep(seed)) {
        mbits_ = std::max<uint64_t>(64, ((uint64_t)std::ceil((double)n * bits_per_key) + 63) / 64 * 64);
        words_ = static_cast<uint64_t*>(aligned_zalloc(mbits_ / 8, 64));
    }
    ~StdBloom() { aligned_free(words_); }
    StdBloom(const StdBloom&) = delete;
    StdBloom& operator=(const StdBloom&) = delete;

    inline void insert(uint64_t key) {
        uint64_t h1 = H::h(key, seed_), h2 = mix64(h1 ^ 0x3c6ef372fe94f82bULL) | 1;
        for (int i = 0; i < k_; ++i) {
            uint64_t pos = fastrange64(h1 + (uint64_t)i * h2, mbits_);
            words_[pos >> 6] |= 1ULL << (pos & 63);
        }
    }
    inline bool contains(uint64_t key) const {
        uint64_t h1 = H::h(key, seed_), h2 = mix64(h1 ^ 0x3c6ef372fe94f82bULL) | 1;
        for (int i = 0; i < k_; ++i) {
            uint64_t pos = fastrange64(h1 + (uint64_t)i * h2, mbits_);
            if (!(words_[pos >> 6] & (1ULL << (pos & 63)))) return false;
        }
        return true;
    }
    size_t bytes() const { return mbits_ / 8; }
    int k() const { return k_; }
    double theory_fpr(size_t n) const {
        return std::pow(1.0 - std::exp(-(double)k_ * (double)n / (double)mbits_), k_);
    }

private:
    int k_;
    uint64_t seed_;
    uint64_t mbits_;
    uint64_t* words_ = nullptr;
};
