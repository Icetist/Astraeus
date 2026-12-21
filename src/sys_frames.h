#pragma once
// The clip's own pictures for the studio while it's paused: one worker decodes them on the studio's graphics device and keeps
// the second around the playhead small on the card, so a drag or a step shows the exact frame at once, and the engine is only
// asked to play. It makes the timeline's pictures too, and keeps them in a small file so a clip opened again has them at once.
// Where the card can't decode the clip, windows' own decoder on the processor does, and a drag shows keyframes.
#include <windows.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "sys_clips.h"

struct ID3D11Device;
struct ID3D11Texture2D;
struct IMFDXGIDeviceManager;

namespace sys::frames {

constexpr int64_t kSec = 10000000;

// the one rule for "the picture at moment want", here, in the timeline's pictures and in a clip made again: the latest
// picture at or before want plus half a frame. true: a picture at frameAt is at or before it
inline bool Shows(int64_t frameAt, int64_t want, int64_t half) { return frameAt <= want + half; }
int64_t HalfFrame(UINT fn, UINT fd); // half a frame at the rate the clip is made again at, in 100 ns

enum class Want { Rough, Exact, Full }; // a hand dragging: a keyframe will do where the exact one is slow; a step: the exact one, small; at rest: the exact one at full size

class Frames {
public:
    Frames(ID3D11Device* dev, IMFDXGIDeviceManager* manager, const std::wstring& path, HWND notify, UINT msg); // msg goes to notify when a picture is in
    ~Frames(); // stops the worker and waits for it: a few ms
    Frames(const Frames&) = delete;
    Frames& operator=(const Frames&) = delete;

    bool Live() const; // the clip is open and its pictures can be shown
    bool Dead() const; // it never will be: the engine seeks as before
    void Request(double at, Want how); // the newest wins
    bool Put(double at, ID3D11Texture2D* into, const RECT& where, bool& exact); // ui thread: the best picture there is for at into that part of a bgra texture. true: a different one than last time. exact: it is the one for at
    void Forget(); // ui thread: something else was drawn into the texture since, so the next Put draws again
    double Step(double at, int dir) const; // the time of the frame dir away from the one at shows, from the file's own times where they're known
    void Strip(const std::vector<double>& at, UINT px, std::function<void(size_t, sys::clips::Picture&&)> got, bool keep = true); // the timeline's pictures, at most px wide, handed to got on the worker as they come: keyframes first, then the exact ones. keep: kept on disk for next time
    void Drop(); // the kept pictures and the decoder let go of: the window lost the focus

private:
    struct Impl;
    std::unique_ptr<Impl> in;
};

}
