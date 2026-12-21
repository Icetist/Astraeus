// The studio's paused pictures. One worker thread owns a source reader on the studio's own device, so the decoder's pictures
// stay on the card: each one wanted is copied out of the decoder's texture at once by the video processor (a shader can't
// read the decoder's textures on every chip), made small, and kept, a second's worth around the playhead. The ui thread puts
// the best kept one into the studio's picture texture with the video processor too. A target in the same second ahead is
// decoded on to; anywhere else the reader seeks to the keyframe before it. Where the card can't decode the clip, windows'
// decoder on the processor gives rgb, and a drag shows keyframes, the exact picture following at rest.
#include "sys_frames.h"

#include <d3d11_4.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <propvarutil.h>
#include <shlobj.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <limits>
#include <mutex>
#include <new>
#include <thread>

#include "mem.h"

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "propsys.lib")

using Microsoft::WRL::ComPtr;

namespace sys::frames {
namespace {

constexpr DWORD kVideo = (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM;
constexpr UINT kKeptW = 960, kKeptH = 540; // a dragged or stepped picture at most this big: nv12, 0.78 MB. the exact one at full size follows at rest
constexpr size_t kKeptCount[] = {60, 30, 15}; // by mem::Level: about a second around the playhead
constexpr uint64_t kKeptBytes[] = {47ull << 20, 24ull << 20, 12ull << 20}; // and never more than this: on the processor's way they're full size
constexpr size_t kKeptLeast = 2;
constexpr int64_t kOnward = kSec; // a target this far ahead is decoded on to, not sought
constexpr int64_t kSlowKeys = 2 * kSec; // keyframes further apart than this: a drag shows them, not the exact picture
constexpr int kEmptyReads = 1000; // reads that gave neither a picture nor the end: the reader has lost its way
constexpr uint64_t kCacheMost = 50ull << 20; // timeline pictures kept on disk, every clip's together
constexpr uint32_t kCacheMagic = 0x50525453, kCacheVersion = 1; // "STRP"
constexpr uint32_t kCacheSide = 4096; // a cached picture bigger than this is a broken file
constexpr std::chrono::seconds kIdleLetGo{8}; // nothing asked for this long: the decoder and its surfaces go, opened again when a picture is wanted
constexpr uint64_t kFnvBasis = 1469598103934665603ull, kFnvPrime = 1099511628211ull;

void StartMf() {
    static std::once_flag once;
    std::call_once(once, [] { MFStartup(MF_VERSION, MFSTARTUP_LITE); });
}

void Trace(const wchar_t* step, HRESULT hr) { // each step that failed said once, where a debugger or a bench sees it
    static std::mutex m;
    static std::vector<const wchar_t*> said;
    {
        std::lock_guard<std::mutex> lock(m);
        if (std::find(said.begin(), said.end(), step) != said.end()) return;
        said.push_back(step);
    }
    wchar_t say[200];
    swprintf_s(say, L"frames: %s failed, 0x%08X\n", step, (unsigned)hr);
    OutputDebugStringW(say);
}

struct Alone { // what one blit sets stays set until it has drawn: no other thread on the device meanwhile
    ID3D11Multithread* mt;
    explicit Alone(ID3D11Multithread* m) : mt(m) { mt->Enter(); }
    ~Alone() { mt->Leave(); }
    Alone(const Alone&) = delete;
    Alone& operator=(const Alone&) = delete;
};

struct Rec { // one kept picture on the card
    int64_t ts = 0, dur = 0; // dur: to the next picture, from the file where it was read
    ComPtr<ID3D11Texture2D> tex;
    UINT w = 0, h = 0;
    bool nv12 = false, big = false; // big: the clip's own size
    bool first = false, last = false; // the clip has nothing before or after it
    uint64_t id = 0;
};

bool Answers(const Rec& r, int64_t want, int64_t half) { // r is the picture for want, by the one rule
    return r.tex && (Shows(r.ts, want, half) || r.first) && (!Shows(r.ts + r.dur, want, half) || r.last);
}

struct Pic { // a picture read on the way, its length known once the next one was read
    IMFSample* s = nullptr;
    int64_t ts = 0, dur = 0;
    bool answer = false, first = false, last = false, lead = false, sure = false; // lead: the first after a seek, a keyframe; sure: dur is the file's
};

uint64_t Fnv(const void* p, size_t n, uint64_t h) {
    const auto* b = static_cast<const uint8_t*>(p);
    for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * kFnvPrime;
    return h;
}

std::wstring CacheDir() { // %LOCALAPPDATA%\Astraeus\strips
    PWSTR base = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &base))) dir = std::wstring(base) + L"\\Astraeus\\strips";
    CoTaskMemFree(base);
    return dir;
}

std::wstring CacheFile(const std::wstring& clip, UINT px, const std::vector<double>& times) { // by the clip's path, size and last write, and the moments: a clip saved over, or a zoomed timeline, is another
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    const std::wstring dir = CacheDir();
    if (dir.empty() || !GetFileAttributesExW(clip.c_str(), GetFileExInfoStandard, &fa)) return {};
    const uint64_t facts[] = {((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow, ((uint64_t)fa.ftLastWriteTime.dwHighDateTime << 32) | fa.ftLastWriteTime.dwLowDateTime, px, times.size(), kCacheVersion};
    const uint64_t h = Fnv(times.data(), times.size() * sizeof(double), Fnv(facts, sizeof(facts), Fnv(clip.data(), clip.size() * sizeof(wchar_t), kFnvBasis)));
    wchar_t name[32];
    swprintf_s(name, L"\\%016llx.strip", (unsigned long long)h);
    return dir + name;
}

bool ReadCache(const std::wstring& file, size_t count, UINT px, std::vector<sys::clips::Picture>& out) { // px: no picture wider was ever written, so a broken file can't ask for much memory
    HANDLE f = CreateFileW(file.c_str(), GENERIC_READ | FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    auto read = [&](void* p, size_t n) {
        DWORD got = 0;
        return n <= MAXDWORD && ReadFile(f, p, (DWORD)n, &got, nullptr) && got == n;
    };
    uint32_t head[3] = {};
    bool ok = read(head, sizeof(head)) && head[0] == kCacheMagic && head[1] == kCacheVersion && head[2] == count;
    out.assign(ok ? count : 0, {});
    for (size_t i = 0; ok && i < count; ++i) {
        uint32_t wh[2] = {};
        ok = read(wh, sizeof(wh)) && wh[0] && wh[1] && wh[0] <= px && wh[1] <= kCacheSide;
        if (!ok) break;
        out[i].w = wh[0], out[i].h = wh[1];
        out[i].px.resize((size_t)wh[0] * wh[1]);
        ok = read(out[i].px.data(), out[i].px.size() * sizeof(uint32_t));
    }
    if (ok) { // used now: the last to go when the folder is trimmed
        FILETIME now;
        GetSystemTimeAsFileTime(&now);
        SetFileTime(f, nullptr, nullptr, &now);
    }
    CloseHandle(f);
    if (!ok) out.clear();
    return ok;
}

void TrimCache(const std::wstring& dir) { // the oldest go until what's left fits
    struct One {
        std::wstring path;
        uint64_t bytes, when;
    };
    std::vector<One> all;
    uint64_t total = 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*.strip").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        const uint64_t bytes = ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        all.push_back({dir + L"\\" + fd.cFileName, bytes, ((uint64_t)fd.ftLastWriteTime.dwHighDateTime << 32) | fd.ftLastWriteTime.dwLowDateTime});
        total += bytes;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (total <= kCacheMost) return;
    std::sort(all.begin(), all.end(), [](const One& a, const One& b) { return a.when < b.when; });
    for (const One& o : all) {
        if (total <= kCacheMost) break;
        if (DeleteFileW(o.path.c_str())) total -= o.bytes;
    }
}

void WriteCache(const std::wstring& file, const std::vector<sys::clips::Picture>& pics) {
    if (file.empty()) return;
    const std::wstring dir = file.substr(0, file.find_last_of(L'\\'));
    CreateDirectoryW(dir.substr(0, dir.find_last_of(L'\\')).c_str(), nullptr); // %LOCALAPPDATA%\Astraeus, if this is the first thing in it
    CreateDirectoryW(dir.c_str(), nullptr);
    const std::wstring part = file + L".part"; // never half a file under the real name
    HANDLE f = CreateFileW(part.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return Trace(L"writing the timeline's pictures to disk", HRESULT_FROM_WIN32(GetLastError()));
    auto write = [&](const void* p, size_t n) {
        DWORD put = 0;
        return n <= MAXDWORD && WriteFile(f, p, (DWORD)n, &put, nullptr) && put == n;
    };
    const uint32_t head[3] = {kCacheMagic, kCacheVersion, (uint32_t)pics.size()};
    bool ok = write(head, sizeof(head));
    for (const sys::clips::Picture& p : pics) {
        const uint32_t wh[2] = {p.w, p.h};
        ok = ok && write(wh, sizeof(wh)) && write(p.px.data(), p.px.size() * sizeof(uint32_t));
    }
    const DWORD err = ok ? 0 : GetLastError();
    CloseHandle(f);
    if (!ok || !MoveFileExW(part.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        Trace(L"writing the timeline's pictures to disk", HRESULT_FROM_WIN32(ok ? GetLastError() : err));
        DeleteFileW(part.c_str());
        return;
    }
    TrimCache(dir);
}

}

int64_t HalfFrame(UINT fn, UINT fd) { return kSec / sys::clips::RoundRate(fn, fd) / 2; }

struct Frames::Impl {
    // set before the worker starts, then only read
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ictx;
    ComPtr<ID3D11Multithread> mt;
    std::wstring path;
    HWND to = nullptr;
    UINT msg = 0;
    ComPtr<IMFDXGIDeviceManager> manager;
    // set by the worker before state goes to 1, then only read: the ui thread uses them too
    ComPtr<ID3D11VideoDevice> vdev;
    ComPtr<ID3D11VideoContext> vctx;
    ComPtr<ID3D11VideoProcessorEnumerator> vpEnum;
    ComPtr<ID3D11VideoProcessor> vpWork, vpShow; // one each: what one thread sets never meets the other's blit
    UINT w = 0, h = 0; // the picture, without the decoder's padding
    int64_t half = kSec / 120;
    bool bt709 = true, fullRange = false;
    bool cpu = false; // windows' decoder on the processor: rgb in memory
    // the worker's own
    ComPtr<IMFSourceReader> r;
    UINT fn = 60, fd = 1, kw = 0, kh = 0;
    bool keptNv12 = false, bgraIn = false;
    size_t keepMost = kKeptLeast;
    bool posValid = false, seeked = false, lastFirst = false, lastLead = false;
    int64_t nextTs = 0, seekAt = 0, keyAt = -1, keyGap = 0;
    uint64_t ids = 0;
    int stripPass = 2; // -1 the disk looked at, 0 keyframes, 1 the exact ones, 2 done
    size_t stripNext = 0;
    uint64_t stripDoing = 0;
    std::vector<sys::clips::Picture> stripDone;
    std::wstring stripFile;
    // shared, under mu
    mutable std::mutex mu;
    std::condition_variable cv;
    bool stop = false, drop = false;
    double wantAt = 0;
    Want wantHow = Want::Exact;
    uint64_t wantSerial = 0, servedSerial = 0;
    std::vector<Rec> kept;
    Rec full;
    std::vector<Rec> strips;
    std::vector<double> stripAt;
    UINT stripPx = 0;
    bool stripKeep = true; // false: a zoomed timeline's, never written to disk
    std::function<void(size_t, sys::clips::Picture&&)> stripGot;
    uint64_t stripSerial = 0;
    std::atomic<int> state{0}; // 0 opening, 1 live, -1 never
    // the ui thread's
    ComPtr<ID3D11Texture2D> outFor;
    ComPtr<ID3D11VideoProcessorOutputView> outView;
    uint64_t shownId = 0;
    int64_t shownTs = 0;
    std::thread worker;

    void Post() const { PostMessageW(to, msg, 0, 0); }

    D3D11_VIDEO_PROCESSOR_COLOR_SPACE Space(bool yuv) const { // rgb: all zero, 0..255
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE c{};
        if (yuv) c.YCbCr_Matrix = bt709 ? 1u : 0u, c.Nominal_Range = fullRange ? D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255 : D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        return c;
    }

    bool Blit(ID3D11VideoProcessor* vp, ID3D11Texture2D* from, UINT slice, const RECT& src, bool yuvIn, ID3D11VideoProcessorOutputView* out, const RECT& dst, bool yuvOut) const {
        const Alone alone(mt.Get());
        ComPtr<ID3D11VideoProcessorInputView> view;
        const D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC vd{0, D3D11_VPIV_DIMENSION_TEXTURE2D, {0, slice}};
        if (const HRESULT hr = vdev->CreateVideoProcessorInputView(from, vpEnum.Get(), &vd, &view); FAILED(hr)) return Trace(L"a picture's input view", hr), false;
        const D3D11_VIDEO_PROCESSOR_COLOR_SPACE inSpace = Space(yuvIn), outSpace = Space(yuvOut); // not 'in': Frames' own member has that name
        vctx->VideoProcessorSetStreamColorSpace(vp, 0, &inSpace);
        vctx->VideoProcessorSetOutputColorSpace(vp, &outSpace);
        vctx->VideoProcessorSetStreamSourceRect(vp, 0, TRUE, &src);
        vctx->VideoProcessorSetStreamDestRect(vp, 0, TRUE, &dst);
        vctx->VideoProcessorSetOutputTargetRect(vp, TRUE, &dst); // what's outside, the studio's clear rim, is left as it is
        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE, stream.pInputSurface = view.Get();
        if (const HRESULT hr = vctx->VideoProcessorBlt(vp, out, 0, 1, &stream); FAILED(hr)) return Trace(L"the video processor's blit", hr), false;
        return true;
    }

    bool MakeTex(UINT tw, UINT th, bool nv12, const D3D11_SUBRESOURCE_DATA* init, ComPtr<ID3D11Texture2D>& tex) const {
        D3D11_TEXTURE2D_DESC d{tw, th, 1, 1, nv12 ? DXGI_FORMAT_NV12 : DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
        if (SUCCEEDED(dev->CreateTexture2D(&d, init, &tex))) return true;
        d.BindFlags = D3D11_BIND_RENDER_TARGET; // the video processor only draws into it
        if (const HRESULT hr = dev->CreateTexture2D(&d, init, &tex); FAILED(hr)) return Trace(L"a kept picture's texture", hr), false;
        return true;
    }

    // the reader
    bool OpenReader(bool gpu) { // again after Drop: the same clip, so what was learnt the first time stays
        r.Reset();
        posValid = false;
        ComPtr<IMFAttributes> a;
        MFCreateAttributes(&a, 1);
        if (gpu) a->SetUnknown(MF_SOURCE_READER_D3D_MANAGER, manager.Get()); // decoded on the studio's own device, handed over as its textures
        else a->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE); // decoded and made rgb by windows
        if (const HRESULT hr = MFCreateSourceReaderFromURL(path.c_str(), a.Get(), &r); FAILED(hr)) return Trace(gpu ? L"opening the clip on the card" : L"opening the clip", hr), false;
        r->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
        r->SetStreamSelection(kVideo, TRUE);
        ComPtr<IMFMediaType> native, want, got;
        UINT32 nw = 0, nh = 0;
        if (const HRESULT hr = r->GetNativeMediaType(kVideo, 0, &native); FAILED(hr) || FAILED(MFGetAttributeSize(native.Get(), MF_MT_FRAME_SIZE, &nw, &nh)) || !nw || !nh)
            return Trace(L"the clip's picture size", hr), r.Reset(), false;
        nw &= ~1u, nh &= ~1u;
        MFCreateMediaType(&want);
        want->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        want->SetGUID(MF_MT_SUBTYPE,gpu ? MFVideoFormat_NV12 : MFVideoFormat_RGB32);
        if (!gpu) MFSetAttributeSize(want.Get(), MF_MT_FRAME_SIZE, nw, nh); // without the decoder's padding
        HRESULT hr = r->SetCurrentMediaType(kVideo, nullptr, want.Get());
        if (FAILED(hr) && !gpu) want->DeleteItem(MF_MT_FRAME_SIZE), hr = r->SetCurrentMediaType(kVideo, nullptr, want.Get());
        if (FAILED(hr)) return Trace(gpu ? L"nv12 from the card's decoder" : L"rgb from the clip", hr), r.Reset(), false;
        if (!gpu && (FAILED(r->GetCurrentMediaType(kVideo, &got)) || FAILED(MFGetAttributeSize(got.Get(), MF_MT_FRAME_SIZE, &nw, &nh)) || !nw || !nh)) return r.Reset(), false;
        if (state == 0) { // learnt once; the ui thread reads them once it's live
            w = nw, h = nh;
            MFGetAttributeRatio(native.Get(), MF_MT_FRAME_RATE, &fn, &fd);
            if (!fn || !fd) fn = 60, fd = 1;
            half = HalfFrame(fn, fd);
            bt709 = MFGetAttributeUINT32(native.Get(), MF_MT_YUV_MATRIX, nh >= 720 ? (UINT32)MFVideoTransferMatrix_BT709 : (UINT32)MFVideoTransferMatrix_BT601) != (UINT32)MFVideoTransferMatrix_BT601;
            fullRange = MFGetAttributeUINT32(native.Get(), MF_MT_VIDEO_NOMINAL_RANGE, 0) == (UINT32)MFNominalRange_0_255;
        }
        return true;
    }

    bool EnsureReader() { return r || OpenReader(!cpu); }

    void SeekTo(double t) { // lands on the keyframe at or before: read forward from there
        const int64_t at = std::llround((std::max)(t, 0.0) * kSec);
        PROPVARIANT pos;
        InitPropVariantFromInt64(at, &pos);
        if (const HRESULT hr = r->SetCurrentPosition(GUID_NULL, pos); FAILED(hr)) Trace(L"a seek", hr);
        PropVariantClear(&pos);
        posValid = false, seeked = true, seekAt = at, keyAt = -1;
    }

    int64_t EstDur(IMFSample* s) const { // the file's own length for a picture whose next one isn't read yet
        LONGLONG d = 0;
        return s && SUCCEEDED(s->GetSampleDuration(&d)) && d > 0 ? d : 2 * half;
    }

    int Read(ComPtr<IMFSample>& s, int64_t& ts) { // 1 a picture, 0 the end, -1 a failure
        for (int empty = 0; empty < kEmptyReads; ++empty) {
            DWORD flags = 0;
            LONGLONG t = 0;
            s.Reset();
            if (const HRESULT hr = r->ReadSample(kVideo, 0, nullptr, &flags, &t, &s); FAILED(hr)) {
                Trace(L"reading a picture", hr);
                posValid = false;
                return -1;
            }
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
                posValid = false;
                return 0;
            }
            if (!s) continue; // a gap in the stream, nothing to show
            ts = t;
            lastLead = seeked, lastFirst = seeked && t > seekAt; // the keyframe before landed after: nothing comes before it
            seeked = false;
            posValid = true, nextTs = t + EstDur(s.Get());
            if (MFGetAttributeUINT32(s.Get(), MFSampleExtension_CleanPoint, 0)) {
                if (keyAt >= 0 && t > keyAt) keyGap = (std::max)(keyGap, t - keyAt);
                keyAt = t;
            }
            return 1;
        }
        Trace(L"reading a picture (only empty reads)", E_FAIL);
        posValid = false;
        return -1;
    }

    bool OnCard() { // the decoder really is the card's: its pictures are textures
        ComPtr<IMFSample> s;
        int64_t ts = 0;
        ComPtr<IMFMediaBuffer> b;
        ComPtr<IMFDXGIBuffer> on;
        if (Read(s, ts) <= 0 || FAILED(s->GetBufferByIndex(0, &b)) || FAILED(b.As(&on))) {
            OutputDebugStringW(L"frames: the clip decodes on the processor\n");
            return false;
        }
        SeekTo(0);
        return true;
    }

    bool MakeProcessors(bool nv12In) {
        vpEnum.Reset(), vpWork.Reset(), vpShow.Reset();
        const D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE, {fn, fd}, w, h, {fn, fd}, w, h, D3D11_VIDEO_USAGE_PLAYBACK_NORMAL};
        if (const HRESULT hr = vdev->CreateVideoProcessorEnumerator(&cd, &vpEnum); FAILED(hr)) return Trace(L"the video processor", hr), false;
        UINT nv12 = 0, bgra = 0, fmt = 0;
        vpEnum->CheckVideoProcessorFormat(DXGI_FORMAT_NV12, &nv12);
        vpEnum->CheckVideoProcessorFormat(DXGI_FORMAT_B8G8R8A8_UNORM, &bgra);
        bgraIn = (bgra & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT) != 0;
        keptNv12 = !cpu && (nv12 & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT) && SUCCEEDED(dev->CheckFormatSupport(DXGI_FORMAT_NV12, &fmt)) && (fmt & D3D11_FORMAT_SUPPORT_RENDER_TARGET);
        const bool shows = (bgra & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT) && (keptNv12 ? (nv12 & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT) != 0 : bgraIn);
        if (!shows || (nv12In && !(nv12 & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT))) return Trace(L"the video processor's formats", E_NOTIMPL), false;
        for (ComPtr<ID3D11VideoProcessor>* vp : {std::addressof(vpWork), std::addressof(vpShow)}) { // comptr's own & gives the raw pointer's address
            if (const HRESULT hr = vdev->CreateVideoProcessor(vpEnum.Get(), 0, vp->ReleaseAndGetAddressOf()); FAILED(hr)) return Trace(L"the video processor", hr), false;
            vctx->VideoProcessorSetStreamFrameFormat(vp->Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
            vctx->VideoProcessorSetStreamAutoProcessingMode(vp->Get(), 0, FALSE); // no driver's idea of nicer colours
            vctx->VideoProcessorSetOutputAlphaFillMode(vp->Get(), D3D11_VIDEO_PROCESSOR_ALPHA_FILL_MODE_OPAQUE, 0);
        }
        return true;
    }

    bool Open() {
        if (const HRESULT hr = dev.As(&vdev); FAILED(hr)) return Trace(L"the video device", hr), false;
        if (const HRESULT hr = ictx.As(&vctx); FAILED(hr)) return Trace(L"the video context", hr), false;
        bool gpu = manager && OpenReader(true) && OnCard() && MakeProcessors(true);
        if (!gpu) {
            cpu = true;
            if (!OpenReader(false) || !MakeProcessors(false)) return false;
        }
        if (cpu) {
            kw = w, kh = h; // in memory at full size: kept as they are
        } else {
            const double s = (std::min)({1.0, (double)kKeptW / w, (double)kKeptH / h});
            kw = (std::max)(2u, (UINT)std::lround(w * s) & ~1u), kh = (std::max)(2u, (UINT)std::lround(h * s) & ~1u);
        }
        const uint64_t bytes = keptNv12 ? (uint64_t)kw * kh * 3 / 2 : (uint64_t)kw * kh * 4;
        const mem::Level lvl = mem::Now();
        keepMost = (std::clamp)((size_t)(std::min)((uint64_t)kKeptCount[lvl], kKeptBytes[lvl] / (std::max)(bytes, (uint64_t)1)), kKeptLeast, kKeptCount[lvl]);
        return true;
    }

    // pictures off the decoder
    bool Copy(IMFSample* s, UINT ow, UINT oh, bool nv12, Rec& out) { // the decoder's picture out of its texture at once, made ow x oh
        if (cpu) return Upload(s, out);
        ComPtr<IMFMediaBuffer> b;
        ComPtr<IMFDXGIBuffer> on;
        ComPtr<ID3D11Texture2D> tex;
        UINT sub = 0;
        if (const HRESULT hr = s->GetBufferByIndex(0, &b); FAILED(hr)) return Trace(L"a picture's buffer", hr), false;
        if (const HRESULT hr = b.As(&on); FAILED(hr)) return Trace(L"a picture on the card", hr), false;
        if (FAILED(on->GetResource(IID_PPV_ARGS(&tex))) || FAILED(on->GetSubresourceIndex(&sub))) return Trace(L"a picture's texture", E_FAIL), false;
        D3D11_TEXTURE2D_DESC sd{};
        tex->GetDesc(&sd);
        const UINT slice = sd.MipLevels ? sub / sd.MipLevels : sub; // the decoder's pictures are slices of one array
        if (!MakeTex(ow, oh, nv12, nullptr, out.tex)) return false;
        ComPtr<ID3D11VideoProcessorOutputView> view;
        const D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{D3D11_VPOV_DIMENSION_TEXTURE2D, {0}};
        if (const HRESULT hr = vdev->CreateVideoProcessorOutputView(out.tex.Get(), vpEnum.Get(), &ovd, &view); FAILED(hr)) return Trace(L"a kept picture's output view", hr), out.tex.Reset(), false;
        if (!Blit(vpWork.Get(), tex.Get(), slice, RECT{0, 0, (LONG)w, (LONG)h}, true, view.Get(), RECT{0, 0, (LONG)ow, (LONG)oh}, nv12)) return out.tex.Reset(), false;
        out.w = ow, out.h = oh, out.nv12 = nv12, out.big = ow == w && oh == h, out.id = ++ids;
        return true;
    }

    bool Pixels(IMFSample* s, std::vector<uint32_t>& px) const { // the processor's rgb picture, top-down and opaque
        ComPtr<IMFMediaBuffer> b;
        if (const HRESULT hr = s->ConvertToContiguousBuffer(&b); FAILED(hr)) return Trace(L"a picture in memory", hr), false;
        BYTE* data = nullptr;
        LONG pitch = (LONG)w * 4;
        DWORD len = 0;
        ComPtr<IMF2DBuffer> b2;
        const bool two = SUCCEEDED(b.As(&b2)) && SUCCEEDED(b2->Lock2D(&data, &pitch)); // pitch below zero: bottom-up, data the top row all the same
        if (!two && FAILED(b->Lock(&data, nullptr, &len))) return false;
        const bool fits = two || (size_t)len >= (size_t)w * h * 4;
        if (fits) {
            px.resize((size_t)w * h);
            for (UINT y = 0; y < h; ++y) std::memcpy(&px[(size_t)y * w], data + (ptrdiff_t)y * pitch, (size_t)w * 4);
            for (uint32_t& p : px) p |= 0xFF000000; // a video's picture is opaque, whatever the alpha says
        }
        if (two) b2->Unlock2D();
        else b->Unlock();
        return fits;
    }

    bool Upload(IMFSample* s, Rec& out) { // the processor's picture onto the card, where the studio draws from
        std::vector<uint32_t> px;
        if (!Pixels(s, px)) return false;
        const D3D11_SUBRESOURCE_DATA init{px.data(), w * 4, 0};
        if (!MakeTex(w, h, false, &init, out.tex)) return false;
        out.w = w, out.h = h, out.nv12 = false, out.big = true, out.id = ++ids;
        return true;
    }

    bool FromPicture(const sys::clips::Picture& p, Rec& out) { // a timeline picture onto the card: it stands in until the real one is in
        if (!bgraIn || p.px.empty()) return false;
        const D3D11_SUBRESOURCE_DATA init{p.px.data(), p.w * 4, 0};
        if (!MakeTex(p.w, p.h, false, &init, out.tex)) return false;
        out.w = p.w, out.h = p.h, out.nv12 = false, out.big = false, out.id = ++ids;
        return true;
    }

    bool ReadBack(ID3D11Texture2D* tex, UINT sw, UINT sh, sys::clips::Picture& pic) const {
        const D3D11_TEXTURE2D_DESC d{sw, sh, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0};
        ComPtr<ID3D11Texture2D> stage;
        if (const HRESULT hr = dev->CreateTexture2D(&d, nullptr, &stage); FAILED(hr)) return Trace(L"a timeline picture's copy", hr), false;
        ictx->CopyResource(stage.Get(), tex);
        D3D11_MAPPED_SUBRESOURCE m{};
        if (const HRESULT hr = ictx->Map(stage.Get(), 0, D3D11_MAP_READ, 0, &m); FAILED(hr)) return Trace(L"reading a timeline picture back", hr), false;
        pic.w = sw, pic.h = sh;
        pic.px.resize((size_t)sw * sh);
        for (UINT y = 0; y < sh; ++y) std::memcpy(&pic.px[(size_t)y * sw], static_cast<const BYTE*>(m.pData) + (size_t)y * m.RowPitch, (size_t)sw * 4);
        ictx->Unmap(stage.Get(), 0);
        for (uint32_t& p : pic.px) p |= 0xFF000000;
        return true;
    }

    bool StripPicture(IMFSample* s, UINT px, sys::clips::Picture& pic, Rec& rc) { // made small on the card, read back for the timeline and the disk
        const UINT sw = (std::max)(2u, (std::min)(px, w) & ~1u), sh = (std::max)(2u, (UINT)std::lround((double)h * sw / w) & ~1u);
        if (!cpu) {
            if (!Copy(s, sw, sh, false, rc) || !ReadBack(rc.tex.Get(), sw, sh, pic)) return false;
            if (!bgraIn) rc.tex.Reset(); // can't stand in: the video processor won't read it
            return true;
        }
        std::vector<uint32_t> all;
        if (!Pixels(s, all)) return false;
        pic.w = sw, pic.h = sh;
        pic.px.resize((size_t)sw * sh);
        for (UINT y = 0; y < sh; ++y) { // nearest pixel: a timeline's picture
            const size_t row = (size_t)((uint64_t)y * h / sh) * w;
            for (UINT x = 0; x < sw; ++x) pic.px[(size_t)y * sw + x] = all[row + (size_t)((uint64_t)x * w / sw)];
        }
        FromPicture(pic, rc);
        return true;
    }

    // what's kept
    void AddKept(Rec&& rc, int64_t want) { // over the limit: the one furthest from where the hand is goes
        std::lock_guard<std::mutex> lock(mu);
        kept.push_back(std::move(rc));
        while (kept.size() > keepMost) {
            auto gone = std::max_element(kept.begin(), kept.end(), [&](const Rec& a, const Rec& b) { return std::llabs(a.ts - want) < std::llabs(b.ts - want); });
            kept.erase(gone);
        }
    }

    void Keep(const Pic& p, Want how, int64_t want, bool force) {
        const int64_t window = (int64_t)keepMost * half; // half the kept pictures either side
        const bool close = p.ts >= want - window && p.ts <= want + window;
        bool have = false;
        {
            std::lock_guard<std::mutex> lock(mu);
            for (Rec& k : kept)
                if (k.ts == p.ts) {
                    have = true;
                    if (p.sure || p.last) k.dur = p.dur, k.last = p.last; // read again in order: its length is the file's now
                    k.first = k.first || p.first;
                }
        }
        if (!have && (close || p.answer || force)) {
            Rec rc;
            if (Copy(p.s, kw, kh, keptNv12, rc)) {
                rc.ts = p.ts, rc.dur = p.dur, rc.first = p.first, rc.last = p.last;
                AddKept(std::move(rc), want);
            }
        }
        if (p.answer && how == Want::Full && !(kw == w && kh == h)) { // at rest: the clip's own size, held apart
            Rec rc;
            if (Copy(p.s, w, h, keptNv12, rc)) {
                rc.ts = p.ts, rc.dur = p.dur, rc.first = p.first, rc.last = p.last;
                std::lock_guard<std::mutex> lock(mu);
                full = std::move(rc);
            }
        }
        if (p.answer || force) Post();
        if (p.answer) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL); // what's ahead is filled in behind everything else
    }

    bool Walk(int64_t want, bool fill, const std::function<void(const Pic&)>& each, const std::function<bool()>& quit) { // decodes on to the picture for want, each read handed to each. fill: on past it, half the kept ones' worth. true: it was found
        const int64_t window = (int64_t)keepMost * half;
        ComPtr<IMFSample> prev;
        Pic p;
        bool answered = false;
        auto settle = [&](int64_t dur, bool sure, bool answer, bool last) {
            p.s = prev.Get();
            p.sure = sure && dur > 0;
            p.dur = dur > 0 ? dur : EstDur(prev.Get());
            p.answer = answer, p.last = last;
            each(p);
            answered = answered || answer;
            prev.Reset();
        };
        for (;;) {
            if (quit()) {
                if (prev) settle(0, false, false, false);
                return answered;
            }
            ComPtr<IMFSample> s;
            int64_t ts = 0;
            const int got = Read(s, ts);
            if (got <= 0) { // the end: the last picture is the one for anything past it
                if (prev) settle(0, false, !answered && got == 0, got == 0);
                return answered;
            }
            if (prev) settle(ts - p.ts, true, !answered && !Shows(ts, want, half), false); // the next is past the moment: this one is it
            prev = s;
            p = Pic{};
            p.ts = ts, p.first = lastFirst, p.lead = lastLead;
            if (answered && (!fill || ts - want > window)) {
                settle(0, false, false, false);
                return true;
            }
        }
    }

    bool HaveFor(int64_t want, Want how) const { // under mu
        if (how == Want::Full && Answers(full, want, half)) return true;
        for (const Rec& k : kept)
            if (Answers(k, want, half) && (how != Want::Full || k.big)) return true;
        return false;
    }

    void Serve(double t, Want how, uint64_t serial) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL); // the hand is waiting
        const int64_t want = std::llround((std::max)(t, 0.0) * kSec);
        {
            std::lock_guard<std::mutex> lock(mu);
            if (HaveFor(want, how)) return; // kept already: the studio finds it
        }
        if (how == Want::Rough && (cpu || keyGap > kSlowKeys)) { // decoding to the exact one is slow here: the keyframe while the hand moves
            SeekTo(t);
            ComPtr<IMFSample> s;
            int64_t ts = 0;
            if (Read(s, ts) <= 0) return;
            Pic p;
            p.s = s.Get(), p.ts = ts, p.dur = EstDur(s.Get()), p.first = lastFirst, p.lead = true;
            Keep(p, how, want, true);
            return;
        }
        if (!(posValid && Shows(nextTs, want, half) && want - nextTs <= kOnward)) SeekTo(t); // the same second ahead: decoded on, not sought
        const auto quit = [&] {
            std::lock_guard<std::mutex> lock(mu);
            return stop || drop || wantSerial != serial; // a newer target: this one is let go
        };
        Walk(want, true, [&](const Pic& p) { Keep(p, how, want, how == Want::Rough && p.lead); }, quit); // a drag sees the keyframe while the rest is decoded
    }

    bool StripLeft() const { return stripSerial && (stripSerial != stripDoing || stripPass < 2); } // under mu

    void StripStep() { // one timeline picture, behind everything else
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        std::vector<double> times;
        UINT px = 0;
        uint64_t serial = 0;
        bool keep = true;
        std::function<void(size_t, sys::clips::Picture&&)> got;
        {
            std::lock_guard<std::mutex> lock(mu);
            times = stripAt, px = stripPx, serial = stripSerial, got = stripGot, keep = stripKeep;
        }
        if (serial != stripDoing) {
            stripDoing = serial, stripPass = -1, stripNext = 0;
            stripDone.assign(times.size(), {});
            stripFile = keep ? CacheFile(path, px, times) : std::wstring{};
            if (times.empty()) stripPass = 2; // nothing to make
        }
        const auto add = [&](size_t i, double t, Rec&& rc) {
            rc.ts = std::llround(t * kSec);
            std::lock_guard<std::mutex> lock(mu);
            if (stripSerial == serial && i < strips.size()) strips[i] = std::move(rc);
        };
        if (stripPass < 0) {
            std::vector<sys::clips::Picture> pics;
            if (!stripFile.empty() && ReadCache(stripFile, times.size(), px, pics)) { // made before: all of them at once
                for (size_t i = 0; i < pics.size(); ++i) {
                    Rec rc;
                    if (FromPicture(pics[i], rc)) add(i, times[i], std::move(rc));
                    if (got) got(i, std::move(pics[i]));
                }
                stripPass = 2;
                return;
            }
            stripPass = 0;
            return;
        }
        if (stripPass > 1 || stripNext >= times.size()) return;
        const size_t i = stripNext;
        const double t = times[i];
        sys::clips::Picture pic;
        Rec rc;
        bool made = false;
        if (stripPass == 0) { // the keyframe before each: one picture decoded, so the strip is there at once
            SeekTo(t);
            ComPtr<IMFSample> s;
            int64_t ts = 0;
            made = Read(s, ts) > 0 && StripPicture(s.Get(), px, pic, rc);
        } else { // then the exact one, by the rule
            const int64_t want = std::llround(t * kSec);
            if (!(posValid && Shows(nextTs, want, half) && want - nextTs <= kOnward)) SeekTo(t);
            bool stopped = false;
            const auto quit = [&] {
                std::lock_guard<std::mutex> lock(mu);
                stopped = stop || drop || wantSerial != servedSerial || stripSerial != serial;
                return stopped;
            };
            Walk(want, false, [&](const Pic& p) { made = made || (p.answer && StripPicture(p.s, px, pic, rc)); }, quit);
            if (stopped && !made) return; // the hand came first: this one again later
            if (made) stripDone[i] = pic;
        }
        if (made) {
            add(i, t, std::move(rc));
            if (got) got(i, std::move(pic));
        }
        if (++stripNext < times.size()) return;
        stripNext = 0;
        if (++stripPass < 2) return;
        const bool whole = std::all_of(stripDone.begin(), stripDone.end(), [](const sys::clips::Picture& p) { return !p.px.empty(); });
        if (whole && !stripFile.empty()) WriteCache(stripFile, stripDone); // only a strip that's all exact is kept
        stripDone.clear();
    }

    void Loop() {
        for (;;) {
            double t = 0;
            Want how = Want::Exact;
            uint64_t serial = 0;
            bool letGo = false, asked = false, rested = false;
            {
                std::unique_lock<std::mutex> lock(mu);
                const auto work = [&] { return stop || drop || wantSerial != servedSerial || StripLeft(); };
                if (r) rested = !cv.wait_for(lock, kIdleLetGo, work);
                else cv.wait(lock, work);
                if (stop) return;
                if (rested) {
                    // only the decoder goes: what's kept stays
                } else if (drop) {
                    drop = false, letGo = true;
                    kept.clear();
                    full = Rec{};
                } else if (wantSerial != servedSerial) {
                    t = wantAt, how = wantHow, serial = servedSerial = wantSerial, asked = true;
                }
            }
            if (letGo || rested) { // the decoder's surfaces go with it; opened again when a picture is asked for
                r.Reset();
                posValid = false;
                continue;
            }
            if (!EnsureReader()) {
                state = -1;
                Post();
                return;
            }
            if (asked) Serve(t, how, serial);
            else StripStep();
        }
    }

    void Run() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        StartMf();
        try {
            if (Open()) {
                state = 1;
                Post();
                Loop();
            } else {
                state = -1;
                Post();
            }
        } catch (const std::bad_alloc&) {
            OutputDebugStringW(L"frames: ran out of memory, the engine seeks instead\n");
            state = -1;
            Post();
        }
        r.Reset(); // before the apartment goes
        CoUninitialize();
    }
};

Frames::Frames(ID3D11Device* dev, IMFDXGIDeviceManager* manager, const std::wstring& path, HWND notify, UINT msg) : in(std::make_unique<Impl>()) {
    in->path = path, in->to = notify, in->msg = msg, in->manager = manager;
    if (!dev) {
        in->state = -1;
        return;
    }
    in->dev = dev;
    dev->GetImmediateContext(&in->ictx);
    if (const HRESULT hr = in->ictx.As(&in->mt); FAILED(hr)) {
        Trace(L"the device's lock", hr);
        in->state = -1;
        return;
    }
    in->worker = std::thread([p = in.get()] { p->Run(); });
}

Frames::~Frames() {
    if (!in->worker.joinable()) return;
    {
        std::lock_guard<std::mutex> lock(in->mu);
        in->stop = true;
    }
    in->cv.notify_all();
    in->worker.join(); // between two reads: a few ms
}

bool Frames::Live() const { return in->state == 1; }
bool Frames::Dead() const { return in->state == -1; }

void Frames::Request(double at, Want how) {
    {
        std::lock_guard<std::mutex> lock(in->mu);
        in->wantAt = at, in->wantHow = how, ++in->wantSerial;
    }
    in->cv.notify_one();
}

bool Frames::Put(double at, ID3D11Texture2D* into, const RECT& where, bool& exact) {
    exact = false;
    if (in->state != 1 || !into) return false;
    Impl& m = *in;
    std::lock_guard<std::mutex> lock(m.mu);
    if (m.outFor.Get() != into) { // a new texture: nothing of ours in it yet
        m.outView.Reset(), m.shownId = 0;
        m.outFor = into;
        const D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{D3D11_VPOV_DIMENSION_TEXTURE2D, {0}};
        if (const HRESULT hr = m.vdev->CreateVideoProcessorOutputView(into, m.vpEnum.Get(), &ovd, &m.outView); FAILED(hr)) Trace(L"the studio picture's output view", hr);
    }
    const int64_t want = std::llround((std::max)(at, 0.0) * kSec);
    const Rec* pick = Answers(m.full, want, m.half) ? &m.full : nullptr;
    for (const Rec& k : m.kept)
        if (Answers(k, want, m.half) && (!pick || (k.big && !pick->big))) pick = &k;
    exact = pick != nullptr;
    if (!pick) { // until it's in: the nearest kept one, or the timeline's picture there
        int64_t best = (std::numeric_limits<int64_t>::max)();
        for (const std::vector<Rec>* list : {&m.kept, &m.strips})
            for (const Rec& k : *list)
                if (k.tex && std::llabs(k.ts - want) < best) best = std::llabs(k.ts - want), pick = &k;
        if (pick && m.shownId && std::llabs(m.shownTs - want) <= best) return false; // what's showing is as near: kept
    }
    if (!pick || pick->id == m.shownId) return false;
    if (!m.outView || !m.Blit(m.vpShow.Get(), pick->tex.Get(), 0, RECT{0, 0, (LONG)pick->w, (LONG)pick->h}, pick->nv12, m.outView.Get(), where, false)) return false;
    m.shownId = pick->id, m.shownTs = pick->ts;
    return true;
}

void Frames::Forget() { in->shownId = 0; }

double Frames::Step(double at, int dir) const {
    if (in->state != 1) return at + dir / 60.0;
    const Impl& m = *in;
    std::lock_guard<std::mutex> lock(m.mu);
    const int64_t want = std::llround((std::max)(at, 0.0) * kSec);
    const Rec* now = Answers(m.full, want, m.half) ? &m.full : nullptr;
    for (const Rec& k : m.kept)
        if (!now && Answers(k, want, m.half)) now = &k;
    if (!now) return (std::max)(0.0, at + dir * 2.0 * m.half / kSec); // nothing kept here yet: a frame at the clip's rate
    if (dir > 0) return (double)(now->ts + now->dur) / kSec;
    const Rec* before = nullptr;
    for (const Rec& k : m.kept)
        if (k.ts < now->ts && (!before || k.ts > before->ts)) before = &k;
    if (before && before->ts + before->dur >= now->ts - m.half) return (double)before->ts / kSec; // the one right before, as the file has it
    return (std::max)(0.0, (double)(now->ts - now->dur) / kSec);
}

void Frames::Strip(const std::vector<double>& at, UINT px, std::function<void(size_t, sys::clips::Picture&&)> got, bool keep) {
    {
        std::lock_guard<std::mutex> lock(in->mu);
        in->stripAt = at, in->stripPx = px, in->stripGot = std::move(got), in->stripKeep = keep, ++in->stripSerial;
        in->strips.assign(at.size(), Rec{});
    }
    in->cv.notify_one();
}

void Frames::Drop() {
    {
        std::lock_guard<std::mutex> lock(in->mu);
        in->drop = true;
    }
    in->cv.notify_one();
}

}
