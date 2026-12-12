// bench.cpp - harness for Project A2 (dense GEMM vs sparse CSR/CSC x dense SpMM).
//
// One executable per build (bin\spmm_scalar.exe, bin\spmm_simd.exe). Modes:
//   --mode test                 correctness suite; exits 1 (and prints FAIL lines) on any error
//   --mode bench   [options]    time kernels, one CSV row per configuration
//   --mode convert [options]    time generation and format conversions
//   --mode stream  [options]    read / triad bandwidth (roofline memory ceilings)
//   --mode peak    [options]    FMA-chain peak FLOP/s (roofline compute ceiling)
//   --mode calib                print the measured core clock (GHz) and exit
//   --mode topo                 print the core / L3 topology and the thread->CPU map
//
// Common options:
//   --threads 1,2,4      team sizes        --placement spread|close   (default spread)
//   --tag NAME --run R   copied into the CSV     --header   print the CSV header first
//   --trials T (5)  --min-ms X (30)  timed trials per config, each a batch >= X ms
// bench/convert options:
//   --kernels dense_naive,dense_ikj,dense_tiled,csr,csr_bcol,csc
//   --M --K --N  --density 0.01,0.1  --structure uniform,banded,block,powerlaw
//   --tile 0,8,16,32,64,128 (csr; default 64)  --sched static,dynamic,nnzbal (csr; default nnzbal)
//   --blk 48:256:4096[,...]  dense_tiled blockings mc:kc:nc   --seed S
// stream options: --kib KiB per array (total)  or  --kib-per-thread KiB per array per thread
//
// Thread pinning: thread t of a team of T runs on ONE logical CPU of physical core order[t];
// 'spread' interleaves the four CCXs (L3 domains) so 4 threads get 4 L3s, 'close' fills a
// CCX first. Threads >= #cores go to the SMT siblings (used only for the 24-thread point).
// libgomp ignores OMP_PLACES on Windows, so pinning is done here with
// SetThreadAffinityMask inside a parallel region and re-verified after every measurement
// (pin_ok column). The process runs at HIGH priority.
#define _WIN32_WINNT 0x0601
#include <windows.h>
#include <omp.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "kernels.h"

using Clock = std::chrono::steady_clock;
static double secs_since(Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); }

// =====================================================================================
// Options
// =====================================================================================
template <class T> static std::vector<T> parse_list(const std::string& s);
template <> std::vector<std::string> parse_list(const std::string& s) {
    std::vector<std::string> r;
    size_t b = 0;
    while (b <= s.size()) {
        size_t e = s.find(',', b);
        if (e == std::string::npos) e = s.size();
        if (e > b) r.push_back(s.substr(b, e - b));
        b = e + 1;
    }
    return r;
}
template <> std::vector<int> parse_list(const std::string& s) {
    std::vector<int> r;
    for (auto& x : parse_list<std::string>(s)) r.push_back(std::stoi(x));
    return r;
}
template <> std::vector<double> parse_list(const std::string& s) {
    std::vector<double> r;
    for (auto& x : parse_list<std::string>(s)) r.push_back(std::stod(x));
    return r;
}

struct Opt {
    std::string mode = "bench", tag = "?", placement = "spread";
    std::vector<std::string> kernels{"csr"}, structures{"uniform"}, scheds{"nnzbal"}, blks{"48:256:4096"};
    std::vector<double> dens{0.01};
    std::vector<int> threads{1}, tiles{64};
    int M = 1024, K = 1024, N = 256, run = 1, trials = 5;
    double min_ms = 30, kib = 262144, kib_pt = 0;
    unsigned long long seed = 12345;
    bool header = false, quick = false;
};

// =====================================================================================
// Topology and pinning
// =====================================================================================
struct Core { int primary = -1, sibling = -1, l3 = -1; };
static std::vector<Core> g_cores;
static std::vector<int> g_order;  // physical-core index per thread slot

static void init_topology(const std::string& placement) {
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationAll, nullptr, &len);
    std::vector<char> buf(len);
    auto* base = (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)buf.data();
    std::vector<unsigned long long> l3masks;
    if (len && GetLogicalProcessorInformationEx(RelationAll, base, &len)) {
        for (DWORD off = 0; off < len;) {
            auto* info = (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)(buf.data() + off);
            if (info->Relationship == RelationProcessorCore && info->Processor.GroupCount >= 1 &&
                info->Processor.GroupMask[0].Group == 0) {
                unsigned long long m = info->Processor.GroupMask[0].Mask;
                Core c;
                for (int b = 0; b < 64; ++b)
                    if (m >> b & 1) {
                        if (c.primary < 0) c.primary = b;
                        else if (c.sibling < 0) c.sibling = b;
                    }
                g_cores.push_back(c);
            } else if (info->Relationship == RelationCache && info->Cache.Level == 3 &&
                       info->Cache.GroupMask.Group == 0) {
                l3masks.push_back(info->Cache.GroupMask.Mask);
            }
            off += info->Size;
        }
    }
    if (g_cores.empty()) {  // fallback: assume SMT pairs (2c, 2c+1)
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        for (DWORD c = 0; c < si.dwNumberOfProcessors / 2; ++c) g_cores.push_back({(int)(2 * c), (int)(2 * c + 1), 0});
    }
    std::sort(g_cores.begin(), g_cores.end(), [](const Core& a, const Core& b) { return a.primary < b.primary; });
    for (auto& c : g_cores) {
        c.l3 = 0;
        for (size_t g = 0; g < l3masks.size(); ++g)
            if (l3masks[g] >> c.primary & 1) c.l3 = (int)g;
    }
    const int nc = (int)g_cores.size();
    g_order.clear();
    if (placement == "close") {
        for (int i = 0; i < nc; ++i) g_order.push_back(i);
    } else {  // spread: round-robin over L3 domains
        int ng = 1;
        for (auto& c : g_cores) ng = std::max(ng, c.l3 + 1);
        std::vector<std::vector<int>> by(ng);
        for (int i = 0; i < nc; ++i) by[g_cores[i].l3].push_back(i);
        for (size_t r = 0; (int)g_order.size() < nc; ++r)
            for (int g = 0; g < ng; ++g)
                if (r < by[g].size()) g_order.push_back(by[g][r]);
    }
}

static int cpu_for_thread(int t) {
    const int nc = (int)g_cores.size();
    if (t < nc) return g_cores[g_order[t]].primary;
    const int s = g_cores[g_order[(t - nc) % nc]].sibling;
    return s >= 0 ? s : g_cores[g_order[(t - nc) % nc]].primary;
}

// Pin every member of a T-thread team (the libgomp pool keeps its threads, so the pinning
// persists for later parallel regions of the same size).
static void pin_team(int T) {
#pragma omp parallel num_threads(T)
    {
        const int t = omp_get_thread_num();
        SetThreadAffinityMask(GetCurrentThread(), (DWORD_PTR)1 << cpu_for_thread(t));
        Sleep(0);
    }
}
// 1 if every team member currently runs on its assigned CPU.
static int verify_team(int T) {
    int ok = 1;
#pragma omp parallel num_threads(T) reduction(& : ok)
    {
        const int t = omp_get_thread_num();
        ok = (omp_get_num_threads() == T) && ((int)GetCurrentProcessorNumber() == cpu_for_thread(t));
    }
    return ok;
}

// =====================================================================================
// Random numbers and matrix generators
// =====================================================================================
struct Rng {
    unsigned long long s;
    explicit Rng(unsigned long long seed) : s(seed * 0x9E3779B97F4A7C15ull + 1) {}
    unsigned long long next() {  // splitmix64
        unsigned long long z = (s += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    double uni() { return (next() >> 11) * (1.0 / 9007199254740992.0); }  // [0,1)
    int below(int n) { return (int)(uni() * n); }
};

// Nonzero values: magnitude in [0.5, 1.5) with random sign (no zeros, no denormals).
// intvals: {-2,-1,1,2} so every product and partial sum is an exactly representable integer.
static float rand_val(Rng& r, bool intvals) {
    if (intvals) {
        const int v = 1 + (int)(r.next() & 1);
        return (r.next() & 1) ? (float)v : -(float)v;
    }
    const float v = 0.5f + (float)r.uni();
    return (r.next() & 1) ? v : -v;
}

// Structures (all with ~density * M * K nonzeros):
//   uniform  : every entry independently nonzero with probability d (geometric skipping)
//   banded   : each row has round(d*K) consecutive nonzeros centred on the scaled diagonal
//   block    : 32x32 blocks, each fully dense with probability d (block-sparse, e.g. pruned NN)
//   powerlaw : row lengths ~ Zipf (len of rank r proportional to 1/(r+1), capped at K),
//              ranks randomly permuted over rows, columns uniform within a row; many rows
//              are empty, a few are full -> load imbalance under static row partitioning
//   powerlaw_sorted : same row lengths, heaviest rows FIRST (like a degree-ordered graph);
//              the worst case for contiguous equal-row (static) partitioning
static CSR gen_csr(int M, int K, double d, const std::string& st, unsigned long long seed, bool intvals = false) {
    CSR A;
    A.M = M;
    A.K = K;
    A.rowptr.assign((size_t)M + 1, 0);
    Rng r(seed);
    d = std::min(1.0, std::max(0.0, d));
    auto push = [&](int c) {
        A.col.push_back(c);
        A.val.push_back(rand_val(r, intvals));
    };
    if (st == "uniform") {
        A.col.reserve((size_t)(d * M * K * 1.05) + 16);
        A.val.reserve(A.col.capacity());
        const double lq = std::log1p(-std::min(d, 0.999999999));
        for (int i = 0; i < M; ++i) {
            if (d >= 1.0) {
                for (int c = 0; c < K; ++c) push(c);
            } else if (d > 0.0) {
                if (d > 0.25) {
                    for (int c = 0; c < K; ++c)
                        if (r.uni() < d) push(c);
                } else {
                    long long c = -1;
                    for (;;) {
                        const double u = 1.0 - r.uni();  // (0,1]
                        c += 1 + (long long)std::floor(std::log(u) / lq);
                        if (c >= K) break;
                        push((int)c);
                    }
                }
            }
            A.rowptr[i + 1] = (int)A.col.size();
        }
    } else if (st == "banded") {
        const int w = std::min(K, (int)std::lround(d * K));
        for (int i = 0; i < M; ++i) {
            const long long centre = (long long)i * K / std::max(M, 1);
            const int start = (int)std::min<long long>(std::max<long long>(centre - w / 2, 0), K - w);
            for (int c = start; c < start + w; ++c) push(c);
            A.rowptr[i + 1] = (int)A.col.size();
        }
    } else if (st == "block") {
        const int bs = 32, nbr = (M + bs - 1) / bs, nbc = (K + bs - 1) / bs;
        std::vector<int> chosen;
        for (int br = 0; br < nbr; ++br) {
            chosen.clear();
            for (int bc = 0; bc < nbc; ++bc)
                if (d >= 1.0 || r.uni() < d) chosen.push_back(bc);
            for (int i = br * bs; i < std::min(M, (br + 1) * bs); ++i) {
                for (int bc : chosen)
                    for (int c = bc * bs; c < std::min(K, (bc + 1) * bs); ++c) push(c);
                A.rowptr[i + 1] = (int)A.col.size();
            }
        }
    } else if (st == "powerlaw" || st == "powerlaw_sorted") {
        const double target = d * (double)M * K;
        auto total = [&](double c) {
            double s = 0;
            for (int k = 0; k < M; ++k) s += std::min((double)K, c / (k + 1));
            return s;
        };
        double lo = 0, hi = (double)K * M + 1;
        for (int it = 0; it < 200; ++it) {
            const double mid = 0.5 * (lo + hi);
            (total(mid) < target ? lo : hi) = mid;
        }
        const double c = d >= 1.0 ? hi : 0.5 * (lo + hi);
        std::vector<int> rank(M);
        for (int i = 0; i < M; ++i) rank[i] = i;
        if (st == "powerlaw")
            for (int i = M - 1; i > 0; --i) std::swap(rank[i], rank[r.below(i + 1)]);
        std::vector<int> mark(K, -1), pick;
        for (int i = 0; i < M; ++i) {
            const double x = std::min((double)K, c / (rank[i] + 1));
            int len = (int)std::floor(x);
            if (r.uni() < x - len) ++len;  // stochastic rounding keeps the expected total
            len = std::min(len, K);
            pick.clear();
            if (len == K) {
                for (int j = 0; j < K; ++j) pick.push_back(j);
            } else {
                for (int j = K - len; j < K; ++j) {  // Floyd's sampling of len distinct columns
                    const int t = r.below(j + 1);
                    if (mark[t] == i) {
                        mark[j] = i;
                        pick.push_back(j);
                    } else {
                        mark[t] = i;
                        pick.push_back(t);
                    }
                }
                std::sort(pick.begin(), pick.end());
            }
            for (int j : pick) push(j);
            A.rowptr[i + 1] = (int)A.col.size();
        }
    } else {
        std::fprintf(stderr, "unknown structure '%s'\n", st.c_str());
        std::exit(2);
    }
    return A;
}

static void fill_dense(float* X, size_t n, unsigned long long seed, bool intvals) {
    Rng r(seed);
    for (size_t i = 0; i < n; ++i)
        X[i] = intvals ? (float)((int)(r.next() % 7) - 3) : rand_val(r, false);
}

// =====================================================================================
// Reference and error bound
// =====================================================================================
// Reference in double. For any summation order (incl. FMA and SIMD reassociation) the fp32
// result of an n-term dot product satisfies |c - c_exact| <= gamma_n * sum|a_k b_k| with
// gamma_n = n u / (1 - n u), u = 2^-24 (Higham, Accuracy and Stability, Sec. 3.1). With
// n = K this bound holds for every kernel here (sparse rows have <= K terms; the dense
// kernels add exact zeros). Returned: max over checked elements of |error| / bound;
// <= 1 is correct, > 1 is a bug. bound == 0 (empty row / zero column) requires exact 0.
static double err_ratio_rows(const CSR& A, int N, const float* B, const float* C, const std::vector<int>& rows) {
    const double u = std::ldexp(1.0, -24), n = std::max(1, A.K);
    const double gamma = n * u / (1.0 - n * u);
    std::vector<double> s(N), ab(N);
    double worst = 0;
    for (int i : rows) {
        std::fill(s.begin(), s.end(), 0.0);
        std::fill(ab.begin(), ab.end(), 0.0);
        for (int p = A.rowptr[i]; p < A.rowptr[i + 1]; ++p) {
            const double a = A.val[p];
            const float* b = B + (size_t)A.col[p] * N;
            for (int j = 0; j < N; ++j) {
                s[j] += a * b[j];
                ab[j] += std::fabs(a * b[j]);
            }
        }
        for (int j = 0; j < N; ++j) {
            const double c = C[(size_t)i * N + j];
            if (std::isnan(c)) return INFINITY;
            const double err = std::fabs(c - s[j]), bnd = gamma * ab[j];
            const double q = bnd > 0 ? err / bnd : (err == 0 ? 0.0 : INFINITY);
            worst = std::max(worst, q);
        }
    }
    return worst;
}

static std::vector<int> sample_rows(int M, unsigned long long seed) {
    std::vector<int> rows;
    if (M <= 0) return rows;
    rows.push_back(0);
    rows.push_back(M - 1);
    Rng r(seed ^ 0xABCDEF);
    for (int i = 0; i < 6; ++i) rows.push_back(r.below(M));
    return rows;
}

// =====================================================================================
// Timing
// =====================================================================================
struct Timing {
    double med = 0, mn = 0, mx = 0;
    long reps = 1;
    int trials = 0;
};

// Warm-up call(s), choose a batch so that one timed trial lasts >= min_ms, then time
// 'trials' batches. Per-call time = batch time / reps. Calls over 1 s get 3 trials.
template <class F> static Timing time_it(F&& f, int trials, double min_ms) {
    Timing r;
    auto t0 = Clock::now();
    f();
    double one = secs_since(t0);
    if (one < min_ms * 1e-3) {  // second warm-up gives a steadier estimate for tiny calls
        t0 = Clock::now();
        f();
        one = std::max(secs_since(t0), 1e-9);
        r.reps = std::max(1L, (long)std::ceil(min_ms * 1e-3 / one));
    }
    if (one > 1.0) trials = std::min(trials, 3);
    std::vector<double> per;
    for (int t = 0; t < trials; ++t) {
        t0 = Clock::now();
        for (long k = 0; k < r.reps; ++k) f();
        per.push_back(secs_since(t0) / r.reps);
    }
    std::sort(per.begin(), per.end());
    const size_t n = per.size();
    r.med = n % 2 ? per[n / 2] : 0.5 * (per[n / 2 - 1] + per[n / 2]);
    r.mn = per.front();
    r.mx = per.back();
    r.trials = trials;
    return r;
}

// =====================================================================================
// CSV output
// =====================================================================================
static const char* kHeader =
    "tag,run,mode,kernel,structure,M,K,N,density,density_actual,nnz,threads,tile,sched,blk,reps,trials,"
    "t_med,t_min,t_max,gflops,gflops_deq,gbs,ws_bytes,err_ratio,pin_ok";

struct RowOut {
    std::string mode, kernel, structure = "-", sched = "-", blk = "-";
    int M = 0, K = 0, N = 0, threads = 1, tile = -1, pin_ok = -1;
    double density = 0, density_actual = 0, nnz = 0;
    double flops = 0, flops_deq = 0, bytes = 0, ws = 0, err = -1;
};

static void emit(const Opt& o, const RowOut& w, const Timing& t) {
    const double gf = w.flops > 0 ? w.flops / t.med * 1e-9 : 0;
    const double gd = w.flops_deq > 0 ? w.flops_deq / t.med * 1e-9 : 0;
    const double gb = w.bytes > 0 ? w.bytes / t.med * 1e-9 : 0;
    std::printf("%s,%d,%s,%s,%s,%d,%d,%d,%.6g,%.6g,%.0f,%d,%d,%s,%s,%ld,%d,%.6e,%.6e,%.6e,%.4f,%.4f,%.4f,%.0f,%.4g,%d\n",
                o.tag.c_str(), o.run, w.mode.c_str(), w.kernel.c_str(), w.structure.c_str(), w.M, w.K, w.N,
                w.density, w.density_actual, w.nnz, w.threads, w.tile, w.sched.c_str(), w.blk.c_str(), t.reps,
                t.trials, t.med, t.mn, t.mx, gf, gd, gb, w.ws, w.err, w.pin_ok);
    std::fflush(stdout);
}

static Sched parse_sched(const std::string& s) {
    if (s == "static") return Sched::Static;
    if (s == "dynamic") return Sched::Dynamic;
    return Sched::NnzBalanced;
}
static GemmBlocking parse_blk(const std::string& s) {
    GemmBlocking b;
    std::sscanf(s.c_str(), "%d:%d:%d", &b.mc, &b.kc, &b.nc);
    return b;
}

// =====================================================================================
// Modes
// =====================================================================================
static double calibrate_ghz() {  // dependent integer adds: 1 per cycle
    std::vector<double> g;
    for (int t = 0; t < 5; ++t) {
        unsigned long long x = 0;
        const long iters = 50000000;
        auto a = Clock::now();
        for (long i = 0; i < iters; ++i) {
#define DEP_ADD x += 1; asm volatile("" : "+r"(x));
            DEP_ADD DEP_ADD DEP_ADD DEP_ADD DEP_ADD DEP_ADD DEP_ADD DEP_ADD
#undef DEP_ADD
        }
        g.push_back(8.0 * iters / (secs_since(a) * 1e9));
        g_kernel_sink = g_kernel_sink + (double)x;
    }
    std::sort(g.begin(), g.end());
    return g[g.size() / 2];
}

static int mode_bench(const Opt& o) {
    const int M = o.M, K = o.K, N = o.N;
    float* B = falloc((size_t)K * N);
    float* C = falloc((size_t)M * N);
    fill_dense(B, (size_t)K * N, o.seed + 7, false);
    float* Bc = nullptr;  // column-major copy for csr_bcol
    float* Ad = nullptr;  // dense copy of A for dense kernels
    const double fl_dense = 2.0 * M * (double)K * N;
    for (const auto& st : o.structures)
        for (double d : o.dens) {
            CSR A = gen_csr(M, K, d, st, o.seed, false);
            CSC Acsc;
            bool have_dense = false, have_csc = false;
            const std::vector<int> rows = sample_rows(M, o.seed);
            for (const auto& kname : o.kernels) {
                const bool dense = kname.rfind("dense", 0) == 0;
                if (dense && !have_dense) {
                    if (!Ad) Ad = falloc((size_t)M * K);
                    csr_to_dense(A, Ad);
                    have_dense = true;
                }
                if (kname == "csc" && !have_csc) {
                    csr_to_csc(A, Acsc);
                    have_csc = true;
                }
                if (kname == "csr_bcol" && !Bc) {
                    Bc = falloc((size_t)K * N);
                    for (int k = 0; k < K; ++k)
                        for (int j = 0; j < N; ++j) Bc[(size_t)j * K + k] = B[(size_t)k * N + j];
                }
                // variants: (tile, sched, blk) lists apply only to the kernels that use them
                std::vector<int> tiles = kname == "csr" ? o.tiles : std::vector<int>{-1};
                std::vector<std::string> scheds = kname == "csr" ? o.scheds : std::vector<std::string>{"-"};
                std::vector<std::string> blks = kname == "dense_tiled" ? o.blks : std::vector<std::string>{"-"};
                for (int tile : tiles)
                    for (const auto& sc : scheds)
                        for (const auto& bk : blks)
                            for (int T : o.threads) {
                                RowOut w;
                                w.mode = "bench";
                                w.kernel = kname;
                                w.structure = st;
                                w.M = M;
                                w.K = K;
                                w.N = N;
                                w.threads = T;
                                w.tile = tile;
                                w.sched = sc;
                                w.blk = bk;
                                w.density = d;
                                w.nnz = (double)A.nnz();
                                w.density_actual = (double)A.nnz() / ((double)M * K);
                                w.flops_deq = fl_dense;
                                w.flops = dense ? fl_dense : 2.0 * (double)A.nnz() * N;
                                w.ws = (dense ? 4.0 * M * (double)K : (double)A.bytes()) + 4.0 * K * N + 4.0 * M * N;
                                w.bytes = w.ws;  // compulsory traffic -> "minimum GB/s"
                                std::function<void()> f;
                                if (kname == "dense_naive") f = [&] { gemm_naive(M, N, K, Ad, B, C, T); };
                                else if (kname == "dense_ikj") f = [&] { gemm_ikj(M, N, K, Ad, B, C, T); };
                                else if (kname == "dense_tiled") {
                                    const GemmBlocking g = parse_blk(bk);
                                    f = [&, g] { gemm_tiled(M, N, K, Ad, B, C, g, T); };
                                } else if (kname == "csr") {
                                    const Sched s = parse_sched(sc);
                                    f = [&, s, tile] { spmm_csr(A, N, B, C, tile, s, T); };
                                } else if (kname == "csr_bcol") f = [&] { spmm_csr_bcol(A, N, Bc, C, T); };
                                else if (kname == "csc") f = [&] { spmm_csc(Acsc, N, B, C, T); };
                                else {
                                    std::fprintf(stderr, "unknown kernel '%s'\n", kname.c_str());
                                    return 2;
                                }
                                std::fill(C, C + (size_t)M * N, NAN);  // every element must be written
                                pin_team(T);
                                const Timing tm = time_it(f, o.trials, o.min_ms);
                                w.pin_ok = verify_team(T);
                                w.err = err_ratio_rows(A, N, B, C, rows);
                                emit(o, w, tm);
                                if (!(w.err <= 1.0))
                                    std::fprintf(stderr, "CHECK FAILED: %s %s d=%g T=%d err_ratio=%g\n", kname.c_str(),
                                                 st.c_str(), d, T, w.err);
                            }
            }
        }
    if (Ad) ffree(Ad);
    if (Bc) ffree(Bc);
    ffree(B);
    ffree(C);
    return 0;
}

static int mode_convert(const Opt& o) {
    const int M = o.M, K = o.K;
    float* Ad = falloc((size_t)M * K);
    for (const auto& st : o.structures)
        for (double d : o.dens) {
            RowOut w;
            w.mode = "convert";
            w.structure = st;
            w.M = M;
            w.K = K;
            w.N = o.N;
            w.density = d;
            pin_team(1);
            CSR A;
            Timing tg = time_it([&] { A = gen_csr(M, K, d, st, o.seed, false); }, std::min(o.trials, 3), o.min_ms);
            w.nnz = (double)A.nnz();
            w.density_actual = w.nnz / ((double)M * K);
            w.ws = 4.0 * M * (double)K + (double)A.bytes();
            w.kernel = "gen_csr";
            w.threads = 1;
            w.pin_ok = verify_team(1);
            emit(o, w, tg);
            w.kernel = "csr_to_dense";
            w.bytes = 4.0 * M * (double)K + (double)A.bytes();
            Timing td = time_it([&] { csr_to_dense(A, Ad); }, o.trials, o.min_ms);
            emit(o, w, td);
            w.kernel = "csr_to_csc";
            w.bytes = 2.0 * (double)A.bytes();
            CSC Cc;
            Timing tc = time_it([&] { csr_to_csc(A, Cc); }, o.trials, o.min_ms);
            emit(o, w, tc);
            w.kernel = "dense_to_csr";
            w.bytes = 8.0 * M * (double)K + (double)A.bytes();  // two read passes + CSR write
            for (int T : o.threads) {
                CSR R;
                pin_team(T);
                Timing tt = time_it([&] { dense_to_csr(M, K, Ad, R, T); }, o.trials, o.min_ms);
                w.threads = T;
                w.pin_ok = verify_team(T);
                w.err = (R.rowptr == A.rowptr && R.col == A.col && R.val == A.val) ? 0.0 : INFINITY;
                emit(o, w, tt);
                if (w.err != 0) std::fprintf(stderr, "CHECK FAILED: dense_to_csr round trip\n");
            }
        }
    ffree(Ad);
    return 0;
}

static int mode_stream(const Opt& o) {
    int maxT = 1;
    for (int T : o.threads) maxT = std::max(maxT, T);
    const size_t nmax = o.kib_pt > 0 ? (size_t)(o.kib_pt * 256) * maxT : (size_t)(o.kib * 256);
    float* a = falloc(nmax);
    float* b = falloc(nmax);
    float* c = falloc(nmax);
#pragma omp parallel for num_threads(maxT) schedule(static)
    for (long long i = 0; i < (long long)nmax; ++i) {
        a[i] = 1.0f;
        b[i] = 2.0f;
        c[i] = 0.5f;
    }
    for (int T : o.threads) {
        const size_t n = o.kib_pt > 0 ? (size_t)(o.kib_pt * 256) * T : nmax;
        // cache-sized: repeat inside the parallel region until each thread moves >= 8 MB
        const int reps = o.kib_pt > 0 ? std::max(1, (int)std::ceil(8.0 * 1048576 / (o.kib_pt * 1024))) : 1;
        pin_team(T);
        RowOut w;
        w.mode = "stream";
        w.structure = o.kib_pt > 0 ? "per_thread" : "total";
        w.threads = T;
        w.ws = 4.0 * n;
        w.kernel = "read";
        w.bytes = 4.0 * n * reps;
        Timing tr = time_it([&] { g_kernel_sink = g_kernel_sink + stream_read(a, n, T, reps); }, o.trials, o.min_ms);
        w.pin_ok = verify_team(T);
        emit(o, w, tr);
        w.kernel = "triad";  // STREAM convention: 12 B/element (write-allocate not counted)
        w.bytes = 12.0 * n * reps;
        Timing tt = time_it([&] { stream_triad(a, b, c, 0.5f, n, T, reps); }, o.trials, o.min_ms);
        emit(o, w, tt);
    }
    ffree(a);
    ffree(b);
    ffree(c);
    return 0;
}

static int mode_peak(const Opt& o) {
    const long iters = 20000000;  // ~0.1 s per thread at 4 GHz (SIMD build)
    for (int T : o.threads) {
        pin_team(T);
        double fl = 0;
        Timing t = time_it(
            [&] {
                double tot = 0;
#pragma omp parallel num_threads(T) reduction(+ : tot)
                tot += peak_flops_kernel(iters, 1.0f + omp_get_thread_num());
                fl = tot;
            },
            o.trials, 1.0);
        RowOut w;
        w.mode = "peak";
        w.kernel = "fma_chains";
        w.threads = T;
        w.flops = fl;
        w.pin_ok = verify_team(T);
        emit(o, w, t);
    }
    return 0;
}

// =====================================================================================
// Correctness suite
// =====================================================================================
static int mode_test(const Opt& o) {
    int maxT = 1;
    for (int T : o.threads) maxT = std::max(maxT, T);
    long checks = 0, fails = 0;
    double worst_float = 0;
    auto fail = [&](const std::string& msg) {
        if (++fails <= 30) std::printf("FAIL: %s\n", msg.c_str());
    };
    std::printf("build: %s, micro-kernel %dx%d, threads tested 1,3,%d\n", kernel_build_name(), gemm_mr(), gemm_nr(),
                maxT);

    // ---- pinning
    {
        pin_team(maxT);
        ++checks;
        if (!verify_team(maxT)) fail("thread pinning: a thread is not on its assigned CPU");
        std::printf("pinning: %d threads ->", maxT);
        for (int t = 0; t < maxT; ++t) std::printf(" %d", cpu_for_thread(t));
        std::printf("\n");
    }

    // ---- shapes: fixed edge cases + random (odd sizes, non-multiples of 8 / MR / NR / tiles)
    struct Shape { int M, K, N; };
    std::vector<Shape> shapes = {{1, 1, 1}, {1, 7, 1}, {7, 1, 5}, {2, 3, 300}, {6, 16, 16}, {64, 64, 64},
                                 {65, 63, 33}, {97, 129, 257}, {300, 1, 17}, {13, 600, 9}, {200, 700, 70},
                                 {130, 40, 129}};
    Rng rs(o.seed + 99);
    if (o.quick) shapes.resize(8);
    for (int i = 0; i < (o.quick ? 4 : 18); ++i) shapes.push_back({1 + rs.below(160), 1 + rs.below(300), 1 + rs.below(140)});
    const std::vector<std::string> structs = {"uniform", "banded", "block", "powerlaw"};
    const std::vector<double> dens = o.quick ? std::vector<double>{0.0, 0.3, 1.0} : std::vector<double>{0.0, 0.03, 0.3, 1.0};
    const std::vector<int> tiles = {0, 8, 16, 32, 64, 128};
    const std::vector<std::string> scheds = {"static", "dynamic", "nnzbal"};
    std::vector<int> Ts = {1, 3, maxT};
    std::sort(Ts.begin(), Ts.end());
    Ts.erase(std::unique(Ts.begin(), Ts.end()), Ts.end());
    const int MR = gemm_mr(), NR = gemm_nr();
    const std::vector<GemmBlocking> blks = {{96, 256, 4096}, {MR, 3, NR}, {13, 5, 20}, {2 * MR, 100, 3 * NR}};

    long caseno = 0, realcases = 0;
    Rng rsel(o.seed + 5);  // picks the real-valued subset (independent of the loop indices)
    for (int pass = 0; pass < 2; ++pass) {  // pass 0: integer values, exact; pass 1: real values, bound
        for (const Shape& sh : shapes)
            for (const auto& st : structs)
                for (double d : dens) {
                    if (pass == 1 && (d == 0.0 || rsel.uni() >= 0.4)) {  // real-valued pass: ~40% subset
                        ++caseno;
                        continue;
                    }
                    ++caseno;
                    const bool iv = pass == 0;
                    if (!iv) ++realcases;
                    const int M = sh.M, K = sh.K, N = sh.N;
                    CSR A = gen_csr(M, K, d, st, o.seed + caseno, iv);
                    // --- structural validity of the generator output
                    ++checks;
                    bool valid = A.rowptr[0] == 0 && (size_t)A.rowptr[M] == A.nnz() && A.col.size() == A.nnz();
                    for (int i = 0; valid && i < M; ++i) {
                        valid = A.rowptr[i] <= A.rowptr[i + 1];
                        for (int p = A.rowptr[i]; valid && p < A.rowptr[i + 1]; ++p)
                            valid = A.col[p] >= 0 && A.col[p] < K && A.val[p] != 0.0f &&
                                    (p == A.rowptr[i] || A.col[p - 1] < A.col[p]);
                    }
                    char tagbuf[160];
                    std::snprintf(tagbuf, sizeof tagbuf, "%s M=%d K=%d N=%d d=%g %s", st.c_str(), M, K, N, d,
                                  iv ? "int" : "real");
                    const std::string tag = tagbuf;
                    if (!valid) {
                        fail("invalid CSR from generator: " + tag);
                        continue;
                    }
                    std::vector<float> Ad((size_t)M * K), B((size_t)K * N), Bc((size_t)K * N), C((size_t)M * N);
                    csr_to_dense(A, Ad.data());
                    fill_dense(B.data(), B.size(), o.seed + 1000 + caseno, iv);
                    for (int k = 0; k < K; ++k)
                        for (int j = 0; j < N; ++j) Bc[(size_t)j * K + k] = B[(size_t)k * N + j];
                    CSC Acsc;
                    csr_to_csc(A, Acsc);
                    // --- conversions
                    for (int T : {1, maxT}) {
                        CSR R;
                        dense_to_csr(M, K, Ad.data(), R, T);
                        ++checks;
                        if (!(R.rowptr == A.rowptr && R.col == A.col && R.val == A.val))
                            fail("dense_to_csr round trip, T=" + std::to_string(T) + ": " + tag);
                    }
                    {
                        ++checks;
                        bool ok = Acsc.colptr[0] == 0 && (size_t)Acsc.colptr[K] == A.nnz();
                        std::vector<float> D((size_t)M * K, 0.0f);
                        for (int k = 0; ok && k < K; ++k)
                            for (int p = Acsc.colptr[k]; p < Acsc.colptr[k + 1]; ++p) {
                                if (p > Acsc.colptr[k] && Acsc.row[p - 1] >= Acsc.row[p]) ok = false;
                                D[(size_t)Acsc.row[p] * K + k] = Acsc.val[p];
                            }
                        if (!ok || D != Ad) fail("csr_to_csc: " + tag);
                    }
                    // --- reference (all rows): exact in double for integer data
                    std::vector<int> allrows(M);
                    for (int i = 0; i < M; ++i) allrows[i] = i;
                    std::vector<double> ref((size_t)M * N, 0.0);
                    for (int i = 0; i < M; ++i)
                        for (int p = A.rowptr[i]; p < A.rowptr[i + 1]; ++p)
                            for (int j = 0; j < N; ++j)
                                ref[(size_t)i * N + j] += (double)A.val[p] * B[(size_t)A.col[p] * N + j];

                    struct Var { std::string name; std::function<void(int)> f; };
                    std::vector<Var> vars;
                    vars.push_back({"dense_naive", [&](int T) { gemm_naive(M, N, K, Ad.data(), B.data(), C.data(), T); }});
                    vars.push_back({"dense_ikj", [&](int T) { gemm_ikj(M, N, K, Ad.data(), B.data(), C.data(), T); }});
                    for (const auto& g : blks)
                        vars.push_back({"dense_tiled " + std::to_string(g.mc) + ":" + std::to_string(g.kc) + ":" +
                                            std::to_string(g.nc),
                                        [&, g](int T) { gemm_tiled(M, N, K, Ad.data(), B.data(), C.data(), g, T); }});
                    for (int tile : tiles)
                        for (const auto& sc : scheds) {
                            const Sched s = parse_sched(sc);
                            vars.push_back({"csr tile=" + std::to_string(tile) + " " + sc,
                                            [&, tile, s](int T) { spmm_csr(A, N, B.data(), C.data(), tile, s, T); }});
                        }
                    vars.push_back({"csr_bcol", [&](int T) { spmm_csr_bcol(A, N, Bc.data(), C.data(), T); }});
                    vars.push_back({"csc", [&](int T) { spmm_csc(Acsc, N, B.data(), C.data(), T); }});

                    for (const auto& v : vars)
                        for (int T : Ts) {
                            std::fill(C.begin(), C.end(), NAN);
                            v.f(T);
                            ++checks;
                            if (iv) {
                                for (size_t e = 0; e < C.size(); ++e)
                                    if ((double)C[e] != ref[e]) {
                                        char b2[200];
                                        std::snprintf(b2, sizeof b2, " T=%d elem (%zu,%zu) got %g want %g", T,
                                                      e / N, e % N, C[e], ref[e]);
                                        fail(v.name + " " + tag + b2);
                                        break;
                                    }
                            } else {
                                const double q = err_ratio_rows(A, N, B.data(), C.data(), allrows);
                                worst_float = std::max(worst_float, q);
                                if (!(q <= 1.0)) fail(v.name + " " + tag + " T=" + std::to_string(T) +
                                                      " err/bound=" + std::to_string(q));
                            }
                        }
                }
    }

    // ---- generator density sanity (large matrix): actual density within 10% of target
    for (const std::string st : {"uniform", "banded", "block", "powerlaw", "powerlaw_sorted"}) {
        const double d = 0.05;
        CSR A = gen_csr(2048, 2048, d, st, o.seed, false);
        const double act = (double)A.nnz() / (2048.0 * 2048.0);
        ++checks;
        std::printf("density check %-15s target %.3f actual %.4f\n", st.c_str(), d, act);
        if (std::fabs(act - d) > 0.1 * d) fail("generator density off: " + st);
    }

    std::printf("real-valued cases: %ld, max error / fp32 bound: %.3g (must be <= 1)\n", realcases, worst_float);
    if (realcases == 0) fail("no real-valued cases were run");
    if (fails) {
        std::printf("TESTS FAILED: %ld of %ld checks\n", fails, checks);
        return 1;
    }
    std::printf("ALL TESTS PASSED (%ld checks)\n", checks);
    return 0;
}

// =====================================================================================
int main(int argc, char** argv) {
    Opt o;
    std::string thr = "", dens = "", kern = "", str = "", tile = "", sched = "", blk = "";
    for (int i = 1; i < argc; ++i) {
        std::string k = argv[i];
        auto val = [&]() -> std::string {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "missing value for %s\n", k.c_str());
                std::exit(2);
            }
            return argv[++i];
        };
        if (k == "--mode") o.mode = val();
        else if (k == "--tag") o.tag = val();
        else if (k == "--run") o.run = std::stoi(val());
        else if (k == "--header") o.header = true;
        else if (k == "--quick") o.quick = true;
        else if (k == "--threads") thr = val();
        else if (k == "--placement") o.placement = val();
        else if (k == "--kernels") kern = val();
        else if (k == "--structure") str = val();
        else if (k == "--density") dens = val();
        else if (k == "--tile") tile = val();
        else if (k == "--sched") sched = val();
        else if (k == "--blk") blk = val();
        else if (k == "--M") o.M = std::stoi(val());
        else if (k == "--K") o.K = std::stoi(val());
        else if (k == "--N") o.N = std::stoi(val());
        else if (k == "--trials") o.trials = std::stoi(val());
        else if (k == "--min-ms") o.min_ms = std::stod(val());
        else if (k == "--kib") o.kib = std::stod(val());
        else if (k == "--kib-per-thread") o.kib_pt = std::stod(val());
        else if (k == "--seed") o.seed = std::stoull(val());
        else {
            std::fprintf(stderr, "unknown option %s (see the header of src/bench.cpp)\n", k.c_str());
            return 2;
        }
    }
    if (!thr.empty()) o.threads = parse_list<int>(thr);
    if (!dens.empty()) o.dens = parse_list<double>(dens);
    if (!kern.empty()) o.kernels = parse_list<std::string>(kern);
    if (!str.empty()) o.structures = parse_list<std::string>(str);
    if (!tile.empty()) o.tiles = parse_list<int>(tile);
    if (!sched.empty()) o.scheds = parse_list<std::string>(sched);
    if (!blk.empty()) o.blks = parse_list<std::string>(blk);

    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    init_topology(o.placement);

    if (o.mode == "calib") {
        pin_team(1);
        std::printf("%.4f\n", calibrate_ghz());
        return 0;
    }
    if (o.mode == "topo") {
        std::printf("build %s; %zu physical cores; placement %s\n", kernel_build_name(), g_cores.size(),
                    o.placement.c_str());
        for (size_t c = 0; c < g_cores.size(); ++c)
            std::printf("core %2zu: logical %2d (+SMT %2d), L3 domain %d\n", c, g_cores[c].primary, g_cores[c].sibling,
                        g_cores[c].l3);
        std::printf("thread -> logical CPU:");
        for (size_t t = 0; t < 2 * g_cores.size(); ++t) std::printf(" %d", cpu_for_thread((int)t));
        std::printf("\n");
        return 0;
    }
    if (o.mode == "test") {
        if (thr.empty()) o.threads = {(int)g_cores.size()};
        return mode_test(o);
    }
    if (o.header) std::printf("%s\n", kHeader);
    if (o.mode == "bench") return mode_bench(o);
    if (o.mode == "convert") return mode_convert(o);
    if (o.mode == "stream") return mode_stream(o);
    if (o.mode == "peak") return mode_peak(o);
    std::fprintf(stderr, "unknown mode %s\n", o.mode.c_str());
    return 2;
}
