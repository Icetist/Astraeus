#pragma once
// What a recording keeps: pictures and sound one after another, in blocks of a megabyte. A short stretch stays in memory and
// never touches the disk; a long one goes to a temp file, a whole block at a time, from a thread of its own, so a busy disk
// never holds up the recorder. Places are counted from the very first byte. A save holds on to the blocks it reads.
#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace sys::clip {

class Stretch;

class Ring {
public:
    Ring() = default;
    Ring(const Ring&) = delete;
    Ring& operator=(const Ring&) = delete;
    ~Ring();
    static bool FitsMemory(uint64_t perSec, int secs); // whether that much would stay off the disk right now
    bool Open(uint64_t perSec, int secs, std::wstring& why); // bytes a second on average, and the longest clip. false, with why in plain words: no room for it
    bool Put(const void* p, size_t n, uint64_t& at); // false: no room, nothing of it is kept; else at is where it went. any thread
    void Forget(uint64_t before); // nothing from before this place is needed any more
    bool Lost(uint64_t at) const { return at < lostTo; } // something from here on never reached the disk
    bool Gone(uint64_t at) const { return at < keptFrom; } // let go to make room for newer
    void Spill(); // memory runs out: from the next block on it goes to the disk. doesn't wait for it
    void Fit(uint64_t perSec, int secs); // more a second, or a longer clip, from here on: room is made for it, on the disk if it has to be, and nothing kept is let go. doesn't wait for it
    uint64_t End() const { return written; } // where the next goes
    uint64_t Used() const; // bytes kept
    double Seconds() const; // the longest clip there's room for: less than asked for on a nearly full disk
    bool OnDisk() const { return disk; }
    bool Behind() const { // the disk is half as far behind as memory lets it be, as when its writes hurry: fewer bits would help
        std::lock_guard<std::mutex> lock(mu);
        return disk && waiting.size() * 2 >= waitMax;
    }
    bool Broken() const { return failures >= kFailuresMax; } // the disk takes nothing any more
    uint32_t Writes() const { return writes; } // to the disk, since the start
    static std::unique_ptr<Stretch> Hold(const std::shared_ptr<Ring>& ring, uint64_t start); // everything from there to here, kept until it's let go

private:
    friend class Stretch;
    struct Page { // a block's memory
        BYTE* p = nullptr;
        Page() = default;
        Page(const Page&) = delete;
        Page& operator=(const Page&) = delete;
        ~Page();
        static std::shared_ptr<Page> Make(); // null: none left
    };
    struct Block {
        std::shared_ptr<Page> page; // null: only on the disk
        uint64_t index = 0; // which one, counted from the start
        int slot = -1; // its place in the file, in blocks; -1: not there
        bool lost = false; // the disk wouldn't take it
    };
    static constexpr uint32_t kFailuresMax = 3; // writes failed in a row

    bool AddBlock(); // mu held, as for the next five
    void DropFront();
    void Recycle(Block& b);
    void Sweep();
    int TakeSlot();
    void ToDisk();
    void Grow(std::unique_lock<std::mutex>& lock);
    bool OpenFile(size_t& blocks, std::wstring& why);
    void Work(bool open);
    bool WriteSlot(int slot, const BYTE* from, bool hurry);
    bool ReadSlot(int slot, BYTE* to) const;
    double SecondsIn(size_t blocks) const;

    mutable std::mutex mu; // held for a copy or a list's change, never for the disk
    std::condition_variable due; // a block waits for the disk, or it's over
    std::deque<std::shared_ptr<Block>> window; // what's kept, in order; the last ones may still be filling
    uint64_t first = 0; // the window's first block, counted from the start
    std::vector<std::shared_ptr<Block>> old; // out of the window, but a save or the disk still has them
    std::deque<std::shared_ptr<Block>> waiting; // full, on their way to the disk; the first is being written
    std::vector<std::shared_ptr<Page>> spare; // used again, so new memory isn't faulted in for every block
    std::deque<int> freeSlots; // the longest free first, so the file is written in order
    int slots = 0, slotsMax = 0; // in the file so far; and at most, with what a save holds on to
    size_t cap = 0, waitMax = 0; // blocks kept at most; waiting for the disk at most
    bool quit = false, stuck = false; // stuck: there was no going to the disk, it stays in memory
    bool squeezed = false, refit = false; // memory ran out; the file has to hold more
    std::wstring folder; // the file's, once it's open
    bool fat = false; // and its disk takes no big files
    uint64_t rate = 1; // bytes a second, with room for busy scenes
    int asked = 0; // seconds
    std::atomic<bool> disk{false};
    std::atomic<uint64_t> written{0}, keptFrom{0}, lostTo{0};
    std::atomic<uint32_t> failures{0}, writes{0};
    HANDLE file = INVALID_HANDLE_VALUE, reader = INVALID_HANDLE_VALUE; // the same file twice: a save's reads don't wait behind the writes, nor at their low priority
    bool hurried = false; // the writes' priority as last set; the writer's thread alone
    std::thread writer;
};

class Stretch { // what one save reads, on one thread. it outlives the recorder
public:
    Stretch() = default;
    Stretch(const Stretch&) = delete;
    Stretch& operator=(const Stretch&) = delete;
    ~Stretch();
    bool Get(uint64_t at, void* to, size_t n); // false: it isn't there any more

private:
    friend class Ring;
    const BYTE* Bytes(uint64_t index); // a whole block, null: gone
    struct Read {
        uint64_t index = 0;
        std::shared_ptr<Ring::Page> page;
    };
    static constexpr size_t kReads = 4; // blocks read back and kept: pictures and the sound that goes with them lie close together
    std::shared_ptr<Ring> ring;
    uint64_t first = 0;
    std::vector<std::shared_ptr<Ring::Block>> blocks;
    Read reads[kReads];
    size_t next = 0; // the one to read into next
};

}
