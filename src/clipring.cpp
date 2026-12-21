#include "clipring.h"

#include "mem.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <utility>

namespace sys::clip {

namespace {

constexpr uint64_t kBlock = 1ull << 20; // what's filled, written and read at a time: whole sectors on any disk
constexpr size_t kBudget[] = {96, 48, 24}; // blocks a recording may keep in memory, by mem::Level
constexpr uint64_t kFreeShare = 10; // and never more than one in so many of the free ones
constexpr size_t kWaitMax = 8, kWaitSmall = 4; // blocks waiting for a busy disk; a small pc can spare fewer
constexpr size_t kSpares = 2; // empty blocks kept to be used again
constexpr int kOverSecs = 3; // kept beyond the longest clip: a keyframe's second, and two more so a whole group always covers it
constexpr uint64_t kRoomPercent = 125; // of the average rate: a busy scene runs over it
constexpr double kLeastSecs = 15; // less than this isn't worth filling a full disk for
constexpr uint64_t kDiskSpare = 2ull << 30; // always left free
constexpr uint64_t kDiskShare = 2; // and of the rest, one part in so many: a save in progress holds on to what it reads while new keeps coming
constexpr int kSlotsTimes = 2; // so the file may grow to this many times what's kept
constexpr size_t kFatBlocks = 4095; // fat32 has no files of 4 gb

size_t BlocksFor(uint64_t rate, int secs) { return (size_t)((rate * (uint64_t)((std::max)(secs, 1) + kOverSecs) + kBlock - 1) / kBlock) + 1; } // one more, for the one being filled

uint64_t WithRoom(uint64_t perSec) { return (std::max)(perSec * kRoomPercent / 100, (uint64_t)1); }

size_t Budget() { return (std::min)(kBudget[mem::Now()], (size_t)(mem::Avail() / kFreeShare / kBlock)); }

}

Ring::Page::~Page() {
    if (p) VirtualFree(p, 0, MEM_RELEASE);
}

std::shared_ptr<Ring::Page> Ring::Page::Make() {
    auto page = std::make_shared<Page>();
    page->p = static_cast<BYTE*>(VirtualAlloc(nullptr, (SIZE_T)kBlock, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)); // on a page's edge, as the disk wants it
    return page->p ? page : nullptr;
}

Ring::~Ring() {
    {
        std::lock_guard<std::mutex> lock(mu);
        quit = true;
    }
    due.notify_all();
    if (writer.joinable()) {
        CancelSynchronousIo(writer.native_handle()); // nobody will read what it's writing
        writer.join();
    }
    if (reader != INVALID_HANDLE_VALUE) CloseHandle(reader);
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file); // gone with the handle: nothing is left behind, even after a crash
}

bool Ring::FitsMemory(uint64_t perSec, int secs) { return BlocksFor(WithRoom(perSec), secs) <= Budget(); }

double Ring::SecondsIn(size_t blocks) const { return blocks ? (double)((blocks - 1) * kBlock) / (double)rate - kOverSecs : 0; }

double Ring::Seconds() const {
    std::lock_guard<std::mutex> lock(mu);
    return (std::clamp)(SecondsIn(cap), 0.0, (double)asked);
}

uint64_t Ring::Used() const {
    const uint64_t oldest = keptFrom, end = written;
    return end > oldest ? end - oldest : 0;
}

bool Ring::Open(uint64_t perSec, int secs, std::wstring& why) {
    rate = WithRoom(perSec), asked = secs;
    waitMax = mem::Now() >= mem::Small ? kWaitSmall : kWaitMax;
    const size_t need = BlocksFor(rate, secs), budget = Budget();
    if (need <= budget) {
        cap = budget;
        return true;
    }
    size_t room = need;
    if (!OpenFile(room, why)) return false;
    cap = room, disk = true;
    writer = std::thread([this] { Work(false); });
    return true;
}

bool Ring::OpenFile(size_t& blocks, std::wstring& why) { // blocks: what's wanted, then what there's room for
    why = L"There's no room on the disk to keep a recording";
    wchar_t dir[MAX_PATH + 1] = {}, root[MAX_PATH + 1] = {}, kind[16] = {};
    const DWORD len = GetTempPathW(MAX_PATH, dir);
    if (!len || len > MAX_PATH) return false;
    ULARGE_INTEGER avail = {};
    const bool known = GetDiskFreeSpaceExW(dir, &avail, nullptr, nullptr) != FALSE;
    if (known) blocks = (std::min)(blocks, avail.QuadPart > kDiskSpare ? (size_t)((avail.QuadPart - kDiskSpare) / kDiskShare / kBlock) : 0); // never fills the disk: a shorter stretch is kept instead
    size_t most = blocks * kSlotsTimes;
    if (GetVolumePathNameW(dir, root, MAX_PATH) && GetVolumeInformationW(root, nullptr, 0, nullptr, nullptr, nullptr, kind, (DWORD)std::size(kind)) && !_wcsnicmp(kind, L"FAT", 3)) most = (std::min)(most, kFatBlocks), fat = true;
    blocks = (std::min)(blocks, most);
    constexpr double kRounding = 0.5; // half a second
    if (SecondsIn(blocks) + kRounding < (std::min)(kLeastSecs, (double)asked)) {
        const std::wstring drive = dir[1] == L':' ? std::wstring(dir, 2) : std::wstring(L"the disk");
        if (known) why = L"Only " + std::to_wstring(avail.QuadPart >> 20) + L" MB free on " + drive + L", too little to keep a clip this long";
        return false;
    }
    wchar_t name[MAX_PATH + 64] = {};
    static std::atomic<uint32_t> opened{0}; // two recordings may go to the disk in the same moment
    swprintf_s(name, L"%sastraeus-replay-%lu-%llu-%u.bin", dir, GetCurrentProcessId(), (unsigned long long)GetTickCount64(), ++opened);
    const DWORD share = FILE_SHARE_READ | FILE_SHARE_DELETE, attributes = FILE_ATTRIBUTE_HIDDEN | FILE_FLAG_DELETE_ON_CLOSE;
    DWORD plain = FILE_FLAG_NO_BUFFERING; // straight to the disk: windows' cache would only hold a second copy
    file = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, share, nullptr, CREATE_ALWAYS, attributes | plain, nullptr);
    if (file == INVALID_HANDLE_VALUE) plain = 0, file = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, share, nullptr, CREATE_ALWAYS, attributes, nullptr); // not every disk driver does that
    if (file == INVALID_HANDLE_VALUE) return false;
    reader = ReOpenFile(file, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, plain); // if it can't, reads share the first
    alignas(8) FILE_IO_PRIORITY_HINT_INFO hint{IoPriorityHintLow}; // the game's own loading goes first
    SetFileInformationByHandle(file, FileIoPriorityHintInfo, &hint, sizeof(hint));
    slotsMax = (int)most;
    folder = dir;
    why.clear();
    return true;
}

void Ring::Recycle(Block& b) { // nobody reads it any more
    if (b.slot >= 0) freeSlots.push_back(b.slot);
    b.slot = -1;
    if (b.page && b.page.use_count() == 1 && spare.size() < kSpares) spare.push_back(std::move(b.page));
    b.page.reset();
}

void Ring::Sweep() { // blocks a save or the disk has let go of since
    std::erase_if(old, [this](const std::shared_ptr<Block>& b) {
        if (b.use_count() > 1) return false;
        std::atomic_thread_fence(std::memory_order_acquire); // what its last reader did is done
        Recycle(*b);
        return true;
    });
}

void Ring::DropFront() {
    std::shared_ptr<Block> b = std::move(window.front());
    window.pop_front();
    keptFrom = ++first * kBlock;
    if (b.use_count() == 1) Recycle(*b);
    else old.push_back(std::move(b));
}

bool Ring::AddBlock() {
    Sweep();
    if (disk && waiting.size() >= waitMax) return false; // the disk is that far behind: memory isn't filled up for it
    auto b = std::make_shared<Block>();
    if (spare.empty()) b->page = Page::Make();
    else b->page = std::move(spare.back()), spare.pop_back();
    if (!b->page) return false;
    b->index = first + window.size();
    window.push_back(std::move(b));
    while (window.size() > cap) DropFront();
    return true;
}

bool Ring::Put(const void* p, size_t n, uint64_t& at) {
    bool full = false;
    {
        std::lock_guard<std::mutex> lock(mu);
        const uint64_t begin = written, end = begin + n;
        if (n > (cap - 1) * kBlock) return false;
        while ((first + window.size()) * kBlock < end)
            if (!AddBlock()) return false;
        const BYTE* next = static_cast<const BYTE*>(p);
        for (uint64_t pos = begin; pos < end;) {
            const uint64_t off = pos % kBlock, part = (std::min)(end - pos, kBlock - off);
            std::memcpy(window[(size_t)(pos / kBlock - first)]->page->p + off, next, (size_t)part);
            pos += part, next += part;
        }
        written = end, at = begin;
        for (uint64_t i = begin / kBlock; disk && i < end / kBlock; ++i) waiting.push_back(window[(size_t)(i - first)]), full = true;
    }
    if (full) due.notify_one();
    return true;
}

void Ring::Forget(uint64_t before) {
    std::lock_guard<std::mutex> lock(mu);
    while (!window.empty() && first < before / kBlock) DropFront();
}

void Ring::Spill() {
    std::lock_guard<std::mutex> lock(mu);
    if (disk) return;
    spare.clear();
    if (stuck) { // the disk had no room before: at least there's less of it in memory
        cap = (std::min)(cap, kBudget[mem::Small]);
        while (window.size() > cap) DropFront();
        return;
    }
    if (writer.joinable()) return;
    waitMax = kWaitSmall, squeezed = true;
    ToDisk();
}

void Ring::Fit(uint64_t perSec, int secs) {
    {
        std::lock_guard<std::mutex> lock(mu);
        rate = WithRoom(perSec), asked = secs;
        const size_t need = BlocksFor(rate, secs), budget = Budget();
        if (need <= cap || stuck) return; // never less: a smaller stretch is let go of as it ages
        if (disk) refit = true;
        else if (need <= budget) cap = budget;
        else ToDisk();
    }
    due.notify_one();
}

void Ring::ToDisk() {
    try {
        writer = std::thread([this] { Work(true); });
    } catch (...) { // not even a thread to be had: it stays as it is
        return;
    }
    disk = true;
}

int Ring::TakeSlot() {
    if (!freeSlots.empty()) {
        const int slot = freeSlots.front();
        freeSlots.pop_front();
        return slot;
    }
    return slots < slotsMax ? slots++ : -1;
}

void Ring::Work(bool open) { // the disk's thread: everything else only ever touches memory
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    std::unique_lock<std::mutex> lock(mu);
    if (open) {
        size_t room = BlocksFor(rate, asked);
        lock.unlock();
        std::wstring why;
        const bool opened = OpenFile(room, why);
        lock.lock();
        const bool ok = opened && (squeezed || room > cap); // a disk that holds less than memory does is no help, unless memory is what ran out
        if (!ok) { // no disk either: it stays in memory, only less of it
            disk = false, stuck = true;
            waiting.clear();
        }
        if (ok) cap = room;
        else if (squeezed) cap = (std::min)(cap, kBudget[mem::Small]);
        while (window.size() > cap) DropFront();
        if (!ok) return;
    }
    for (;;) {
        due.wait(lock, [this] { return quit || refit || !waiting.empty(); });
        if (quit) return;
        if (refit) {
            refit = false;
            Grow(lock);
            continue;
        }
        const std::shared_ptr<Block> b = waiting.front(); // stays in the line till it's done: it takes its memory until then
        const std::shared_ptr<Page> page = b->page;
        const bool hurry = waiting.size() * 2 >= waitMax;
        const int slot = TakeSlot();
        lock.unlock();
        const bool ok = slot >= 0 && WriteSlot(slot, page->p, hurry);
        lock.lock();
        waiting.pop_front();
        if (ok) {
            b->slot = slot, failures = 0;
        } else {
            if (slot >= 0) freeSlots.push_back(slot);
            b->lost = true, ++failures;
            lostTo = (b->index + 1) * kBlock;
        }
        b->page.reset();
        if (page.use_count() == 1 && spare.size() < kSpares) spare.push_back(page); // a save may be reading it just now
    }
}

void Ring::Grow(std::unique_lock<std::mutex>& lock) { // the writer's thread: as much more as the disk has to spare
    const size_t need = BlocksFor(rate, asked);
    const uint64_t ours = (uint64_t)slots * kBlock;
    lock.unlock();
    ULARGE_INTEGER avail = {};
    const bool known = GetDiskFreeSpaceExW(folder.c_str(), &avail, nullptr, nullptr) != FALSE;
    lock.lock();
    const uint64_t room = avail.QuadPart + ours; // what the file has by now is there to be used again
    size_t blocks = !known ? need : room > kDiskSpare ? (std::min)(need, (size_t)((room - kDiskSpare) / kDiskShare / kBlock)) : 0;
    size_t most = blocks * kSlotsTimes;
    if (fat) most = (std::min)(most, kFatBlocks);
    blocks = (std::min)(blocks, most);
    cap = (std::max)(cap, blocks), slotsMax = (std::max)(slotsMax, (int)most);
}

bool Ring::WriteSlot(int slot, const BYTE* data, bool hurry) {
    if (hurry != hurried) { // behind: ahead of the other quiet work, until it has caught up
        alignas(8) FILE_IO_PRIORITY_HINT_INFO hint{hurry ? IoPriorityHintNormal : IoPriorityHintLow};
        SetFileInformationByHandle(file, FileIoPriorityHintInfo, &hint, sizeof(hint));
        hurried = hurry;
    }
    const uint64_t pos = (uint64_t)slot * kBlock;
    OVERLAPPED o = {};
    o.Offset = (DWORD)pos, o.OffsetHigh = (DWORD)(pos >> 32);
    DWORD done = 0;
    ++writes;
    return WriteFile(file, data, (DWORD)kBlock, &done, &o) && done == kBlock;
}

bool Ring::ReadSlot(int slot, BYTE* to) const {
    const uint64_t pos = (uint64_t)slot * kBlock;
    OVERLAPPED o = {};
    o.Offset = (DWORD)pos, o.OffsetHigh = (DWORD)(pos >> 32);
    DWORD done = 0;
    return ReadFile(reader != INVALID_HANDLE_VALUE ? reader : file, to, (DWORD)kBlock, &done, &o) && done == kBlock;
}

std::unique_ptr<Stretch> Ring::Hold(const std::shared_ptr<Ring>& ring, uint64_t start) {
    auto held = std::make_unique<Stretch>();
    held->ring = ring;
    std::lock_guard<std::mutex> lock(ring->mu);
    held->first = (std::max)(ring->first, start / kBlock);
    for (uint64_t i = held->first; i < ring->first + ring->window.size(); ++i) held->blocks.push_back(ring->window[(size_t)(i - ring->first)]);
    return held;
}

Stretch::~Stretch() {
    blocks.clear();
    if (!ring) return;
    std::lock_guard<std::mutex> lock(ring->mu);
    ring->Sweep(); // now, not at the next block: there may be none for a long while
}

const BYTE* Stretch::Bytes(uint64_t index) {
    for (const Read& r : reads)
        if (r.page && r.index == index) return r.page->p;
    if (index < first || index - first >= blocks.size()) return nullptr;
    std::shared_ptr<Ring::Page> page;
    int slot = -1;
    {
        std::lock_guard<std::mutex> lock(ring->mu);
        const Ring::Block& b = *blocks[(size_t)(index - first)];
        if (b.lost) return nullptr;
        page = b.page, slot = b.slot;
    }
    if (!page) { // only on the disk by now
        page = Ring::Page::Make();
        if (!page || slot < 0 || !ring->ReadSlot(slot, page->p)) return nullptr;
    }
    Read& r = reads[next];
    next = (next + 1) % kReads;
    r.index = index, r.page = std::move(page);
    return r.page->p;
}

bool Stretch::Get(uint64_t at, void* to, size_t n) {
    BYTE* out = static_cast<BYTE*>(to);
    while (n) {
        const uint64_t off = at % kBlock;
        const size_t part = (size_t)(std::min)((uint64_t)n, kBlock - off);
        const BYTE* data = Bytes(at / kBlock);
        if (!data) return false;
        std::memcpy(out, data + off, part);
        at += part, out += part, n -= part;
    }
    return true;
}

}
