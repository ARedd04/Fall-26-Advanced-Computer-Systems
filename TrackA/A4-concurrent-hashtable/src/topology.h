// topology.h - CPU topology from GetLogicalProcessorInformationEx and thread placement
// (Windows only; the benchmark is Windows-only, the stress test is portable).
//
// Physical cores come from RelationProcessorCore (SMT siblings = the logical processors
// in one core's mask, NOT assumed to be adjacent numbers); CCXs come from the L3
// RelationCache entries (one L3 per CCX on Zen+). NUMA nodes are recorded too. The die
// of a CCX is not exposed by Windows in UMA mode; we assume CCX i is on die i/2
// (2 CCX per die on the Threadripper 2920X) and say so in the output.
//
// Placements (thread i -> logical processor):
//   compact  physical cores in CCX order, first SMT thread of each core; only after every
//            core has one thread do the SMT siblings get used (threads > cores = SMT)
//   spread   round-robin over CCXs with dies alternating (CCX 0,2,1,3,...) so consecutive
//            threads sit on different dies/CCXs
//   smtpack  both SMT siblings of a core before the next core (compact order)
#pragma once
#include <string>
#include <vector>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace ht {

struct Topology {
    std::vector<std::vector<int>> core_lps;  // per physical core: its logical processors
    std::vector<int> core_ccx;               // per core: L3 (CCX) index
    std::vector<int> core_numa;              // per core: NUMA node
    int nccx = 0, nnuma = 0, nlp = 0;

    static Topology detect() {
        Topology t;
        DWORD len = 0;
        GetLogicalProcessorInformationEx(RelationAll, nullptr, &len);
        std::vector<char> buf(len);
        auto* base = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data());
        if (!GetLogicalProcessorInformationEx(RelationAll, base, &len)) return t;
        std::vector<KAFFINITY> l3, numa;
        for (DWORD off = 0; off < len;) {
            auto* e = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data() + off);
            if (e->Relationship == RelationProcessorCore) {
                std::vector<int> lps;
                KAFFINITY m = e->Processor.GroupMask[0].Mask;  // single processor group (<= 64 LPs)
                for (int i = 0; i < 64; ++i)
                    if (m & (KAFFINITY(1) << i)) lps.push_back(i);
                t.core_lps.push_back(lps);
            } else if (e->Relationship == RelationCache && e->Cache.Level == 3) {
                l3.push_back(e->Cache.GroupMask.Mask);
            } else if (e->Relationship == RelationNumaNode) {
                numa.push_back(e->NumaNode.GroupMask.Mask);
            }
            off += e->Size;
        }
        t.nccx = int(l3.size());
        t.nnuma = int(numa.size());
        for (auto& lps : t.core_lps) {
            KAFFINITY bit = KAFFINITY(1) << lps[0];
            int c = 0, n = 0;
            for (size_t i = 0; i < l3.size(); ++i)
                if (l3[i] & bit) c = int(i);
            for (size_t i = 0; i < numa.size(); ++i)
                if (numa[i] & bit) n = int(i);
            t.core_ccx.push_back(c);
            t.core_numa.push_back(n);
            t.nlp += int(lps.size());
        }
        return t;
    }

    int ncores() const { return int(core_lps.size()); }

    // Cores ordered by (ccx, first LP).
    std::vector<int> compact_cores() const {
        std::vector<int> idx;
        for (int c = 0; c < nccx || (nccx == 0 && c == 0); ++c)
            for (int i = 0; i < ncores(); ++i)
                if (core_ccx[i] == c || nccx == 0) idx.push_back(i);
        return idx;
    }

    // Returns one logical processor per thread, or empty if the placement can't fit.
    std::vector<int> place(int threads, const std::string& policy) const {
        std::vector<int> out;
        std::vector<int> cc = compact_cores();
        if (policy == "smtpack") {
            for (int c : cc)
                for (int lp : core_lps[c]) out.push_back(lp);
        } else if (policy == "spread") {
            // CCX visiting order alternates dies: 0,2,1,3 (die = ccx/2 assumed)
            std::vector<int> order;
            for (int d = 0; d < 2; ++d)
                for (int c = d; c < nccx; c += 2) order.push_back(c);
            if (order.empty()) order.push_back(0);
            std::vector<std::vector<int>> per(nccx ? nccx : 1);
            for (int c : cc) per[nccx ? core_ccx[c] : 0].push_back(c);
            for (int smt = 0; smt < 2; ++smt)
                for (size_t k = 0;; ++k) {
                    bool any = false;
                    for (int x : order)
                        if (k < per[x].size()) {
                            any = true;
                            const auto& lps = core_lps[per[x][k]];
                            if (smt < (int)lps.size()) out.push_back(lps[smt]);
                        }
                    if (!any) break;
                }
        } else {  // compact
            for (int smt = 0; smt < 2; ++smt)
                for (int c : cc)
                    if (smt < (int)core_lps[c].size()) out.push_back(core_lps[c][smt]);
        }
        if ((int)out.size() < threads) return {};
        out.resize(threads);
        return out;
    }

    int core_of_lp(int lp) const {
        for (int i = 0; i < ncores(); ++i)
            for (int x : core_lps[i])
                if (x == lp) return i;
        return -1;
    }

    std::string describe() const {
        std::string s = "logical processors: " + std::to_string(nlp) + ", physical cores: " + std::to_string(ncores()) +
                        ", L3 domains (CCX): " + std::to_string(nccx) + ", NUMA nodes: " + std::to_string(nnuma) + "\n";
        s += "die of a CCX assumed = ccx/2 (not exposed by Windows in UMA mode)\n";
        s += "core,ccx,die_assumed,numa,logical_processors\n";
        for (int i = 0; i < ncores(); ++i) {
            s += std::to_string(i) + "," + std::to_string(core_ccx[i]) + "," + std::to_string(core_ccx[i] / 2) + "," +
                 std::to_string(core_numa[i]) + ",";
            for (size_t k = 0; k < core_lps[i].size(); ++k) s += (k ? " " : "") + std::to_string(core_lps[i][k]);
            s += "\n";
        }
        return s;
    }
};

inline bool pin_this_thread(int lp) {
    return SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR(1) << lp) != 0;
}

}  // namespace ht
