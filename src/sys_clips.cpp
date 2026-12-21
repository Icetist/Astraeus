// The clips on disk. Listing reads the folders and windows' own idea of each file's length; pictures come from windows'
// thumbnails, or from decoding the frame wanted when scrubbing; a trim copies the kept stretch as it is, without encoding it
// again, so it's instant and loses nothing. Deleting sends to the recycle bin.
#include "sys_clips.h"

#include "clipedit.h"
#include "sys_clip.h"
#include "sys_frames.h"
#include "sys_render.h"

#include <codecapi.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mftransform.h>
#include <propkey.h>
#include <propvarutil.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <strmif.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <mutex>
#include <thread>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "propsys.lib")

using Microsoft::WRL::ComPtr;

namespace sys::clips {
namespace {

constexpr LONGLONG kSec = 10000000;
constexpr int64_t kFileTimeToUnix = 11644473600LL; // seconds from 1601 to 1970
constexpr size_t kNameMax = 120;
constexpr DWORD kSettleMs = 400; // a burst of changes, a clip being written or a folder emptied, counts once
constexpr double kShrinkFill = 0.95; // of the limit the bitrate aims for: the container and a busy scene need room
constexpr double kShrinkAgain = 0.97; // a second try aims this far under what would just have fitted
constexpr int kShrinkPasses = 2;
constexpr double kShrinkPeak = 1.3; // a busy moment may take this much over the average: more would risk the limit
constexpr UINT kShrinkAudio = 12000; // aac at 96 kbit/s
constexpr UINT kShrinkMinVideo = 250000, kShrinkMaxVideo = 25000000; // below the first there's no picture left to see; past the last nobody sees more
constexpr double kHalfRateBits = 0.6; // half the pictures take this share of the bits, not half: each is further from the one before
constexpr double kRateSlack = 1.25; // a clip this far over a rate is thinned out to it; closer, it's that rate, measured unevenly
constexpr double kSlotSlack = 0.25; // a picture this much of a slot early still belongs to it
constexpr double kBufferSecs = 2; // how long the bitrate is averaged over: hard pictures borrow from easy ones
constexpr double kKeySecs = 2; // between keyframes: closer ones cost bits, further ones make jumping about slow
constexpr UINT32 kBestLook = 80, kLightLook = 33; // the encoder's quality against its speed, 0..100; light on the processor or beside a game
constexpr DWORD kMostTransforms = 4;
constexpr int kKeyLook = 600; // samples read looking for a trim's keyframe: ten seconds at 60, past any keyframe gap a clip has
constexpr int64_t kPartAge = 3600, kSmallAge = 24 * 3600; // seconds: an unfinished clip untouched for that long is nobody's any more, and a small copy has long been pasted
constexpr wchar_t kSmallDir[] = L"Astraeus clips"; // in windows' temp folder

void StartMf() {
    static std::once_flag once;
    std::call_once(once, [] { MFStartup(MF_VERSION, MFSTARTUP_LITE); });
}

int64_t Unix(const FILETIME& ft) {
    ULARGE_INTEGER u{{ft.dwLowDateTime, ft.dwHighDateTime}};
    return (int64_t)(u.QuadPart / kSec) - kFileTimeToUnix;
}

double ShellLength(const std::wstring& path) { // windows keeps it in the file's properties: no decoding
    ComPtr<IShellItem2> item;
    ULONGLONG d = 0;
    if (FAILED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&item))) || FAILED(item->GetUInt64(PKEY_Media_Duration, &d))) return 0;
    return (double)d / kSec;
}

void Gather(const std::wstring& dir, const std::wstring& game, std::vector<Clip>& out) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*.mp4").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        Clip c;
        c.path = dir + L"\\" + fd.cFileName;
        c.game = game;
        c.name = fd.cFileName;
        if (c.name.size() > 4) c.name.resize(c.name.size() - 4);
        c.when = Unix(fd.ftLastWriteTime);
        c.bytes = ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        out.push_back(std::move(c));
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

bool FromBitmap(HBITMAP bmp, Picture& out) {
    BITMAP bm{};
    if (!GetObjectW(bmp, sizeof(bm), &bm) || bm.bmWidth <= 0 || bm.bmHeight == 0) return false;
    UINT w = (UINT)bm.bmWidth, h = (UINT)std::abs(bm.bmHeight);
    BITMAPINFO bi{};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), (LONG)w, -(LONG)h, 1, 32, BI_RGB}; // top-down
    out.px.assign((size_t)w * h, 0);
    HDC dc = GetDC(nullptr);
    bool ok = GetDIBits(dc, bmp, 0, h, out.px.data(), &bi, DIB_RGB_COLORS) == (int)h;
    ReleaseDC(nullptr, dc);
    if (!ok) return false;
    for (uint32_t& p : out.px) p |= 0xFF000000; // a video's picture is opaque, whatever the alpha says
    out.w = w, out.h = h;
    return true;
}

}

std::wstring Root() {
    PWSTR videos = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Videos, KF_FLAG_CREATE, nullptr, &videos))) dir = std::wstring(videos) + L"\\Astraeus";
    CoTaskMemFree(videos);
    return dir;
}

std::wstring SafeName(std::wstring s) {
    for (wchar_t& ch : s)
        if (wcschr(L"\\/:*?\"<>|", ch) || ch < 32) ch = L' ';
    while (!s.empty() && (s.back() == L' ' || s.back() == L'.')) s.pop_back(); // windows drops a trailing dot or space anyway
    while (!s.empty() && s.front() == L' ') s.erase(s.begin());
    if (s.size() > kNameMax) s.resize(kNameMax);
    return s.empty() ? L"Game" : s;
}

std::wstring FolderOf(const std::wstring& game) {
    std::wstring root = Root();
    return root.empty() ? root : root + L"\\" + SafeName(game);
}

std::vector<Clip> List(const std::wstring& game, size_t max) {
    std::vector<Clip> out;
    std::wstring root = Root();
    if (root.empty()) return out;
    if (!game.empty()) {
        Gather(FolderOf(game), SafeName(game), out);
    } else {
        Gather(root, L"", out); // clips kept before they went in folders
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((root + L"\\*").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && fd.cFileName[0] != L'.') Gather(root + L"\\" + fd.cFileName, fd.cFileName, out);
            while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
    std::sort(out.begin(), out.end(), [](const Clip& a, const Clip& b) { return a.when > b.when; });
    if (out.size() > max) out.resize(max);
    for (Clip& c : out) c.secs = ShellLength(c.path);
    return out;
}

bool Thumb(const std::wstring& path, UINT px, Picture& out) {
    ComPtr<IShellItemImageFactory> f;
    HBITMAP bmp = nullptr;
    if (FAILED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&f))) || FAILED(f->GetImage({(LONG)px, (LONG)px}, SIIGBF_BIGGERSIZEOK | SIIGBF_THUMBNAILONLY, &bmp))) return false;
    bool ok = FromBitmap(bmp, out);
    DeleteObject(bmp);
    return ok;
}

namespace {

ComPtr<IMFSourceReader> RgbReader(const std::wstring& path, UINT maxW, UINT32& w, UINT32& h) { // decoded and turned into rgb for us, made small by windows when it can
    ComPtr<IMFAttributes> attr;
    MFCreateAttributes(&attr, 1);
    attr->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
    ComPtr<IMFSourceReader> r;
    if (FAILED(MFCreateSourceReaderFromURL(path.c_str(), attr.Get(), &r))) return nullptr;
    r->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    r->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
    ComPtr<IMFMediaType> native, want, got;
    UINT32 nw = 0, nh = 0;
    if (SUCCEEDED(r->GetNativeMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &native))) MFGetAttributeSize(native.Get(), MF_MT_FRAME_SIZE, &nw, &nh);
    MFCreateMediaType(&want);
    want->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    want->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    bool scaled = false;
    if (nw && nh && nw > maxW) { // scaled as it's converted: far less to copy and read
        UINT32 sw = maxW & ~1u, sh = (UINT32)((double)nh * sw / nw) & ~1u;
        MFSetAttributeSize(want.Get(), MF_MT_FRAME_SIZE, sw, (std::max)(sh, 2u));
        scaled = SUCCEEDED(r->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, want.Get()));
        if (!scaled) want->DeleteItem(MF_MT_FRAME_SIZE);
    }
    if (!scaled && FAILED(r->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, want.Get()))) return nullptr;
    if (FAILED(r->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &got)) || FAILED(MFGetAttributeSize(got.Get(), MF_MT_FRAME_SIZE, &w, &h)) || !w || !h) return nullptr;
    return r;
}

bool Grab(IMFSourceReader* r, UINT32 w, UINT32 h, double at, UINT maxW, Picture& out, bool key = false); // key: the first picture the seek gives, its keyframe

}

void Frames(const std::wstring& path, const std::vector<double>& at, UINT maxW, const std::function<void(size_t, Picture&&)>& got) {
    StartMf();
    UINT32 w = 0, h = 0;
    ComPtr<IMFSourceReader> r = RgbReader(path, maxW, w, h);
    for (size_t i = 0; i < at.size(); ++i) {
        Picture p;
        if (!r || !Grab(r.Get(), w, h, at[i], maxW, p)) { // a reader that lost its way: a fresh one, once, for this picture
            r = RgbReader(path, maxW, w, h);
            if (!r || !Grab(r.Get(), w, h, at[i], maxW, p)) continue;
        }
        got(i, std::move(p));
    }
}

bool Frame(const std::wstring& path, double at, UINT maxW, Picture& out) {
    StartMf();
    UINT32 w = 0, h = 0;
    ComPtr<IMFSourceReader> r = RgbReader(path, maxW, w, h);
    return r && Grab(r.Get(), w, h, at, maxW, out);
}

bool KeyFrame(const std::wstring& path, double at, UINT maxW, Picture& out) {
    StartMf();
    UINT32 w = 0, h = 0;
    ComPtr<IMFSourceReader> r = RgbReader(path, maxW, w, h);
    return r && Grab(r.Get(), w, h, at, maxW, out, true);
}

double KeyAt(const std::wstring& path, double at) {
    StartMf();
    ComPtr<IMFSourceReader> r;
    if (const HRESULT hr = MFCreateSourceReaderFromURL(path.c_str(), nullptr, &r); FAILED(hr)) { // native samples: nothing is decoded, as a trim reads them
        wchar_t say[96];
        swprintf_s(say, L"clips: opening the clip to find a trim's keyframe failed, 0x%08X\n", (unsigned)hr);
        OutputDebugStringW(say);
        return -1;
    }
    r->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    r->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
    const LONGLONG start = (LONGLONG)((std::max)(at, 0.0) * kSec);
    PROPVARIANT pos;
    InitPropVariantFromInt64(start, &pos);
    r->SetCurrentPosition(GUID_NULL, pos); // the same seek Trim makes
    PropVariantClear(&pos);
    for (int guard = 0; guard < kKeyLook; ++guard) {
        DWORD idx = 0, flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> s;
        if (const HRESULT hr = r->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &idx, &flags, &ts, &s); FAILED(hr)) {
            wchar_t say[96];
            swprintf_s(say, L"clips: reading for a trim's keyframe failed, 0x%08X\n", (unsigned)hr);
            OutputDebugStringW(say);
            return -1;
        }
        if (flags & (MF_SOURCE_READERF_ENDOFSTREAM | MF_SOURCE_READERF_ERROR)) return -1;
        if (s && MFGetAttributeUINT32(s.Get(), MFSampleExtension_CleanPoint, FALSE)) return (double)(std::min)(ts, start) / kSec; // as Trim takes time zero
    }
    return -1;
}

namespace {

bool Grab(IMFSourceReader* r, UINT32 w, UINT32 h, double at, UINT maxW, Picture& out, bool key) {
    LONGLONG target = (LONGLONG)((std::max)(at, 0.0) * kSec);
    PROPVARIANT pos;
    InitPropVariantFromInt64(target, &pos);
    r->SetCurrentPosition(GUID_NULL, pos); // lands on the keyframe before: decoded forward from there
    PropVariantClear(&pos);
    ComPtr<IMFMediaType> native;
    UINT32 fn = 60, fd = 1;
    if (SUCCEEDED(r->GetNativeMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &native))) MFGetAttributeRatio(native.Get(), MF_MT_FRAME_RATE, &fn, &fd);
    const LONGLONG half = frames::HalfFrame(fn, fd);
    ComPtr<IMFSample> keep;
    for (int guard = 0; guard < 600; ++guard) { // ten seconds of frames at most
        DWORD idx = 0, flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> s;
        if (FAILED(r->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &idx, &flags, &ts, &s)) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) break;
        if (!s) continue;
        if (keep && !frames::Shows(ts, target, half)) break; // past the moment: the one before is it, by the rule the studio and a clip made again use
        keep = s; // the first is kept whatever its time: nothing comes before it
        if (key) break; // the keyframe the seek landed on is the answer
    }
    if (!keep) return false;
    ComPtr<IMFMediaBuffer> buf;
    if (FAILED(keep->ConvertToContiguousBuffer(&buf))) return false;
    BYTE* data = nullptr;
    LONG pitch = (LONG)w * 4;
    ComPtr<IMF2DBuffer> b2;
    bool locked2d = SUCCEEDED(buf.As(&b2)) && SUCCEEDED(b2->Lock2D(&data, &pitch));
    DWORD len = 0;
    if (!locked2d && FAILED(buf->Lock(&data, nullptr, &len))) return false;
    float scale = (std::min)(1.0f, (float)maxW / w);
    out.w = (std::max)(1u, (UINT)(w * scale)), out.h = (std::max)(1u, (UINT)(h * scale));
    out.px.resize((size_t)out.w * out.h);
    for (UINT y = 0; y < out.h; ++y) { // nearest pixel: a scrub preview, not the clip
        const BYTE* row = data + (LONG)((UINT)(y / scale)) * pitch;
        for (UINT x = 0; x < out.w; ++x) {
            uint32_t p;
            std::memcpy(&p, row + (size_t)(UINT)(x / scale) * 4, 4);
            out.px[(size_t)y * out.w + x] = p | 0xFF000000;
        }
    }
    if (locked2d) b2->Unlock2D();
    else buf->Unlock();
    return true;
}

}

double Length(const std::wstring& path) {
    StartMf();
    ComPtr<IMFSourceReader> r;
    if (FAILED(MFCreateSourceReaderFromURL(path.c_str(), nullptr, &r))) return 0;
    PROPVARIANT d;
    PropVariantInit(&d);
    double secs = SUCCEEDED(r->GetPresentationAttribute((DWORD)MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &d)) ? (double)d.uhVal.QuadPart / kSec : 0;
    PropVariantClear(&d);
    return secs;
}

bool Trim(const std::wstring& path, double from, double to, const std::wstring& out, std::wstring& why, std::atomic<int>* percent, std::atomic<bool>* cancel, double* began) {
    StartMf();
    if (to - from < 0.5) return why = L"Too short to keep", false;
    ComPtr<IMFSourceReader> r;
    if (FAILED(MFCreateSourceReaderFromURL(path.c_str(), nullptr, &r))) return why = L"The clip couldn't be opened", false;
    ComPtr<IMFAttributes> attr;
    MFCreateAttributes(&attr, 2);
    attr->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
    attr->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4); // an mp4 whatever it's called: written as .part, then renamed
    ComPtr<IMFSinkWriter> w;
    if (FAILED(MFCreateSinkWriterFromURL(out.c_str(), nullptr, attr.Get(), &w))) return why = L"The new clip couldn't be written", false;
    DWORD map[8];
    bool isVideo[8] = {}, hasVideo = false;
    DWORD streams = 0;
    for (DWORD s = 0; s < 8; ++s) { // every stream as it is: the same type in and out, so nothing is encoded again
        ComPtr<IMFMediaType> t;
        if (FAILED(r->GetNativeMediaType(s, 0, &t))) break;
        r->SetStreamSelection(s, TRUE);
        GUID major{};
        t->GetGUID(MF_MT_MAJOR_TYPE, &major);
        isVideo[s] = major == MFMediaType_Video;
        hasVideo = hasVideo || isVideo[s];
        if (FAILED(w->AddStream(t.Get(), &map[s])) || FAILED(w->SetInputMediaType(map[s], t.Get(), nullptr))) return why = L"This clip's format can't be trimmed", false;
        streams = s + 1;
    }
    if (!streams || FAILED(w->BeginWriting())) return why = L"The new clip couldn't be started", false;
    PROPVARIANT pos;
    InitPropVariantFromInt64((LONGLONG)(from * kSec), &pos);
    r->SetCurrentPosition(GUID_NULL, pos);
    PropVariantClear(&pos);
    const LONGLONG start = (LONGLONG)(from * kSec), end = (LONGLONG)(to * kSec);
    LONGLONG base = -1;
    bool wrote = false;
    struct Held {
        DWORD stream;
        LONGLONG ts;
        ComPtr<IMFSample> s;
    };
    std::vector<Held> held; // sound read before the first picture: where the clip starts isn't known yet
    auto put = [&](DWORD stream, LONGLONG ts, IMFSample* s) {
        if (ts < base) return true; // sound from before the keyframe
        MoveSample(s, ts - base);
        wrote = true;
        return SUCCEEDED(w->WriteSample(map[stream], s));
    };
    auto begin = [&](LONGLONG at) { // time zero found: what was held goes first
        base = at;
        for (const Held& x : held)
            if (!put(x.stream, x.ts, x.s.Get())) return false;
        held.clear();
        return true;
    };
    auto anyOn = [&] {
        for (DWORD i = 0; i < streams; ++i) {
            BOOL on = FALSE;
            r->GetStreamSelection(i, &on);
            if (on) return true;
        }
        return false;
    };
    for (;;) {
        if (cancel && *cancel) return why = kStopped, false;
        DWORD idx = 0, flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> s;
        if (const HRESULT hr = r->ReadSample((DWORD)MF_SOURCE_READER_ANY_STREAM, 0, &idx, &flags, &ts, &s); FAILED(hr)) { // a piece of it must not pass for the whole
            wchar_t say[80];
            swprintf_s(say, L"clips: a trim's read failed, 0x%08X\n", (unsigned)hr);
            OutputDebugStringW(say);
            return why = L"The clip couldn't be read", false;
        }
        if (flags & MF_SOURCE_READERF_ERROR) return OutputDebugStringW(L"clips: a trim's reader reported an error\n"), why = L"The clip couldn't be read", false;
        bool done = (flags & MF_SOURCE_READERF_ENDOFSTREAM) || (s && ts > end); // this stream has given all it will
        if (done && idx < streams) {
            r->SetStreamSelection(idx, FALSE);
            if (!anyOn()) break;
            continue;
        }
        if (!s || idx >= streams) continue;
        if (base < 0 && !isVideo[idx]) { // an early sound can't say where it starts: the keyframe would fall before it and be lost
            held.push_back({idx, ts, s});
            continue;
        }
        if (base < 0 && !MFGetAttributeUINT32(s.Get(), MFSampleExtension_CleanPoint, FALSE)) continue; // time zero is the first keyframe's: a picture before it can't be shown
        if ((base < 0 && !begin((std::min)(ts, start))) || !put(idx, ts, s.Get())) return why = L"The disk is full or the clip couldn't be written", false; // the keyframe the seek landed on; a clip whose picture starts late keeps its sound from start
        if (percent && isVideo[idx] && end > start) *percent = (int)(std::clamp)(100.0 * (ts - start) / (end - start), 0.0, 100.0);
    }
    if (base < 0 && hasVideo) return why = L"There's no picture to keep in that stretch", false; // sound alone isn't the clip
    if (base < 0 && !held.empty() && !begin(held.front().ts)) return why = L"The disk is full or the clip couldn't be written", false;
    if (!wrote || FAILED(w->Finalize())) return why = L"The new clip couldn't be finished", false;
    if (began) *began = (double)base / kSec;
    return true;
}

bool Rename(const std::wstring& path, const std::wstring& name, std::wstring& newPath, std::wstring& why) {
    std::wstring clean = SafeName(name);
    size_t slash = path.find_last_of(L'\\');
    newPath = (slash == std::wstring::npos ? L"" : path.substr(0, slash + 1)) + clean + L".mp4";
    if (newPath == path) return true;
    if (GetFileAttributesW(newPath.c_str()) != INVALID_FILE_ATTRIBUTES) return why = L"A clip already has that name", false;
    if (!MoveFileExW(path.c_str(), newPath.c_str(), 0)) return why = L"It couldn't be renamed: is it open somewhere?", false;
    return true;
}

bool Recycle(const std::wstring& path) {
    std::wstring from = path + L'\0'; // the list ends with a second nul
    SHFILEOPSTRUCTW op{};
    op.wFunc = FO_DELETE;
    op.pFrom = from.c_str();
    op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
    return SHFileOperationW(&op) == 0 && !op.fAnyOperationsAborted;
}

bool Copy(HWND owner, const std::wstring& path) {
    size_t bytes = sizeof(DROPFILES) + (path.size() + 2) * sizeof(wchar_t);
    HGLOBAL files = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
    HGLOBAL effect = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DWORD));
    if (!files || !effect) {
        if (files) GlobalFree(files);
        if (effect) GlobalFree(effect);
        return false;
    }
    auto* df = static_cast<DROPFILES*>(GlobalLock(files));
    df->pFiles = sizeof(DROPFILES);
    df->fWide = TRUE;
    std::memcpy(reinterpret_cast<BYTE*>(df) + sizeof(DROPFILES), path.c_str(), path.size() * sizeof(wchar_t));
    GlobalUnlock(files);
    *static_cast<DWORD*>(GlobalLock(effect)) = DROPEFFECT_COPY; // pasted, it's copied: the clip stays here
    GlobalUnlock(effect);
    if (!OpenClipboard(owner)) {
        GlobalFree(files), GlobalFree(effect);
        return false;
    }
    EmptyClipboard();
    bool ok = SetClipboardData(CF_HDROP, files) != nullptr;
    if (!ok) GlobalFree(files);
    if (!SetClipboardData(RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT), effect)) GlobalFree(effect);
    CloseClipboard();
    return ok;
}

void Watch(HWND notify, UINT msg) {
    static std::once_flag once;
    std::call_once(once, [notify, msg] {
        std::wstring root = Root();
        if (root.empty()) return;
        SHCreateDirectoryExW(nullptr, root.c_str(), nullptr);
        std::thread([root, notify, msg] { // asleep in windows until the folder changes: costs nothing meanwhile
            HANDLE h = FindFirstChangeNotificationW(root.c_str(), TRUE, FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME);
            if (h == INVALID_HANDLE_VALUE) return;
            while (WaitForSingleObject(h, INFINITE) == WAIT_OBJECT_0) {
                Sleep(kSettleMs);
                if (!FindNextChangeNotification(h)) break;
                while (WaitForSingleObject(h, 0) == WAIT_OBJECT_0 && FindNextChangeNotification(h)) {
                }
                PostMessageW(notify, msg, 1, 0);
            }
            FindCloseChangeNotification(h);
        }).detach();
    });
}

namespace {

struct Rung { // one way of asking for an encoder
    UINT32 profile; // 0: whatever it likes
    bool extras, labels;
};
constexpr Rung kRungs[] = {{eAVEncH264VProfile_High, true, true}, {eAVEncH264VProfile_High, false, true}, {eAVEncH264VProfile_High, false, false}, {eAVEncH264VProfile_Main, false, false}, {0, false, false}};

void Label(IMFMediaType* t, IMFMediaType* source) { // which colours the numbers mean: unsaid, every player guesses for itself. the clip's own, or hd video's
    const struct {
        const GUID* key;
        UINT32 hd;
    } marks[] = {{&MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709}, {&MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709}, {&MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709}, {&MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235}};
    for (const auto& m : marks) {
        UINT32 own = source ? MFGetAttributeUINT32(source, *m.key, 0) : 0; // 0 is "unknown" for all four
        t->SetUINT32(*m.key, own ? own : m.hd);
    }
}

ULONG PerKey(const Encode& how) { return (ULONG)(std::max)(1.0, (double)how.fn / how.fd * kKeySecs); }

void Tune(IMFSinkWriter* w, DWORD stream, const Encode& how) { // the encoder's own controls, for one that didn't take them with its type. what it refuses, it refuses
    ComPtr<IMFSinkWriterEx> ex;
    if (FAILED(w->QueryInterface(IID_PPV_ARGS(&ex)))) return;
    for (DWORD i = 0; i < kMostTransforms; ++i) { // a converter can sit in front of it
        GUID cat{};
        ComPtr<IMFTransform> mft;
        ComPtr<ICodecAPI> api;
        ComPtr<IMFAttributes> about;
        if (FAILED(ex->GetTransformForStream(stream, i, &cat, &mft))) return;
        if (cat != MFT_CATEGORY_VIDEO_ENCODER || FAILED(mft.As(&api))) continue;
        bool card = SUCCEEDED(mft->GetAttributes(&about)) && about && MFGetAttributeUINT32(about.Get(), MF_TRANSFORM_ASYNC, 0) != 0; // every graphics card's is asynchronous, the processor's isn't
        auto set = [&](const GUID& key, ULONG v) {
            VARIANT var;
            VariantInit(&var);
            var.vt = VT_UI4, var.ulVal = v;
            api->SetValue(&key, &var);
        };
        set(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_PeakConstrainedVBR);
        set(CODECAPI_AVEncCommonMeanBitRate, how.bits);
        set(CODECAPI_AVEncCommonMaxBitRate, (ULONG)(how.bits * how.peak));
        set(CODECAPI_AVEncCommonBufferSize, (ULONG)(how.bits * kBufferSecs / 8));
        set(CODECAPI_AVEncMPVGOPSize, PerKey(how));
        set(CODECAPI_AVEncCommonQualityVsSpeed, card && !how.gentle ? kBestLook : kLightLook);
        VARIANT on;
        VariantInit(&on);
        on.vt = VT_BOOL, on.boolVal = VARIANT_TRUE;
        api->SetValue(&CODECAPI_AVEncH264CABACEnable, &on); // smaller for the same picture; microsoft's own encoder has it off
        return;
    }
}

}

bool OpenWriter(const std::wstring& out, const Encode& how, IMFMediaType* in, IMFMediaType* source, IMFSinkWriter** writer, DWORD& stream, std::wstring& why) {
    for (const Rung& rung : kRungs) { // a new writer each time: a stream can't be taken out of one
        ComPtr<IMFAttributes> wa, extras;
        MFCreateAttributes(&wa, 2); // throttling stays on: a slow encoder holds the decoding back instead of raw frames piling up in memory
        wa->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE); // the graphics card encodes
        wa->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4); // an mp4 whatever it's called: written as .part, then renamed
        ComPtr<IMFSinkWriter> w;
        if (FAILED(MFCreateSinkWriterFromURL(out.c_str(), nullptr, wa.Get(), &w))) return why = L"The new clip couldn't be written", false;
        ComPtr<IMFMediaType> h264, fed;
        MFCreateMediaType(&h264);
        h264->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        h264->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        h264->SetUINT32(MF_MT_AVG_BITRATE, how.bits);
        h264->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        if (rung.profile) h264->SetUINT32(MF_MT_MPEG2_PROFILE, rung.profile); // unasked, it's baseline: more bits for the same picture
        MFSetAttributeSize(h264.Get(), MF_MT_FRAME_SIZE, how.w, how.h);
        MFSetAttributeRatio(h264.Get(), MF_MT_FRAME_RATE, how.fn, how.fd);
        MFSetAttributeRatio(h264.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        MFCreateMediaType(&fed);
        in->CopyAllItems(fed.Get());
        MFSetAttributeRatio(fed.Get(), MF_MT_FRAME_RATE, how.fn, how.fd); // the same either side: nothing in between converts it
        if (rung.labels) Label(h264.Get(), source), Label(fed.Get(), source);
        if (rung.extras && SUCCEEDED(MFCreateAttributes(&extras, 5))) { // given with the type, as some encoders take them no later
            extras->SetUINT32(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_PeakConstrainedVBR);
            extras->SetUINT32(CODECAPI_AVEncCommonMaxBitRate, (UINT32)(how.bits * how.peak));
            extras->SetUINT32(CODECAPI_AVEncCommonBufferSize, (UINT32)(how.bits * kBufferSecs / 8)); // in bytes
            extras->SetUINT32(CODECAPI_AVEncMPVGOPSize, PerKey(how));
            extras->SetUINT32(CODECAPI_AVEncCommonQualityVsSpeed, how.gentle ? kLightLook : kBestLook);
        }
        if (FAILED(w->AddStream(h264.Get(), &stream)) || FAILED(w->SetInputMediaType(stream, fed.Get(), extras.Get()))) continue;
        Tune(w.Get(), stream, how);
        *writer = w.Detach();
        return true;
    }
    return why = L"No encoder took the clip", false;
}

UINT RoundRate(UINT fn, UINT fd) {
    constexpr double kAbout30 = 33, kAbout60 = 75; // a clip recorded at 30 never averages more than about that; over 75 it was 120
    double fps = fd ? (double)fn / fd : 60;
    return fps <= kAbout30 ? 30u : fps <= kAbout60 ? 60u : 120u;
}

void MoveSample(IMFSample* s, LONGLONG to) {
    LONGLONG was = to;
    UINT64 decode = 0;
    s->GetSampleTime(&was);
    if (SUCCEEDED(s->GetUINT64(MFSampleExtension_DecodeTimestamp, &decode))) s->SetUINT64(MFSampleExtension_DecodeTimestamp, (UINT64)((LONGLONG)decode + to - was));
    s->SetSampleTime(to);
}

namespace {

struct Size { // what a small copy can be with at least this many bits a second
    double bits;
    UINT tall, fps;
};
constexpr Size kSizes[] = {{8e6, 1080, 60}, {5e6, 900, 60}, {3e6, 720, 60}, {1.8e6, 720, 30}, {0.9e6, 540, 30}, {0, 480, 30}};

const Size& SizeFor(UINT bits, bool slow) { // slow: the clip is at 30 itself, so a row made for 60 takes fewer bits
    for (const Size& s : kSizes)
        if (bits >= s.bits * (slow && s.fps > 30 ? kHalfRateBits : 1)) return s;
    return kSizes[std::size(kSizes) - 1];
}

uint64_t BytesOf(const std::wstring& path) { // 0: not there
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    return GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa) ? ((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow : 0;
}

bool ShrinkOnce(const std::wstring& path, const std::wstring& out, double secs, UINT vbit, std::atomic<int>* percent, std::atomic<bool>* cancel, bool gentle, std::wstring& why, const clipedit::Edit* edit,
                const std::vector<float>* sound0) {
    ComPtr<IMFAttributes> ra;
    MFCreateAttributes(&ra, 1);
    ra->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE); // decoded, scaled and turned to nv12 for the encoder
    ComPtr<IMFSourceReader> r;
    if (FAILED(MFCreateSourceReaderFromURL(path.c_str(), ra.Get(), &r))) return why = L"The clip couldn't be opened", false;
    ComPtr<IMFMediaType> native;
    UINT32 w = 0, h = 0, fn = 60, fd = 1;
    if (FAILED(r->GetNativeMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &native)) || FAILED(MFGetAttributeSize(native.Get(), MF_MT_FRAME_SIZE, &w, &h)) || !w || !h)
        return why = L"The clip has no picture", false;
    MFGetAttributeRatio(native.Get(), MF_MT_FRAME_RATE, &fn, &fd);
    if (!fn || !fd) fn = 60, fd = 1;
    if (edit) {
        int ow = 0, oh = 0;
        clipedit::OutSize(edit->shape, (int)w, (int)h, ow, oh);
        w = (UINT32)ow, h = (UINT32)oh;
    }
    const Size& size = SizeFor(vbit, RoundRate(fn, fd) <= 30);
    double most = size.tall * size.tall * 16 / 9.0, px = (double)w * h; // by how many pixels, so a tall or square clip stays as sharp as a wide one
    if (px > most) { // fewer pixels for fewer bits: it stays sharp
        double k = std::sqrt(most / px);
        w = (UINT32)std::lround(w * k / 2) * 2, h = (UINT32)std::lround(h * k / 2) * 2;
    }
    w = (std::max)(w & ~1u, 2u), h = (std::max)(h & ~1u, 2u);
    bool thin = (double)fn / fd > size.fps * kRateSlack; // more pictures than it has bits for: thinned out by time
    if (thin) fn = size.fps, fd = 1;
    clipedit::Edit whole;
    clipedit::Init(whole, secs);
    sys::render::SmallCopy copy;
    copy.w = w, copy.h = h, copy.fps = (std::min)(RoundRate(fn, fd), size.fps), copy.bits = vbit, copy.peak = kShrinkPeak, copy.soundBytes = kShrinkAudio;
    copy.cardOnly = !edit; // without an edit, what follows is the better way on the processor
    const sys::render::Made made = sys::render::MakeCopy(path, edit ? *edit : whole, sound0, copy, out, percent, why, cancel, gentle);
    if (made != sys::render::Made::NotThisWay) return made == sys::render::Made::Yes;
    why.clear();
    ComPtr<IMFMediaType> nv12, pcm, aac, readerPcm, nvIn;
    MFCreateMediaType(&nv12);
    nv12->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    nv12->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    MFSetAttributeSize(nv12.Get(), MF_MT_FRAME_SIZE, w, h);
    if (FAILED(r->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, nv12.Get())) || FAILED(r->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &nvIn)))
        return why = L"The clip couldn't be decoded", false;
    MFCreateMediaType(&pcm);
    pcm->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    pcm->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    pcm->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    bool sound = SUCCEEDED(r->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, pcm.Get())) &&
                 SUCCEEDED(r->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, &readerPcm));
    r->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    r->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
    if (sound) r->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE); // the first track: the game and the voice together
    Encode how;
    how.w = w, how.h = h, how.fn = fn, how.fd = fd, how.bits = vbit, how.peak = kShrinkPeak, how.gentle = gentle;
    ComPtr<IMFSinkWriter> sw;
    DWORD vs = 0, as = 0;
    if (!OpenWriter(out, how, nvIn.Get(), native.Get(), &sw, vs, why)) return false;
    if (sound) {
        UINT32 rate = MFGetAttributeUINT32(readerPcm.Get(), MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000), ch = MFGetAttributeUINT32(readerPcm.Get(), MF_MT_AUDIO_NUM_CHANNELS, 2);
        MFCreateMediaType(&aac);
        aac->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        aac->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
        aac->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, rate);
        aac->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, ch);
        aac->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        aac->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, kShrinkAudio);
        sound = SUCCEEDED(sw->AddStream(aac.Get(), &as)) && SUCCEEDED(sw->SetInputMediaType(as, readerPcm.Get(), nullptr));
        if (!sound) r->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, FALSE);
    }
    if (FAILED(sw->BeginWriting())) return why = L"The small copy couldn't be started", false;
    bool videoDone = false, audioDone = !sound;
    LONGLONG slotWas = -1;
    while (!videoDone || !audioDone) {
        if (cancel && *cancel) return why = kStopped, false;
        DWORD idx = 0, flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> s;
        if (FAILED(r->ReadSample((DWORD)MF_SOURCE_READER_ANY_STREAM, 0, &idx, &flags, &ts, &s))) return why = L"The clip couldn't be read", false;
        ComPtr<IMFMediaType> t;
        GUID major{};
        if (SUCCEEDED(r->GetCurrentMediaType(idx, &t))) t->GetGUID(MF_MT_MAJOR_TYPE, &major);
        bool video = major == MFMediaType_Video;
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
            bool& done = video ? videoDone : audioDone;
            if (!done) sw->NotifyEndOfSegment(video ? vs : as); // the other stream doesn't wait for more of this one
            done = true;
            continue;
        }
        if (flags & MF_SOURCE_READERF_STREAMTICK) sw->SendStreamTick(video ? vs : as, ts);
        if (!s) continue;
        if (video && percent) *percent = (int)(std::clamp)(100.0 * ts / (secs * kSec), 0.0, 100.0);
        if (video && thin) { // the first picture in each of the slower rate's slots, set on the slot so they come evenly
            LONGLONG slot = (LONGLONG)std::floor((double)ts * size.fps / kSec + kSlotSlack);
            if (slot <= slotWas) continue;
            slotWas = slot;
            s->SetSampleTime(slot * kSec / size.fps);
            s->SetSampleDuration(kSec / size.fps);
        }
        if (FAILED(sw->WriteSample(video ? vs : as, s.Get()))) return why = L"The small copy couldn't be written", false;
    }
    if (FAILED(sw->Finalize())) return why = L"The small copy couldn't be finished", false;
    return true;
}

std::wstring UpTo(double secs) { // "90 s", "3 min": rounded down, so a clip of that length fits
    return secs < 120 ? std::to_wstring((int)secs) + L" s" : std::to_wstring((int)(secs / 60)) + L" min";
}

}

bool Shrink(const std::wstring& path, uint64_t maxBytes, std::wstring& out, std::wstring& why, std::atomic<int>* percent, std::atomic<bool>* cancel, bool gentle, const clipedit::Edit* edit,
            const std::vector<float>* finished) {
    uint64_t bytes = BytesOf(path);
    if (!edit && bytes && (!maxBytes || bytes <= maxBytes)) return out = path, true; // fits already: nothing looks better than the clip itself
    Behind behind;
    StartMf();
    double secs = edit ? clipedit::OutLength(*edit) : Length(path);
    if (secs <= 0) return why = L"The clip couldn't be read", false;
    const double room = (double)maxBytes * 8 * kShrinkFill, sound = kShrinkAudio * 8.0; // bits to fill, and the sound's a second
    if ((kShrinkMinVideo + sound) * secs > room) // even the worst picture worth having is too big: said now, not after encoding it
        return why = L"Too long for " + std::to_wstring(maxBytes / 1000000) + L" MB. Pick up to " + UpTo(room / (kShrinkMinVideo + sound)), false;
    wchar_t tmp[MAX_PATH];
    if (!GetTempPathW(MAX_PATH, tmp)) return why = L"There's nowhere to put the small copy", false;
    std::wstring dir = std::wstring(tmp) + kSmallDir;
    CreateDirectoryW(dir.c_str(), nullptr);
    size_t slash = path.find_last_of(L'\\');
    out = dir + L"\\" + path.substr(slash + 1, path.size() - slash - 5) + L" (small).mp4";
    double bits = (std::clamp)(room / (std::max)(secs, 1.0) - sound, (double)kShrinkMinVideo, (double)kShrinkMaxVideo);
    for (int pass = 0; pass < kShrinkPasses; ++pass) {
        DeleteFileW(out.c_str());
        if (!ShrinkOnce(path, out, secs, (UINT)bits, percent, cancel, gentle, why, edit, finished)) return DeleteFileW(out.c_str()), false;
        if (cancel && *cancel) return DeleteFileW(out.c_str()), why = kStopped, false; // esc as the last of it was written
        uint64_t got = BytesOf(out);
        if (got && got <= maxBytes) return true;
        if (!got) break;
        bits *= (double)maxBytes / got * kShrinkAgain; // a busy clip came out too big: made once more, by as much as it missed
    }
    DeleteFileW(out.c_str());
    return why = L"It couldn't be made small enough. Trim it shorter and try again", false;
}

namespace {

int64_t UnixNow() {
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    return Unix(now);
}

std::vector<std::wstring> OlderThan(const std::wstring& dir, const wchar_t* which, int64_t secs) { // plain files there, last written that long ago
    std::vector<std::wstring> out;
    const int64_t before = UnixNow() - secs;
    WIN32_FIND_DATAW fd;
    const HANDLE h = FindFirstFileW((dir + L"\\" + which).c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && Unix(fd.ftLastWriteTime) < before) out.push_back(dir + L"\\" + fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return out;
}

void TidyParts(const std::wstring& dir) { // clips cut off as they were written: by a crash, or the pc going off
    constexpr wchar_t kPart[] = L".part", kMp4[] = L".mp4";
    constexpr size_t kPartLen = std::size(kPart) - 1, kMp4Len = std::size(kMp4) - 1;
    for (const std::wstring& part : OlderThan(dir, L"*.mp4.part", kPartAge)) {
        double secs = 0;
        if (!clip::Finished(part, secs)) {
            DeleteFileW(part.c_str());
            continue;
        }
        const std::wstring stem = part.substr(0, part.size() - kPartLen - kMp4Len); // whole, and only its name was missing: nothing is lost
        std::wstring to = stem + kMp4;
        for (int n = 2; GetFileAttributesW(to.c_str()) != INVALID_FILE_ATTRIBUTES; ++n) to = stem + L" " + std::to_wstring(n) + kMp4;
        MoveFileExW(part.c_str(), to.c_str(), 0);
    }
}

bool OnClipboard(std::vector<std::wstring>& files) { // the files on it. false: another program has it open just now
    if (!IsClipboardFormatAvailable(CF_HDROP)) return true;
    if (!OpenClipboard(nullptr)) return false;
    if (const auto drop = static_cast<HDROP>(GetClipboardData(CF_HDROP))) {
        const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0); // all of them: how many
        for (UINT i = 0; i < count; ++i) {
            std::wstring file((size_t)DragQueryFileW(drop, i, nullptr, 0) + 1, L'\0');
            file.resize(DragQueryFileW(drop, i, file.data(), (UINT)file.size()));
            files.push_back(std::move(file));
        }
    }
    CloseClipboard();
    return true;
}

void TidySmall(const std::vector<std::wstring>& kept) {
    wchar_t tmp[MAX_PATH];
    if (!GetTempPathW(MAX_PATH, tmp)) return;
    for (const std::wstring& file : OlderThan(std::wstring(tmp) + kSmallDir, L"*", kSmallAge)) // one still open stays: windows won't delete it
        if (std::none_of(kept.begin(), kept.end(), [&](const std::wstring& k) { return !_wcsicmp(k.c_str(), file.c_str()); })) DeleteFileW(file.c_str());
}

}

void Tidy() {
    std::thread([] {
        std::vector<std::wstring> kept;
        const bool known = OnClipboard(kept); // first, at full speed: nobody else can paste while it's open
        SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN); // the disk too: anything else goes first
        if (known) TidySmall(kept);
        const std::wstring root = Root();
        if (root.empty()) return;
        TidyParts(root);
        WIN32_FIND_DATAW fd;
        const HANDLE h = FindFirstFileW((root + L"\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return;
        do {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && fd.cFileName[0] != L'.') TidyParts(root + L"\\" + fd.cFileName);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }).detach();
}

void Show(const std::wstring& path) {
    PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(path.c_str());
    if (!pidl) return;
    SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0);
    ILFree(pidl);
}

}
