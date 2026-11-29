#pragma once
// Screen recording. A scene is laid out from sources (a screen, a window, an area, the camera, a picture, words), drawn on
// the graphics card every frame and encoded there too, with the sound of the whole pc and the microphone on their own
// tracks. Scenes can be switched while recording.
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace sys::rec {

struct Source {
    enum Kind { kScreen, kWindow, kArea, kCamera, kImage, kText, kKinds };
    int kind = kScreen;
    std::wstring what; // a screen's device name, a window's title, a camera's name, a picture's path, the words
    HWND window = nullptr; // a window picked this session
    RECT area{}; // an area, in screen pixels
    float x = 0, y = 0, w = 1, h = 1; // where it sits, as parts of the finished picture
    float round = 0; // corner rounding as a part of its shorter side; 0.5 a circle
    bool shown = true;
};

struct Scene {
    std::wstring name = L"Scene";
    std::vector<Source> sources; // back to front
};

struct Options {
    int codec = 0; // 0 h.264, 1 hevc, 2 av1
    int rate = 1; // 0 constant bitrate, 1 variable, 2 constant quality
    int mbps = 16; // bitrate, megabits a second
    int quality = 70; // constant quality, 1..100
    int fps = 60;
    int height = 0; // 0: the first source's own size, else scaled to this height
    int keySecs = 2; // a keyframe this often, for seeking and editing
    bool fragmented = false; // written in pieces: a crash keeps all but the last second
    bool sound = true; // what the pc plays
    DWORD soundOf = 0; // a process: its sound alone (and what it started), rather than the whole pc's
    bool mic = false;
    bool cursor = true;
    bool clicks = false; // a ring where the mouse clicks
};

std::vector<std::wstring> Cameras(); // what's plugged in, by name
bool CanEncode(int codec); // the graphics card has a hardware encoder for it
std::wstring Folder(); // Videos\Screen Recordings, made when missing

class Recorder {
public:
    static std::unique_ptr<Recorder> Start(const Scene& scene, const Options& o, const std::wstring& path, std::wstring& why);
    virtual ~Recorder() = default; // stops and finishes the file
    virtual void SetScene(const Scene& scene) = 0; // switched without a gap
    virtual void Pause(bool on) = 0;
    virtual bool Paused() const = 0;
    virtual double Seconds() const = 0; // recorded so far, pauses left out
    virtual uint64_t Bytes() const = 0;
    virtual bool Failed(std::wstring& why) const = 0; // the encoder or the disk gave up
};

}
