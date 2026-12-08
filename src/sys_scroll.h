#pragma once
// A scrolling capture: a long picture of whatever moves inside an area of the screen, a web page, a pdf, a chat or a list.
// What scrolls is asked through the accessibility tree, which can move it to an exact place and say where it is, so the
// page is gone through from its top to its end without guessing; an app that says nothing about scrolling gets the wheel.
// Each new view is matched against the last where the two overlap, and only what's new is laid under it. Bars that stay
// put at the top or the bottom (a site's header, a viewer's toolbar) are found by what doesn't move and kept once.
#include <windows.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <thread>

#include "sys_grab.h"

namespace sys::scroll {

enum End { kGot, kNoScreen, kNothing, kLost }; // how a capture ended, posted as the message's wparam

class Capture {
public:
    static std::unique_ptr<Capture> Start(HMONITOR mon, const RECT& rc, POINT at, HWND notify, UINT msg); // at: where it was picked; posts msg once it's done
    ~Capture();
    Capture(const Capture&) = delete;
    Capture& operator=(const Capture&) = delete;
    void Stop() { stop = true; } // finish with what's caught so far
    bool Take(grab::Picture& out); // once msg came: the long picture, empty when nothing moved
    int Steps() const { return steps.load(); }

private:
    Capture() = default;
    void Run();
    int Go(); // the capture itself: an End
    HMONITOR mon = nullptr;
    RECT rc{};
    POINT at{};
    HWND notify = nullptr;
    UINT msg = 0;
    std::atomic<bool> stop{false};
    std::atomic<int> steps{0};
    std::mutex mu;
    grab::Picture result;
    std::thread th;
};

}
