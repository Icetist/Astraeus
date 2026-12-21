#pragma once
// The screenshot editor's undo steps and whether they've been written out. No window and no device in here, so
// the order of drawing, saving and undoing can be tested on its own.
#include <d2d1_1.h>

#include <cstdint>
#include <vector>

#include "grade.h"
#include "shot_marks.h"

namespace shot {

struct State {
    Marks marks;
    D2D1_RECT_F crop{}; // picture pixels; empty: all of it
    int backdrop = 0; // 0 none; else a gradient round it, rounded corners and a shadow, in the file too
    grade::Grade light; // what's done to the picture's light and colour, under the marks
    uint64_t rev = 0; // never given twice: a place in the undo list is, once a step is undone and another drawn
};

class Steps {
public:
    Steps() : list(1) {}
    void Commit(State& now) { // what was undone is gone from here on
        now.rev = ++last;
        list.resize(at + 1);
        list.push_back(now);
        ++at;
    }
    bool Undo(State& now) {
        if (!CanUndo()) return false;
        now = list[--at];
        return true;
    }
    bool Redo(State& now) {
        if (!CanRedo()) return false;
        now = list[++at];
        return true;
    }
    bool CanUndo() const { return at > 0; }
    bool CanRedo() const { return at + 1 < list.size(); }
    void Wrote(uint64_t rev) { written = rev; } // the state in the file
    bool Unsaved(const State& now) const { return now.rev != written; }

private:
    std::vector<State> list; // the first: the picture as it came
    size_t at = 0;
    uint64_t last = 0, written = 0;
};

}
