#pragma once
// The word on a clip while a game has the screen: a small picture over it for a moment, in place of the pill and the graphics
// device it would need. Drawn ahead by the processor on a thread of its own, so a save only has to show it. The mouse goes
// through it, it never takes the keyboard, and its window is gone once it has faded. Everything here is called on the ui thread.
#include <windows.h>

#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "gfx.h"

class ClipMark {
public:
    enum Kind { kSaving, kSaved, kFailed };
    struct Words {
        Kind kind = kSaving;
        std::wstring title, detail; // detail may be empty: the mark is one line then
        bool operator==(const Words&) const = default;
    };
    struct Look { // nothing but floats, so it's compared as it lies
        Color fill, edge, dot, icon, text, dim;
        float scale = 1; // pixels to a dip
        bool operator==(const Look& o) const { return std::memcmp(this, &o, sizeof(Look)) == 0; }
    };

    ClipMark();
    ~ClipMark();
    ClipMark(const ClipMark&) = delete;
    ClipMark& operator=(const ClipMark&) = delete;

    void Ready(std::vector<Words> all, const Look& l); // the ones likely wanted, drawn in the background; nothing when they already are
    void Rest(); // nothing is recorded any more: their pictures go. one that's up stays its moment
    void Show(const Words& w, const Look& l, HMONITOR on, int edge, bool calm); // edge: the pill's, 0 top, 1 left, 2 right; calm: no fade

private:
    struct Picture;
    struct Painter;
    static LRESULT CALLBACK Proc(HWND h, UINT msg, WPARAM wp, LPARAM lp);
    void Push(const Words& w, const Look& l, bool now);
    void Collect(); // what the thread has drawn
    void Prune(); // only the ones to keep ready
    std::shared_ptr<Picture> Find(const Words& w, const Look& l) const;
    bool Window();
    void Drawn(int which);
    void Present(std::shared_ptr<Picture> p);
    bool Blend();
    void Tick();
    void Leave();

    std::unique_ptr<Painter> painter;
    std::thread thread;
    std::vector<std::shared_ptr<Picture>> pictures;
    std::vector<Words> wanted;
    Look look;

    HWND window = nullptr; // only while a mark is up or on its way
    std::shared_ptr<Picture> up; // the one showing
    HMONITOR place = nullptr;
    int side = 0;
    POINT at{};
    int step = 0; // of the fade
    bool shown = false, out = false, still = false;
    int asked = 0; // the newest mark asked for: one drawn for an older one isn't shown
    bool waiting = false; // it's being drawn
    Words askedWords;
    Look askedLook;
    ULONGLONG askedAt = 0;
};
