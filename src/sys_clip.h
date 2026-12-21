#pragma once
#include <windows.h>

#include <cstdint>
#include <memory>
#include <string>

namespace sys::clip { // the game's window, and nothing else, recorded: the last stretch is kept, in memory or in a temp file when it's long, and a clip is its end written out as an mp4

struct Options {
    int fps = 60;
    int quality = 1; // 0 light, 1 balanced, 2 high, 3 max
    int height = 0; // 0: the game's own size, else scaled down to this
    int audio = 1; // 0 none, 1 the game's own sound, 2 everything but astraeus
    bool cursor = false; // the mouse pointer drawn in
    bool mic = false; // a microphone mixed into the sound
    std::wstring micId; // which: empty, the one windows uses for voice chat; else this one by its id, a bluetooth headset's too
    int keepSecs = 30; // the longest a clip can be
    bool steady = false; // always full quality: nothing is eased off when the pc is full
    bool operator==(const Options&) const = default;
};

struct Ease { // what the governor took off to keep the game smooth, right now
    int fps = 0; // the rate it records at, 0: as asked
    bool lighter = false; // fewer bits than asked too
};

struct Ear { // one sound as it's being heard
    bool open = false; // windows hands it over right now
    bool heard = false; // anything but silence since it opened
    HRESULT hr = S_OK; // why it couldn't be opened or went, S_OK: nothing failed
};

struct Hearing { // the game's sound and the microphone's
    Ear game, mic;
    bool headset = false; // the microphone windows uses for voice chat is a bluetooth headset's, left out: it would lower the headset's sound in the game. picked by name it's used
};

struct Stats { // where every picture went since the start: arrived + repeated = refused + held + dropped + fed, give or take the few on their way
    uint32_t arrived = 0; // handed over by windows
    uint32_t refused = 0; // faster than the clip's rate, or while nothing is recorded
    uint32_t held = 0; // the encoder still had every surface, or the processor hadn't got to it before a newer one came: the one before it stays up a tick longer
    uint32_t dropped = 0; // something failed on the way
    uint32_t repeated = 0; // the last one again, for a still game or a tick the game drew nothing for
    uint32_t fed = 0; // taken by the encoder
    uint32_t encoded = 0; // come out of it
    uint32_t unkept = 0; // of those, the ones the disk was too far behind for: the clip goes on at the next keyframe
    uint32_t late = 0; // times the encoder's thread woke over half a picture's time after one came; they're kept all the same
    uint32_t wakes = 0; // of the encoder's thread
    uint32_t writes = 0; // to the disk, a megabyte each: none while the stretch fits in memory
    double longestMs = 0; // the longest gap between two kept pictures
};

struct Setup { // what the encoder really works with, read back from it. -1: it doesn't say
    bool hardware = false; // false: the processor's
    uint32_t vendor = 0; // the graphics card's maker, by its pci number
    int step = 0; // what it took of what was asked: 0 all, 1 at most 60 a second, 2 at most 1440 high too, 3 1080, 4 720
    int settings = 0; // 0 a mean with a peak above it, 1 an even rate over a second, 2 an even rate without delay
    int width = 0, height = 0, fps = 0;
    int64_t rateMode = -1, mean = -1, peak = -1, buffer = -1; // codecapi's mode; bits a second, twice; bytes
    int64_t effort = -1, lowLatency = -1, cabac = -1, group = -1, bPictures = -1; // quality over speed, of 100; on or off, twice; pictures from one of its own keyframes to the next; pictures out of order
    int profile = 0; // h.264's number for it, 0: the encoder's choice
    bool forcesKeys = false; // a keyframe when it's asked for one
    bool colours = false; // it took the names of the picture's colours
};

inline constexpr wchar_t kWaiting[] = L"Waiting for the game to come back"; // Start's why while the game is minimised or has no size yet: nothing is wrong, try again in a moment

inline constexpr wchar_t kHidden[] = L"This game hides its window from recording"; // and while the game says nobody may capture it, which is respected

enum class Trouble { None, Passing, Lasting }; // why a start failed: it may work in a moment, or it won't for this window and these settings
enum class State { Ok, Waiting, Lost }; // how a recording is doing. waiting: nothing to record just now, or no picture yet. lost: it won't come back by itself, start another

enum Unseen { kLocked = 1, kAsleep = 2, kDark = 4 }; // why nobody sees the game: the pc is locked, asleep, or its screen is off

class Recorder {
public:
    static std::unique_ptr<Recorder> Start(HWND game, DWORD pid, const Options& o, std::wstring& why, Trouble* kind = nullptr); // null, with why in plain words, when the game can't be recorded. takes a moment, so not the interface's own thread; com has to be up on it
    virtual ~Recorder() = default;
    virtual void Pause(bool on) = 0; // paused, nothing is kept: a clip after resuming starts there
    virtual bool Paused() const = 0;
    virtual void Suspend(int why, bool on) = 0; // nobody sees the game, an Unseen each: nothing is recorded or heard, but what's kept stays, and can be saved. a minimised or closed window it notices by itself
    virtual void Change(const Options& o) = 0; // other settings from here on, and what's kept stays. another size, rate or quality once the game is in front; a clip then holds only pictures that fit together
    virtual void Finish() = 0; // the game is over: everything is let go of but what's kept, which can still be saved. waits a moment for the last pictures
    virtual bool Follow(HWND w) = 0; // the game moved to another window: that one is recorded from its first picture on. false: it can't be yet, the old one goes on
    virtual bool Alive() const = 0; // false once the window is gone or it's finished
    virtual State Health() const = 0; // any thread, and it costs nothing
    virtual size_t Bytes() const = 0; // what the kept stretch takes, in memory or on the disk
    virtual bool OnDisk() const = 0; // false: all of it is in memory, and nothing is written while the game runs
    virtual double Room() const = 0; // the longest clip it can keep, seconds: less than asked for on a nearly full disk
    virtual void LowMemory() = 0; // the pc runs out of it: from here on the stretch goes to the disk. returns at once
    virtual double Seconds() const = 0; // how much is kept so far, the breaks not counted
    virtual double Length(int secs) const = 0; // how long a clip of the last secs would really be: less after a start, a pause or a change of size
    virtual bool Lost() const = 0; // true once the encoder failed, while it has kept every surface for too long, or once the disk takes nothing any more. any thread
    virtual bool HardwareEncoder() const = 0; // false: the cpu encodes
    virtual Stats Counts() const = 0; // any thread
    virtual Setup Encoder() const = 0; // any thread. the newest one, kept after the end
    virtual Ease Eased() const = 0; // any thread
    virtual Hearing Hears() const = 0; // any thread
    virtual bool Strained() const = 0; // the pc stayed full with nothing left to ease: the game's next start is smaller. any thread
    // the last secs up to this very moment written to path off the ui thread, plus the after seconds still to come (recording goes on
    // meanwhile); then msg goes to notify with wparam 1 saved or 0 not and lparam a new std::wstring* (the path, or why not) for the
    // receiver to delete. saved is only said of a finished file of the right length. nothing is ever replaced: if path is taken, the file
    // gets " 2" and so on, and the message has the name it got. returns at once and never touches the disk. path's folder is made
    virtual void Save(int secs, int after, const std::wstring& path, HWND notify, UINT msg) = 0;
};

bool HidesItself(HWND w); // the window may not be captured: its app said so
bool Supported(); // windows here can capture a single window

struct Underway { // a clip being written or put in its place, while this lives: quitting waits for it. any thread
    Underway();
    ~Underway();
    Underway(const Underway&) = delete;
    Underway& operator=(const Underway&) = delete;
};
bool WaitUnderway(DWORD ms); // until none is. false: they take longer than that
int Held(); // clips that couldn't be written, kept a minute in case there's room again
int Again(); // those written once more, each with its message as before: how many
double SavedSecs(const std::wstring& path); // how long a clip saved lately really is, by the path its message had. 0: not known
bool SavedMute(const std::wstring& path); // the game gave no sound in a clip saved lately: its sound failed, or was silent all through. false: not known
bool Finished(const std::wstring& path, double& secs); // an mp4 written to its end; secs: how long its pictures last, 0 if it doesn't say. reads the disk

double Estimate(const Options& o); // bits a second the pictures take in a game that fills the main screen: to tell before one is recorded
bool FitsMemory(double bytesPerSec, int secs); // whether a stretch that long would be kept in memory on this pc right now, or else on its disk

}
