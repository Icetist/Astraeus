#pragma once
// the file jobs' insides, shared by sys_filejob*.cpp only
#include "filejob.h"

#include <atomic>
#include <mutex>
#include <unordered_set>

namespace sys {

struct FileJob::Run {
    mutable std::mutex lock; // guards st
    State st;
    std::atomic<bool> cancel{false};
    std::atomic<uint64_t> bytes{0};
    std::atomic<uint32_t> files{0}, failed{0};
    std::atomic<ULONGLONG> told{0};
    HWND notify = nullptr;
    UINT msg = 0;
    bool Stop() const { return cancel.load(std::memory_order_relaxed); }
    void Doing(const std::wstring& name);
    void Fail(const std::wstring& why); // counted; the first reason is the one shown
    void Made(const std::wstring& path);
    void Tell(bool now = false); // the window hears, a few times a second at most
};

namespace filejob {
constexpr HRESULT kNoSound = MAKE_HRESULT(SEVERITY_ERROR, FACILITY_ITF, 0x0A01); // our own: the bar's message says what's missing
constexpr HRESULT kNoPicture = MAKE_HRESULT(SEVERITY_ERROR, FACILITY_ITF, 0x0A02);
struct Item { // one file or folder of the job, flattened
    std::wstring src, rel; // rel starts at the picked item's own name: "Photos\2024\a.jpg"
    uint64_t size = 0;
    FILETIME written{};
    DWORD attrs = 0;
    bool dir = false;
    size_t top = 0; // which of the picked items it's under
};
std::vector<Item> List(const std::vector<std::wstring>& from, FileJob::Run& r); // folders before what's in them; links into other folders aren't followed
std::wstring Free(const std::wstring& dir, const std::wstring& name, std::unordered_set<std::wstring>* taken = nullptr); // dir\name, or name (2), never over something there nor a name already handed out
std::wstring Long(const std::wstring& p); // \\?\ form: past MAX_PATH too
std::wstring Plain(const std::wstring& p); // what the user and the shelf see
std::wstring Parent(const std::wstring& path);
std::wstring Leaf(const std::wstring& path);
bool Spinning(const std::wstring& path); // on a disk with a seek penalty: one file at a time is fastest there
unsigned Workers(bool spinning);
std::wstring Why(DWORD err); // windows' own words, one line
void Zip(FileJob::Run& r, const FileJob::Spec& s);
void Convert(FileJob::Run& r, const FileJob::Spec& s);
const wchar_t* Ext(int format); // "jpg"
bool MediaCanMake(int format); // an audio or video encoder for it is installed
HRESULT Transcode(FileJob::Run& r, const std::wstring& src, const std::wstring& dst, int format, UINT maxSide, uint64_t size); // sound or video through windows' codecs; size: the source's, for the bar
HRESULT VideoGif(FileJob::Run& r, const std::wstring& src, const std::wstring& dst, UINT maxSide, uint64_t size); // a short looping gif from a video
HRESULT PdfPages(FileJob::Run& r, const std::wstring& src, const std::wstring& dir, int format, uint64_t size, std::unordered_set<std::wstring>& taken); // every page a picture, into dir
}

}
