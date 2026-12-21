#pragma once
#include <atomic>
#include <string>

#include "clipedit.h"
#include "sys_audiofx.h"

// A clip made again from an edit: its picture decoded, retimed for speed and removed parts, framed tall or square, and
// encoded on the graphics card, with the finished sound laid under it: by the processor instead when the card can't or is
// busy. When only the sound changed, the pictures are copied as they are. Slow: a worker thread only.
namespace sys::render {

bool Render(const std::wstring& src, const clipedit::Edit& e, const audiofx::Pcm& sound, const std::wstring& out, std::atomic<int>* percent, std::wstring& why, std::atomic<bool>* cancel = nullptr,
            bool gentle = false); // gentle: a game is running, so half the cores and the encoder's light settings

enum class Made { Yes, No, NotThisWay };

struct SmallCopy { // what a small copy is made with
    unsigned w = 0, h = 0; // 0: the edit's own size
    unsigned fps = 0; // 0: the clip's own rate. a lower one thins the pictures out evenly
    unsigned bits = 0; // a second, for the pictures
    double peak = 1.3; // how far over bits a busy moment may go
    unsigned soundBytes = 12000; // a second, aac: 12000, 16000, 20000 or 24000
    bool cardOnly = false; // NotThisWay when the graphics card can't, with nothing in out worth keeping: the caller has a better way than the processor's here
};
// the edit in one pass from the clip itself. sound: the finished sound, as for Render. null: the clip's own over the edit's
// stretch, for an edit that's no more than a trim and a frame. Yes or No, No with why; on No the caller deletes out
Made MakeCopy(const std::wstring& src, const clipedit::Edit& e, const audiofx::Pcm* sound, const SmallCopy& copy, const std::wstring& out, std::atomic<int>* percent, std::wstring& why,
              std::atomic<bool>* cancel = nullptr, bool gentle = false);

}
