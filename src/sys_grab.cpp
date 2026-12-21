// Screens through desktop duplication: no border, no prompt, the frame the screen shows right now, at its own resolution and
// rotation. An hdr screen hands over half floats in scrgb; they're brought to sdr against that screen's own sdr white with a
// soft shoulder for highlights, so a screenshot looks the way the screen did to the eye. A window comes through windows'
// window capture, so what's in front of it never shows. Saving goes through wic: png lossless, jpg, or jxr with the hdr kept.
#include "sys_grab.h"

#include <d3d11.h>
#include <dxgi1_6.h>
#include <immintrin.h>
#include <shlwapi.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.Imaging.h>
#include <winrt/Windows.Media.Ocr.h>
#include <winrt/Windows.Storage.Streams.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <thread>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

using Microsoft::WRL::ComPtr;
namespace WGC = winrt::Windows::Graphics::Capture;
namespace WGX = winrt::Windows::Graphics::DirectX;

namespace sys::grab {

namespace {

constexpr UINT kAcquireMs = 60, kAcquireTries = 8; // a fresh duplication hands its first frame over at once; a busy gpu gets a moment
constexpr DWORD kWindowWaitMs = 1000;
constexpr float kDefaultWhite = 2.5f; // 200 nits, when windows won't say
constexpr float kKnee = 0.75f; // highlights above this ease towards white instead of clipping
constexpr int kLut = 4096; // linear to srgb, finely enough that no banding shows
constexpr float kHalfMax = 65504; // the largest finite half float
constexpr UINT kRowsEach = 64; // rows a worker converts, or an encoder is given, at a time
constexpr int kFullColourFrom = 90; // jpg quality that keeps colour at full size: halved, red and blue words go fuzzy
constexpr int kSwapTries = 4; // a scanner or a thumbnailer may hold the old file for a moment
constexpr DWORD kSwapWaitMs = 25;

const std::vector<uint8_t>& Srgb() { // linear 0..1 in kLut steps to srgb 8 bit
    static const std::vector<uint8_t> lut = [] {
        std::vector<uint8_t> t(kLut + 1);
        for (int i = 0; i <= kLut; ++i) {
            double v = (double)i / kLut;
            double s = v <= 0.0031308 ? v * 12.92 : 1.055 * std::pow(v, 1 / 2.4) - 0.055;
            t[(size_t)i] = (uint8_t)std::lround((std::clamp)(s, 0.0, 1.0) * 255);
        }
        return t;
    }();
    return lut;
}

float SdrWhite(const wchar_t* gdiName) { // the screen's "sdr content brightness", which is what white looks like next to hdr
    UINT32 np = 0, nm = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) != ERROR_SUCCESS) return kDefaultWhite;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(np);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(nm);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths.data(), &nm, modes.data(), nullptr) != ERROR_SUCCESS) return kDefaultWhite;
    for (UINT32 i = 0; i < np; ++i) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME src = {};
        src.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof src, paths[i].sourceInfo.adapterId, paths[i].sourceInfo.id};
        if (DisplayConfigGetDeviceInfo(&src.header) != ERROR_SUCCESS || wcscmp(src.viewGdiDeviceName, gdiName)) continue;
        DISPLAYCONFIG_SDR_WHITE_LEVEL wl = {};
        wl.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL, sizeof wl, paths[i].targetInfo.adapterId, paths[i].targetInfo.id};
        if (DisplayConfigGetDeviceInfo(&wl.header) == ERROR_SUCCESS && wl.SDRWhiteLevel) return wl.SDRWhiteLevel / 1000.0f; // 1000 is 80 nits, scrgb's 1
    }
    return kDefaultWhite;
}

void Parallel(UINT rows, const std::function<void(UINT, UINT)>& f) { // rows split over the cores: a 4k hdr frame converts in a few milliseconds
    unsigned n = (std::max)(1u, (std::min)(std::thread::hardware_concurrency(), (unsigned)(rows / kRowsEach) + 1));
    std::vector<std::thread> pool;
    UINT step = (rows + n - 1) / n;
    for (unsigned k = 1; k < n; ++k) pool.emplace_back(f, (std::min)(rows, k * step), (std::min)(rows, (k + 1) * step));
    f(0, (std::min)(rows, step));
    for (auto& t : pool) t.join();
}

void ToneMap(const uint8_t* half, size_t pitch, UINT w, UINT h, float white, uint8_t* out) { // scrgb half floats, pitch bytes a row, to srgb bgra
    const auto& lut = Srgb();
    float inv = 1 / white;
    Parallel(h, [&](UINT y0, UINT y1) {
        for (UINT y = y0; y < y1; ++y) {
            const uint16_t* s = (const uint16_t*)(half + y * pitch);
            uint8_t* d = out + (size_t)y * w * 4;
            for (UINT x = 0; x < w; ++x, s += 4, d += 4) {
                __m128 v = _mm_cvtph_ps(_mm_loadl_epi64((const __m128i*)s)); // four halves at once
                float rgb[4];
                _mm_storeu_ps(rgb, v);
                for (float& c : rgb)
                    if (!(c < kHalfMax)) c = kHalfMax; // infinity or nan: the brightest a half holds, never an index past the table
                float r = (std::max)(rgb[0] * inv, 0.0f), g = (std::max)(rgb[1] * inv, 0.0f), b = (std::max)(rgb[2] * inv, 0.0f); // wide-gamut negatives sit outside srgb: dropped
                float peak = (std::max)(r, (std::max)(g, b));
                if (peak > kKnee) { // a shoulder, keeping the hue: highlights brighten towards white rather than clip flat
                    float to = kKnee + (1 - kKnee) * (1 - std::exp(-(peak - kKnee) / (1 - kKnee)));
                    float k = to / peak;
                    r *= k, g *= k, b *= k;
                }
                d[0] = lut[(size_t)((std::min)(b, 1.0f) * kLut)], d[1] = lut[(size_t)((std::min)(g, 1.0f) * kLut)], d[2] = lut[(size_t)((std::min)(r, 1.0f) * kLut)], d[3] = 255;
            }
        }
    });
}

Picture Rotate(Picture p, DXGI_MODE_ROTATION rot) { // duplication hands a turned screen's frame over unturned
    if (rot != DXGI_MODE_ROTATION_ROTATE90 && rot != DXGI_MODE_ROTATION_ROTATE180 && rot != DXGI_MODE_ROTATION_ROTATE270) return p;
    bool swap = rot != DXGI_MODE_ROTATION_ROTATE180;
    Picture o;
    o.w = swap ? p.h : p.w, o.h = swap ? p.w : p.h, o.white = p.white;
    o.px.resize(p.px.size());
    const uint32_t* s = (const uint32_t*)p.px.data();
    uint32_t* d = (uint32_t*)o.px.data();
    for (UINT y = 0; y < p.h; ++y)
        for (UINT x = 0; x < p.w; ++x) {
            UINT nx, ny;
            if (rot == DXGI_MODE_ROTATION_ROTATE90) nx = p.h - 1 - y, ny = x;
            else if (rot == DXGI_MODE_ROTATION_ROTATE270) nx = y, ny = p.w - 1 - x;
            else nx = p.w - 1 - x, ny = p.h - 1 - y;
            d[(size_t)ny * o.w + nx] = s[(size_t)y * p.w + x];
        }
    return o; // the hdr copy isn't turned: a turned hdr screen saves its jxr as sdr
}

void DrawCursor(Picture& p, const RECT& screen) { // the pointer as windows draws it, over the picture where it is
    CURSORINFO ci = {sizeof ci};
    if (!GetCursorInfo(&ci) || !(ci.flags & CURSOR_SHOWING) || !PtInRect(&screen, ci.ptScreenPos)) return;
    ICONINFO ii = {};
    if (!GetIconInfo(ci.hCursor, &ii)) return;
    if (ii.hbmMask) DeleteObject(ii.hbmMask);
    if (ii.hbmColor) DeleteObject(ii.hbmColor);
    BITMAPINFO bi = {};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), (LONG)p.w, -(LONG)p.h, 1, 32, BI_RGB};
    void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP dib = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (dib) {
        HGDIOBJ old = SelectObject(dc, dib);
        memcpy(bits, p.px.data(), p.px.size());
        DrawIconEx(dc, ci.ptScreenPos.x - screen.left - (int)ii.xHotspot, ci.ptScreenPos.y - screen.top - (int)ii.yHotspot, ci.hCursor, 0, 0, 0, nullptr, DI_NORMAL | DI_DEFAULTSIZE);
        GdiFlush();
        memcpy(p.px.data(), bits, p.px.size());
        for (size_t i = 3; i < p.px.size(); i += 4) p.px[i] = 255; // gdi leaves alpha as it likes: a screen is opaque
        SelectObject(dc, old);
        DeleteObject(dib);
    }
    DeleteDC(dc);
}

bool Read(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* tex, UINT w, UINT h, Picture& out, bool hdr, bool keepHdr, float white) {
    D3D11_TEXTURE2D_DESC d;
    tex->GetDesc(&d);
    d.Width = w, d.Height = h;
    d.Usage = D3D11_USAGE_STAGING, d.BindFlags = 0, d.CPUAccessFlags = D3D11_CPU_ACCESS_READ, d.MiscFlags = 0, d.MipLevels = 1, d.ArraySize = 1;
    ComPtr<ID3D11Texture2D> stage;
    if (FAILED(dev->CreateTexture2D(&d, nullptr, &stage))) return false;
    D3D11_BOX box = {0, 0, 0, w, h, 1};
    ctx->CopySubresourceRegion(stage.Get(), 0, 0, 0, 0, tex, 0, &box);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(stage.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
    out.w = w, out.h = h, out.white = white;
    out.px.resize((size_t)w * h * 4);
    if (hdr) {
        if (keepHdr) {
            out.hdr.resize((size_t)w * h * 4);
            for (UINT y = 0; y < h; ++y) memcpy(out.hdr.data() + (size_t)y * w * 4, (const uint8_t*)m.pData + (size_t)y * m.RowPitch, (size_t)w * 8);
        }
        ToneMap((const uint8_t*)m.pData, m.RowPitch, w, h, white, out.px.data()); // straight off the frame: no copy of it just for this
    } else {
        for (UINT y = 0; y < h; ++y) memcpy(out.px.data() + (size_t)y * w * 4, (const uint8_t*)m.pData + (size_t)y * m.RowPitch, (size_t)w * 4);
    }
    ctx->Unmap(stage.Get(), 0);
    return true;
}

bool Opaque(const Picture& p) {
    for (size_t i = 3; i < p.px.size(); i += 4)
        if (p.px[i] != 255) return false;
    return true;
}

HRESULT Begin(IWICImagingFactory* f, IStream* stream, int format, int quality, UINT w, UINT h, ComPtr<IWICBitmapEncoder>& enc, ComPtr<IWICBitmapFrameEncode>& frame) { // the file's one frame, its options set, waiting for its pixel format
    ComPtr<IPropertyBag2> bag;
    const GUID& container = format == kJpg ? GUID_ContainerFormatJpeg : format == kJxr ? GUID_ContainerFormatWmp : GUID_ContainerFormatPng;
    HRESULT hr;
    if (FAILED(hr = f->CreateEncoder(container, nullptr, &enc)) || FAILED(hr = enc->Initialize(stream, WICBitmapEncoderNoCache)) || FAILED(hr = enc->CreateNewFrame(&frame, &bag)))
        return hr;
    if (bag && format != kPng) {
        PROPBAG2 opt = {};
        opt.pstrName = (LPOLESTR)L"ImageQuality";
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_R4;
        v.fltVal = format == kJxr ? 1.0f : (std::clamp)(quality, 1, 100) / 100.0f; // jxr at full quality: nothing lost
        bag->Write(1, &opt, &v);
        if (format == kJpg && quality >= kFullColourFrom) {
            opt.pstrName = (LPOLESTR)L"JpegYCrCbSubsampling";
            VariantInit(&v);
            v.vt = VT_UI1;
            v.bVal = (BYTE)WICJpegYCrCbSubsampling444;
            bag->Write(1, &opt, &v);
        }
    }
    if (FAILED(hr = frame->Initialize(bag.Get()))) return hr;
    return frame->SetSize(w, h);
}

HRESULT Encode(const Picture& p, IStream* stream, int format, int quality) {
    ComPtr<IWICImagingFactory> f;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f));
    if (FAILED(hr)) return hr;
    bool hdr = format == kJxr && p.hdr.size() == (size_t)p.w * p.h * 4;
    bool alpha = !Opaque(p);
    ComPtr<IWICBitmap> bmp;
    if (hdr) hr = f->CreateBitmapFromMemory(p.w, p.h, GUID_WICPixelFormat64bppRGBAHalf, p.w * 8, (UINT)(p.hdr.size() * 2), (BYTE*)p.hdr.data(), &bmp);
    else hr = f->CreateBitmapFromMemory(p.w, p.h, GUID_WICPixelFormat32bppPBGRA, p.w * 4, (UINT)p.px.size(), (BYTE*)p.px.data(), &bmp);
    if (FAILED(hr)) return hr;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(hr = Begin(f.Get(), stream, format, quality, p.w, p.h, enc, frame))) return hr;
    WICPixelFormatGUID want = hdr ? GUID_WICPixelFormat64bppRGBAHalf : (format == kJpg || !alpha) ? GUID_WICPixelFormat24bppBGR : GUID_WICPixelFormat32bppBGRA; // opaque pngs leave the alpha out: smaller, the same picture
    WICPixelFormatGUID have = want;
    if (FAILED(hr = frame->SetPixelFormat(&have))) return hr;
    ComPtr<IWICBitmapSource> src = bmp;
    WICPixelFormatGUID from = hdr ? GUID_WICPixelFormat64bppRGBAHalf : GUID_WICPixelFormat32bppPBGRA;
    if (have != from) {
        ComPtr<IWICFormatConverter> conv;
        if (FAILED(hr = f->CreateFormatConverter(&conv)) || FAILED(hr = conv->Initialize(bmp.Get(), have, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))) return hr;
        src = conv;
    }
    if (FAILED(hr = frame->WriteSource(src.Get(), nullptr)) || FAILED(hr = frame->Commit())) return hr;
    return enc->Commit();
}

void Straight(uint8_t* p, size_t pixels) { // the colour taken back out of its alpha
    for (uint8_t* end = p + pixels * 4; p < end; p += 4) {
        const uint8_t a = p[3];
        if (a == 255 || a == 0) continue;
        for (int i = 0; i < 3; ++i) p[i] = (uint8_t)(std::min)(255, p[i] * 255 / a);
    }
}

void Pack(uint8_t* p, size_t pixels) { // the alpha squeezed out, in place: it only ever writes behind what it reads
    const uint8_t* s = p;
    for (size_t i = 0; i < pixels; ++i, s += 4, p += 3) p[0] = s[0], p[1] = s[1], p[2] = s[2];
}

HRESULT Encode(const Source& s, IStream* stream, int format, int quality) { // as above, from rows as they come: png and jpg
    if (!s.w || !s.h || !s.step || !s.rows) return E_INVALIDARG;
    ComPtr<IWICImagingFactory> f;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> frame;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f));
    if (FAILED(hr) || FAILED(hr = Begin(f.Get(), stream, format, quality, s.w, s.h, enc, frame))) return hr;
    const bool alpha = s.alpha && format != kJpg;
    const WICPixelFormatGUID want = alpha ? GUID_WICPixelFormat32bppBGRA : GUID_WICPixelFormat24bppBGR;
    WICPixelFormatGUID have = want;
    if (FAILED(hr = frame->SetPixelFormat(&have))) return hr;
    if (have != want) return WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT; // windows' own png and jpg writers take both
    std::vector<uint8_t> buf((size_t)s.w * s.step * 4);
    const UINT stride = s.w * (alpha ? 4 : 3);
    for (UINT y = 0; y < s.h; y += s.step) {
        const UINT n = (std::min)(s.step, s.h - y);
        if (!s.rows(y, n, buf.data())) return E_FAIL;
        if (alpha) Straight(buf.data(), (size_t)s.w * n);
        else Pack(buf.data(), (size_t)s.w * n);
        if (FAILED(hr = frame->WritePixels(n, stride, stride * n, buf.data()))) return hr;
    }
    if (FAILED(hr = frame->Commit())) return hr;
    return enc->Commit();
}

}

namespace {

bool Through(const WGC::GraphicsCaptureItem& item, bool cursor, bool hdr, bool keepHdr, float white, Picture& out) { // one frame of windows' capture of a window or a screen
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<IDXGIDevice> dxgi;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx)) || FAILED(dev.As(&dxgi)))
        return false;
    winrt::com_ptr<::IInspectable> insp;
    if (FAILED(CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), insp.put()))) return false;
    auto rt = insp.as<WGX::Direct3D11::IDirect3DDevice>();
    auto fmt = hdr ? WGX::DirectXPixelFormat::R16G16B16A16Float : WGX::DirectXPixelFormat::B8G8R8A8UIntNormalized;
    auto pool = WGC::Direct3D11CaptureFramePool::CreateFreeThreaded(rt, fmt, 1, item.Size());
    auto session = pool.CreateCaptureSession(item);
    session.IsCursorCaptureEnabled(cursor);
    try {
        session.IsBorderRequired(false); // windows 11: no yellow frame flashing round it
    } catch (...) {
    }
    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    auto token = pool.FrameArrived([ready](auto&&, auto&&) { SetEvent(ready); });
    session.StartCapture();
    bool ok = WaitForSingleObject(ready, kWindowWaitMs) == WAIT_OBJECT_0;
    if (ok) {
        auto frame = pool.TryGetNextFrame();
        ok = frame != nullptr;
        if (ok) {
            auto size = frame.ContentSize();
            auto access = frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
            ComPtr<ID3D11Texture2D> tex;
            ok = SUCCEEDED(access->GetInterface(IID_PPV_ARGS(&tex))) && size.Width > 0 && size.Height > 0 &&
                 Read(dev.Get(), ctx.Get(), tex.Get(), (UINT)size.Width, (UINT)size.Height, out, hdr, keepHdr, white);
        }
    }
    pool.FrameArrived(token);
    session.Close();
    pool.Close();
    CloseHandle(ready);
    return ok && !out.Empty();
}

bool Monitor(HMONITOR mon, bool cursor, bool keepHdr, Picture& out) {
    try {
        MONITORINFOEXW mi = {};
        mi.cbSize = sizeof mi;
        GetMonitorInfoW(mon, &mi);
        bool hdr = false;
        float white = 1;
        ComPtr<IDXGIFactory1> f;
        ComPtr<IDXGIAdapter1> a;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&f))))
            for (UINT i = 0; f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; ++i, a.Reset()) {
                ComPtr<IDXGIOutput> o;
                for (UINT j = 0; a->EnumOutputs(j, &o) != DXGI_ERROR_NOT_FOUND; ++j, o.Reset()) {
                    ComPtr<IDXGIOutput6> o6;
                    DXGI_OUTPUT_DESC1 d = {};
                    if (SUCCEEDED(o.As(&o6)) && SUCCEEDED(o6->GetDesc1(&d)) && d.Monitor == mon && d.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020)
                        hdr = true, white = SdrWhite(mi.szDevice);
                }
            }
        auto interop = winrt::get_activation_factory<WGC::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        WGC::GraphicsCaptureItem item{nullptr};
        if (FAILED(interop->CreateForMonitor(mon, winrt::guid_of<WGC::GraphicsCaptureItem>(), winrt::put_abi(item))) || !item) return false;
        return Through(item, cursor, hdr, keepHdr, white, out);
    } catch (...) {
        return false;
    }
}

}

std::vector<Screen> Screens(bool cursor, bool keepHdr) {
    std::vector<Screen> out;
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return out;
    ComPtr<IDXGIAdapter1> a;
    for (UINT ai = 0; factory->EnumAdapters1(ai, &a) != DXGI_ERROR_NOT_FOUND; ++ai, a.Reset()) {
        ComPtr<ID3D11Device> dev;
        ComPtr<ID3D11DeviceContext> ctx;
        ComPtr<IDXGIOutput> o;
        for (UINT oi = 0; a->EnumOutputs(oi, &o) != DXGI_ERROR_NOT_FOUND; ++oi, o.Reset()) {
            ComPtr<IDXGIOutput6> o6;
            DXGI_OUTPUT_DESC1 d = {};
            if (FAILED(o.As(&o6)) || FAILED(o6->GetDesc1(&d)) || !d.AttachedToDesktop) continue;
            if (!dev && FAILED(D3D11CreateDevice(a.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx)))
                break; // one device per graphics card, made only if it drives a screen
            bool hdr = d.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
            DXGI_FORMAT want[] = {hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM};
            ComPtr<IDXGIOutputDuplication> dup;
            if (FAILED(o6->DuplicateOutput1(dev.Get(), 0, 1, want, &dup))) {
                hdr = false;
                if (FAILED(o6->DuplicateOutput(dev.Get(), &dup))) continue; // another app holds it, or a secure desktop is up
            }
            ComPtr<IDXGIResource> res;
            DXGI_OUTDUPL_FRAME_INFO fi = {};
            HRESULT hr = DXGI_ERROR_WAIT_TIMEOUT;
            for (UINT t = 0; t < kAcquireTries; ++t) { // a frame that only moved the pointer has no picture yet: the next one with one
                res.Reset();
                hr = dup->AcquireNextFrame(kAcquireMs, &fi, &res);
                if (SUCCEEDED(hr) && fi.LastPresentTime.QuadPart) break;
                if (SUCCEEDED(hr)) dup->ReleaseFrame(), hr = DXGI_ERROR_WAIT_TIMEOUT;
            }
            if (FAILED(hr)) { // the screen stood still: windows' own capture of it has the picture at once
                Screen s;
                s.mon = d.Monitor;
                s.rc = d.DesktopCoordinates;
                if (Monitor(d.Monitor, cursor, keepHdr, s.pic)) out.push_back(std::move(s));
                continue;
            }
            ComPtr<ID3D11Texture2D> tex;
            Screen s;
            s.mon = d.Monitor;
            s.rc = d.DesktopCoordinates;
            if (SUCCEEDED(res.As(&tex))) {
                D3D11_TEXTURE2D_DESC td;
                tex->GetDesc(&td);
                if (Read(dev.Get(), ctx.Get(), tex.Get(), td.Width, td.Height, s.pic, hdr, keepHdr, hdr ? SdrWhite(d.DeviceName) : 1)) {
                    s.pic = Rotate(std::move(s.pic), d.Rotation);
                    if (cursor) DrawCursor(s.pic, s.rc);
                    out.push_back(std::move(s));
                }
            }
            dup->ReleaseFrame();
        }
    }
    std::sort(out.begin(), out.end(), [](const Screen& x, const Screen& y) { return x.rc.left != y.rc.left ? x.rc.left < y.rc.left : x.rc.top < y.rc.top; }); // left to right, as they're arranged
    return out;
}

bool Window(HWND w, bool cursor, Picture& out) {
    try {
        auto interop = winrt::get_activation_factory<WGC::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        WGC::GraphicsCaptureItem item{nullptr};
        if (FAILED(interop->CreateForWindow(w, winrt::guid_of<WGC::GraphicsCaptureItem>(), winrt::put_abi(item))) || !item) return false;
        return Through(item, cursor, false, false, 1, out); // always caught as sdr
    } catch (...) {
        return false;
    }
}

Picture Crop(const Picture& p, const RECT& r) {
    RECT c = {(std::clamp)(r.left, 0L, (LONG)p.w), (std::clamp)(r.top, 0L, (LONG)p.h), (std::clamp)(r.right, 0L, (LONG)p.w), (std::clamp)(r.bottom, 0L, (LONG)p.h)};
    Picture o;
    if (c.right <= c.left || c.bottom <= c.top) return o;
    o.w = (UINT)(c.right - c.left), o.h = (UINT)(c.bottom - c.top), o.white = p.white;
    o.px.resize((size_t)o.w * o.h * 4);
    for (UINT y = 0; y < o.h; ++y) memcpy(o.px.data() + (size_t)y * o.w * 4, p.px.data() + ((size_t)(c.top + y) * p.w + c.left) * 4, (size_t)o.w * 4);
    if (p.hdr.size() == (size_t)p.w * p.h * 4) {
        o.hdr.resize((size_t)o.w * o.h * 4);
        for (UINT y = 0; y < o.h; ++y) memcpy(o.hdr.data() + (size_t)y * o.w * 4, p.hdr.data() + ((size_t)(c.top + y) * p.w + c.left) * 4, (size_t)o.w * 8);
    }
    return o;
}

namespace {

bool There(const std::wstring& path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

std::wstring TempBeside(const std::wstring& path) { // the same folder, so the same drive: putting it in place is a rename
    size_t slash = path.find_last_of(L"\\/");
    wchar_t name[48];
    swprintf_s(name, L"~shot%08lx%08lx%08lx.tmp", GetCurrentProcessId(), GetCurrentThreadId(), GetTickCount());
    return (slash == std::wstring::npos ? std::wstring() : path.substr(0, slash + 1)) + name;
}

bool Flush(const std::wstring& path) { // on the disk before it takes the old one's place: a power cut leaves one or the other
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    bool ok = FlushFileBuffers(f) != 0;
    CloseHandle(f);
    return ok;
}

bool PutInPlace(const std::wstring& temp, const std::wstring& path, bool fresh) {
    for (int i = 1;; ++i) {
        if (fresh) {
            if (MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH)) return true; // looked for and put there in one step: nothing slips in between
            if (There(path)) return DeleteFileW(temp.c_str()), true;
            if (i >= kSwapTries) return false;
            Sleep(kSwapWaitMs);
            continue;
        }
        if (There(path) && ReplaceFileW(path.c_str(), temp.c_str(), nullptr, REPLACEFILE_IGNORE_MERGE_ERRORS | REPLACEFILE_IGNORE_ACL_ERRORS, nullptr, nullptr)) return true; // keeps the old file's permissions and its date made
        if (MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true; // a new file, or a drive that can't do the other
        if (i >= kSwapTries) return false;
        Sleep(kSwapWaitMs);
    }
}

}

namespace {

bool Whole(const std::wstring& path, bool fresh, const std::function<HRESULT(IStream*)>& write) { // whole or not at all: what's there already isn't touched until the new one is complete
    const std::wstring temp = TempBeside(path);
    ComPtr<IStream> s;
    if (FAILED(SHCreateStreamOnFileEx(temp.c_str(), STGM_FAILIFTHERE | STGM_WRITE | STGM_SHARE_EXCLUSIVE, FILE_ATTRIBUTE_NORMAL, TRUE, nullptr, &s))) return false;
    HRESULT hr = E_OUTOFMEMORY;
    try {
        hr = write(s.Get());
    } catch (const std::bad_alloc&) { // the half-made file still goes
    }
    if (SUCCEEDED(hr)) hr = s->Commit(STGC_DEFAULT); // the last of it may fail on a full disk: heard here, not lost when it closes
    s.Reset();
    const bool had = There(path);
    const bool ready = SUCCEEDED(hr) && Flush(temp);
    if (ready && PutInPlace(temp, path, fresh)) return true;
    if (!ready || !had || There(path)) DeleteFileW(temp.c_str()); // only ever our own file, and not when windows lost the old one half way: then it's the only copy
    return false;
}

}

Source Rows(const Picture& p) {
    Source s;
    s.w = p.w, s.h = p.h, s.step = kRowsEach;
    s.alpha = !Opaque(p);
    s.rows = [&p](UINT y, UINT rows, uint8_t* out) {
        memcpy(out, p.px.data() + (size_t)y * p.w * 4, (size_t)rows * p.w * 4);
        return true;
    };
    return s;
}

bool Save(const Picture& p, const std::wstring& path, int format, int quality, bool fresh) {
    return !p.Empty() && Whole(path, fresh, [&](IStream* s) { return Encode(p, s, format, quality); });
}

bool Save(const Source& p, const std::wstring& path, int format, int quality, bool fresh) {
    return Whole(path, fresh, [&](IStream* s) { return Encode(p, s, format, quality); });
}

bool SaveFile(const std::vector<uint8_t>& file, const std::wstring& path, bool fresh) {
    if (file.empty() || file.size() > ULONG_MAX) return false;
    return Whole(path, fresh, [&](IStream* s) {
        ULONG wrote = 0;
        HRESULT hr = s->Write(file.data(), (ULONG)file.size(), &wrote);
        return SUCCEEDED(hr) && wrote != file.size() ? E_FAIL : hr;
    });
}

bool Png(const Source& p, std::vector<uint8_t>& out) {
    out.clear();
    ComPtr<IStream> mem;
    HGLOBAL g = nullptr; // the stream's own: it goes with it
    STATSTG st = {};
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &mem)) || FAILED(Encode(p, mem.Get(), kPng, 100)) || FAILED(mem->Stat(&st, STATFLAG_NONAME)) || FAILED(GetHGlobalFromStream(mem.Get(), &g)))
        return false;
    const auto* bytes = (const uint8_t*)GlobalLock(g);
    if (!bytes) return false;
    out.assign(bytes, bytes + (size_t)st.cbSize.QuadPart);
    GlobalUnlock(g);
    return !out.empty();
}

bool Text(const Picture& p, std::wstring& out) {
    out.clear();
    if (p.Empty()) return false;
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded); // its own worker thread: the wait below is allowed there
    } catch (...) {
    }
    try {
        auto engine = winrt::Windows::Media::Ocr::OcrEngine::TryCreateFromUserProfileLanguages(); // the languages windows is set to, no download
        if (!engine) return false;
        Picture pic = p;
        const UINT most = winrt::Windows::Media::Ocr::OcrEngine::MaxImageDimension();
        while (pic.w > most || pic.h > most) { // too big to read whole: halved until it fits
            Picture half;
            half.w = pic.w / 2, half.h = pic.h / 2;
            half.px.resize((size_t)half.w * half.h * 4);
            for (UINT y = 0; y < half.h; ++y)
                for (UINT x = 0; x < half.w; ++x) memcpy(&half.px[((size_t)y * half.w + x) * 4], &pic.px[((size_t)y * 2 * pic.w + x * 2) * 4], 4);
            pic = std::move(half);
        }
        winrt::Windows::Storage::Streams::Buffer buf((uint32_t)pic.px.size());
        memcpy(buf.data(), pic.px.data(), pic.px.size());
        buf.Length((uint32_t)pic.px.size());
        auto bmp = winrt::Windows::Graphics::Imaging::SoftwareBitmap::CreateCopyFromBuffer(buf, winrt::Windows::Graphics::Imaging::BitmapPixelFormat::Bgra8, (int32_t)pic.w, (int32_t)pic.h,
                                                                                         winrt::Windows::Graphics::Imaging::BitmapAlphaMode::Premultiplied);
        auto result = engine.RecognizeAsync(bmp).get();
        for (const auto& line : result.Lines()) {
            if (!out.empty()) out += L"\r\n";
            out += line.Text().c_str();
        }
        return !out.empty();
    } catch (...) {
        return false;
    }
}

bool CopyText(HWND owner, const std::wstring& s) {
    if (s.empty() || !OpenClipboard(owner)) return false;
    EmptyClipboard();
    bool ok = false;
    size_t bytes = (s.size() + 1) * sizeof(wchar_t);
    if (HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, bytes)) {
        memcpy(GlobalLock(g), s.c_str(), bytes);
        GlobalUnlock(g);
        if (SetClipboardData(CF_UNICODETEXT, g)) ok = true;
        else GlobalFree(g);
    }
    CloseClipboard();
    return ok;
}

namespace {

HGLOBAL NewDib(UINT w, UINT ht, uint8_t*& bits) { // straight alpha, bottom up, as most apps read it; locked, for its pixels
    size_t pixels = (size_t)w * ht * 4;
    HGLOBAL dib = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPV5HEADER) + pixels);
    if (!dib) return nullptr;
    auto* h = (BITMAPV5HEADER*)GlobalLock(dib);
    if (!h) {
        GlobalFree(dib);
        return nullptr;
    }
    *h = {};
    h->bV5Size = sizeof *h, h->bV5Width = (LONG)w, h->bV5Height = (LONG)ht, h->bV5Planes = 1, h->bV5BitCount = 32, h->bV5Compression = BI_BITFIELDS;
    h->bV5RedMask = 0x00FF0000, h->bV5GreenMask = 0x0000FF00, h->bV5BlueMask = 0x000000FF, h->bV5AlphaMask = 0xFF000000;
    h->bV5CSType = LCS_sRGB, h->bV5Intent = LCS_GM_IMAGES, h->bV5SizeImage = (DWORD)pixels;
    bits = (uint8_t*)(h + 1);
    return dib;
}

HGLOBAL DibOf(const std::vector<uint8_t>& png) { // the picture as a bitmap
    ComPtr<IWICImagingFactory> f;
    ComPtr<IWICStream> mem;
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICBitmapSource> src;
    UINT w = 0, h = 0;
    if (png.empty() || png.size() > MAXDWORD || FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) || FAILED(f->CreateStream(&mem)) ||
        FAILED(mem->InitializeFromMemory(const_cast<BYTE*>(png.data()), (DWORD)png.size())) || FAILED(f->CreateDecoderFromStream(mem.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec)) ||
        FAILED(dec->GetFrame(0, &frame)) || FAILED(WICConvertBitmapSource(GUID_WICPixelFormat32bppBGRA, frame.Get(), &src)) || FAILED(src->GetSize(&w, &h)) || !w || !h ||
        (uint64_t)w * h * 4 > UINT_MAX)
        return nullptr;
    uint8_t* d = nullptr;
    HGLOBAL dib = NewDib(w, h, d);
    if (!dib) return nullptr;
    const size_t row = (size_t)w * 4;
    const bool ok = SUCCEEDED(src->CopyPixels(nullptr, w * 4, (UINT)(row * h), d));
    for (UINT y = 0; ok && y < h / 2; ++y) std::swap_ranges(d + y * row, d + (y + 1) * row, d + (h - 1 - y) * row); // read top down, then turned over in place: no second copy
    GlobalUnlock(dib);
    if (ok) return dib;
    GlobalFree(dib);
    return nullptr;
}

HGLOBAL BytesBlock(const std::vector<uint8_t>& bytes) {
    HGLOBAL g = bytes.empty() ? nullptr : GlobalAlloc(GMEM_MOVEABLE, bytes.size());
    if (!g) return nullptr;
    void* to = GlobalLock(g);
    if (!to) {
        GlobalFree(g);
        return nullptr;
    }
    memcpy(to, bytes.data(), bytes.size());
    GlobalUnlock(g);
    return g;
}

bool Hand(UINT format, HGLOBAL g) { // the clipboard owns it from here, or nobody does
    if (!g) return false;
    if (SetClipboardData(format, g)) return true;
    GlobalFree(g);
    return false;
}

}

bool Offer(HWND owner, const std::vector<uint8_t>& png) {
    HGLOBAL g = BytesBlock(png);
    if (!g) return false;
    if (!OpenClipboard(owner)) {
        GlobalFree(g);
        return false;
    }
    EmptyClipboard();
    SetClipboardData(CF_DIBV5, nullptr); // promised, not made: it's many times the png's size and most apps never ask
    const bool ok = Hand(RegisterClipboardFormatW(L"PNG"), g); // what browsers, chats and office take first: no quality lost
    CloseClipboard();
    return ok;
}

void Render(UINT format, const std::vector<uint8_t>& png) {
    if (format == CF_DIBV5) Hand(CF_DIBV5, DibOf(png));
}

}
