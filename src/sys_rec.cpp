// The screen recorder. Every source comes in on the graphics card: screens, windows and areas through windows' capture, the
// camera through media foundation, pictures once through wic. A thread wakes once a frame, lays the scene out with direct2d
// on one texture, turns it to nv12 with the video processor and hands it to the sink writer, which encodes on the card.
// Sound is kept on a timeline shared by every source, so a quiet stretch is silence rather than a gap that drifts; the
// first track is everything mixed, the second the voice alone, to turn down later.
#include "sys_rec.h"

#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <avrt.h>
#include <codecapi.h>
#include <d2d1_1.h>
#include <d2d1_1helper.h>
#include <d3d11_4.h>
#include <dwrite.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mmdeviceapi.h>
#include <shlobj.h>
#include <strmif.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <algorithm>
#include <optional>
#include <cmath>
#include <mutex>
#include <thread>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "mf.lib")
#pragma comment(lib, "mmdevapi.lib")
#pragma comment(lib, "avrt.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")

using Microsoft::WRL::ComPtr;
namespace WGC = winrt::Windows::Graphics::Capture;
namespace WGX = winrt::Windows::Graphics::DirectX;

namespace sys::rec {

namespace {

constexpr LONGLONG kSec = 10000000; // media foundation's clock: 100 ns
constexpr UINT kRate = 48000, kCh = 2;
constexpr UINT kAacBytes = 24000; // 192 kbit/s
constexpr LONGLONG kMixBehind = 3000000; // sound is mixed this far behind now: every source has handed its part over by then
constexpr UINT kRingSecs = 8; // each source's sound ring
constexpr UINT kChunk = kRate / 50; // 20 ms of sound a sample
constexpr int kSurfaces = 8; // nv12 pictures handed round to the encoder
constexpr UINT kMaxSide = 4096; // what every encoder takes
constexpr UINT kCamW = 1280, kCamH = 720;
constexpr float kRingLife = 0.45f, kRingMax = 34; // a click's ring: how long, how big in pixels of the finished picture
constexpr DWORD kAudioPollMs = 10, kReopenMs = 1000; // sound read this often; a lost device looked for again this often
constexpr DWORD kActivateMs = 5000; // windows hands one app's sound over within this, or not at all
constexpr int kQualityFloor = 1, kQualityTop = 100;
constexpr float kTextLine = 56; // words fill their box's height: a line this tall at size 40
const GUID* const kCodecs[] = {&MFVideoFormat_H264, &MFVideoFormat_HEVC, &MFVideoFormat_AV1};

LONGLONG Now() { // the same clock windows stamps capture and sound with
    static const LONGLONG freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f.QuadPart; }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (LONGLONG)((double)c.QuadPart * kSec / freq);
}

void MfUp() {
    static std::once_flag once;
    std::call_once(once, [] { MFStartup(MF_VERSION, MFSTARTUP_LITE); });
}

class Ring { // one source's sound, laid out by time: what isn't written is silence
public:
    explicit Ring(LONGLONG start) : origin(start), pcm((size_t)kRate * kRingSecs * kCh, 0) {}
    void Put(LONGLONG at, const int16_t* s, UINT frames) {
        std::lock_guard<std::mutex> g(mu);
        int64_t f0 = (at - origin) * kRate / kSec;
        if (f0 < 0) return;
        for (UINT i = 0; i < frames; ++i) {
            size_t k = (size_t)((f0 + i) % ((int64_t)kRate * kRingSecs)) * kCh;
            for (UINT c = 0; c < kCh; ++c) pcm[k + c] = s ? s[i * kCh + c] : 0;
        }
    }
    void Take(int64_t f0, UINT frames, int16_t* out, bool add) { // read and clear, so the ring's next lap starts silent
        std::lock_guard<std::mutex> g(mu);
        for (UINT i = 0; i < frames; ++i) {
            size_t k = (size_t)((f0 + i) % ((int64_t)kRate * kRingSecs)) * kCh;
            for (UINT c = 0; c < kCh; ++c) {
                int v = (add ? out[i * kCh + c] : 0) + pcm[k + c];
                out[i * kCh + c] = (int16_t)(std::clamp)(v, -32768, 32767);
                pcm[k + c] = 0;
            }
        }
    }

private:
    std::mutex mu;
    LONGLONG origin;
    std::vector<int16_t> pcm;
};

class Grabber { // windows' capture of a screen or a window; the newest frame copied into a texture direct2d can draw
public:
    bool Begin(ID3D11Device* dev, const WGX::Direct3D11::IDirect3DDevice& rt, const WGC::GraphicsCaptureItem& it, bool cursor) {
        try {
            d3d = dev;
            dev->GetImmediateContext(&ctx);
            item = it;
            size = it.Size();
            pool = WGC::Direct3D11CaptureFramePool::CreateFreeThreaded(rt, WGX::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, size);
            session = pool.CreateCaptureSession(item);
            session.IsCursorCaptureEnabled(cursor);
            try {
                session.IsBorderRequired(false); // windows 11: no yellow frame round what's recorded
            } catch (...) {
            }
            token = pool.FrameArrived([this, rt](const WGC::Direct3D11CaptureFramePool& p, auto&&) { Arrived(p, rt); });
            session.StartCapture();
            return true;
        } catch (...) {
            return false;
        }
    }
    ~Grabber() {
        try {
            if (pool) pool.FrameArrived(token), pool.Close();
            if (session) session.Close();
        } catch (...) {
        }
    }
    ComPtr<ID3D11Texture2D> Latest(UINT& w, UINT& h) {
        std::lock_guard<std::mutex> g(mu);
        w = shownW, h = shownH;
        return shown;
    }

private:
    void Arrived(const WGC::Direct3D11CaptureFramePool& p, const WGX::Direct3D11::IDirect3DDevice& rt) {
        try {
            auto frame = p.TryGetNextFrame();
            if (!frame) return;
            auto s = frame.ContentSize();
            auto access = frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
            ComPtr<ID3D11Texture2D> tex;
            if (FAILED(access->GetInterface(IID_PPV_ARGS(&tex)))) return;
            std::lock_guard<std::mutex> g(mu);
            if (!shown || shownW != (UINT)s.Width || shownH != (UINT)s.Height) {
                D3D11_TEXTURE2D_DESC d = {(UINT)s.Width, (UINT)s.Height, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
                shown.Reset();
                if (FAILED(d3d->CreateTexture2D(&d, nullptr, &shown))) return;
                shownW = (UINT)s.Width, shownH = (UINT)s.Height;
            }
            D3D11_BOX box = {0, 0, 0, shownW, shownH, 1};
            ctx->CopySubresourceRegion(shown.Get(), 0, 0, 0, 0, tex.Get(), 0, &box);
            if (s.Width != size.Width || s.Height != size.Height) size = s, p.Recreate(rt, WGX::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, s); // a window resized: the capture follows
        } catch (...) {
        }
    }
    ComPtr<ID3D11Device> d3d;
    ComPtr<ID3D11DeviceContext> ctx;
    WGC::GraphicsCaptureItem item{nullptr};
    WGC::Direct3D11CaptureFramePool pool{nullptr};
    WGC::GraphicsCaptureSession session{nullptr};
    winrt::event_token token{};
    winrt::Windows::Graphics::SizeInt32 size{};
    std::mutex mu;
    ComPtr<ID3D11Texture2D> shown;
    UINT shownW = 0, shownH = 0;
};

class Camera { // the camera read on its own thread, its newest picture kept as bgra
public:
    bool Begin(const std::wstring& name) {
        MfUp();
        ComPtr<IMFAttributes> a;
        IMFActivate** list = nullptr;
        UINT32 n = 0;
        MFCreateAttributes(&a, 1);
        a->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
        if (FAILED(MFEnumDeviceSources(a.Get(), &list, &n))) return false;
        ComPtr<IMFMediaSource> src;
        for (UINT32 i = 0; i < n; ++i) {
            WCHAR* fn = nullptr;
            UINT32 len = 0;
            bool match = name.empty();
            if (SUCCEEDED(list[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &fn, &len))) match = match || name == fn, CoTaskMemFree(fn);
            if (match && !src) list[i]->ActivateObject(IID_PPV_ARGS(&src));
            list[i]->Release();
        }
        CoTaskMemFree(list);
        if (!src) return false;
        ComPtr<IMFAttributes> ra;
        MFCreateAttributes(&ra, 1);
        ra->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE); // turned into bgra at the size asked, whatever the camera speaks
        if (FAILED(MFCreateSourceReaderFromMediaSource(src.Get(), ra.Get(), &reader))) return false;
        ComPtr<IMFMediaType> t, got;
        MFCreateMediaType(&t);
        t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        t->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
        MFSetAttributeSize(t.Get(), MF_MT_FRAME_SIZE, kCamW, kCamH);
        if (FAILED(reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, t.Get())) || FAILED(reader->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &got)))
            return false;
        MFGetAttributeSize(got.Get(), MF_MT_FRAME_SIZE, &w, &h);
        stride = (LONG)MFGetAttributeUINT32(got.Get(), MF_MT_DEFAULT_STRIDE, w * 4);
        thread = std::thread([this] { Loop(); });
        return true;
    }
    ~Camera() {
        stop = true;
        if (thread.joinable()) thread.join();
    }
    bool Take(std::vector<uint8_t>& out, UINT& ow, UINT& oh) { // the newest picture, once
        std::lock_guard<std::mutex> g(mu);
        if (!fresh) return false;
        fresh = false;
        out.swap(px);
        ow = w, oh = h;
        return true;
    }

private:
    void Loop() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        while (!stop) {
            DWORD idx = 0, flags = 0;
            LONGLONG ts = 0;
            ComPtr<IMFSample> s;
            if (FAILED(reader->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &idx, &flags, &ts, &s)) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) break;
            ComPtr<IMFMediaBuffer> b;
            BYTE* data = nullptr;
            DWORD len = 0;
            if (!s || FAILED(s->ConvertToContiguousBuffer(&b)) || FAILED(b->Lock(&data, nullptr, &len))) continue;
            std::vector<uint8_t> frame((size_t)w * h * 4);
            LONG pitch = stride < 0 ? -stride : stride;
            for (UINT y = 0; y < h && (size_t)(y + 1) * pitch <= len; ++y) {
                const uint8_t* row = data + (size_t)(stride < 0 ? h - 1 - y : y) * pitch;
                uint8_t* d = frame.data() + (size_t)y * w * 4;
                memcpy(d, row, (size_t)w * 4);
                for (UINT x = 0; x < w; ++x) d[x * 4 + 3] = 255; // the camera's fourth byte means nothing
            }
            b->Unlock();
            std::lock_guard<std::mutex> g(mu);
            px.swap(frame);
            fresh = true;
        }
        reader.Reset();
        CoUninitialize();
    }
    ComPtr<IMFSourceReader> reader;
    UINT w = 0, h = 0;
    LONG stride = 0;
    std::thread thread;
    std::atomic<bool> stop{false};
    std::mutex mu;
    std::vector<uint8_t> px;
    bool fresh = false;
};

class Activation : public winrt::implements<Activation, IActivateAudioInterfaceCompletionHandler> { // windows hands one app's sound over on another thread
public:
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ~Activation() { CloseHandle(done); }
    STDMETHODIMP ActivateCompleted(IActivateAudioInterfaceAsyncOperation*) override {
        SetEvent(done);
        return S_OK;
    }
};

ComPtr<IAudioClient> AppSound(DWORD pid) { // what one process (and what it started) plays, on its own
    AUDIOCLIENT_ACTIVATION_PARAMS ap{};
    ap.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    ap.ProcessLoopbackParams.TargetProcessId = pid;
    ap.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;
    PROPVARIANT pv{};
    pv.vt = VT_BLOB;
    pv.blob.cbSize = sizeof(ap);
    pv.blob.pBlobData = reinterpret_cast<BYTE*>(&ap);
    auto handler = winrt::make_self<Activation>();
    ComPtr<IActivateAudioInterfaceAsyncOperation> op;
    ComPtr<IAudioClient> client;
    ComPtr<IUnknown> unk;
    HRESULT hr = E_FAIL;
    if (SUCCEEDED(ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &pv, handler.get(), &op)) &&
        WaitForSingleObject(handler->done, kActivateMs) == WAIT_OBJECT_0 && SUCCEEDED(op->GetActivateResult(&hr, &unk)) && SUCCEEDED(hr))
        unk.As(&client);
    return client;
}

HMONITOR MonitorNamed(const std::wstring& name) {
    struct Find {
        const std::wstring* name;
        HMONITOR found = nullptr;
    } f{&name};
    EnumDisplayMonitors(nullptr, nullptr,
                        [](HMONITOR m, HDC, LPRECT, LPARAM lp) -> BOOL {
                            auto* f = (Find*)lp;
                            MONITORINFOEXW mi = {};
                            mi.cbSize = sizeof mi;
                            GetMonitorInfoW(m, &mi);
                            if (*f->name == mi.szDevice) return f->found = m, FALSE;
                            return TRUE;
                        },
                        (LPARAM)&f);
    return f.found ? f.found : MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
}

HWND WindowTitled(const std::wstring& title) {
    struct Find {
        const std::wstring* title;
        HWND found = nullptr;
    } f{&title};
    EnumWindows(
        [](HWND w, LPARAM lp) -> BOOL {
            auto* f = (Find*)lp;
            wchar_t t[256] = {};
            GetWindowTextW(w, t, (int)std::size(t));
            if (IsWindowVisible(w) && *f->title == t) return f->found = w, FALSE;
            return TRUE;
        },
        (LPARAM)&f);
    return f.found;
}

struct Live { // a source while it's recorded
    Source src;
    std::unique_ptr<Grabber> grab;
    std::unique_ptr<Camera> cam;
    ComPtr<ID2D1Bitmap> picture; // an image, or the camera's last picture
    UINT natW = 0, natH = 0; // its own size
    RECT screen{}; // where a screen or an area's screen is, for the mouse's clicks
};

class Impl final : public Recorder {
public:
    explicit Impl(const Options& o) : opt(o) {}
    ~Impl() override {
        stop = true;
        if (loop.joinable()) loop.join();
        if (sysThread.joinable()) sysThread.join();
        if (micThread.joinable()) micThread.join();
        if (writer && begun) {
            Mix(paused ? pausedAt.load() : Now()); // the last of the sound, up to where the picture stopped
            writer->Finalize();
        }
        lives.clear();
        if (manager) manager.Reset();
    }

    bool Begin(const Scene& scene, const std::wstring& path, std::wstring& why) {
        MfUp();
        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx))) return why = L"The graphics card couldn't be used", false;
        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(dev.As(&mt))) mt->SetMultithreadProtected(TRUE); // capture, the camera and the encoder all reach it from their own threads
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<ID2D1Device> d2dev;
        D2D1_FACTORY_OPTIONS fo = {};
        if (FAILED(dev.As(&dxgi)) || FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, __uuidof(ID2D1Factory1), &fo, (void**)d2dFactory.GetAddressOf())) ||
            FAILED(d2dFactory->CreateDevice(dxgi.Get(), &d2dev)) || FAILED(d2dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &d2d)))
            return why = L"The graphics card couldn't draw the scene", false;
        DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown**)dw.GetAddressOf());
        try {
            winrt::com_ptr<::IInspectable> insp;
            if (FAILED(CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), insp.put()))) return why = L"Windows' capture couldn't start", false;
            rt = insp.as<WGX::Direct3D11::IDirect3DDevice>();
        } catch (...) {
            return why = L"Windows' capture couldn't start", false;
        }
        Load(scene);
        UINT w = 0, h = 0;
        for (auto& l : lives)
            if (l->src.shown && l->natW && (l->src.kind == Source::kScreen || l->src.kind == Source::kWindow || l->src.kind == Source::kArea)) {
                w = (UINT)(l->natW / (std::max)(l->src.w, 0.05f)), h = (UINT)(l->natH / (std::max)(l->src.h, 0.05f)); // the first picture's own size sets the scene's
                break;
            }
        if (!w || !h) w = 1920, h = 1080;
        if (opt.height > 0 && (UINT)opt.height < h) w = (UINT)((double)w * opt.height / h), h = (UINT)opt.height;
        double fit = (std::min)(1.0, (double)kMaxSide / (std::max)(w, h));
        W = (std::max)((UINT)(w * fit) & ~1u, 2u), H = (std::max)((UINT)(h * fit) & ~1u, 2u);
        if (!MakeTargets(why) || !MakeWriter(path, why)) return false;
        start = Now();
        if (opt.sound) sysRing = std::make_unique<Ring>(start); // the sound's timeline starts with the picture's: they never drift
        if (opt.mic) micRing = std::make_unique<Ring>(start);
        loop = std::thread([this] { Loop(); });
        if (opt.sound) sysThread = std::thread([this] { Listen(false); });
        if (opt.mic) micThread = std::thread([this] { Listen(true); });
        return true;
    }

    void SetScene(const Scene& scene) override {
        std::lock_guard<std::mutex> g(sceneMu);
        pendingScene = scene;
        hasPending = true;
    }
    void Pause(bool on) override {
        if (on == paused) return;
        LONGLONG t = Now();
        if (on) pausedAt = t;
        else pausedFor += t - pausedAt;
        paused = on;
    }
    bool Paused() const override { return paused; }
    double Seconds() const override { return (double)((paused ? pausedAt.load() : Now()) - start - pausedFor) / kSec; }
    uint64_t Bytes() const override {
        WIN32_FILE_ATTRIBUTE_DATA a;
        return GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &a) ? (uint64_t)a.nFileSizeHigh << 32 | a.nFileSizeLow : 0;
    }
    bool Failed(std::wstring& why) const override {
        std::lock_guard<std::mutex> g(failMu);
        why = failure;
        return !failure.empty();
    }

private:
    void Fail(const std::wstring& why) {
        std::lock_guard<std::mutex> g(failMu);
        if (failure.empty()) failure = why;
        stop = true;
    }

    static bool Same(const Source& a, const Source& b) { // the same thing shown, wherever it sits now
        return a.kind == b.kind && a.what == b.what && a.window == b.window && EqualRect(&a.area, &b.area);
    }

    void Load(const Scene& scene) { // every source made live; on the loop's thread after the first
        std::vector<std::unique_ptr<Live>> next;
        for (const Source& s : scene.sources) {
            auto kept = std::find_if(lives.begin(), lives.end(), [&](const std::unique_ptr<Live>& l) { return l && Same(l->src, s); });
            if (kept != lives.end()) { // moved, sized, hidden or shown: it keeps running, no black frames and no camera restart
                (*kept)->src = s;
                next.push_back(std::move(*kept));
                continue;
            }
            auto l = std::make_unique<Live>();
            l->src = s;
            try {
                auto interop = winrt::get_activation_factory<WGC::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
                WGC::GraphicsCaptureItem item{nullptr};
                if (s.kind == Source::kScreen || s.kind == Source::kArea) {
                    HMONITOR m = s.kind == Source::kArea ? MonitorFromPoint({(s.area.left + s.area.right) / 2, (s.area.top + s.area.bottom) / 2}, MONITOR_DEFAULTTONEAREST) : MonitorNamed(s.what);
                    MONITORINFO mi = {sizeof mi};
                    GetMonitorInfoW(m, &mi);
                    l->screen = mi.rcMonitor;
                    interop->CreateForMonitor(m, winrt::guid_of<WGC::GraphicsCaptureItem>(), winrt::put_abi(item));
                } else if (s.kind == Source::kWindow) {
                    HWND w = s.window && IsWindow(s.window) ? s.window : WindowTitled(s.what);
                    if (w) interop->CreateForWindow(w, winrt::guid_of<WGC::GraphicsCaptureItem>(), winrt::put_abi(item));
                }
                if (item) {
                    l->grab = std::make_unique<Grabber>();
                    if (!l->grab->Begin(dev.Get(), rt, item, opt.cursor)) l->grab.reset();
                    auto sz = item.Size();
                    l->natW = (UINT)sz.Width, l->natH = (UINT)sz.Height;
                    if (s.kind == Source::kArea) l->natW = (UINT)(s.area.right - s.area.left), l->natH = (UINT)(s.area.bottom - s.area.top);
                }
            } catch (...) {
            }
            if (s.kind == Source::kCamera) {
                l->cam = std::make_unique<Camera>();
                if (!l->cam->Begin(s.what)) l->cam.reset();
            } else if (s.kind == Source::kImage) {
                ComPtr<IWICImagingFactory> wic;
                ComPtr<IWICBitmapDecoder> dec;
                ComPtr<IWICBitmapFrameDecode> fr;
                ComPtr<IWICFormatConverter> conv;
                if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
                    SUCCEEDED(wic->CreateDecoderFromFilename(s.what.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) && SUCCEEDED(dec->GetFrame(0, &fr)) &&
                    SUCCEEDED(wic->CreateFormatConverter(&conv)) && SUCCEEDED(conv->Initialize(fr.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
                    d2d->CreateBitmapFromWicBitmap(conv.Get(), nullptr, &l->picture);
            }
            next.push_back(std::move(l));
        }
        lives.swap(next);
    }

    bool MakeTargets(std::wstring& why) {
        D3D11_TEXTURE2D_DESC d = {W, H, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
        ComPtr<IDXGISurface> surf;
        D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
        if (FAILED(dev->CreateTexture2D(&d, nullptr, &canvasTex)) || FAILED(canvasTex.As(&surf)) || FAILED(d2d->CreateBitmapFromDxgiSurface(surf.Get(), &bp, &canvas)))
            return why = L"The graphics card couldn't make room for the recording", false;
        for (auto& s : surfaces) {
            D3D11_TEXTURE2D_DESC n = {W, H, 1, 1, DXGI_FORMAT_NV12, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER, 0, 0};
            if (FAILED(dev->CreateTexture2D(&n, nullptr, &s))) {
                n.BindFlags = D3D11_BIND_RENDER_TARGET; // not every driver lets the encoder flag through
                if (FAILED(dev->CreateTexture2D(&n, nullptr, &s))) return why = L"The graphics card couldn't make room for the recording", false;
            }
        }
        if (FAILED(dev.As(&vdev)) || FAILED(ctx.As(&vctx))) return why = L"The graphics card's video engine couldn't be used", false;
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE, {(UINT)opt.fps, 1}, W, H, {(UINT)opt.fps, 1}, W, H, D3D11_VIDEO_USAGE_OPTIMAL_QUALITY};
        if (FAILED(vdev->CreateVideoProcessorEnumerator(&cd, &vpEnum)) || FAILED(vdev->CreateVideoProcessor(vpEnum.Get(), 0, &vp))) return why = L"The graphics card's video engine couldn't be used", false;
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE inCs{}, outCs{};
        outCs.YCbCr_Matrix = 1, outCs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235; // bt.709, as players expect
        vctx->VideoProcessorSetStreamColorSpace(vp.Get(), 0, &inCs);
        vctx->VideoProcessorSetOutputColorSpace(vp.Get(), &outCs);
        vctx->VideoProcessorSetStreamFrameFormat(vp.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC iv = {0, D3D11_VPIV_DIMENSION_TEXTURE2D, {0, 0}};
        if (FAILED(vdev->CreateVideoProcessorInputView(canvasTex.Get(), vpEnum.Get(), &iv, &inView))) return why = L"The graphics card's video engine couldn't be used", false;
        for (int i = 0; i < kSurfaces; ++i) {
            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ov = {D3D11_VPOV_DIMENSION_TEXTURE2D, {0}};
            if (FAILED(vdev->CreateVideoProcessorOutputView(surfaces[i].Get(), vpEnum.Get(), &ov, &outViews[i]))) return why = L"The graphics card's video engine couldn't be used", false;
        }
        return true;
    }

    bool MakeWriter(const std::wstring& path, std::wstring& why) {
        file = path;
        if (FAILED(MFCreateDXGIDeviceManager(&token, &manager)) || FAILED(manager->ResetDevice(dev.Get(), token))) return why = L"The encoder couldn't use the graphics card", false;
        ComPtr<IMFAttributes> wa;
        MFCreateAttributes(&wa, 4);
        wa->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
        wa->SetUnknown(MF_SINK_WRITER_D3D_MANAGER, manager.Get()); // pictures stay on the card all the way into the encoder
        wa->SetGUID(MF_TRANSCODE_CONTAINERTYPE, opt.fragmented ? MFTranscodeContainerType_FMPEG4 : MFTranscodeContainerType_MPEG4);
        if (FAILED(MFCreateSinkWriterFromURL(path.c_str(), nullptr, wa.Get(), &writer))) return why = L"The recording couldn't be written there", false;
        int codec = (std::clamp)(opt.codec, 0, 2);
        UINT32 bits = (UINT32)(std::clamp)(opt.mbps, 1, 400) * 1000000u;
        ComPtr<IMFMediaType> out, in;
        MFCreateMediaType(&out);
        out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        out->SetGUID(MF_MT_SUBTYPE, *kCodecs[codec]);
        out->SetUINT32(MF_MT_AVG_BITRATE, bits);
        out->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(out.Get(), MF_MT_FRAME_SIZE, W, H);
        MFSetAttributeRatio(out.Get(), MF_MT_FRAME_RATE, (UINT32)opt.fps, 1);
        MFSetAttributeRatio(out.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        if (codec == 0) out->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
        MFCreateMediaType(&in);
        in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        in->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        in->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(in.Get(), MF_MT_FRAME_SIZE, W, H);
        MFSetAttributeRatio(in.Get(), MF_MT_FRAME_RATE, (UINT32)opt.fps, 1);
        MFSetAttributeRatio(in.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        if (FAILED(writer->AddStream(out.Get(), &vs)) || FAILED(writer->SetInputMediaType(vs, in.Get(), nullptr))) return why = L"No encoder took that format here", false;
        ComPtr<IMFSinkWriterEx> ex;
        ComPtr<IMFTransform> mft;
        ComPtr<ICodecAPI> api;
        GUID cat = {};
        if (SUCCEEDED(writer.As(&ex)) && SUCCEEDED(ex->GetTransformForStream(vs, 0, &cat, &mft)) && SUCCEEDED(mft.As(&api))) { // the encoder's own controls, as obs offers them
            VARIANT v;
            VariantInit(&v);
            v.vt = VT_UI4;
            v.ulVal = opt.rate == 0 ? eAVEncCommonRateControlMode_CBR : opt.rate == 2 ? eAVEncCommonRateControlMode_Quality : eAVEncCommonRateControlMode_PeakConstrainedVBR;
            api->SetValue(&CODECAPI_AVEncCommonRateControlMode, &v);
            v.ulVal = bits;
            api->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &v);
            if (opt.rate == 1) v.ulVal = bits + bits / 2, api->SetValue(&CODECAPI_AVEncCommonMaxBitRate, &v); // a busy scene may run half over
            if (opt.rate == 2) v.ulVal = (ULONG)(std::clamp)(opt.quality, kQualityFloor, kQualityTop), api->SetValue(&CODECAPI_AVEncCommonQuality, &v);
            v.ulVal = (ULONG)(std::max)(1, opt.fps * (std::max)(1, opt.keySecs));
            api->SetValue(&CODECAPI_AVEncMPVGOPSize, &v);
        }
        auto sound = [&](DWORD& stream) {
            ComPtr<IMFMediaType> aac, pcm;
            MFCreateMediaType(&aac);
            aac->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            aac->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
            aac->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kRate);
            aac->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kCh);
            aac->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            aac->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, kAacBytes);
            MFCreateMediaType(&pcm);
            pcm->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            pcm->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
            pcm->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kRate);
            pcm->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kCh);
            pcm->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            pcm->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, kCh * 2);
            pcm->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, kRate * kCh * 2);
            return SUCCEEDED(writer->AddStream(aac.Get(), &stream)) && SUCCEEDED(writer->SetInputMediaType(stream, pcm.Get(), nullptr));
        };
        if (opt.sound || opt.mic) hasMix = sound(mixStream);
        if (opt.mic && hasMix) hasVoice = sound(voiceStream); // the voice alone as a second track, to turn down later in an editor
        if (FAILED(writer->BeginWriting())) return why = L"The recording couldn't be started", false;
        begun = true;
        return true;
    }

    void Listen(bool mic) { // the pc's sound (or the microphone) into its ring, stamped by windows on the shared clock
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        DWORD taskIndex = 0;
        HANDLE task = AvSetMmThreadCharacteristicsW(L"Audio", &taskIndex);
        Ring& ring = mic ? *micRing : *sysRing;
        WAVEFORMATEX fmt{WAVE_FORMAT_PCM, (WORD)kCh, kRate, kRate * kCh * 2, (WORD)(kCh * 2), 16, 0};
        bool app = !mic && opt.soundOf; // one app's sound: it only hands over in our own format, and when it has some
        HANDLE ready = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        while (!stop) { // opened again whenever the device goes: headphones unplugged, another default picked
            ComPtr<IMMDeviceEnumerator> devices;
            ComPtr<IMMDevice> device;
            ComPtr<IAudioClient> client;
            ComPtr<IAudioCaptureClient> capture;
            bool ok = false;
            if (app) {
                client = AppSound(opt.soundOf);
                ok = client && SUCCEEDED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK, kSec / 5, 0, &fmt, nullptr)) &&
                     SUCCEEDED(client->SetEventHandle(ready));
            } else {
                ok = SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&devices))) &&
                     SUCCEEDED(devices->GetDefaultAudioEndpoint(mic ? eCapture : eRender, eConsole, &device)) &&
                     SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.GetAddressOf()))) &&
                     SUCCEEDED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, (mic ? 0 : AUDCLNT_STREAMFLAGS_LOOPBACK) | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                                  kSec / 5, 0, &fmt, nullptr));
            }
            ok = ok && SUCCEEDED(client->GetService(IID_PPV_ARGS(&capture))) && SUCCEEDED(client->Start());
            while (ok && !stop) {
                WaitForSingleObject(ready, kAudioPollMs); // one app's sound wakes it; a device's is read on the beat
                UINT32 frames = 0;
                HRESULT hr = S_OK; // stopped before the first look: nothing failed
                while (!stop && SUCCEEDED(hr = capture->GetNextPacketSize(&frames)) && frames) {
                    BYTE* data = nullptr;
                    DWORD flags = 0;
                    UINT64 qpc = 0;
                    if (FAILED(hr = capture->GetBuffer(&data, &frames, &flags, nullptr, &qpc))) break;
                    if (!paused) ring.Put((qpc ? (LONGLONG)qpc : Now()) - pausedFor, (flags & AUDCLNT_BUFFERFLAGS_SILENT) ? nullptr : (const int16_t*)data, frames);
                    capture->ReleaseBuffer(frames);
                }
                if (FAILED(hr)) ok = false; // the device went: the outer loop finds the new one
            }
            if (client) client->Stop();
            for (DWORD waited = 0; !stop && waited < kReopenMs; waited += kAudioPollMs) Sleep(kAudioPollMs); // what's missed meanwhile is silence
        }
        CloseHandle(ready);
        if (task) AvRevertMmThreadCharacteristics(task);
        CoUninitialize();
    }

    void Mix(LONGLONG upTo) { // sound mixed and written in 20 ms steps up to a moment every source has passed
        if (!hasMix) return;
        int64_t to = (upTo - start - pausedFor) * kRate / kSec;
        std::vector<int16_t> mix(kChunk * kCh), voice(kChunk * kCh);
        while (mixedFrames + kChunk <= to) {
            std::fill(mix.begin(), mix.end(), (int16_t)0);
            if (sysRing) sysRing->Take(mixedFrames, kChunk, mix.data(), true);
            if (micRing) {
                std::fill(voice.begin(), voice.end(), (int16_t)0);
                micRing->Take(mixedFrames, kChunk, voice.data(), false);
                for (size_t i = 0; i < mix.size(); ++i) mix[i] = (int16_t)(std::clamp)((int)mix[i] + voice[i], -32768, 32767);
            }
            LONGLONG at = mixedFrames * kSec / kRate, dur = (LONGLONG)kChunk * kSec / kRate;
            auto write = [&](DWORD stream, const std::vector<int16_t>& s) {
                ComPtr<IMFMediaBuffer> buf;
                ComPtr<IMFSample> smp;
                BYTE* d = nullptr;
                DWORD bytes = (DWORD)(s.size() * 2);
                if (FAILED(MFCreateMemoryBuffer(bytes, &buf)) || FAILED(buf->Lock(&d, nullptr, nullptr))) return;
                memcpy(d, s.data(), bytes);
                buf->Unlock();
                buf->SetCurrentLength(bytes);
                MFCreateSample(&smp);
                smp->AddBuffer(buf.Get());
                smp->SetSampleTime(at);
                smp->SetSampleDuration(dur);
                if (FAILED(writer->WriteSample(stream, smp.Get()))) Fail(L"The disk is full or the recording couldn't be written");
            };
            write(mixStream, mix);
            if (hasVoice) write(voiceStream, voice);
            mixedFrames += kChunk;
        }
    }

    void Draw(LONGLONG now) { // the scene, laid out on the canvas texture
        d2d->SetTarget(canvas.Get());
        d2d->BeginDraw();
        d2d->Clear(D2D1::ColorF(0, 0, 0, 1));
        float fw = (float)W, fh = (float)H;
        for (auto& lp : lives) {
            Live& l = *lp;
            const Source& s = l.src;
            if (!s.shown) continue;
            D2D1_RECT_F box = {s.x * fw, s.y * fh, (s.x + s.w) * fw, (s.y + s.h) * fh};
            float bw = box.right - box.left, bh = box.bottom - box.top;
            if (s.kind == Source::kText) {
                if (!textFormat && dw) dw->CreateTextFormat(L"Segoe UI Variable Display", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 40, L"", &textFormat);
                ComPtr<ID2D1SolidColorBrush> white;
                d2d->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &white);
                if (textFormat && white && bh > 0) {
                    float k = bh / kTextLine;
                    d2d->SetTransform(D2D1::Matrix3x2F::Scale(k, k) * D2D1::Matrix3x2F::Translation(box.left, box.top));
                    d2d->DrawText(s.what.c_str(), (UINT32)s.what.size(), textFormat.Get(), D2D1::RectF(0, 0, bw / k, kTextLine), white.Get());
                    d2d->SetTransform(D2D1::Matrix3x2F::Identity());
                }
                continue;
            }
            ComPtr<ID2D1Bitmap> bmp;
            D2D1_RECT_F from{};
            if (l.grab) {
                UINT tw = 0, th = 0;
                ComPtr<ID3D11Texture2D> tex = l.grab->Latest(tw, th);
                ComPtr<IDXGISurface> surf;
                D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
                ComPtr<ID2D1Bitmap1> b1;
                if (tex && SUCCEEDED(tex.As(&surf)) && SUCCEEDED(d2d->CreateBitmapFromDxgiSurface(surf.Get(), &bp, &b1))) bmp = b1;
                from = {0, 0, (float)tw, (float)th};
                if (s.kind == Source::kArea) // the area, out of its screen's picture
                    from = {(float)(s.area.left - l.screen.left), (float)(s.area.top - l.screen.top), (float)(s.area.right - l.screen.left), (float)(s.area.bottom - l.screen.top)};
            } else if (l.cam) {
                std::vector<uint8_t> px;
                UINT cw = 0, ch = 0;
                if (l.cam->Take(px, cw, ch)) {
                    D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
                    l.picture.Reset();
                    d2d->CreateBitmap({cw, ch}, px.data(), cw * 4, bp, &l.picture);
                }
                bmp = l.picture;
                if (bmp) from = {0, 0, bmp->GetSize().width, bmp->GetSize().height};
            } else if (l.picture) {
                bmp = l.picture;
                from = {0, 0, bmp->GetSize().width, bmp->GetSize().height};
            }
            if (!bmp || from.right <= from.left || from.bottom <= from.top) continue;
            float sw = from.right - from.left, sh = from.bottom - from.top;
            bool cover = s.kind == Source::kCamera || s.kind == Source::kImage; // the camera fills its shape; a screen is shown whole
            D2D1_RECT_F src = from, dst = box;
            if (cover) {
                float k = (std::max)(bw / sw, bh / sh), cw = bw / k, ch = bh / k;
                src = {from.left + (sw - cw) / 2, from.top + (sh - ch) / 2, from.left + (sw + cw) / 2, from.top + (sh + ch) / 2};
            } else {
                float k = (std::min)(bw / sw, bh / sh), dw2 = sw * k, dh = sh * k;
                dst = {box.left + (bw - dw2) / 2, box.top + (bh - dh) / 2, box.left + (bw + dw2) / 2, box.top + (bh + dh) / 2};
            }
            float r = s.round * (std::min)(dst.right - dst.left, dst.bottom - dst.top);
            ComPtr<ID2D1RoundedRectangleGeometry> shape;
            if (r > 0.5f && SUCCEEDED(d2dFactory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(dst, r, r), &shape)))
                d2d->PushLayer(D2D1::LayerParameters1(dst, shape.Get(), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE), nullptr); // a circle or soft corners, cleanly cut
            d2d->DrawBitmap(bmp.Get(), dst, 1, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, &src);
            if (shape) d2d->PopLayer();
            if (opt.clicks && (s.kind == Source::kScreen || s.kind == Source::kArea) && !rings.empty()) { // where the mouse clicked, as rings that grow and fade
                RECT shown = s.kind == Source::kArea ? s.area : l.screen;
                float kx = (dst.right - dst.left) / (float)(shown.right - shown.left), ky = (dst.bottom - dst.top) / (float)(shown.bottom - shown.top);
                ComPtr<ID2D1SolidColorBrush> ink;
                d2d->CreateSolidColorBrush(D2D1::ColorF(1, 0.85f, 0.2f, 1), &ink);
                for (const auto& [at, pt] : rings) {
                    float age = (float)(now - at) / kSec / kRingLife;
                    if (age >= 1 || !PtInRect(&shown, pt) || !ink) continue;
                    ink->SetOpacity(1 - age);
                    D2D1_POINT_2F c = {dst.left + (pt.x - shown.left) * kx, dst.top + (pt.y - shown.top) * ky};
                    d2d->DrawEllipse(D2D1::Ellipse(c, kRingMax * age, kRingMax * age), ink.Get(), 3);
                }
            }
        }
        if (FAILED(d2d->EndDraw())) Fail(L"The graphics card stopped drawing the recording");
    }

    void Loop() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        DWORD taskIndex = 0;
        HANDLE task = AvSetMmThreadCharacteristicsW(L"Capture", &taskIndex);
        HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        const LONGLONG period = kSec / (std::max)(opt.fps, 1);
        LONGLONG next = Now();
        int slot = 0;
        LONGLONG lastFrame = -1; // the last frame slot written
        bool wasDown[2] = {};
        while (!stop) {
            next += period;
            LONGLONG wait = next - Now();
            if (wait > 0 && timer) {
                LARGE_INTEGER due;
                due.QuadPart = -wait;
                SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
                WaitForSingleObject(timer, (DWORD)(wait / 10000 + 2));
            } else if (wait < -period * 4) {
                next = Now(); // far behind: catch up rather than rush a burst of frames
            }
            std::optional<Scene> fresh;
            {
                std::lock_guard<std::mutex> g(sceneMu); // held only to take the scene: the panel never waits on a camera opening
                if (hasPending) hasPending = false, fresh = std::move(pendingScene);
            }
            if (fresh) Load(*fresh); // a new scene: new sources start, ones it still shows keep going, the rest stop
            LONGLONG now = Now();
            if (opt.clicks) {
                int keys[2] = {VK_LBUTTON, VK_RBUTTON};
                for (int k = 0; k < 2; ++k) {
                    bool down = GetAsyncKeyState(keys[k]) < 0;
                    POINT pt;
                    if (down && !wasDown[k] && GetCursorPos(&pt)) rings.push_back({now, pt});
                    wasDown[k] = down;
                }
                rings.erase(std::remove_if(rings.begin(), rings.end(), [&](const auto& r) { return now - r.first > (LONGLONG)(kRingLife * kSec); }), rings.end());
            }
            if (paused) continue;
            LONGLONG frameAt = (now - start - pausedFor + period / 2) / period; // on the frame grid: a frame late after a stall never lands on the next one's tick
            if (frameAt <= lastFrame) {
                Mix(now - kMixBehind);
                continue; // that slot is filled already
            }
            lastFrame = frameAt;
            Draw(now);
            D3D11_VIDEO_PROCESSOR_STREAM stream = {TRUE, 0, 0, 0, 0, nullptr, inView.Get(), nullptr};
            if (FAILED(vctx->VideoProcessorBlt(vp.Get(), outViews[slot].Get(), 0, 1, &stream))) {
                Fail(L"The graphics card's video engine stopped");
                break;
            }
            ComPtr<IMFMediaBuffer> buf;
            ComPtr<IMFSample> smp;
            ComPtr<IMF2DBuffer> b2;
            DWORD len = 0;
            if (SUCCEEDED(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), surfaces[slot].Get(), 0, FALSE, &buf)) && SUCCEEDED(buf.As(&b2)) && SUCCEEDED(b2->GetContiguousLength(&len))) {
                buf->SetCurrentLength(len);
                MFCreateSample(&smp);
                smp->AddBuffer(buf.Get());
                smp->SetSampleTime(frameAt * period);
                smp->SetSampleDuration(period);
                if (FAILED(writer->WriteSample(vs, smp.Get()))) {
                    Fail(L"The disk is full or the recording couldn't be written");
                    break;
                }
            }
            slot = (slot + 1) % kSurfaces;
            Mix(now - kMixBehind);
        }
        if (timer) CloseHandle(timer);
        if (task) AvRevertMmThreadCharacteristics(task);
        CoUninitialize();
    }

    Options opt;
    std::unique_ptr<Ring> sysRing, micRing;
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID2D1Factory1> d2dFactory;
    ComPtr<ID2D1DeviceContext> d2d;
    ComPtr<IDWriteFactory> dw;
    ComPtr<IDWriteTextFormat> textFormat;
    WGX::Direct3D11::IDirect3DDevice rt{nullptr};
    ComPtr<ID3D11Texture2D> canvasTex;
    ComPtr<ID2D1Bitmap1> canvas;
    ComPtr<ID3D11Texture2D> surfaces[kSurfaces];
    ComPtr<ID3D11VideoDevice> vdev;
    ComPtr<ID3D11VideoContext> vctx;
    ComPtr<ID3D11VideoProcessorEnumerator> vpEnum;
    ComPtr<ID3D11VideoProcessor> vp;
    ComPtr<ID3D11VideoProcessorInputView> inView;
    ComPtr<ID3D11VideoProcessorOutputView> outViews[kSurfaces];
    ComPtr<IMFDXGIDeviceManager> manager;
    UINT token = 0;
    ComPtr<IMFSinkWriter> writer;
    DWORD vs = 0, mixStream = 0, voiceStream = 0;
    bool hasMix = false, hasVoice = false, begun = false; // begun: the writer started, so it has something to finish
    int64_t mixedFrames = 0;
    UINT W = 0, H = 0;
    std::wstring file;
    std::vector<std::unique_ptr<Live>> lives;
    std::mutex sceneMu;
    Scene pendingScene;
    bool hasPending = false;
    std::vector<std::pair<LONGLONG, POINT>> rings;
    LONGLONG start = 0;
    std::atomic<LONGLONG> pausedAt{0}, pausedFor{0};
    std::atomic<bool> stop{false}, paused{false};
    std::thread loop, sysThread, micThread;
    mutable std::mutex failMu;
    std::wstring failure;
};

}

std::vector<std::wstring> Cameras() {
    MfUp();
    std::vector<std::wstring> out;
    ComPtr<IMFAttributes> a;
    IMFActivate** list = nullptr;
    UINT32 n = 0;
    MFCreateAttributes(&a, 1);
    a->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
    if (FAILED(MFEnumDeviceSources(a.Get(), &list, &n))) return out;
    for (UINT32 i = 0; i < n; ++i) {
        WCHAR* fn = nullptr;
        UINT32 len = 0;
        if (SUCCEEDED(list[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &fn, &len))) out.push_back(fn), CoTaskMemFree(fn);
        list[i]->Release();
    }
    CoTaskMemFree(list);
    return out;
}

bool CanEncode(int codec) {
    static int known[3] = {};
    codec = (std::clamp)(codec, 0, 2);
    if (!known[codec]) {
        MfUp();
        MFT_REGISTER_TYPE_INFO out = {MFMediaType_Video, *kCodecs[codec]};
        IMFActivate** list = nullptr;
        UINT32 n = 0;
        if (SUCCEEDED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER, nullptr, &out, &list, &n))) {
            for (UINT32 i = 0; i < n; ++i) list[i]->Release();
            CoTaskMemFree(list);
        }
        known[codec] = n > 0 || codec == 0 ? 1 : -1; // h.264 has windows' own encoder to fall back on
    }
    return known[codec] > 0;
}

std::wstring Folder() {
    PWSTR p = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Videos, KF_FLAG_CREATE, nullptr, &p))) out = std::wstring(p) + L"\\Screen Recordings"; // where windows' own recordings go
    CoTaskMemFree(p);
    if (!out.empty()) CreateDirectoryW(out.c_str(), nullptr);
    return out;
}

std::unique_ptr<Recorder> Recorder::Start(const Scene& scene, const Options& o, const std::wstring& path, std::wstring& why) {
    auto r = std::make_unique<Impl>(o);
    if (!r->Begin(scene, path, why)) {
        r.reset();
        DeleteFileW(path.c_str());
        return nullptr;
    }
    return r;
}

}
