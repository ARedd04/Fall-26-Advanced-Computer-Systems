// cuckoo.h - dynamic cuckoo filter (Fan et al. 2014): 4-way buckets of F-bit
// fingerprints (F = 8, 12 or 16), partial-key cuckoo hashing, bounded evictions,
// insert / contains / remove.
//
// Layout: nb buckets x 4 slots x F bits, bit-packed so one bucket is 4F bits = F/2 bytes
// (4, 6 or 8 bytes); a bucket is read with one unaligned 8-byte load and masked. The
// fingerprint value 0 marks an empty slot, so fingerprints are drawn from [1, 2^F - 1].
//   h   = hash(key)
//   i1  = fastrange32(hi32(h), nb)
//   fp  = 1 + fastrange32(lo32(h), 2^F - 1)
//   i2  = alt(i1, fp), where alt is an involution that depends only on (i, fp):
//         power-of-two nb : alt(i, fp) = i XOR (hash(fp) & (nb - 1))       [classic]
//         any other nb    : alt(i, fp) = (hash(fp) mod nb - i) mod nb       [alt(alt(i)) = i]
//   The second form lets the table be sized to an exact target load (space experiment);
//   the load-factor sweep uses power-of-two tables and the classic XOR form.
// Lookup: compare fp against the 4 lanes of buckets i1 and i2 (SWAR "has-zero-lane" test),
// both always read: 2 cache lines (1 if both buckets share a line). FPR ~= 1 - (1 - 1/(2^F - 1))^(8 alpha) ~= 8 alpha / 2^F.
// Insert: free slot in i1 or i2; else evict a random lane, move the victim to its alternate
// bucket, repeat up to max_kicks. If the chain runs out, the homeless fingerprint goes to a
// one-entry victim stash (so no inserted key is ever lost) and the filter reports "full":
// later inserts are refused until a delete frees space.
// Delete: removes ONE copy of fp from i1/i2 (or the stash). Deleting a key that was never
// inserted may remove another key's identical fingerprint -> false negatives (pitfall).
// Space: F * 4 nb / n = F / alpha bits per key.
#pragma once
#include "common.h"

struct CuckooStats {
    uint64_t kicks = 0;          // total evictions
    uint64_t stash_events = 0;   // eviction chains that ran out of kicks
    uint64_t refused = 0;        // inserts refused because the stash was occupied
    uint32_t max_chain = 0;      // longest eviction chain of a successful insert
};

template <int F, class H = MixHash>
class CuckooFilter {
public:
    static constexpr int B = 4;
    static constexpr int BB = F * B / 8;  // bytes per bucket
    static constexpr uint64_t FMASK = (1ULL << F) - 1;
    static constexpr uint64_t BMASK = (F == 16) ? ~0ULL : ((1ULL << (B * F)) - 1);
    static constexpr uint64_t LO = 1ULL | (1ULL << F) | (1ULL << (2 * F)) | (1ULL << (3 * F));
    static constexpr uint64_t HI = LO << (F - 1);
    static_assert(F == 8 || F == 12 || F == 16, "F must be 8, 12 or 16");

    CuckooFilter(size_t nbuckets, uint64_t seed, int max_kicks = 500)
        : nb_(std::max<size_t>(2, nbuckets)), seed_(H::prep(seed)), altseed_(mix64(seed ^ 0xa5a5a5a5a5a5a5a5ULL)),
          max_kicks_(max_kicks), rng_(seed ^ 0x1234567ULL) {
        pow2_ = (nb_ & (nb_ - 1)) == 0;
        t_ = static_cast<uint8_t*>(aligned_zalloc(nb_ * BB + 16, 64));
    }
    ~CuckooFilter() { aligned_free(t_); }
    CuckooFilter(const CuckooFilter&) = delete;
    CuckooFilter& operator=(const CuckooFilter&) = delete;

    static size_t buckets_for(size_t n, double load) { return (size_t)std::ceil((double)n / (B * load)); }

    // true: key stored (possibly in the stash, after which the filter is full).
    // false: refused because the filter was already full.
    bool insert(uint64_t key) {
        last_kicks_ = 0;
        if (victim_used_) { stats_.refused++; return false; }
        size_t i1; uint32_t fp; idx_fp(key, i1, fp);
        insert_fp(i1, fp);
        return true;
    }
    // Branch-free on data: both buckets are always read and tested (their loads overlap);
    // the stash test is a predictable branch (the stash is empty except when full).
    inline bool contains(uint64_t key) const {
        size_t i1; uint32_t fp; idx_fp(key, i1, fp);
        size_t i2 = alt(i1, fp);
        bool hit = has_fp(load_bucket(i1), fp) | has_fp(load_bucket(i2), fp);
        if (__builtin_expect(victim_used_, 0))
            hit |= victim_fp_ == fp && (victim_i_ == i1 || victim_i_ == i2);
        return hit;
    }
    bool remove(uint64_t key) {
        size_t i1; uint32_t fp; idx_fp(key, i1, fp);
        size_t i2 = alt(i1, fp);
        if (remove_fp(i1, fp) || remove_fp(i2, fp)) {
            count_--;
            if (victim_used_) {  // space was freed: move the stashed fingerprint back in
                victim_used_ = false; count_--;
                insert_fp(victim_i_, victim_fp_);
            }
            return true;
        }
        if (victim_used_ && victim_fp_ == fp && (victim_i_ == i1 || victim_i_ == i2)) {
            victim_used_ = false; count_--;
            return true;
        }
        return false;
    }

    size_t size() const { return count_; }
    size_t slots() const { return nb_ * B; }
    size_t nbuckets() const { return nb_; }
    double load() const { return (double)count_ / (double)slots(); }
    bool full() const { return victim_used_; }
    bool pow2() const { return pow2_; }
    size_t bytes() const { return nb_ * BB; }
    uint32_t last_kicks() const { return last_kicks_; }
    const CuckooStats& stats() const { return stats_; }
    double theory_fpr() const { return 1.0 - std::pow(1.0 - 1.0 / (double)FMASK, 2.0 * B * load()); }
    // occ[j] = number of buckets holding j fingerprints (j = 0..4)
    void occupancy(size_t occ[B + 1]) const {
        for (int j = 0; j <= B; ++j) occ[j] = 0;
        for (size_t i = 0; i < nb_; ++i) {
            uint64_t w = load_bucket(i); int c = 0;
            for (int j = 0; j < B; ++j) c += ((w >> (j * F)) & FMASK) != 0;
            occ[c]++;
        }
    }

private:
    inline void idx_fp(uint64_t key, size_t& i1, uint32_t& fp) const {
        uint64_t h = H::h(key, seed_);
        i1 = fastrange32((uint32_t)(h >> 32), (uint32_t)nb_);
        fp = 1 + fastrange32((uint32_t)h, (uint32_t)FMASK);
    }
    inline size_t alt(size_t i, uint32_t fp) const {
        uint64_t hf = mix64((uint64_t)fp ^ altseed_);
        if (pow2_) return i ^ (size_t)(hf & (nb_ - 1));
        size_t m = fastrange32((uint32_t)hf, (uint32_t)nb_);
        return m >= i ? m - i : m + nb_ - i;
    }
    inline uint64_t load_bucket(size_t i) const {
        uint64_t w; std::memcpy(&w, t_ + i * BB, 8); return w & BMASK;
    }
    inline void store_bucket(size_t i, uint64_t w) {
        if constexpr (F == 16) { std::memcpy(t_ + i * BB, &w, 8); }
        else {  // keep the neighbouring bucket's bytes that share the 8-byte word
            uint64_t old; std::memcpy(&old, t_ + i * BB, 8);
            old = (old & ~BMASK) | (w & BMASK);
            std::memcpy(t_ + i * BB, &old, 8);
        }
    }
    // SWAR: some lane of w equals fp  <=>  some lane of (w ^ broadcast(fp)) is zero.
    static inline bool has_fp(uint64_t w, uint32_t fp) {
        uint64_t x = w ^ (LO * fp);
        return ((x - LO) & ~x & HI) != 0;
    }
    inline bool try_put(size_t i, uint32_t fp) {
        uint64_t w = load_bucket(i);
        for (int j = 0; j < B; ++j)
            if (((w >> (j * F)) & FMASK) == 0) { store_bucket(i, w | ((uint64_t)fp << (j * F))); return true; }
        return false;
    }
    inline bool remove_fp(size_t i, uint32_t fp) {
        uint64_t w = load_bucket(i);
        for (int j = 0; j < B; ++j)
            if (((w >> (j * F)) & FMASK) == fp) { store_bucket(i, w & ~(FMASK << (j * F))); return true; }
        return false;
    }
    void insert_fp(size_t i1, uint32_t fp) {
        count_++;
        if (try_put(i1, fp)) return;
        size_t i2 = alt(i1, fp);
        if (try_put(i2, fp)) return;
        size_t i = (rng_.next() & 1) ? i1 : i2;
        for (int n = 0; n < max_kicks_; ++n) {
            int j = (int)(rng_.next() & 3);
            uint64_t w = load_bucket(i);
            uint32_t old = (uint32_t)((w >> (j * F)) & FMASK);
            store_bucket(i, (w & ~(FMASK << (j * F))) | ((uint64_t)fp << (j * F)));
            fp = old;
            i = alt(i, fp);
            stats_.kicks++; last_kicks_++;
            if (try_put(i, fp)) {
                stats_.max_chain = std::max<uint32_t>(stats_.max_chain, (uint32_t)(n + 1));
                return;
            }
        }
        victim_used_ = true; victim_fp_ = fp; victim_i_ = i;  // homeless fp -> stash
        stats_.stash_events++;
    }

    size_t nb_;
    uint64_t seed_, altseed_;
    int max_kicks_;
    Rng rng_;
    bool pow2_ = false;
    uint8_t* t_ = nullptr;
    size_t count_ = 0;
    bool victim_used_ = false;
    uint32_t victim_fp_ = 0;
    size_t victim_i_ = 0;
    uint32_t last_kicks_ = 0;
    CuckooStats stats_;
};
