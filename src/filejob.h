#pragma once
// What the shelf does to the files it holds: copied, moved, zipped or converted, off the ui thread and as fast as the disks go.
#include <windows.h>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace sys {

class FileJob { // one at a time; the window hears about it as it goes and once more when it's done
public:
    enum Kind { kCopy, kMove, kZip, kConvert };
    enum Format { kJpg, kPng, kWebp, kHeic, kAvif, kTiff, kBmp, kGif, kIco, kPdf, kMp4, kWmv, kMp3, kM4a, kWav, kFlac, kWma, kFormats };
    enum Media { kNoMedia, kPicture, kVideo, kAudio, kDocument }; // what a file is, by its extension; a document is a pdf
    struct Spec {
        Kind kind = kCopy;
        std::vector<std::wstring> from; // files and folders
        std::wstring to; // the folder they go into; convert: empty, each beside its original
        int format = kPng; // convert
        int quality = 90; // convert: lossy formats
        UINT maxSide = 0; // convert: the longer side at most this, 0 keeps the size
    };
    struct State { // a copy of where it's at, for the ui
        bool running = false, done = false, cancelled = false;
        Kind kind = kCopy;
        uint64_t bytes = 0, total = 0; // done of all, for the bar
        uint32_t files = 0, count = 0, failed = 0;
        std::wstring now, to, error; // the file in hand, where it all goes, why something didn't
        std::vector<std::wstring> made; // zip and convert: the new files
        std::vector<std::pair<std::wstring, std::wstring>> moved; // move: each item's old path and new one
    };

    static const wchar_t* FormatName(int f); // "JPG"
    static bool CanMake(int f); // windows has an encoder for it here; asked once, then remembered
    static int MediaOf(const std::wstring& path); // a Media
    static int FormatOf(const std::wstring& path); // the Format its name says, or -1
    static bool Fits(int media, int format); // that format is offered for that kind of file: a video to gif or mp3, a pdf to png
    static std::wstring FrontFolder(HWND skip); // the folder open in the explorer window nearest the front, empty when none
    static std::wstring FolderAt(POINT pt, HWND skip); // where a drop at pt lands: the folder icon under it, the explorer window's folder, or the desktop
    static std::wstring PickFolder(HWND owner); // windows' folder picker, empty when cancelled

    FileJob() = default;
    ~FileJob(); // a running job is told to stop and left to finish on its own
    FileJob(const FileJob&) = delete;
    FileJob& operator=(const FileJob&) = delete;

    bool Start(Spec s, HWND notify, UINT msg); // false while another runs
    void Cancel();
    State Now() const;
    bool Busy() const;
    void Seen(); // the finished state was handled: the next can start

    struct Run;

private:
    std::shared_ptr<Run> run; // shared with the worker so a late finish never touches a freed job
};

}
