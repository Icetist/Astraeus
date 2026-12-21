#pragma once
#include <windows.h>

#include <functional>
#include <map>
#include <memory>
#include <string>

#include "gfx.h"
#include "sys_clips.h"

// A page's pictures, made on a worker thread that ends when it has nothing to do. The page asks for one by its key each frame and
// draws without it until it's in; the panel is redrawn as each arrives. Everything but the maker itself runs on the ui thread.
class ArtQueue {
public:
    using Picture = sys::clips::Picture;
    using Make = bool (*)(const std::wstring& key, Picture& out); // on the worker, in an apartment of its own; false: no picture to be had

    ArtQueue(size_t cap, ULONGLONG retryMs); // cap: kept at most, unless more are on screen. retryMs: a miss is asked again after this, 0: not until Forget
    ArtQueue(const ArtQueue&) = delete;
    ArtQueue& operator=(const ArtQueue&) = delete;

    ID2D1Bitmap* Get(Canvas& c, HWND panel, const std::wstring& key, Make make); // null while it's being made, or when there is none
    void DropIf(const std::function<bool(const std::wstring& key)>& gone); // those pictures no longer count: their work is called off too
    void Forget(); // the device is going: its bitmaps go, the pixels stay for the next one unless memory is short, and what had no picture is tried again
    void Cap(size_t most) { cap = most; } // another limit from here on: the pc may be running short

    static std::wstring Path(const std::wstring& key); // keys are "path|whatever tells its versions apart": no path holds a bar
    static bool Decode(const std::wstring& path, UINT maxPx, Picture& out); // a picture file, its longest side at most maxPx
    static void Shrink(Picture& pic, UINT maxPx); // one that came bigger than asked for brought down to that; left as it is if it can't be

private:
    struct Entry {
        ComPtr<ID2D1Bitmap> bmp; // on this device
        Picture pic; // what it's made from
        uint64_t ticket = 0; // the job it waits for, 0: none
        bool missed = false;
        ULONGLONG missedAt = 0, used = 0;
    };
    struct Shared;
    void Collect(); // what the worker finished
    void MakeRoom(ULONGLONG now);
    void Ask(Entry& e, HWND panel, const std::wstring& key, Make make);

    std::map<std::wstring, Entry> entries;
    std::shared_ptr<Shared> shared; // the worker's too: it may outlive the page
    uint64_t tickets = 0;
    size_t cap;
    ULONGLONG retryMs;
};
