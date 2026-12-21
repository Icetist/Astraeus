#pragma once
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

struct IMFMediaType;
struct IMFSample;
struct IMFSinkWriter;

namespace clipedit { struct Edit; }

namespace sys::clips { // the clips on disk: videos\astraeus\<game>\<game> <date>.mp4. listing, pictures and edits; anything slow runs off the ui thread

struct Clip {
    std::wstring path, game, name; // name: the file's, without .mp4
    int64_t when = 0; // last written, unix seconds
    double secs = 0; // 0 when windows doesn't know yet
    uint64_t bytes = 0;
};

struct Picture { // premultiplied bgra, top-down
    std::vector<uint32_t> px;
    UINT w = 0, h = 0;
};

std::wstring Root(); // videos\astraeus, empty if there's no videos folder
std::wstring SafeName(std::wstring s); // a title as a file or folder name: what windows won't take becomes a space
std::wstring FolderOf(const std::wstring& game); // root\<game>
std::vector<Clip> List(const std::wstring& game, size_t max); // newest first; game empty: every game's
bool Thumb(const std::wstring& path, UINT px, Picture& out); // windows' own thumbnail of the clip
bool Frame(const std::wstring& path, double at, UINT maxW, Picture& out); // the picture at that second, decoded
bool KeyFrame(const std::wstring& path, double at, UINT maxW, Picture& out); // the keyframe a seek to that second lands on: one picture decoded, for a card
double KeyAt(const std::wstring& path, double at); // where a trim from that second really starts: the keyframe Trim begins on, nothing decoded. -1: unknown
void Frames(const std::wstring& path, const std::vector<double>& at, UINT maxW, const std::function<void(size_t, Picture&&)>& got); // several, from one opening, each handed over as soon as it's made
double Length(const std::wstring& path); // seconds, read from the file
bool Trim(const std::wstring& path, double from, double to, const std::wstring& out, std::wstring& why, std::atomic<int>* percent = nullptr, std::atomic<bool>* cancel = nullptr,
          double* began = nullptr); // copies that stretch, nothing encoded again: it starts on the keyframe at or before from. began: the source second its time zero is. a read that fails fails the trim
bool Rename(const std::wstring& path, const std::wstring& name, std::wstring& newPath, std::wstring& why);
bool Recycle(const std::wstring& path); // to the recycle bin: a mistake can be undone there
bool Copy(HWND owner, const std::wstring& path); // onto the clipboard as a file: pasted into a chat, it's sent
void Show(const std::wstring& path); // its folder, with it selected
void Tidy(); // once after the start, off the ui thread and behind everything else: unfinished clips from earlier runs go, or get their name if they were whole, and so do old small copies that aren't on the clipboard
void Watch(HWND notify, UINT msg); // once: windows says when anything in the clips folder changes, and msg goes to notify with wparam 1. no polling

constexpr int kShareMb[] = {10, 20, 50, 0}; // what a copied clip may weigh at most, for the upload limits chats have; 0: as it is
constexpr wchar_t kStopped[] = L"Stopped. Your clip is as it was"; // why, when cancel was set
bool Shrink(const std::wstring& path, uint64_t maxBytes, std::wstring& out, std::wstring& why, std::atomic<int>* percent = nullptr, std::atomic<bool>* cancel = nullptr,
            bool gentle = false, const clipedit::Edit* edit = nullptr,
            const std::vector<float>* sound = nullptr); // encoded again, under maxBytes, into a temp folder; out is path itself when that fits already. gentle: a game is running. edit: made in the same pass, with this finished sound; sound null: the clip's own. slow: off the ui thread

// what the small copy and the studio's exports share
struct Encode { // a clip's new pictures
    UINT w = 0, h = 0, fn = 60, fd = 1, bits = 0;
    double peak = 1.5; // how far over bits a busy moment may go
    bool gentle = false; // a game is running: the encoder's light settings
};
bool OpenWriter(const std::wstring& out, const Encode& how, IMFMediaType* in, IMFMediaType* source, IMFSinkWriter** writer, DWORD& stream, std::wstring& why); // an mp4 with its picture stream ready, in the best profile an encoder here takes. in: the pictures handed to it; source: the clip they came from
UINT RoundRate(UINT fn, UINT fd); // 30, 60 or 120: a clip's average says 38 when the game ran slow or the screen stood still
void MoveSample(IMFSample* s, LONGLONG to); // an encoded picture or sound to another time, its decoding time with it

struct Behind { // this thread gives way to everything else while it lasts
    int was = GetThreadPriority(GetCurrentThread());
    Behind() { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL); }
    ~Behind() { SetThreadPriority(GetCurrentThread(), was); }
    Behind(const Behind&) = delete;
    Behind& operator=(const Behind&) = delete;
};

}
