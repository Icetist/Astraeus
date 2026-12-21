#pragma once
// A quiet governor for a game's recording: once a second it hears whether the pc is full, and eases the recording off a step at
// a time before the game feels it, then back once it has long been calm. Only the steps are here: what each one does is the
// recorder's (sys_clip.cpp), and none of them starts the encoder or the file over.

namespace sys::clip {

struct Governor {
    static constexpr int kBadSecs = 3; // full this many seconds in a row: a step down
    static constexpr int kGoodSecs = 30; // calm this many in a row: a step back up
    static constexpr int kStepSecs = 10; // at most one step in this long, either way: it never flaps

    int level = 0; // steps down from what was asked, 0: none
    int most = 0; // steps there are to take with this encoder
    int bad = 0, good = 0; // seconds in a row
    int since = kStepSecs; // seconds since the last step

    bool Second(bool full, bool calm) { // one second's news: full, calm, or neither. true: the level changed
        if (since < kStepSecs) ++since;
        bad = full ? bad + 1 : 0;
        good = calm ? good + 1 : 0;
        if (since < kStepSecs) return false;
        if (bad >= kBadSecs && level < most) {
            ++level;
            return Moved();
        }
        if (good >= kGoodSecs && level > 0) {
            --level;
            return Moved();
        }
        return false;
    }
    void Calm() { level = 0, bad = 0, good = 0; } // back to what was asked, at once

private:
    bool Moved() {
        since = 0, bad = 0, good = 0;
        return true;
    }
};

}
