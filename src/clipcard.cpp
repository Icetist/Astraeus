#include "clipcard.h"

#include <winternl.h>
#include <d3dkmthk.h>

#include <algorithm>

namespace sys::clip {

namespace {
constexpr NTSTATUS kNotSupported = (NTSTATUS)0xC00000BBL; // the card has no 3d engine it names, or this process can't be asked about

LONGLONG Qpc() {
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return c.QuadPart;
}
}

long CardLoad::Open(LUID card) {
    Close();
    D3DKMT_OPENADAPTERFROMLUID open{};
    open.AdapterLuid = card;
    if (const NTSTATUS st = D3DKMTOpenAdapterFromLuid(&open)) return st;
    adapter = open.hAdapter, id = card;
    D3DKMT_QUERYSTATISTICS q{};
    q.Type = D3DKMT_QUERYSTATISTICS_ADAPTER, q.AdapterLuid = card;
    if (const NTSTATUS st = D3DKMTQueryStatistics(&q)) return Close(), st;
    for (ULONG i = 0; i < q.QueryResult.AdapterInformation.NodeCount; ++i) {
        D3DKMT_NODEMETADATA md{};
        md.NodeOrdinalAndAdapterIndex = i; // the card's first adapter, in the high word
        D3DKMT_QUERYADAPTERINFO qi{};
        qi.hAdapter = adapter, qi.Type = KMTQAITYPE_NODEMETADATA, qi.pPrivateDriverData = &md, qi.PrivateDriverDataSize = sizeof(md);
        if (!D3DKMTQueryAdapterInfo(&qi) && md.NodeData.EngineType == DXGK_ENGINE_TYPE_3D) nodes.push_back(i);
    }
    self = OpenProcess(PROCESS_QUERY_INFORMATION, FALSE, GetCurrentProcessId()); // the statistics refuse the pseudo handle and a limited one
    if (nodes.empty() || !self) return Close(), kNotSupported;
    allAt.assign(nodes.size(), 0), oursAt.assign(nodes.size(), 0);
    Share first;
    Look(first); // only where the next look counts from
    return 0;
}

bool CardLoad::Look(Share& s) {
    if (!adapter) return false;
    const LONGLONG now = Qpc();
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    const double span = lookedAt ? (double)(now - lookedAt) * 1e7 / (double)freq.QuadPart : 0; // 100 ns
    const bool counting = lookedAt != 0;
    lookedAt = now;
    s = {};
    bool read = false;
    for (size_t k = 0; k < nodes.size(); ++k) {
        D3DKMT_QUERYSTATISTICS all{};
        all.Type = D3DKMT_QUERYSTATISTICS_NODE, all.AdapterLuid = id, all.QueryNode.NodeId = nodes[k];
        D3DKMT_QUERYSTATISTICS ours{};
        ours.Type = D3DKMT_QUERYSTATISTICS_PROCESS_NODE, ours.AdapterLuid = id, ours.hProcess = self, ours.QueryProcessNode.NodeId = nodes[k];
        if (D3DKMTQueryStatistics(&all) || D3DKMTQueryStatistics(&ours)) continue;
        const LONGLONG a = all.QueryResult.NodeInformation.GlobalInformation.RunningTime.QuadPart;
        const LONGLONG o = ours.QueryResult.ProcessNodeInformation.RunningTime.QuadPart;
        if (counting && span > 0 && allAt[k] && a >= allAt[k] && o >= oursAt[k]) { // a driver that started over counts from nothing again
            s.busy = (std::max)(s.busy, (std::min)(1.0, (double)(a - allAt[k]) / span));
            s.ours = (std::max)(s.ours, (std::min)(1.0, (double)(o - oursAt[k]) / span));
            read = true;
        }
        allAt[k] = a, oursAt[k] = o;
    }
    return read;
}

void CardLoad::Close() {
    if (adapter) {
        D3DKMT_CLOSEADAPTER c{};
        c.hAdapter = adapter;
        D3DKMTCloseAdapter(&c);
    }
    if (self) CloseHandle(self);
    adapter = 0, self = nullptr, lookedAt = 0;
    nodes.clear(), allAt.clear(), oursAt.clear();
}

}
