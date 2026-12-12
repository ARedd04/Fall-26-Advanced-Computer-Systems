// common.h - helpers for the A1 benchmark (Windows 10 + MSYS2 UCRT64 g++)
//
// Contents
//   - topology discovery (GetLogicalProcessorInformationEx): SMT siblings, L3 (CCX)
//     groups, NUMA nodes, dies; placement selection relative to a victim CPU
//   - thread pinning with SetThreadGroupAffinity (works across processor groups)
//   - clock calibration (dependent adds) and TSC rate (for QueryThreadCycleTime)
//   - page-backed buffers: 4 KB or 2 MB large pages, large-page verification with
//     QueryWorkingSetEx, optional "no pre-touch" for the first-touch pitfall
//   - pointer-chase layouts (every line / one line per 4 KB page), chain check
//   - aggressor threads (compute, sequential read, pointer chase) that run until stopped
//   - OS statistics: thread cycle time, page-fault count, observed CPU numbers
//   - CSV output that appends to a file (keeps PowerShell encodings out of the data)
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#include <x86intrin.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <numeric>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace a1 {

constexpr size_t LINE = 64;
constexpr size_t PAGE_4K = 4096;
constexpr size_t KiB = 1024, MiB = 1024 * 1024;
using Clock = std::chrono::steady_clock;

inline double secs(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double>(b - a).count();
}
// Keeps a value alive so the compiler cannot delete the loop that produced it
template <class T> inline void keep(T const& v) { asm volatile("" : : "r,m"(v) : "memory"); }

[[noreturn]] inline void die(const std::string& msg) {
    fprintf(stderr, "FATAL: %s\n", msg.c_str());
    exit(2);
}

// ---------------------------------------------------------------------------
// Statistics
// ---------------------------------------------------------------------------
struct Stats { double median = 0, min = 0, max = 0, mean = 0, sd = 0; size_t n = 0; };
inline Stats stats(std::vector<double> v) {
    Stats s;
    if (v.empty()) return s;
    std::sort(v.begin(), v.end());
    s.n = v.size();
    s.min = v.front();
    s.max = v.back();
    s.median = v.size() % 2 ? v[v.size() / 2] : 0.5 * (v[v.size() / 2 - 1] + v[v.size() / 2]);
    s.mean = std::accumulate(v.begin(), v.end(), 0.0) / v.size();
    double var = 0;
    for (double x : v) var += (x - s.mean) * (x - s.mean);
    s.sd = v.size() > 1 ? std::sqrt(var / (v.size() - 1)) : 0.0;
    return s;
}

// ---------------------------------------------------------------------------
// Topology
// Global CPU id = position in the list of active logical processors, ordered by
// (group, number). With <= 64 CPUs (this machine: 24, one group) it equals the
// Windows logical processor number.
// ---------------------------------------------------------------------------
struct LCpu { WORD group = 0; BYTE number = 0; int core = -1, l3 = -1, numa = 0, die = 0; };

struct Topology {
    std::vector<LCpu> cpu;
    std::vector<std::vector<int>> core_cpus;   // core -> logical CPUs (SMT siblings)
    std::vector<std::vector<int>> l3_cores;    // L3 group (CCX) -> cores
    std::vector<int> core_l3, core_die;
    int nnuma = 1, ndie = 1;
    bool die_from_numa = false;
    DWORD l1d = 0, l2 = 0, l3 = 0;
    DWORD_PTR group_mask[4] = {0, 0, 0, 0};    // active CPUs per group (for "unpinned")

    int id_of(WORD g, BYTE n) const {
        for (size_t i = 0; i < cpu.size(); i++)
            if (cpu[i].group == g && cpu[i].number == n) return (int)i;
        return -1;
    }
    int sibling(int c) const {
        for (int o : core_cpus[cpu[c].core]) if (o != c) return o;
        return -1;
    }
};

inline Topology discover_topology() {
    Topology T;
    WORD ng = GetActiveProcessorGroupCount();
    for (WORD g = 0; g < ng && g < 4; g++) {
        DWORD n = GetActiveProcessorCount(g);
        for (DWORD i = 0; i < n; i++) {
            LCpu c; c.group = g; c.number = (BYTE)i;
            T.cpu.push_back(c);
            T.group_mask[g] |= (DWORD_PTR)1 << i;
        }
    }
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationAll, nullptr, &len);
    std::vector<char> buf(len);
    if (!GetLogicalProcessorInformationEx(RelationAll, (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)buf.data(), &len))
        die("GetLogicalProcessorInformationEx failed");

    auto cpus_in = [&](const GROUP_AFFINITY& ga) {
        std::vector<int> v;
        for (int b = 0; b < 64; b++)
            if (ga.Mask & ((KAFFINITY)1 << b)) { int id = T.id_of(ga.Group, (BYTE)b); if (id >= 0) v.push_back(id); }
        return v;
    };
    std::vector<std::vector<int>> l3_cpus;
    std::map<DWORD, std::vector<int>> numa_cpus;
    for (DWORD off = 0; off < len;) {
        auto* r = (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)(buf.data() + off);
        if (r->Relationship == RelationProcessorCore) {
            std::vector<int> v;
            for (WORD i = 0; i < r->Processor.GroupCount; i++) {
                auto w = cpus_in(r->Processor.GroupMask[i]);
                v.insert(v.end(), w.begin(), w.end());
            }
            int core = (int)T.core_cpus.size();
            for (int c : v) T.cpu[c].core = core;
            T.core_cpus.push_back(v);
        } else if (r->Relationship == RelationCache) {
            auto& ca = r->Cache;
            if (ca.Level == 1 && (ca.Type == CacheData || ca.Type == CacheUnified)) T.l1d = ca.CacheSize;
            if (ca.Level == 2) T.l2 = ca.CacheSize;
            if (ca.Level == 3) { T.l3 = ca.CacheSize; l3_cpus.push_back(cpus_in(ca.GroupMask)); }
        } else if (r->Relationship == RelationNumaNode) {
            auto v = cpus_in(r->NumaNode.GroupMask);
            auto& dst = numa_cpus[r->NumaNode.NodeNumber];
            dst.insert(dst.end(), v.begin(), v.end());
        }
        off += r->Size;
    }
    T.nnuma = std::max<int>(1, (int)numa_cpus.size());
    int idx = 0;
    for (auto& kv : numa_cpus) { for (int c : kv.second) T.cpu[c].numa = idx; idx++; }

    if (l3_cpus.empty()) l3_cpus.push_back({});          // no L3 reported: one group
    T.core_l3.assign(T.core_cpus.size(), 0);
    T.l3_cores.assign(l3_cpus.size(), {});
    for (size_t k = 0; k < l3_cpus.size(); k++)
        for (int c : l3_cpus[k]) T.cpu[c].l3 = (int)k;
    for (size_t core = 0; core < T.core_cpus.size(); core++) {
        int k = T.cpu[T.core_cpus[core][0]].l3;
        if (k < 0) k = 0;
        T.core_l3[core] = k;
        T.l3_cores[k].push_back((int)core);
    }
    // Dies: with >1 NUMA node (Ryzen Master "local"/NUMA mode) each node is one die.
    // In UMA ("distributed") mode Windows reports one node, so dies are inferred:
    // Zen / Zen+ put 2 CCXs (L3 groups) on each die, enumerated in order. The c2c
    // latency matrix checks this assumption (cross-die pairs are the slowest).
    T.core_die.assign(T.core_cpus.size(), 0);
    if (T.nnuma > 1) {
        T.die_from_numa = true;
        for (size_t core = 0; core < T.core_cpus.size(); core++) T.core_die[core] = T.cpu[T.core_cpus[core][0]].numa;
        T.ndie = T.nnuma;
    } else {
        for (size_t core = 0; core < T.core_cpus.size(); core++) T.core_die[core] = T.core_l3[core] / 2;
        T.ndie = std::max<int>(1, ((int)T.l3_cores.size() + 1) / 2);
    }
    for (auto& c : T.cpu) if (c.core >= 0) c.die = T.core_die[c.core];
    return T;
}

// Relation between two logical CPUs, from closest to farthest
inline std::string relation(const Topology& T, int a, int b) {
    if (a == b) return "same";
    const auto &A = T.cpu[a], &B = T.cpu[b];
    if (A.core == B.core) return "smt";
    if (A.l3 == B.l3) return "ccx";
    if (A.die == B.die) return "xccx";
    return "xdie";
}

// Placements of an aggressor relative to the victim CPU. -1 = not pinned.
struct Placement { std::string name; int victim, aggr; };

inline int first_cpu_of_core(const Topology& T, int core) { return T.core_cpus[core][0]; }

// Victim: first logical CPU of core 'vcore' (default core 1 = CPUs 2/3 here, as in
// projects 1-2; core 0 takes most interrupts). Partners are chosen to avoid core 0.
inline std::map<std::string, int> partner_cpus(const Topology& T, int vcpu) {
    std::map<std::string, int> m;
    int vcore = T.cpu[vcpu].core, vl3 = T.cpu[vcpu].l3, vdie = T.cpu[vcpu].die;
    m["same"] = vcpu;
    int s = T.sibling(vcpu);
    if (s >= 0) m["smt"] = s;
    auto pick = [&](auto pred) {
        int best = -1;
        for (size_t core = 0; core < T.core_cpus.size(); core++) {
            if ((int)core == vcore || !pred((int)core)) continue;
            if (best < 0 || (best == 0 && core != 0)) best = (int)core;
            if (best != 0) break;
        }
        return best;
    };
    int c;
    if ((c = pick([&](int k) { return T.core_l3[k] == vl3; })) >= 0) m["ccx"] = first_cpu_of_core(T, c);
    if ((c = pick([&](int k) { return T.core_l3[k] != vl3 && T.core_die[k] == vdie; })) >= 0) m["xccx"] = first_cpu_of_core(T, c);
    if ((c = pick([&](int k) { return T.core_die[k] != vdie; })) >= 0) m["xdie"] = first_cpu_of_core(T, c);
    return m;
}

inline std::string describe(const Topology& T) {
    std::string s;
    char b[256];
    snprintf(b, sizeof b, "logical CPUs: %zu, cores: %zu, L3 groups (CCX): %zu, NUMA nodes: %d, dies: %d (%s)\n",
             T.cpu.size(), T.core_cpus.size(), T.l3_cores.size(), T.nnuma, T.ndie,
             T.die_from_numa ? "from NUMA nodes" : "inferred: 2 CCX per die (UMA mode)");
    s += b;
    snprintf(b, sizeof b, "cache sizes: L1d %lu KB, L2 %lu KB, L3 %lu KB (per group)\n", T.l1d / 1024, T.l2 / 1024, T.l3 / 1024);
    s += b;
    for (size_t core = 0; core < T.core_cpus.size(); core++) {
        std::string cl;
        for (int c : T.core_cpus[core]) cl += (cl.empty() ? "" : ",") + std::to_string(c);
        snprintf(b, sizeof b, "core %2zu: CPUs %-6s L3 group %d  die %d  NUMA %d\n", core, cl.c_str(),
                 T.core_l3[core], T.core_die[core], T.cpu[T.core_cpus[core][0]].numa);
        s += b;
    }
    return s;
}

// ---------------------------------------------------------------------------
// Pinning
// ---------------------------------------------------------------------------
inline bool pin_thread(const Topology& T, HANDLE h, int cpu) {
    GROUP_AFFINITY ga{};
    if (cpu < 0) {                               // unpinned: any CPU of group 0
        ga.Group = 0; ga.Mask = T.group_mask[0];
    } else {
        ga.Group = T.cpu[cpu].group; ga.Mask = (KAFFINITY)1 << T.cpu[cpu].number;
    }
    return SetThreadGroupAffinity(h, &ga, nullptr) != 0;
}
inline bool pin_self(const Topology& T, int cpu) {
    bool ok = pin_thread(T, GetCurrentThread(), cpu);
    if (cpu >= 0) SwitchToThread();              // make sure we are now running there
    return ok;
}
inline int current_cpu(const Topology& T) {
    PROCESSOR_NUMBER pn;
    GetCurrentProcessorNumberEx(&pn);
    return T.id_of(pn.Group, pn.Number);
}

// ---------------------------------------------------------------------------
// Clocks
// ---------------------------------------------------------------------------
// TSC ticks per second (QueryThreadCycleTime counts TSC ticks while the thread runs)
inline double tsc_hz() {
    static double hz = [] {
        auto t0 = Clock::now();
        uint64_t c0 = __rdtsc();
        while (secs(t0, Clock::now()) < 0.1) {}
        uint64_t c1 = __rdtsc();
        return (c1 - c0) / secs(t0, Clock::now());
    }();
    return hz;
}
// Core clock from a chain of dependent adds (1 cycle each); RDTSC ticks at a fixed
// rate on Zen, so it cannot tell the real clock. A trial only counts if this thread
// had its CPU to itself (thread cycle time / wall time >= 0.95); another runnable
// thread on the same CPU would otherwise halve the apparent clock. Median of up to
// 5 clean trials (at most 15 attempts; if none is clean, the median of all is used
// and a warning is printed).
inline double calibrate_ghz() {
    std::vector<double> clean, all;
    for (int t = 0; t < 15 && clean.size() < 5; t++) {
        unsigned long long x = 0;
        const long iters = 40'000'000;
        ULONG64 c0, c1;
        QueryThreadCycleTime(GetCurrentThread(), &c0);
        auto s = Clock::now();
        for (long i = 0; i < iters; i++) {
#define DEP_ADD x += 1; asm volatile("" : "+r"(x));
            DEP_ADD DEP_ADD DEP_ADD DEP_ADD DEP_ADD DEP_ADD DEP_ADD DEP_ADD
#undef DEP_ADD
        }
        double ns = std::chrono::duration<double, std::nano>(Clock::now() - s).count();
        QueryThreadCycleTime(GetCurrentThread(), &c1);
        keep(x);
        double share = (c1 - c0) / (tsc_hz() * ns * 1e-9);
        all.push_back(8.0 * iters / ns);
        if (share >= 0.95) clean.push_back(8.0 * iters / ns);
    }
    if (clean.empty()) {
        fprintf(stderr, "WARNING: clock calibration never had the CPU to itself (another process is running on it)\n");
        return stats(all).median;
    }
    return stats(clean).median;
}

// ---------------------------------------------------------------------------
// OS statistics (user mode)
//   cpu_share : thread CPU time / wall time. 1.0 = the thread ran the whole time;
//               0.5 = it shared its CPU with another runnable thread.
//   faults    : process page faults (soft + hard) inside the window.
// ---------------------------------------------------------------------------
struct OsSnap { ULONG64 tcycles = 0; DWORD faults = 0; Clock::time_point t; };
inline OsSnap os_snap() {
    OsSnap s;
    QueryThreadCycleTime(GetCurrentThread(), &s.tcycles);
    PROCESS_MEMORY_COUNTERS pmc{};
    pmc.cb = sizeof pmc;
    GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc);
    s.faults = pmc.PageFaultCount;
    s.t = Clock::now();
    return s;
}
struct OsDelta { double cpu_share, wall_s; long faults; };
inline OsDelta os_delta(const OsSnap& a, const OsSnap& b) {
    double wall = secs(a.t, b.t);
    return {wall > 0 ? (b.tcycles - a.tcycles) / (tsc_hz() * wall) : 0.0, wall, (long)(b.faults - a.faults)};
}

// ---------------------------------------------------------------------------
// Large pages
// ---------------------------------------------------------------------------
// Enables SeLockMemoryPrivilege in this process token. The right itself must have been
// granted to the user (tools\grant_lock_memory.exe, admin once, then sign out/in).
inline bool enable_large_pages(std::string* why = nullptr) {
    static int state = -1;
    static std::string reason;
    if (state < 0) {
        state = 0;
        HANDLE tok;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) {
            reason = "OpenProcessToken failed";
        } else {
            TOKEN_PRIVILEGES tp{};
            tp.PrivilegeCount = 1;
            tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
            if (!LookupPrivilegeValueA(nullptr, "SeLockMemoryPrivilege", &tp.Privileges[0].Luid)) {
                reason = "LookupPrivilegeValue failed";
            } else {
                AdjustTokenPrivileges(tok, FALSE, &tp, 0, nullptr, nullptr);
                DWORD e = GetLastError();
                if (e == ERROR_NOT_ALL_ASSIGNED) reason = "user lacks 'Lock pages in memory' (run tools\\grant_lock_memory.exe as admin, then sign out/in)";
                else if (e != ERROR_SUCCESS) reason = "AdjustTokenPrivileges error " + std::to_string(e);
                else if (GetLargePageMinimum() == 0) reason = "GetLargePageMinimum() == 0";
                else state = 1;
            }
            CloseHandle(tok);
        }
        if (state == 1) {                           // the right works: try a real 2 MB allocation
            void* p = VirtualAlloc(nullptr, GetLargePageMinimum(), MEM_RESERVE | MEM_COMMIT | MEM_LARGE_PAGES, PAGE_READWRITE);
            if (!p) { state = 0; reason = "test MEM_LARGE_PAGES allocation failed, error " + std::to_string(GetLastError()); }
            else VirtualFree(p, 0, MEM_RELEASE);
        }
        if (state == 1) reason = "ok";
    }
    if (why) *why = reason;
    return state == 1;
}

// Page-backed buffer. 4K buffers are written once at allocation (pre-touch), so no
// first-touch page fault lands in a timed region, unless pretouch=false (pitfall
// demo). Large-page allocations are committed and zeroed by VirtualAlloc itself.
class Buffer {
public:
    Buffer() = default;
    Buffer(size_t bytes, bool large, bool pretouch = true) : large_(large) {
        auto t0 = Clock::now();
        if (large) {
            size_t lp = GetLargePageMinimum();
            if (lp == 0) return;
            bytes = (bytes + lp - 1) / lp * lp;
            p_ = (char*)VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT | MEM_LARGE_PAGES, PAGE_READWRITE);
        } else {
            p_ = (char*)VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        }
        if (!p_) { err_ = GetLastError(); return; }
        bytes_ = bytes;
        if (pretouch) std::memset(p_, 0, bytes_);
        alloc_ms_ = 1e3 * secs(t0, Clock::now());
    }
    ~Buffer() { if (p_) VirtualFree(p_, 0, MEM_RELEASE); }
    Buffer(Buffer&& o) noexcept { *this = std::move(o); }
    Buffer& operator=(Buffer&& o) noexcept {
        if (this != &o) {
            if (p_) VirtualFree(p_, 0, MEM_RELEASE);
            p_ = o.p_; bytes_ = o.bytes_; large_ = o.large_; alloc_ms_ = o.alloc_ms_; err_ = o.err_;
            o.p_ = nullptr;
        }
        return *this;
    }
    Buffer(const Buffer&) = delete;
    Buffer& operator=(const Buffer&) = delete;

    char* data() const { return p_; }
    size_t size() const { return bytes_; }
    bool large() const { return large_; }
    double alloc_ms() const { return alloc_ms_; }
    DWORD error() const { return err_; }
    explicit operator bool() const { return p_ != nullptr; }
    const char* page_name() const { return large_ ? "2M" : "4K"; }

    // Fraction of sampled pages that QueryWorkingSetEx reports as resident large pages.
    // Samples up to 4096 addresses spread over the buffer. Must be ~1.0 for a 2M buffer
    // and 0.0 for a 4K buffer; anything else means we did not get what we asked for.
    double large_fraction() const {
        if (!p_) return 0;
        size_t step = std::max<size_t>(PAGE_4K, bytes_ / 4096);
        std::vector<PSAPI_WORKING_SET_EX_INFORMATION> w;
        for (size_t off = 0; off < bytes_; off += step) {
            PSAPI_WORKING_SET_EX_INFORMATION e{};
            e.VirtualAddress = p_ + off;
            w.push_back(e);
        }
        if (!QueryWorkingSetEx(GetCurrentProcess(), w.data(), (DWORD)(w.size() * sizeof(w[0])))) return -1;
        size_t lg = 0;
        for (auto& e : w) if (e.VirtualAttributes.Valid && e.VirtualAttributes.LargePage) lg++;
        return (double)lg / w.size();
    }

private:
    char* p_ = nullptr;
    size_t bytes_ = 0;
    bool large_ = false;
    double alloc_ms_ = 0;
    DWORD err_ = 0;
};

// ---------------------------------------------------------------------------
// Pointer chase. Each node holds the ADDRESS of the next node (p = *p), so every
// load depends on the previous one: one miss in flight, no prefetchable pattern.
// ---------------------------------------------------------------------------
// Every 64 B line of 'bytes' is a node, visited in random order (true working set:
// cache footprint = span).
inline std::vector<size_t> line_offsets(size_t bytes, uint64_t seed) {
    size_t n = bytes / LINE;
    std::vector<size_t> off(n);
    for (size_t i = 0; i < n; i++) off[i] = i * LINE;
    std::mt19937_64 rng(seed);
    std::shuffle(off.begin(), off.end(), rng);
    return off;
}
// One node per 4 KB page at a random line of the page, random page order. Cache
// footprint = span/64, but every hop touches a new 4 KB page: isolates translation.
// (A fixed line offset would put every node in the same cache sets.)
inline std::vector<size_t> page_offsets(size_t bytes, uint64_t seed) {
    size_t pages = bytes / PAGE_4K;
    std::mt19937_64 rng(seed);
    std::vector<size_t> off(pages);
    for (size_t p = 0; p < pages; p++) off[p] = p * PAGE_4K + (rng() % (PAGE_4K / LINE)) * LINE;
    std::shuffle(off.begin(), off.end(), rng);
    return off;
}
inline void* link_chain(char* base, const std::vector<size_t>& off) {
    size_t n = off.size();
    for (size_t i = 0; i < n; i++) *(void**)(base + off[i]) = base + off[(i + 1) % n];
    return base + off[0];
}
__attribute__((noinline)) inline void* chase(void* p, size_t hops) {
    for (size_t h = 0; h < hops; h++) p = *(void**)p;
    return p;
}
// Validation (and warm-up): the chain must return to its start after exactly n hops
inline bool chain_ok(void* start, size_t n) {
    void* p = *(void**)start;
    size_t count = 1;
    while (p != start && count <= n) { p = *(void**)p; count++; }
    return p == start && count == n;
}

// Full-cache-line read (all 8 words of every line), returns a checksum
__attribute__((noinline)) inline uint64_t read_lines(const char* base, size_t nlines) {
    const uint64_t* p = (const uint64_t*)base;
    uint64_t s0 = 0, s1 = 0;
    for (size_t i = 0; i < nlines; i++) {
        const uint64_t* q = p + 8 * i;
        s0 += q[0] + q[2] + q[4] + q[6];
        s1 += q[1] + q[3] + q[5] + q[7];
    }
    return s0 ^ s1;
}

// ---------------------------------------------------------------------------
// Aggressor: a thread that repeats one kind of work until stopped and counts it.
//   alu   : integer arithmetic in registers, no memory traffic (SMT port pressure)
//   seq   : sequential full-line reads over a buffer (cache capacity / bandwidth)
//   chase : random pointer chase over a prepared chain (TLB / latency-bound)
// It records which CPU it is on after every chunk (for the unpinned case).
// ---------------------------------------------------------------------------
struct AggrSpec {
    std::string name = "none";
    enum Kind { NONE, ALU, SEQ, CHASE } kind = NONE;
    const char* base = nullptr;
    size_t lines = 0;          // SEQ: buffer lines
    void* start = nullptr;     // CHASE: chain start
    std::string page = "-";    // page size of the aggressor's buffer
};

class Aggressor {
public:
    Aggressor(const Topology& T, const AggrSpec& s, int cpu) : spec_(s) {
        if (s.kind == AggrSpec::NONE) return;
        th_ = std::thread([this, &T, cpu] {
            pin_thread(T, GetCurrentThread(), cpu);
            SwitchToThread();
            cpu_now_.store(current_cpu(T));
            ready_.store(true);
            uint64_t sink = 0;
            void* p = spec_.start;
            size_t cursor = 0;
            while (!stop_.load(std::memory_order_relaxed)) {
                uint64_t units = 0;
                switch (spec_.kind) {
                case AggrSpec::ALU: {
                    uint64_t a = sink | 1, b = 2, c = 3, d = 4;
                    for (int i = 0; i < 16384; i++) {
                        a = a * 0x9E3779B97F4A7C15ull + 1; b ^= b << 13; b ^= b >> 7; c += c >> 3; d += a ^ c;
                        asm volatile("" : "+r"(a), "+r"(b), "+r"(c), "+r"(d));
                    }
                    sink ^= a ^ b ^ c ^ d;
                    units = 16384;
                    break;
                }
                case AggrSpec::SEQ: {             // 1 MB pieces, wrapping around the buffer
                    size_t n = std::min<size_t>(16384, spec_.lines - cursor);
                    sink ^= read_lines(spec_.base + cursor * LINE, n);
                    cursor = (cursor + n) % spec_.lines;
                    units = n;
                    break;
                }
                case AggrSpec::CHASE:
                    p = chase(p, 8192);
                    units = 8192;
                    break;
                default: break;
                }
                work_.fetch_add(units, std::memory_order_relaxed);
                cpu_now_.store(current_cpu(T), std::memory_order_relaxed);
                ULONG64 cy;
                QueryThreadCycleTime(GetCurrentThread(), &cy);
                cycles_.store(cy, std::memory_order_relaxed);
            }
            keep(sink); keep(p);
        });
        while (!ready_.load()) _mm_pause();
        // let it run ~1 chunk before measuring
        uint64_t w0 = work_.load();
        auto t0 = Clock::now();
        while (work_.load() == w0 && secs(t0, Clock::now()) < 0.5) _mm_pause();
    }
    ~Aggressor() { stop_.store(true); if (th_.joinable()) th_.join(); }
    bool active() const { return spec_.kind != AggrSpec::NONE; }
    uint64_t work() const { return work_.load(std::memory_order_relaxed); }
    int cpu_now() const { return cpu_now_.load(std::memory_order_relaxed); }
    // aggressor thread's CPU time so far (TSC ticks), updated after every chunk (~1 ms)
    uint64_t cycles() const { return cycles_.load(std::memory_order_relaxed); }
    const AggrSpec& spec() const { return spec_; }

private:
    AggrSpec spec_;
    std::thread th_;
    std::atomic<bool> stop_{false}, ready_{false};
    std::atomic<uint64_t> work_{0}, cycles_{0};
    std::atomic<int> cpu_now_{-1};
};

// ---------------------------------------------------------------------------
// Victim measurement. chunk() does a fixed amount of work and returns the units it
// did (hops, lines). A trial is a whole number of chunks lasting ~target_ms. After
// every chunk the victim's CPU (and the aggressor's) is sampled.
// ---------------------------------------------------------------------------
struct VictimResult {
    Stats per_unit_ns;        // ns per unit (hop or line) over the trials
    double cpu_share = 0;     // victim thread CPU time / wall time in the window
    long faults = 0;          // page faults during the timed window
    int cpus_seen = 0;        // distinct CPUs the victim ran on
    int victim_cpu = -1;      // CPU at the end
    double same_core_frac = -1; // fraction of samples with aggressor on the victim's core
    double aggr_rate = 0;     // aggressor work units per second during the window
    double aggr_share = -1;   // aggressor thread CPU time / wall time (~1 when it had its CPU)
};

inline VictimResult measure_victim(const Topology& T, const std::function<uint64_t()>& chunk, int trials,
                                   double target_ms, const Aggressor* ag) {
    // warm-up and pilot: run chunks for >= 20 ms to learn the chunk duration
    auto t0 = Clock::now();
    int nchunks = 0;
    uint64_t units = 0;
    while (secs(t0, Clock::now()) < 0.02 || nchunks < 2) { units += chunk(); nchunks++; }
    double chunk_ms = 1e3 * secs(t0, Clock::now()) / nchunks;
    int per_trial = std::max(1, (int)std::lround(target_ms / chunk_ms));

    std::set<int> seen;
    long same_core = 0, samples = 0;
    std::vector<double> v;
    OsSnap a = os_snap();
    uint64_t w0 = ag ? ag->work() : 0, c0 = ag ? ag->cycles() : 0;
    for (int t = 0; t < trials; t++) {
        uint64_t u = 0;
        auto s = Clock::now();
        for (int c = 0; c < per_trial; c++) {
            u += chunk();
            int me = current_cpu(T);
            seen.insert(me);
            if (ag && ag->active()) {
                int o = ag->cpu_now();
                samples++;
                if (o >= 0 && me >= 0 && T.cpu[o].core == T.cpu[me].core) same_core++;
            }
        }
        v.push_back(std::chrono::duration<double, std::nano>(Clock::now() - s).count() / u);
    }
    uint64_t w1 = ag ? ag->work() : 0, c1 = ag ? ag->cycles() : 0;
    OsSnap b = os_snap();
    OsDelta d = os_delta(a, b);
    VictimResult r;
    r.per_unit_ns = stats(v);
    r.cpu_share = d.cpu_share;
    r.faults = d.faults;
    r.cpus_seen = (int)seen.size();
    r.victim_cpu = current_cpu(T);
    r.same_core_frac = samples ? (double)same_core / samples : -1;
    r.aggr_rate = (ag && ag->active() && d.wall_s > 0) ? (w1 - w0) / d.wall_s : 0;
    if (ag && ag->active() && d.wall_s > 0) r.aggr_share = (c1 - c0) / (tsc_hz() * d.wall_s);
    return r;
}

// ---------------------------------------------------------------------------
// CSV output appended to a file; writes the header when the file is new or empty.
// ---------------------------------------------------------------------------
class Csv {
public:
    Csv(const std::string& path, const std::string& header) {
        f_ = fopen(path.c_str(), "ab");
        if (!f_) die("cannot open " + path);
        fseek(f_, 0, SEEK_END);
        if (ftell(f_) == 0) fprintf(f_, "%s\n", header.c_str());
    }
    ~Csv() { if (f_) fclose(f_); }
    void row(const char* fmt, ...) __attribute__((format(gnu_printf, 2, 3))) {
        va_list ap;
        va_start(ap, fmt);
        vfprintf(f_, fmt, ap);
        va_end(ap);
        fputc('\n', f_);
        fflush(f_);
    }
private:
    FILE* f_ = nullptr;
};

}  // namespace a1
