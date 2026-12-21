#pragma once
// Looks after a game's recording: starts it once the game's window has settled, notices when it died and starts another, and
// holds on to what an ended or a dead one kept. Starting, stopping and following a window take time, so a thread of their own
// does them and the interface never waits. Everything here is called on the ui thread.
#include <windows.h>

#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "sys_clip.h"

enum ClipNews : WPARAM { // what a WM_APP_CLIP says
    kClipFailed, // a clip couldn't be written: lparam a new std::wstring* with why, the receiver's to delete, as the next and the last two
    kClipWritten, // with its path
    kClipSaving, // the key was pressed: lparam's low word the clip's seconds, its high word how many of them are still to come
    kClipKeyTaken, // a clip key couldn't be held
    kClipAnswered, // a start was answered: time for another look
    kClipNothing, // the key was pressed and there's nothing to save
    kClipTrouble, // a game can't be recorded: said once for each, not found out when the moment's gone
};

class ClipKeeper {
public:
    struct Game {
        HWND window = nullptr;
        const std::wstring& id;
        const std::wstring& name;
        int secs = 0; // how long it's been played
    };
    enum Mood { kIdle, kSoon, kRecording, kPaused, kRetrying, kTrouble };

    ClipKeeper() = default;
    ClipKeeper(const ClipKeeper&) = delete;
    ClipKeeper& operator=(const ClipKeeper&) = delete;
    ~ClipKeeper(); // lets go of everything; a driver that hangs is waited for only so long

    void Open(HWND to, UINT message) { notify = to, msg = message; }
    void Sync(const Game& g, const sys::clip::Options& o); // this game is to be recorded like that. once a second or more often
    void Ended(); // it's over: its last stretch can be saved for a minute
    void Off(); // it isn't to be recorded any more: nothing of it stays
    void ForgetLast();

    explicit operator bool() const { return now != nullptr; } // a recorder is there
    sys::clip::Recorder* Get() const { return now.get(); }
    sys::clip::Recorder* operator->() const { return now.get(); }
    sys::clip::Recorder* Last() const { return last.get(); } // the game's that just ended, or the one that died before this
    const std::wstring& LastId() const { return lastId; }
    const std::wstring& LastName() const { return lastName; }
    bool FromLast() const; // a clip asked for now comes from that one: the moment was before this one began
    sys::clip::Recorder* TakeEarlier(); // the one that died, when this one is too young to cover a whole clip; only once, null: there's none

    void Pause(bool on); // remembered, as the next: a recorder started again is as the one before
    void Suspend(int bit, bool on); // nobody sees the game, a sys::clip::Unseen each
    void LowMemory();
    Mood Now() const;
    std::wstring Why() const; // why nothing is recorded, empty: all is well or it's about to start
    bool Blind(int secs) const; // a clip that long would be one still picture
    std::wstring WhyNothing() const; // why there's no clip to be had right now, always something

private:
    struct Hand; // the thread, and what it shares with us
    struct Answer;
    void Ask(std::unique_ptr<sys::clip::Recorder>& r, bool finish); // the slow goodbyes
    void Drop(std::unique_ptr<sys::clip::Recorder>& r) { Ask(r, false); }
    void Retire(bool over);
    void Expire(ULONGLONG t);
    void Take(ULONGLONG t);
    void Begin();
    void Watch(ULONGLONG t);
    void Follow(ULONGLONG t);
    void Later(ULONGLONG t);
    void Tell();
    Hand& Worker();

    HWND notify = nullptr;
    UINT msg = 0;
    std::shared_ptr<Hand> hand; // made with the first game
    std::thread thread;
    uint32_t turn = 0; // goes up as a recorder goes: an answer meant for an earlier one is let go of

    std::unique_ptr<sys::clip::Recorder> now, last;
    ULONGLONG lastAt = 0; // when it ended or died
    std::wstring lastId, lastName;
    bool lastOver = false, lastTaken = false; // its game ended; its part has been saved beside a newer one's

    std::wstring id, name; // the game being looked after, empty: none
    sys::clip::Options opts;
    HWND window = nullptr, followed = nullptr; // the game's now; the one being recorded
    ULONGLONG settledAt = 0; // when its window has been there for long enough
    bool starting = false, following = false, held = false; // asked for, not answered yet; paused by hand
    int unseen = 0; // sys::clip::Unseen, a bit each

    sys::clip::Trouble trouble = sys::clip::Trouble::None;
    std::wstring why;
    ULONGLONG nextAt = 0, goodAt = 0, lookedAt = 0, followAt = 0; // the next try; since when it's been running; the last look; the next try to follow
    int fails = 0; // in a row
    uint32_t pictures = 0; // as last counted
    ULONGLONG picturesAt = 0; // and since when no more came
    bool exclusive = false; // the game has the screen to itself: windows hands over no pictures of it
    std::unordered_set<std::wstring> told; // games said to be trouble already
    std::unordered_map<std::wstring, int> smaller; // games the pc couldn't keep up with even eased: recorded this tall at most from their next start, while the app runs
    sys::clip::Options Capped(const sys::clip::Options& o) const; // as asked, or smaller for such a game
    void Shrink(); // the recorder ran out of steps: the game's next start is a size smaller
};
