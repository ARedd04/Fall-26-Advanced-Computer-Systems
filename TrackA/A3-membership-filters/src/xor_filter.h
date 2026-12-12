// xor_filter.h - static 3-wise XOR filter (Graf & Lemire 2020) with 8/12/16-bit
// fingerprints stored in a bit-packed array.
//
// Layout: capacity = 3 * seg slots of F bits, seg = ceil((32 + ceil(1.23 n)) / 3).
//   h  = hash(key)          (re-seeded on every construction retry)
//   s0 = fastrange32(lo32(h),            seg)
//   s1 = fastrange32(lo32(rotl(h, 21)),  seg) + seg
//   s2 = fastrange32(lo32(rotl(h, 42)),  seg) + 2 seg
//   fp = (h ^ (h >> 32)) mod 2^F
// Invariant after build: fp(key) == B[s0] ^ B[s1] ^ B[s2] for every key in the set.
// Query = 3 independent random accesses (3 cache lines), no branches on data.
// Space: F * capacity / n  ~= 1.23 F + 32 F / n bits per key.
// FPR = 2^-F (a non-member matches a uniformly random F-bit value).
//
// Construction (peeling): count how many keys hit each slot and XOR their hashes; any
// slot hit by exactly one key "owns" that key -> push (key hash, slot) on a stack and
// remove the key from its other two slots; repeat. If all n keys get peeled, assign
// fingerprints in reverse stack order. If peeling stalls (a 2-core remains, likely when
// capacity < ~1.22 n or there are DUPLICATE keys) retry with a new seed; retries are
// counted. Duplicate keys can never be peeled (they hash identically and cancel in the
// XOR), so build() fails after max_retries unless dedup is requested.
#pragma once
#include "common.h"

// Bit-packed array of F-bit values (F <= 24). Element i lives at bit i*F; reads/writes
// use an unaligned 32-bit access, so the buffer carries 8 bytes of padding.
template <int F>
struct Packed {
    static constexpr uint32_t MASK = (F == 32) ? 0xffffffffu : ((1u << F) - 1);
    static size_t bytes_for(size_t n) { return (n * F + 7) / 8 + 8; }
    static inline uint32_t get(const uint8_t* a, size_t i) {
        if constexpr (F == 8) return a[i];
        if constexpr (F == 16) { uint16_t v; std::memcpy(&v, a + 2 * i, 2); return v; }
        size_t bit = i * F; uint32_t w;
        std::memcpy(&w, a + (bit >> 3), 4);
        return (w >> (bit & 7)) & MASK;
    }
    static inline void set(uint8_t* a, size_t i, uint32_t v) {
        if constexpr (F == 8) { a[i] = (uint8_t)v; return; }
        if constexpr (F == 16) { uint16_t x = (uint16_t)v; std::memcpy(a + 2 * i, &x, 2); return; }
        size_t bit = i * F; uint32_t w, sh = (uint32_t)(bit & 7);
        std::memcpy(&w, a + (bit >> 3), 4);
        w = (w & ~(MASK << sh)) | ((v & MASK) << sh);
        std::memcpy(a + (bit >> 3), &w, 4);
    }
};

struct XorBuildStats { bool ok = false; int retries = 0; double ms = 0; size_t keys = 0; };

template <int F, class H = MixHash>
class XorFilter {
public:
    using P = Packed<F>;
    XorFilter() = default;
    ~XorFilter() { aligned_free(fp_); }
    XorFilter(const XorFilter&) = delete;
    XorFilter& operator=(const XorFilter&) = delete;

    // Builds over keys[0..n). factor/extra set the capacity (1.23 n + 32 by default).
    // dedup: sort+unique a copy of the keys first (needed if the input may repeat keys).
    XorBuildStats build(const uint64_t* keys_in, size_t n_in, uint64_t seed, int max_retries = 100,
                        bool dedup = false, double factor = 1.23, size_t extra = 32) {
        XorBuildStats st;
        auto t0 = Clock::now();
        std::vector<uint64_t> uniq;
        const uint64_t* keys = keys_in; size_t n = n_in;
        if (dedup) {
            uniq.assign(keys_in, keys_in + n_in);
            std::sort(uniq.begin(), uniq.end());
            uniq.erase(std::unique(uniq.begin(), uniq.end()), uniq.end());
            keys = uniq.data(); n = uniq.size();
        }
        st.keys = n;
        size_t cap = extra + (size_t)std::ceil(factor * (double)n);
        seg_ = (uint32_t)((cap + 2) / 3);
        cap = 3 * (size_t)seg_;
        cap_ = cap;
        aligned_free(fp_);
        fp_ = static_cast<uint8_t*>(aligned_zalloc(P::bytes_for(cap), 64));

        std::vector<uint32_t> count(cap);
        std::vector<uint64_t> xr(cap);
        std::vector<uint32_t> queue; queue.reserve(cap);
        std::vector<std::pair<uint64_t, uint32_t>> stack(n);
        for (int attempt = 0; attempt <= max_retries; ++attempt) {
            seed_ = H::prep(seed + (uint64_t)attempt * 0x632be59bd9b4e019ULL);
            std::fill(count.begin(), count.end(), 0u);
            std::fill(xr.begin(), xr.end(), 0ull);
            for (size_t i = 0; i < n; ++i) {
                uint64_t h = H::h(keys[i], seed_);
                uint32_t s[3]; slots(h, s);
                for (int j = 0; j < 3; ++j) { count[s[j]]++; xr[s[j]] ^= h; }
            }
            queue.clear();
            for (uint32_t i = 0; i < cap; ++i) if (count[i] == 1) queue.push_back(i);
            size_t top = 0;
            while (!queue.empty()) {
                uint32_t i = queue.back(); queue.pop_back();
                if (count[i] != 1) continue;
                uint64_t h = xr[i];
                stack[top++] = {h, i};
                uint32_t s[3]; slots(h, s);
                for (int j = 0; j < 3; ++j) {
                    count[s[j]]--; xr[s[j]] ^= h;
                    if (count[s[j]] == 1) queue.push_back(s[j]);
                }
            }
            if (top == n) {  // success: assign in reverse peel order
                std::memset(fp_, 0, P::bytes_for(cap));
                for (size_t t = n; t-- > 0;) {
                    uint64_t h = stack[t].first; uint32_t i = stack[t].second;
                    uint32_t s[3]; slots(h, s);
                    uint32_t v = fingerprint(h) ^ P::get(fp_, s[0]) ^ P::get(fp_, s[1]) ^ P::get(fp_, s[2]);
                    P::set(fp_, i, v);  // slot i is still 0 here, so v excludes it
                }
                st.ok = true;
                break;
            }
            st.retries = attempt + 1;
        }
        built_ = st.ok;
        st.ms = secs_since(t0) * 1e3;
        return st;
    }
    inline bool contains(uint64_t key) const {
        uint64_t h = H::h(key, seed_);
        uint32_t s[3]; slots(h, s);
        return fingerprint(h) == (P::get(fp_, s[0]) ^ P::get(fp_, s[1]) ^ P::get(fp_, s[2]));
    }
    size_t bytes() const { return (cap_ * F + 7) / 8; }  // excludes the 8-byte read padding
    size_t capacity() const { return cap_; }
    bool built() const { return built_; }
    // FNV-1a over the fingerprint array: build determinism check.
    uint64_t digest() const {
        uint64_t d = 1469598103934665603ULL;
        for (size_t i = 0; i < bytes(); ++i) { d ^= fp_[i]; d *= 1099511628211ULL; }
        return d;
    }
    static double theory_fpr() { return std::ldexp(1.0, -F); }

private:
    static inline uint32_t fingerprint(uint64_t h) { return (uint32_t)(h ^ (h >> 32)) & P::MASK; }
    inline void slots(uint64_t h, uint32_t* s) const {
        s[0] = fastrange32((uint32_t)h, seg_);
        s[1] = fastrange32((uint32_t)rotl64(h, 21), seg_) + seg_;
        s[2] = fastrange32((uint32_t)rotl64(h, 42), seg_) + 2 * seg_;
    }
    uint64_t seed_ = 0;
    uint32_t seg_ = 1;
    size_t cap_ = 0;
    bool built_ = false;
    uint8_t* fp_ = nullptr;
};
