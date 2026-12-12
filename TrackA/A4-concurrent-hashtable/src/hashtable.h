// hashtable.h - concurrent hash table (separate chaining, fixed bucket count) with
// pluggable synchronization. Portable C++17; SRWLOCK is used on Windows, and on other
// systems (the ThreadSanitizer build) "srw" falls back to std::shared_mutex.
//
// ONE class template covers every strategy, so strategies differ only in the policy knobs:
//
//   Table<Lock, RW, Align, Variant>
//     Lock    LockStd (std::mutex), LockStdRW (std::shared_mutex), LockSrw (Win32 SRWLOCK)
//     RW      false: every operation takes its stripe lock exclusively
//             true : find() takes it shared (reader-writer striping)
//     Align   alignment of one stripe {lock, count}: 64 / 128 = padded to its own cache
//             line(s); 0 = packed (4 SRW stripes share a 64 B line -> false sharing)
//     Variant Correct      per-stripe element counts, kept under the stripe lock
//             AtomicSize   + a global std::atomic size counter (correct, but one hot line)
//             BugRacySize  DELIBERATE BUG: global plain counter updated after unlock
//             BugCheckThenAct DELIBERATE BUG: insert checks with find(), unlocks, then links
//
//   coarse  = Table with stripes = 1      (one global lock: the mandatory baseline)
//   striped = Table with stripes = S > 1  (lock striping, stripe = bucket % S)
//   rw      = Table<.., RW = true, ..>    (striped reader-writer locks)
//
// ---- Invariants (checked by check_invariants()) ---------------------------------------
//   I1  every node in chain b satisfies bucket_of(node.key) == b
//   I2  a key appears at most once in the table (equivalently: once in its chain)
//   I3  stripe[s].count == number of nodes in the buckets b with b % S == s
//   I4  chains are acyclic and nullptr-terminated
//   I5  the chain of bucket b (heads_[b] and every node->next reachable from it) is read
//       or written only while holding stripe (b % S): shared for reads (RW mode), else
//       exclusive. Node payloads are covered by the same lock.
//
// ---- Lock ordering and deadlock freedom ------------------------------------------------
//   * find / insert / update / erase hold exactly ONE stripe lock and never acquire a
//     second lock (nor call another public method) while holding it. Locks are not
//     recursive, so calling find() from inside insert's critical section would
//     self-deadlock -- which is the pressure that produces the check-then-act bug.
//   * size() (Correct variant), clear(), for_each(), check_invariants() take ALL stripes
//     in ascending index order 0..S-1 and release them in reverse. A cycle in the
//     wait-for graph would need a thread holding stripe j while waiting for i < j; no
//     code path does that, so there is no deadlock.
//   * No resize: the bucket count is fixed at construction and sized for the dataset
//     (load factor <= 1 at the largest key count used), so no operation ever needs all
//     locks on the hot path. A resize would take all stripes in the same ascending order.
//
// ---- Memory safety --------------------------------------------------------------------
//   * Nodes are never handed out: find() copies the value out under the lock, so no
//     pointer into the table escapes a critical section.
//   * A node is unlinked under its stripe lock; after unlock it is unreachable, and since
//     every traversal happens under that lock, no other thread can still be reading it.
//     It is then pushed on the eraser's private free list (no use-after-free, no ABA:
//     there are no lock-free readers).
//   * Allocation happens BEFORE taking the lock and the spare node is released after
//     unlocking, so malloc (and its heap lock) never runs inside a critical section.
//   * Pools are per thread (tid). A pool is touched only by its owner thread, except in
//     quiescent phases (setup, between trials) that are separated by a barrier.
//   * All node memory belongs to the table and is freed in its destructor.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <string>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace ht {

constexpr size_t kLine = 64;

// Fixed-size 16-byte value. The stress test stores b = a ^ check(key) so a torn or
// misplaced value is detectable.
struct Value {
    uint64_t a, b;
};

// splitmix64 finalizer: a bijection on 64-bit integers.
inline uint64_t mix64(uint64_t x) {
    x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27; x *= 0x94d049bb133111ebULL;
    x ^= x >> 31;
    return x;
}

inline size_t next_pow2(size_t x) {
    size_t p = 1;
    while (p < x) p <<= 1;
    return p;
}

// ---- Lock wrappers: uniform lock / unlock / lock_shared / unlock_shared --------------
// NOTE (MinGW/winpthreads): std::mutex and std::shared_mutex are 8-byte HANDLES to a
// lazily heap-allocated pthread object, so their real lock word is NOT inside the stripe.
// Padding experiments therefore use SRWLOCK, whose 8-byte lock word lives in place.
// The lazy allocation is also unsafe when many threads use a fresh std::shared_mutex at
// the same moment (process hangs; tools/winpthreads_rwlock_repro.cpp), so every wrapper
// warms its lock once in the constructor, which runs single-threaded in Table's ctor.
struct LockStd {
    std::mutex m;
    LockStd() { m.lock(); m.unlock(); }
    void lock() { m.lock(); }
    void unlock() { m.unlock(); }
    void lock_shared() { m.lock(); }
    void unlock_shared() { m.unlock(); }
    static constexpr const char* name = "std";
};
struct LockStdRW {
    std::shared_mutex m;
    LockStdRW() { m.lock(); m.unlock(); m.lock_shared(); m.unlock_shared(); }
    void lock() { m.lock(); }
    void unlock() { m.unlock(); }
    void lock_shared() { m.lock_shared(); }
    void unlock_shared() { m.unlock_shared(); }
    static constexpr const char* name = "std";
};
#ifdef _WIN32
struct LockSrw {
    SRWLOCK l = SRWLOCK_INIT;
    void lock() { AcquireSRWLockExclusive(&l); }
    void unlock() { ReleaseSRWLockExclusive(&l); }
    void lock_shared() { AcquireSRWLockShared(&l); }
    void unlock_shared() { ReleaseSRWLockShared(&l); }
    static constexpr const char* name = "srw";
};
#else
struct LockSrw : LockStdRW {
    static constexpr const char* name = "srw(shared_mutex fallback)";
};
#endif

enum class Variant { Correct, AtomicSize, BugRacySize, BugCheckThenAct };

inline const char* variant_name(Variant v) {
    switch (v) {
        case Variant::Correct: return "correct";
        case Variant::AtomicSize: return "atomic_size";
        case Variant::BugRacySize: return "bug_racy_size";
        case Variant::BugCheckThenAct: return "bug_check_then_act";
    }
    return "?";
}

template <class L>
struct ExclGuard {
    L& l;
    explicit ExclGuard(L& x) : l(x) { l.lock(); }
    ~ExclGuard() { l.unlock(); }
    ExclGuard(const ExclGuard&) = delete;
    ExclGuard& operator=(const ExclGuard&) = delete;
};
template <class L>
struct SharedGuard {
    L& l;
    explicit SharedGuard(L& x) : l(x) { l.lock_shared(); }
    ~SharedGuard() { l.unlock_shared(); }
    SharedGuard(const SharedGuard&) = delete;
    SharedGuard& operator=(const SharedGuard&) = delete;
};

template <class L, bool RW, size_t Align, Variant V = Variant::Correct>
class Table {
public:
    struct Node {
        uint64_t key;
        Value val;
        Node* next;
    };  // 32 bytes

    // Per-thread node pool: free list + bump allocation from 4096-node chunks.
    struct alignas(kLine) Pool {
        Node* free_list = nullptr;
        Node* bump = nullptr;
        Node* bump_end = nullptr;
        size_t nfree = 0;
        std::vector<Node*> chunks;

        Node* alloc() {
            if (free_list) {
                Node* n = free_list;
                free_list = n->next;
                --nfree;
                return n;
            }
            if (bump == bump_end) grow(4096);
            return bump++;
        }
        void release(Node* n) {
            n->next = free_list;
            free_list = n;
            ++nfree;
        }
        size_t available() const { return nfree + size_t(bump_end - bump); }
        // Make at least n nodes available without further malloc; pages are touched now
        // so page faults don't land in a timed region.
        void reserve(size_t n) {
            if (available() >= n) return;
            while (bump != bump_end) release(bump++);
            grow(n - nfree);
        }
        void grow(size_t n) {
            Node* c = static_cast<Node*>(std::malloc(n * sizeof(Node)));
            if (!c) throw std::bad_alloc();
            std::memset(static_cast<void*>(c), 0, n * sizeof(Node));
            chunks.push_back(c);
            bump = c;
            bump_end = c + n;
        }
        ~Pool() {
            for (Node* c : chunks) std::free(c);
        }
    };

private:
    struct StripeBody {
        L lock;
        int64_t count;
    };
    static constexpr size_t kStripeAlign = Align ? Align : alignof(StripeBody);
    struct alignas(kStripeAlign) Stripe {
        L lock;
        int64_t count = 0;  // nodes in this stripe's buckets; guarded by lock
    };

    size_t nb_, nb_mask_, ns_, ns_mask_;
    std::unique_ptr<Node*[]> heads_;
    std::unique_ptr<Stripe[]> stripes_;
    int npools_;
    std::unique_ptr<Pool[]> pools_;
    alignas(kLine) std::atomic<int64_t> size_atomic_{0};  // Variant::AtomicSize
    alignas(kLine) int64_t size_racy_ = 0;                // Variant::BugRacySize (data race!)
    char pad_tail_[kLine - sizeof(int64_t)];

    size_t stripe_index(size_t b) const { return b & ns_mask_; }

    // RAII for the multi-stripe operations: ascending acquisition, reverse release.
    struct AllGuard {
        Table& t;
        explicit AllGuard(Table& x) : t(x) {
            for (size_t i = 0; i < t.ns_; ++i) t.stripes_[i].lock.lock();
        }
        ~AllGuard() {
            for (size_t i = t.ns_; i-- > 0;) t.stripes_[i].lock.unlock();
        }
    };

public:
    // buckets and stripes are rounded up to powers of two; stripes <= buckets.
    Table(size_t buckets, size_t stripes, int max_threads)
        : nb_(next_pow2(buckets < stripes ? stripes : buckets)),
          nb_mask_(nb_ - 1),
          ns_(next_pow2(stripes ? stripes : 1)),
          ns_mask_(ns_ - 1),
          heads_(new Node*[nb_]()),
          stripes_(new Stripe[ns_]),
          npools_(max_threads),
          pools_(new Pool[max_threads]) {
        (void)pad_tail_;
    }
    Table(const Table&) = delete;
    Table& operator=(const Table&) = delete;

    static constexpr bool kRW = RW;
    static constexpr size_t kAlign = Align;
    static constexpr Variant kVariant = V;
    static const char* lock_name() { return L::name; }
    static constexpr size_t stripe_bytes() { return sizeof(Stripe); }
    size_t buckets() const { return nb_; }
    size_t stripes() const { return ns_; }
    Pool& pool(int tid) { return pools_[tid]; }
    int npools() const { return npools_; }

    size_t bucket_of(uint64_t key) const { return mix64(key) & nb_mask_; }

    bool find(uint64_t key, Value* out) {
        const size_t b = bucket_of(key);
        Stripe& s = stripes_[stripe_index(b)];
        if constexpr (RW) {
            SharedGuard<L> g(s.lock);
            return find_locked(b, key, out);
        } else {
            ExclGuard<L> g(s.lock);
            return find_locked(b, key, out);
        }
    }

    // Insert if absent. Returns true if the key was inserted.
    bool insert(uint64_t key, const Value& v, int tid) {
        Pool& p = pools_[tid];
        Node* nn = p.alloc();  // allocation outside the critical section
        nn->key = key;
        nn->val = v;
        const size_t b = bucket_of(key);
        Stripe& s = stripes_[stripe_index(b)];

        if constexpr (V == Variant::BugCheckThenAct) {
            // BUG: the check and the act are two critical sections. Two threads can both
            // see "absent" and both link the key -> duplicate keys, both report success.
            if (find(key, nullptr)) { p.release(nn); return false; }
            ExclGuard<L> g(s.lock);
            nn->next = heads_[b];
            heads_[b] = nn;
            ++s.count;
            return true;
        } else {
            bool inserted;
            {
                ExclGuard<L> g(s.lock);
                Node* n = heads_[b];
                while (n && n->key != key) n = n->next;
                inserted = (n == nullptr);
                if (inserted) {
                    nn->next = heads_[b];
                    heads_[b] = nn;
                    ++s.count;
                    if constexpr (V == Variant::AtomicSize) size_atomic_.fetch_add(1, std::memory_order_relaxed);
                }
            }
            if (!inserted) { p.release(nn); return false; }
            if constexpr (V == Variant::BugRacySize) ++size_racy_;  // BUG: outside the lock, not atomic
            return true;
        }
    }

    // Overwrite the value of an existing key. Returns false if absent.
    bool update(uint64_t key, const Value& v) {
        const size_t b = bucket_of(key);
        Stripe& s = stripes_[stripe_index(b)];
        ExclGuard<L> g(s.lock);
        for (Node* n = heads_[b]; n; n = n->next)
            if (n->key == key) { n->val = v; return true; }
        return false;
    }

    bool erase(uint64_t key, int tid) {
        const size_t b = bucket_of(key);
        Stripe& s = stripes_[stripe_index(b)];
        Node* victim = nullptr;
        {
            ExclGuard<L> g(s.lock);
            Node** pp = &heads_[b];
            while (*pp && (*pp)->key != key) pp = &(*pp)->next;
            if (*pp) {
                victim = *pp;
                *pp = victim->next;
                --s.count;
                if constexpr (V == Variant::AtomicSize) size_atomic_.fetch_sub(1, std::memory_order_relaxed);
            }
        }
        if (!victim) return false;
        if constexpr (V == Variant::BugRacySize) --size_racy_;  // BUG: outside the lock
        pools_[tid].release(victim);  // unreachable now: safe to reuse (see header)
        return true;
    }

    // Exact element count. Correct variant: consistent snapshot under all stripe locks.
    int64_t size() {
        if constexpr (V == Variant::AtomicSize) return size_atomic_.load(std::memory_order_relaxed);
        if constexpr (V == Variant::BugRacySize) return size_racy_;
        AllGuard g(*this);
        return size_unlocked();
    }

    // Visit every element under all stripe locks (a consistent snapshot).
    template <class F>
    void for_each(F&& f) {
        AllGuard g(*this);
        for (size_t b = 0; b < nb_; ++b)
            for (Node* n = heads_[b]; n; n = n->next) f(n->key, n->val);
    }

    // Remove everything; freed nodes go to pool dst_tid. Caller must not race with
    // operations that use pool dst_tid.
    void clear(int dst_tid) {
        AllGuard g(*this);
        Pool& p = pools_[dst_tid];
        for (size_t b = 0; b < nb_; ++b) {
            Node* n = heads_[b];
            while (n) {
                Node* nx = n->next;
                p.release(n);
                n = nx;
            }
            heads_[b] = nullptr;
        }
        for (size_t i = 0; i < ns_; ++i) stripes_[i].count = 0;
        size_atomic_.store(0);
        size_racy_ = 0;
    }

    // Quiescent only: move up to n free nodes from pool `from` to pool `to`.
    void move_free_nodes(int from, int to, size_t n) {
        Pool& a = pools_[from];
        Pool& b = pools_[to];
        while (n-- && a.free_list) {
            Node* x = a.free_list;
            a.free_list = x->next;
            --a.nfree;
            b.release(x);
        }
    }

    // Checks I1-I4 (and size() vs the real count) under all stripe locks.
    // Returns the number of elements, or -1 and an explanation in *err.
    int64_t check_invariants(std::string* err) {
        AllGuard g(*this);
        const int64_t reported = size_unlocked();
        std::vector<int64_t> per(ns_, 0);
        int64_t total = 0;
        const int64_t cap = int64_t(1) << 34;  // cycle guard
        std::vector<uint64_t> keys;
        for (size_t b = 0; b < nb_; ++b) {
            keys.clear();
            int64_t len = 0;
            for (Node* n = heads_[b]; n; n = n->next) {
                if (++len > cap) return fail(err, "I4 cycle in bucket " + std::to_string(b));
                if (bucket_of(n->key) != b)
                    return fail(err, "I1 key " + std::to_string(n->key) + " in wrong bucket " + std::to_string(b));
                for (uint64_t k : keys)
                    if (k == n->key) return fail(err, "I2 duplicate key " + std::to_string(n->key));
                keys.push_back(n->key);
            }
            per[stripe_index(b)] += len;
            total += len;
        }
        for (size_t i = 0; i < ns_; ++i)
            if (per[i] != stripes_[i].count)
                return fail(err, "I3 stripe " + std::to_string(i) + " count " + std::to_string(stripes_[i].count) +
                                     " != " + std::to_string(per[i]) + " nodes");
        if (reported != total)
            return fail(err, "size() = " + std::to_string(reported) + " but table holds " + std::to_string(total));
        return total;
    }

private:
    // Caller holds all stripe locks (or the table is quiescent).
    int64_t size_unlocked() const {
        if constexpr (V == Variant::AtomicSize) return size_atomic_.load(std::memory_order_relaxed);
        if constexpr (V == Variant::BugRacySize) return size_racy_;
        int64_t n = 0;
        for (size_t i = 0; i < ns_; ++i) n += stripes_[i].count;
        return n;
    }
    bool find_locked(size_t b, uint64_t key, Value* out) const {
        for (Node* n = heads_[b]; n; n = n->next)
            if (n->key == key) {
                if (out) *out = n->val;
                return true;
            }
        return false;
    }
    static int64_t fail(std::string* err, const std::string& m) {
        if (err) *err = m;
        return -1;
    }
};

}  // namespace ht
