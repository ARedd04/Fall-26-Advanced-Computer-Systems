// winpthreads_rwlock_repro.cpp - minimal reproduction of a hang found by stress.exe.
//
// MinGW-w64 (MSYS2 UCRT64, g++ 13.1, posix thread model) implements std::shared_mutex
// with a winpthreads pthread_rwlock_t that is statically initialized and allocated
// LAZILY on first use. When several threads use a fresh std::shared_mutex for the
// first time at the same moment (after a start barrier), the process often hangs
// forever with every thread blocked.
// Warming each lock once on a single thread before the threads start avoids it, and
// hashtable.h does exactly that in the lock wrappers' constructors.
//
//   g++ -std=c++17 -O2 -static tools/winpthreads_rwlock_repro.cpp -o bin/rwlock_repro.exe
//   bin\rwlock_repro.exe 8 16 0     # threads, locks, prewarm=0 -> usually prints HANG
//   bin\rwlock_repro.exe 8 16 1     # prewarm=1              -> prints ok
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <vector>

struct alignas(64) S {
    std::shared_mutex m;
    long long x = 0;
};
std::atomic<long long> done{0};
std::atomic<int> go{0};

int main(int argc, char** argv) {
    int T = argc > 1 ? std::atoi(argv[1]) : 8;        // threads
    int NL = argc > 2 ? std::atoi(argv[2]) : 16;      // locks
    int prewarm = argc > 3 ? std::atoi(argv[3]) : 0;  // 1 = use every lock once single-threaded
    for (int rep = 0; rep < 20; ++rep) {
        S* s = new S[NL];
        done = 0;
        go = 0;
        if (prewarm)
            for (int i = 0; i < NL; ++i) {
                s[i].m.lock(); s[i].m.unlock();
                s[i].m.lock_shared(); s[i].m.unlock_shared();
            }
        std::vector<std::thread> th;
        for (int t = 0; t < T; ++t)
            th.emplace_back([t, s, NL] {
                unsigned r = t * 7 + 1;
                while (!go) {
                }
                for (int i = 0; i < 20000; ++i) {
                    r = r * 1103515245 + 12345;
                    S& l = s[(r >> 20) % NL];
                    if ((r >> 16) % 100 < 15) {
                        l.m.lock_shared(); volatile long long y = l.x; (void)y; l.m.unlock_shared();
                    } else {
                        l.m.lock(); ++l.x; l.m.unlock();
                    }
                }
                done++;
            });
        go = 1;  // all threads hit their fresh locks at the same moment
        auto t0 = std::chrono::steady_clock::now();
        while (done < T) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(10)) {
                std::printf("HANG in repetition %d: %lld of %d threads finished\n", rep, done.load(), T);
                std::fflush(stdout);
                std::_Exit(3);
            }
        }
        for (auto& t : th) t.join();
        delete[] s;
    }
    std::printf("ok (20 repetitions, no hang)\n");
    return 0;
}
