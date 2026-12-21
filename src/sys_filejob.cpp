// The shelf's file jobs: the explorer window to send to, and copying and moving as fast as the disks allow. Big files are
// piped by hand, unbuffered, the next piece read while the last is written; small ones go to windows' own copy, many at once
// on an ssd and one by one on a spinning disk. Names never land over something already there: a clash becomes "name (2)".
#include "filejob_impl.h"

#include <ole2.h>

#include <dwmapi.h>
#include <exdisp.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <uiautomation.h>
#include <winioctl.h>
#include <wrl/client.h>

#include <algorithm>
#include <cwctype>
#include <semaphore>
#include <thread>
#include <unordered_set>

#include "mem.h"

using Microsoft::WRL::ComPtr;

namespace sys {

namespace {

constexpr uint64_t kBig = 4ull << 20; // a file this big is piped by hand; below it windows' copy is as quick and keeps everything
constexpr size_t kPipe[] = {8u << 20, 8u << 20, 2u << 20}; // one read or write of a big file, by mem::Level; whole kAligns
constexpr uint64_t kAlign = 4096; // unbuffered io moves whole sectors
constexpr unsigned kWorkersMin = 2;
constexpr unsigned kWorkersMax[] = {8, 4, 2}; // by mem::Level: each one holds a file or a photo
constexpr ptrdiff_t kBigAtOnce = 2; // big files piped together on an ssd: more only splits the same bandwidth
constexpr ULONGLONG kTellMs = 120;
constexpr int kNameTries = 999;
constexpr DWORD kKeepAttrs = FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED;
constexpr size_t kZoneMax = 4096;
constexpr wchar_t kZone[] = L":Zone.Identifier"; // where a download is marked as one: a copy keeps the warning
constexpr int kItemDepth = 4; // from the text under the mouse up to the icon it belongs to

const wchar_t* const kFormatNames[FileJob::kFormats] = {L"JPG", L"PNG", L"WebP", L"HEIC", L"AVIF", L"TIFF", L"BMP", L"GIF", L"ICO", L"PDF",
                                                        L"MP4", L"WMV", L"MP3", L"M4A", L"WAV", L"FLAC", L"WMA"};
const wchar_t* const kPictures[] = {L"jpg", L"jpeg", L"jpe", L"jfif", L"png", L"bmp", L"dib", L"gif", L"tif", L"tiff", L"ico", L"webp", L"heic", L"heif",
                                    L"avif", L"jxr", L"wdp", L"dng", L"cr2", L"cr3", L"nef", L"arw", L"orf", L"rw2", L"raf"};
const wchar_t* const kVideos[] = {L"mp4", L"m4v", L"mov", L"mkv", L"webm", L"avi", L"wmv", L"asf", L"3gp", L"3g2", L"ts", L"m2ts", L"mts", L"mpg", L"mpeg"};
const wchar_t* const kSounds[] = {L"mp3", L"m4a", L"aac", L"wav", L"flac", L"wma", L"ogg", L"opus", L"aif", L"aiff", L"alac", L"amr", L"ac3", L"ec3"};

using filejob::Leaf;
using filejob::Plain;

bool Lower(const std::wstring& a, const std::wstring& b) { return _wcsicmp(a.c_str(), b.c_str()) == 0; }

std::wstring Volume(const std::wstring& path) {
    wchar_t v[MAX_PATH] = {};
    return GetVolumePathNameW(path.c_str(), v, MAX_PATH) ? std::wstring(v) : L"";
}

void Walk(const std::wstring& dir, const std::wstring& rel, size_t top, std::vector<filejob::Item>& out, FileJob::Run& r) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) {
        if (GetLastError() != ERROR_FILE_NOT_FOUND) r.Fail(Leaf(rel) + L": " + filejob::Why(GetLastError()));
        return;
    }
    do {
        std::wstring name = fd.cFileName;
        if (name == L"." || name == L"..") continue;
        filejob::Item it;
        it.src = dir + L"\\" + name;
        it.rel = rel + L"\\" + name;
        it.attrs = fd.dwFileAttributes;
        it.written = fd.ftLastWriteTime;
        it.top = top;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue; // a junction or a folder link: following it can loop forever
            it.dir = true;
            out.push_back(it);
            Walk(it.src, it.rel, top, out, r);
        } else {
            it.size = (uint64_t)fd.nFileSizeHigh << 32 | fd.nFileSizeLow;
            out.push_back(std::move(it));
        }
    } while (!r.Stop() && FindNextFileW(h, &fd));
    FindClose(h);
}

void CopyZone(const std::wstring& src, const std::wstring& dst) {
    HANDLE in = CreateFileW((src + kZone).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (in == INVALID_HANDLE_VALUE) return; // not downloaded, or not ntfs
    char buf[kZoneMax];
    DWORD got = 0;
    bool ok = ReadFile(in, buf, sizeof buf, &got, nullptr) && got;
    CloseHandle(in);
    if (!ok) return;
    HANDLE out = CreateFileW((dst + kZone).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (out == INVALID_HANDLE_VALUE) return;
    DWORD put = 0;
    WriteFile(out, buf, got, &put, nullptr);
    CloseHandle(out);
}

struct Io { // a file opened for overlapped io, with one event per slot
    HANDLE h = INVALID_HANDLE_VALUE;
    OVERLAPPED o[2] = {};
    bool busy[2] = {};
    Io() {
        for (auto& x : o) x.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }
    ~Io() {
        for (int s = 0; s < 2; ++s) Finish(s, true);
        for (auto& x : o)
            if (x.hEvent) CloseHandle(x.hEvent);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
    Io(const Io&) = delete;
    Io& operator=(const Io&) = delete;
    OVERLAPPED* At(int s, uint64_t off) {
        HANDLE e = o[s].hEvent;
        o[s] = {};
        o[s].hEvent = e;
        o[s].Offset = (DWORD)off;
        o[s].OffsetHigh = (DWORD)(off >> 32);
        busy[s] = true;
        return &o[s];
    }
    DWORD Finish(int s, bool drop = false) { // waits for the slot; its bytes, or 0 on failure with the error left for GetLastError
        if (!busy[s]) return 0;
        busy[s] = false;
        if (drop) CancelIoEx(h, &o[s]);
        DWORD n = 0;
        if (!GetOverlappedResult(h, &o[s], &n, TRUE)) return 0;
        return n;
    }
};

DWORD Pipe(const filejob::Item& it, const std::wstring& dst, size_t piece, FileJob::Run& r) { // 0, or why not; the copy is gone again on failure
    DWORD err = 0;
    uint64_t sent = 0;
    {
        Io in, out;
        in.h = CreateFileW(it.src.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_NO_BUFFERING | FILE_FLAG_OVERLAPPED | FILE_FLAG_SEQUENTIAL_SCAN, nullptr); // past the cache: it never fills ram with a copy
        if (in.h == INVALID_HANDLE_VALUE) return GetLastError();
        out.h = CreateFileW(dst.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_FLAG_NO_BUFFERING | FILE_FLAG_OVERLAPPED, nullptr);
        if (out.h == INVALID_HANDLE_VALUE) return GetLastError();
        FILE_ALLOCATION_INFO alloc = {};
        alloc.AllocationSize.QuadPart = (LONGLONG)it.size;
        SetFileInformationByHandle(out.h, FileAllocationInfo, &alloc, sizeof alloc); // claimed at once: one run on disk, no growing as it goes
        uint8_t* buf = (uint8_t*)VirtualAlloc(nullptr, 2 * piece, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE); // page aligned, as unbuffered io needs
        if (!buf) return ERROR_NOT_ENOUGH_MEMORY;
        uint64_t pieces = (it.size + piece - 1) / piece;
        auto read = [&](uint64_t k) {
            int s = (int)(k & 1);
            if (!ReadFile(in.h, buf + s * piece, (DWORD)piece, nullptr, in.At(s, k * piece)) && GetLastError() != ERROR_IO_PENDING) {
                in.busy[s] = false;
                err = GetLastError();
            }
        };
        if (pieces) read(0);
        for (uint64_t k = 0; k < pieces && !err; ++k) {
            int s = (int)(k & 1);
            uint64_t want = (std::min)((uint64_t)piece, it.size - k * piece);
            DWORD got = in.Finish(s);
            if (got < want) { // shrank while copying, or the read failed
                err = got ? ERROR_HANDLE_EOF : GetLastError();
                break;
            }
            if (out.busy[s ^ 1] && !out.Finish(s ^ 1)) { // the other slot is read into next: its write must be done
                err = GetLastError();
                break;
            }
            if (k + 1 < pieces) read(k + 1);
            if (err) break;
            if (r.Stop()) {
                err = ERROR_CANCELLED;
                break;
            }
            uint64_t len = (want + kAlign - 1) & ~(kAlign - 1); // whole sectors; the end is cut back below
            if (len > want) memset(buf + s * piece + want, 0, (size_t)(len - want));
            if (!WriteFile(out.h, buf + s * piece, (DWORD)len, nullptr, out.At(s, k * piece)) && GetLastError() != ERROR_IO_PENDING) {
                out.busy[s] = false;
                err = GetLastError();
                break;
            }
            sent += want;
            r.bytes += want;
            r.Tell();
        }
        for (int s = 0; s < 2; ++s) {
            in.Finish(s, true);
            if (out.busy[s] && !out.Finish(s) && !err) err = GetLastError();
        }
        VirtualFree(buf, 0, MEM_RELEASE);
        if (!err) {
            FILE_END_OF_FILE_INFO eof = {};
            eof.EndOfFile.QuadPart = (LONGLONG)it.size;
            if (!SetFileInformationByHandle(out.h, FileEndOfFileInfo, &eof, sizeof eof)) err = GetLastError();
        }
        FILETIME made, seen, wrote;
        if (!err && GetFileTime(in.h, &made, &seen, &wrote)) SetFileTime(out.h, &made, &seen, &wrote);
    }
    if (err) {
        DeleteFileW(dst.c_str());
        r.bytes -= sent; // windows' copy may take it from the start
        return err;
    }
    SetFileAttributesW(dst.c_str(), it.attrs & kKeepAttrs);
    CopyZone(it.src, dst);
    return 0;
}

DWORD Small(const filejob::Item& it, const std::wstring& dst, FileJob::Run& r) { // windows' copy: streams, attributes, times, all of it
    COPYFILE2_EXTENDED_PARAMETERS p = {sizeof p};
    p.dwCopyFlags = COPY_FILE_FAIL_IF_EXISTS;
    BOOL cancel = FALSE;
    p.pfCancel = &cancel;
    HRESULT hr = CopyFile2(it.src.c_str(), dst.c_str(), &p);
    if (FAILED(hr)) return HRESULT_FACILITY(hr) == FACILITY_WIN32 ? HRESULT_CODE(hr) : ERROR_GEN_FAILURE;
    r.bytes += it.size;
    return 0;
}

void Pool(std::vector<const filejob::Item*>& files, std::vector<std::wstring>& dsts, std::vector<char>& ok, unsigned workers, FileJob::Run& r) {
    std::atomic<size_t> next{0};
    std::counting_semaphore<kBigAtOnce> big(workers > 1 ? kBigAtOnce : 1);
    const size_t piece = kPipe[mem::Now()]; // once: the level may change halfway through a file
    auto work = [&] {
        for (size_t i; (i = next++) < files.size() && !r.Stop();) {
            const filejob::Item& it = *files[i];
            r.Doing(Leaf(it.rel));
            DWORD e = ERROR_INVALID_FUNCTION;
            if (it.size >= kBig) {
                big.acquire();
                e = Pipe(it, dsts[i], piece, r);
                big.release();
            }
            if (e && e != ERROR_CANCELLED && e != ERROR_FILE_EXISTS) e = Small(it, dsts[i], r); // a disk that won't do unbuffered io still copies
            if (e && e != ERROR_CANCELLED) r.Fail(Leaf(it.rel) + L": " + filejob::Why(e));
            ok[i] = !e;
            ++r.files;
            r.Tell();
        }
    };
    std::vector<std::thread> pool;
    for (unsigned k = 1; k < workers; ++k) pool.emplace_back(work);
    work();
    for (auto& t : pool) t.join();
}

bool Inside(const std::wstring& path, const std::wstring& dir) { // path is dir or somewhere under it
    return path.size() >= dir.size() && _wcsnicmp(path.c_str(), dir.c_str(), dir.size()) == 0 && (path.size() == dir.size() || path[dir.size()] == L'\\');
}

void Delete(const std::vector<filejob::Item>& items, size_t top, const std::wstring& topPath) { // the originals after a move: files, then folders deepest first
    for (const auto& it : items)
        if (it.top == top && !it.dir) {
            if (it.attrs & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(it.src.c_str(), it.attrs & ~FILE_ATTRIBUTE_READONLY);
            DeleteFileW(it.src.c_str());
        }
    for (auto it = items.rbegin(); it != items.rend(); ++it)
        if (it->top == top && it->dir) RemoveDirectoryW(it->src.c_str());
    if (GetFileAttributesW(topPath.c_str()) & FILE_ATTRIBUTE_DIRECTORY) RemoveDirectoryW(topPath.c_str());
}

void CopyMove(FileJob::Run& r, const FileJob::Spec& s) {
    bool move = s.kind == FileJob::kMove;
    std::vector<filejob::Item> items = filejob::List(s.from, r);
    std::vector<std::wstring> tops(s.from.size()); // where each picked item lands
    std::vector<char> renamed(s.from.size(), 0), skip(s.from.size(), 0);
    std::unordered_set<std::wstring> taken;
    std::wstring vol = Volume(s.to);
    for (size_t t = 0; t < s.from.size() && !r.Stop(); ++t) {
        const std::wstring& src = s.from[t];
        if (move && Lower(filejob::Parent(src), s.to)) { // already there
            skip[t] = 1;
            continue;
        }
        if (Inside(s.to, src)) {
            r.Fail(Leaf(src) + L": a folder can't go inside itself");
            skip[t] = 1;
            continue;
        }
        std::wstring name = Leaf(src);
        tops[t] = filejob::Free(s.to, name, &taken); // two picked from different folders may share a name
        if (tops[t].empty()) {
            r.Fail(name + L": no free name for it there");
            skip[t] = 1;
        } else if (move && Lower(Volume(src), vol) && MoveFileExW(src.c_str(), tops[t].c_str(), 0)) { // the same drive: a rename, instant whatever the size
            renamed[t] = 1;
            std::lock_guard<std::mutex> g(r.lock);
            r.st.moved.push_back({Plain(src), Plain(tops[t])});
        }
    }
    for (const auto& it : items)
        if (renamed[it.top] || skip[it.top]) {
            r.bytes += it.size;
            if (!it.dir) ++r.files;
        }
    r.Tell(true);
    std::vector<const filejob::Item*> files;
    std::vector<std::wstring> dsts;
    for (const auto& it : items) {
        if (renamed[it.top] || skip[it.top] || r.Stop()) continue;
        std::wstring dst = tops[it.top] + it.rel.substr(Leaf(s.from[it.top]).size()); // the rest of its path under the new name
        if (it.dir) {
            if (!CreateDirectoryW(dst.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) r.Fail(Leaf(it.rel) + L": " + filejob::Why(GetLastError()));
            continue;
        }
        files.push_back(&it);
        dsts.push_back(std::move(dst));
    }
    std::vector<char> ok(files.size(), 0);
    bool spin = filejob::Spinning(s.to) || std::any_of(s.from.begin(), s.from.end(), [](const std::wstring& f) { return filejob::Spinning(f); });
    Pool(files, dsts, ok, filejob::Workers(spin), r);
    if (!move || r.Stop()) return; // a move called off keeps both: nothing is deleted that wasn't copied
    std::vector<char> clean(s.from.size(), 1);
    for (size_t i = 0; i < files.size(); ++i)
        if (!ok[i]) clean[files[i]->top] = 0;
    for (size_t t = 0; t < s.from.size(); ++t) {
        if (renamed[t] || skip[t] || !clean[t]) continue; // one file failed: the original stays whole
        Delete(items, t, s.from[t]);
        std::lock_guard<std::mutex> g(r.lock);
        r.st.moved.push_back({Plain(s.from[t]), Plain(tops[t])});
    }
}

void Work(FileJob::Run& r, FileJob::Spec& s) {
    for (auto& f : s.from) f = filejob::Long(f);
    if (!s.to.empty()) s.to = filejob::Long(s.to);
    while (s.to.size() > 7 && s.to.back() == L'\\') s.to.pop_back();
    if (s.kind == FileJob::kZip) filejob::Zip(r, s);
    else if (s.kind == FileJob::kConvert) filejob::Convert(r, s);
    else CopyMove(r, s);
}

}

void FileJob::Run::Doing(const std::wstring& name) {
    std::lock_guard<std::mutex> g(lock);
    st.now = name;
}

void FileJob::Run::Fail(const std::wstring& why) {
    ++failed;
    std::lock_guard<std::mutex> g(lock);
    if (st.error.empty()) st.error = why;
}

void FileJob::Run::Made(const std::wstring& path) {
    std::lock_guard<std::mutex> g(lock);
    st.made.push_back(Plain(path));
}

void FileJob::Run::Tell(bool now) {
    ULONGLONG t = GetTickCount64(), last = told.load();
    if (!now && t - last < kTellMs) return;
    if (!told.compare_exchange_strong(last, t) && !now) return; // another worker just told
    if (notify) PostMessageW(notify, msg, 0, 0);
}

namespace filejob {

std::vector<Item> List(const std::vector<std::wstring>& from, FileJob::Run& r) {
    std::vector<Item> out;
    for (size_t t = 0; t < from.size() && !r.Stop(); ++t) {
        WIN32_FILE_ATTRIBUTE_DATA a;
        if (!GetFileAttributesExW(from[t].c_str(), GetFileExInfoStandard, &a)) {
            r.Fail(Leaf(from[t]) + L": " + Why(GetLastError()));
            continue;
        }
        Item it;
        it.src = from[t];
        it.rel = Leaf(from[t]);
        it.attrs = a.dwFileAttributes;
        it.written = a.ftLastWriteTime;
        it.top = t;
        it.dir = (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        it.size = it.dir ? 0 : (uint64_t)a.nFileSizeHigh << 32 | a.nFileSizeLow;
        out.push_back(it);
        if (it.dir) Walk(it.src, it.rel, t, out, r);
    }
    uint64_t total = 0;
    uint32_t count = 0;
    for (const auto& it : out)
        if (!it.dir) total += it.size, ++count;
    std::lock_guard<std::mutex> g(r.lock);
    r.st.total = total;
    r.st.count = count;
    return out;
}

std::wstring Free(const std::wstring& dir, const std::wstring& name, std::unordered_set<std::wstring>* taken) {
    size_t dot = name.find_last_of(L'.');
    if (dot == 0) dot = std::wstring::npos; // ".gitignore" is all name
    std::wstring stem = dot == std::wstring::npos ? name : name.substr(0, dot), ext = dot == std::wstring::npos ? L"" : name.substr(dot);
    std::wstring path = dir + L"\\" + name;
    auto key = [](std::wstring p) {
        CharLowerBuffW(p.data(), (DWORD)p.size());
        return p;
    };
    for (int i = 2; GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES || (taken && taken->count(key(path))); ++i) {
        if (i > kNameTries) return L"";
        path = dir + L"\\" + stem + L" (" + std::to_wstring(i) + L")" + ext;
    }
    if (taken) taken->insert(key(path));
    return path;
}

std::wstring Long(const std::wstring& p) {
    if (p.rfind(L"\\\\?\\", 0) == 0) return p;
    if (p.rfind(L"\\\\", 0) == 0) return L"\\\\?\\UNC\\" + p.substr(2);
    return L"\\\\?\\" + p;
}

std::wstring Plain(const std::wstring& p) {
    if (p.rfind(L"\\\\?\\UNC\\", 0) == 0) return L"\\\\" + p.substr(8);
    if (p.rfind(L"\\\\?\\", 0) == 0) return p.substr(4);
    return p;
}

std::wstring Parent(const std::wstring& path) {
    size_t s = path.find_last_of(L'\\');
    return s == std::wstring::npos ? L"" : path.substr(0, s);
}

std::wstring Leaf(const std::wstring& path) {
    size_t s = path.find_last_of(L'\\');
    return s == std::wstring::npos ? path : path.substr(s + 1);
}

bool Spinning(const std::wstring& path) {
    wchar_t vol[MAX_PATH] = {}, name[MAX_PATH] = {};
    if (!GetVolumePathNameW(Plain(path).c_str(), vol, MAX_PATH) || !GetVolumeNameForVolumeMountPointW(vol, name, MAX_PATH)) return false; // a network share: many at once suits it
    std::wstring dev = name;
    if (!dev.empty() && dev.back() == L'\\') dev.pop_back();
    HANDLE h = CreateFileW(dev.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr); // no access asked: no admin needed
    if (h == INVALID_HANDLE_VALUE) return false;
    STORAGE_PROPERTY_QUERY q = {StorageDeviceSeekPenaltyProperty, PropertyStandardQuery};
    DEVICE_SEEK_PENALTY_DESCRIPTOR d = {};
    DWORD got = 0;
    bool ok = DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof q, &d, sizeof d, &got, nullptr);
    CloseHandle(h);
    return ok && d.IncursSeekPenalty;
}

unsigned Workers(bool spinning) {
    return spinning ? 1 : (std::clamp)(std::thread::hardware_concurrency(), kWorkersMin, kWorkersMax[mem::Now()]);
}

std::wstring Why(DWORD err) {
    wchar_t* text = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, err, 0, (LPWSTR)&text, 0, nullptr);
    std::wstring s = text ? text : L"error " + std::to_wstring(err);
    LocalFree(text);
    while (!s.empty() && (iswspace(s.back()) || s.back() == L'.')) s.pop_back();
    return s;
}

}

const wchar_t* FileJob::FormatName(int f) { return f >= 0 && f < kFormats ? kFormatNames[f] : L""; }

int FileJob::MediaOf(const std::wstring& path) {
    size_t dot = path.find_last_of(L'.'), slash = path.find_last_of(L'\\');
    if (dot == std::wstring::npos || (slash != std::wstring::npos && slash > dot)) return kNoMedia;
    std::wstring ext = path.substr(dot + 1);
    auto in = [&](const auto& list) { return std::any_of(std::begin(list), std::end(list), [&](const wchar_t* e) { return Lower(ext, e); }); };
    if (in(kPictures)) return kPicture;
    if (in(kVideos)) return kVideo;
    if (in(kSounds)) return kAudio;
    return Lower(ext, L"pdf") ? kDocument : kNoMedia;
}

int FileJob::FormatOf(const std::wstring& path) {
    size_t dot = path.find_last_of(L'.'), slash = path.find_last_of(L'\\');
    if (dot == std::wstring::npos || (slash != std::wstring::npos && slash > dot)) return -1;
    std::wstring ext = path.substr(dot + 1);
    if (Lower(ext, L"jpeg")) return kJpg; // the long spellings name the same format
    if (Lower(ext, L"tiff")) return kTiff;
    for (int f = 0; f < kFormats; ++f)
        if (Lower(ext, filejob::Ext(f))) return f;
    return -1;
}

bool FileJob::Fits(int media, int f) {
    switch (media) {
    case kPicture: return f <= kPdf;
    case kVideo: return f == kMp4 || f == kWmv || f == kGif || (f >= kMp3 && f <= kWma); // the sound alone too
    case kAudio: return f >= kMp3 && f <= kWma;
    case kDocument: return f == kPng || f == kJpg; // every page a picture
    default: return false;
    }
}

namespace {

std::vector<std::pair<HWND, std::wstring>> Explorers() { // each explorer window's showing tab and its folder on disk, by its frame
    std::vector<std::pair<HWND, std::wstring>> open;
    ComPtr<IShellWindows> wins;
    if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&wins)))) return open;
    long n = 0;
    wins->get_Count(&n);
    for (long i = 0; i < n; ++i) {
        VARIANT v = {};
        v.vt = VT_I4;
        v.lVal = i;
        ComPtr<IDispatch> d;
        if (FAILED(wins->Item(v, &d)) || !d) continue;
        ComPtr<IWebBrowserApp> app;
        ComPtr<IServiceProvider> sp;
        ComPtr<IShellBrowser> sb;
        ComPtr<IShellView> view;
        ComPtr<IFolderView> fv;
        ComPtr<IPersistFolder2> pf;
        SHANDLE_PTR frame = 0;
        HWND tab = nullptr;
        if (FAILED(d.As(&app)) || FAILED(app->get_HWND(&frame)) || FAILED(d.As(&sp)) || FAILED(sp->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&sb))))
            continue;
        if (SUCCEEDED(sb->GetWindow(&tab)) && tab && !IsWindowVisible(tab)) continue; // a tab in the background
        PIDLIST_ABSOLUTE pidl = nullptr;
        wchar_t path[MAX_PATH * 4] = {};
        if (SUCCEEDED(sb->QueryActiveShellView(&view)) && SUCCEEDED(view.As(&fv)) && SUCCEEDED(fv->GetFolder(IID_PPV_ARGS(&pf))) &&
            SUCCEEDED(pf->GetCurFolder(&pidl)) && SHGetPathFromIDListEx(pidl, path, (DWORD)std::size(path), GPFIDL_DEFAULT))
            open.push_back({(HWND)frame, path}); // this pc, home and the like have no folder on disk: left out
        CoTaskMemFree(pidl);
    }
    return open;
}

std::wstring Known(REFKNOWNFOLDERID id) {
    PWSTR p = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &p))) out = p;
    CoTaskMemFree(p);
    return out;
}

std::wstring ItemAt(POINT pt) { // the name of the file or folder icon under the point, in explorer or on the desktop
    ComPtr<IUIAutomation> ua;
    ComPtr<IUIAutomationElement> el;
    if (FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&ua))) || FAILED(ua->ElementFromPoint(pt, &el)) || !el) return L"";
    ComPtr<IUIAutomationTreeWalker> up;
    ua->get_ControlViewWalker(&up);
    for (int depth = 0; el && depth < kItemDepth; ++depth) { // the name's text sits inside the item
        CONTROLTYPEID type = 0;
        el->get_CurrentControlType(&type);
        if (type == UIA_ListItemControlTypeId || type == UIA_DataItemControlTypeId) {
            BSTR name = nullptr;
            std::wstring out;
            if (SUCCEEDED(el->get_CurrentName(&name)) && name) out = name;
            SysFreeString(name);
            return out;
        }
        ComPtr<IUIAutomationElement> parent;
        if (!up || FAILED(up->GetParentElement(el.Get(), &parent))) break;
        el = parent;
    }
    return L"";
}

}

std::wstring FileJob::FolderAt(POINT pt, HWND skip) {
    HWND w = WindowFromPoint(pt), root = w ? GetAncestor(w, GA_ROOT) : nullptr;
    if (!root || root == skip) return L"";
    wchar_t cls[64] = {};
    GetClassNameW(root, cls, (int)std::size(cls));
    std::wstring dir;
    if (!wcscmp(cls, L"Progman") || !wcscmp(cls, L"WorkerW")) dir = Known(FOLDERID_Desktop);
    else
        for (const auto& [frame, path] : Explorers())
            if (frame == root) dir = path;
    if (dir.empty()) return L"";
    std::wstring item = ItemAt(pt);
    if (!item.empty()) { // over a folder's icon: into it, as explorer would
        std::wstring in = dir + (dir.back() == L'\\' ? L"" : L"\\") + item;
        DWORD a = GetFileAttributesW(in.c_str());
        if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) return in;
    }
    return dir;
}

std::wstring FileJob::FrontFolder(HWND skip) {
    std::vector<std::pair<HWND, std::wstring>> open = Explorers();
    for (HWND w = GetTopWindow(nullptr); w; w = GetWindow(w, GW_HWNDNEXT)) { // front to back
        if (w == skip || !IsWindowVisible(w) || IsIconic(w)) continue;
        BOOL cloaked = FALSE;
        if (SUCCEEDED(DwmGetWindowAttribute(w, DWMWA_CLOAKED, &cloaked, sizeof cloaked)) && cloaked) continue; // on another desktop
        for (const auto& [frame, path] : open)
            if (frame == w) return path;
    }
    return L"";
}

std::wstring FileJob::PickFolder(HWND owner) {
    ComPtr<IFileOpenDialog> dlg;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return L"";
    FILEOPENDIALOGOPTIONS o = 0;
    dlg->GetOptions(&o);
    dlg->SetOptions(o | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    dlg->SetTitle(L"Where should it go?");
    ComPtr<IShellItem> item;
    PWSTR path = nullptr;
    if (FAILED(dlg->Show(owner)) || FAILED(dlg->GetResult(&item)) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) return L"";
    std::wstring out = path;
    CoTaskMemFree(path);
    return out;
}

FileJob::~FileJob() {
    if (run) run->cancel = true; // the worker holds its own share and finishes on its own
}

bool FileJob::Start(Spec s, HWND notify, UINT msg) {
    if (run || s.from.empty() || (s.kind != kConvert && s.to.empty())) return false;
    auto r = std::make_shared<Run>();
    r->notify = notify;
    r->msg = msg;
    r->st.kind = s.kind;
    r->st.running = true;
    r->st.to = s.to;
    run = r;
    std::thread([r, s = std::move(s)]() mutable {
        HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        Work(*r, s);
        if (SUCCEEDED(co)) CoUninitialize();
        {
            std::lock_guard<std::mutex> g(r->lock);
            r->st.running = false;
            r->st.done = true;
            r->st.cancelled = r->Stop();
            r->st.now.clear();
        }
        r->Tell(true);
    }).detach();
    return true;
}

void FileJob::Cancel() {
    if (run) run->cancel = true;
}

FileJob::State FileJob::Now() const {
    if (!run) return {};
    std::lock_guard<std::mutex> g(run->lock);
    State s = run->st;
    s.bytes = (std::min)(run->bytes.load(), s.total);
    s.files = run->files;
    s.failed = run->failed;
    return s;
}

bool FileJob::Busy() const { return run != nullptr; }

void FileJob::Seen() {
    if (run && !Now().running) run.reset();
}

}
