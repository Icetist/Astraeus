#pragma once
// How full the graphics card's 3d engine is, and this app's own part of it: what a recording takes from a game that fills the
// card, which the encoder's own counts never show. Windows keeps these times anyway (task manager shows them); a look costs tens of
// microseconds.
#include <windows.h>

#include <vector>

namespace sys::clip {

class CardLoad {
public:
    struct Share {
        double busy = 0; // of the time since the last look, 0..1: the busiest 3d engine
        double ours = 0; // and this app's part of that engine
    };

    CardLoad() = default;
    CardLoad(const CardLoad&) = delete;
    CardLoad& operator=(const CardLoad&) = delete;
    ~CardLoad() { Close(); }

    long Open(LUID card); // 0: it can tell from here on; else windows' status, and it tells nothing
    bool Look(Share& s); // false: nothing to tell yet (the first look only starts the count), or it can't
    void Close();

private:
    unsigned adapter = 0; // the kernel's handle to the card
    LUID id{};
    HANDLE self = nullptr; // this process, as the statistics want it
    std::vector<unsigned> nodes; // the card's 3d engines
    std::vector<LONGLONG> allAt, oursAt; // their running times at the last look, 100 ns
    LONGLONG lookedAt = 0; // qpc
};

}
