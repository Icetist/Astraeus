#include "mem.h"

#include <windows.h>

#include <algorithm>
#include <atomic>

namespace mem {

namespace {

constexpr uint64_t kMb = 1024 * 1024, kGb = 1024 * kMb;
constexpr uint64_t kSmallUnder = 3 * kGb, kTightUnder = 6 * kGb; // installed memory, as windows reports it: a little less than what's on the box
constexpr uint64_t kLowAvail = 150 * kMb, kLowPercent = 8; // free physical memory under the larger of the two is low
constexpr uint64_t kLowCommit = 300 * kMb; // and so is this little left to commit: allocations fail next
constexpr uint64_t kCalmTimes = 2; // over the limits by this much before it counts as fine again: no flapping around them
constexpr ULONGLONG kCalmMs = 60000; // and for this long

bool Read(MEMORYSTATUSEX& m) {
    m = {};
    m.dwLength = sizeof(m);
    return GlobalMemoryStatusEx(&m) && m.ullTotalPhys > 0;
}

Level Installed() {
    MEMORYSTATUSEX m;
    if (!Read(m)) return Roomy; // unknown: nothing is cut back on a guess
    return m.ullTotalPhys < kSmallUnder ? Small : m.ullTotalPhys < kTightUnder ? Tight : Roomy;
}

struct State {
    const Level base = Installed();
    std::atomic<Level> now{base};
};

State& S() {
    static State s; // made on first use, from whichever thread asks first
    return s;
}

bool Short(const MEMORYSTATUSEX& m, uint64_t times) { // under that many times the limits
    uint64_t phys = (std::max)(kLowAvail, m.ullTotalPhys * kLowPercent / 100);
    return m.ullAvailPhys < phys * times || m.ullAvailPageFile < kLowCommit * times;
}

bool Signalled() { // windows' own word for it
    static const HANDLE note = CreateMemoryResourceNotification(LowMemoryResourceNotification); // asked, never waited on: it stays signalled as long as memory is low
    BOOL low = FALSE;
    return note && QueryMemoryResourceNotification(note, &low) && low;
}

}

Level Now() { return S().now.load(std::memory_order_relaxed); }

uint64_t Avail() {
    MEMORYSTATUSEX m;
    return Read(m) ? m.ullAvailPhys : 0;
}

bool Look() {
    static bool low = false; // apart from the level: a small pc is always at Small, and still has to hear it's running out
    static ULONGLONG calmAt = 0; // since when it's been fine again, 0: it isn't
    MEMORYSTATUSEX m;
    if (!Read(m)) return false;
    bool signalled = Signalled();
    if (signalled || Short(m, 1)) {
        calmAt = 0;
        if (low) return false;
        low = true;
        S().now.store(Small, std::memory_order_relaxed);
        return true;
    }
    if (!low) return false;
    if (Short(m, kCalmTimes)) {
        calmAt = 0;
        return false;
    }
    ULONGLONG now = GetTickCount64();
    if (!calmAt) calmAt = now;
    if (now - calmAt < kCalmMs) return false;
    low = false;
    calmAt = 0;
    S().now.store(S().base, std::memory_order_relaxed);
    return false;
}

}
