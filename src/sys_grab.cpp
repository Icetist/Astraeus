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
constexpr UINT kRowsEach = 64; // rows a worker converts at a time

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

void ToneMap(const uint16_t* half, UINT w, UINT h, float white, uint8_t* out) { // scrgb half floats to srgb bgra
    const auto& lut = Srgb();
    float inv = 1 / white;
    Parallel(h, [&](UINT y0, UINT y1) {
        for (UINT y = y0; y < y1; ++y) {
            const uint16_t* s = half + (size_t)y * w * 4;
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

bool Read(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* tex, UINT w, UINT h, Picture& out, bool hdr, float white) {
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
        out.hdr.resize((size_t)w * h * 4);
        for (UINT y = 0; y < h; ++y) memcpy(out.hdr.data() + (size_t)y * w * 4, (const uint8_t*)m.pData + (size_t)y * m.RowPitch, (size_t)w * 8);
        ToneMap(out.hdr.data(), w, h, white, out.px.data());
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
    ComPtr<IPropertyBag2> bag;
    const GUID& container = format == kJpg ? GUID_ContainerFormatJpeg : format == kJxr ? GUID_ContainerFormatWmp : GUID_ContainerFormatPng;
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
    }
    if (FAILED(hr = frame->Initialize(bag.Get())) || FAILED(hr = frame->SetSize(p.w, p.h))) return hr;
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

}

namespace {

bool Through(const WGC::GraphicsCaptureItem& item, bool cursor, bool hdr, float white, Picture& out) { // one frame of windows' capture of a window or a screen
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
                 Read(dev.Get(), ctx.Get(), tex.Get(), (UINT)size.Width, (UINT)size.Height, out, hdr, white);
        }
    }
    pool.FrameArrived(token);
    session.Close();
    pool.Close();
    CloseHandle(ready);
    return ok && !out.Empty();
}

bool Monitor(HMONITOR mon, bool cursor, Picture& out) {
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
        return Through(item, cursor, hdr, white, out);
    } catch (...) {
        return false;
    }
}

}

std::vector<Screen> Screens(bool cursor) {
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
                if (Monitor(d.Monitor, cursor, s.pic)) out.push_back(std::move(s));
                continue;
            }
            ComPtr<ID3D11Texture2D> tex;
            Screen s;
            s.mon = d.Monitor;
            s.rc = d.DesktopCoordinates;
            if (SUCCEEDED(res.As(&tex))) {
                D3D11_TEXTURE2D_DESC td;
                tex->GetDesc(&td);
                if (Read(dev.Get(), ctx.Get(), tex.Get(), td.Width, td.Height, s.pic, hdr, hdr ? SdrWhite(d.DeviceName) : 1)) {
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
        return Through(item, cursor, false, 1, out);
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

bool Save(const Picture& p, const std::wstring& path, int format, int quality) {
    if (p.Empty()) return false;
    ComPtr<IStream> s;
    if (FAILED(SHCreateStreamOnFileEx(path.c_str(), STGM_CREATE | STGM_WRITE | STGM_SHARE_EXCLUSIVE, FILE_ATTRIBUTE_NORMAL, TRUE, nullptr, &s))) return false;
    HRESULT hr = Encode(p, s.Get(), format, quality);
    s.Reset();
    if (FAILED(hr)) DeleteFileW(path.c_str()); // half a picture is no picture
    return SUCCEEDED(hr);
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

bool Copy(HWND owner, const Picture& p) {
    if (p.Empty()) return false;
    ComPtr<IStream> mem;
    std::vector<uint8_t> png;
    if (SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &mem)) && SUCCEEDED(Encode(p, mem.Get(), kPng, 100))) {
        HGLOBAL g = nullptr;
        STATSTG st = {};
        if (SUCCEEDED(mem->Stat(&st, STATFLAG_NONAME)) && SUCCEEDED(GetHGlobalFromStream(mem.Get(), &g)))
            if (const uint8_t* b = (const uint8_t*)GlobalLock(g)) png.assign(b, b + st.cbSize.QuadPart), GlobalUnlock(g);
    }
    size_t pixels = (size_t)p.w * p.h * 4;
    HGLOBAL dib = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPV5HEADER) + pixels);
    if (dib) { // straight alpha, bottom up, as most apps read it
        auto* h = (BITMAPV5HEADER*)GlobalLock(dib);
        *h = {};
        h->bV5Size = sizeof *h, h->bV5Width = (LONG)p.w, h->bV5Height = (LONG)p.h, h->bV5Planes = 1, h->bV5BitCount = 32, h->bV5Compression = BI_BITFIELDS;
        h->bV5RedMask = 0x00FF0000, h->bV5GreenMask = 0x0000FF00, h->bV5BlueMask = 0x000000FF, h->bV5AlphaMask = 0xFF000000;
        h->bV5CSType = LCS_sRGB, h->bV5Intent = LCS_GM_IMAGES, h->bV5SizeImage = (DWORD)pixels;
        uint8_t* d = (uint8_t*)(h + 1);
        for (UINT y = 0; y < p.h; ++y) {
            const uint8_t* s = p.px.data() + (size_t)(p.h - 1 - y) * p.w * 4;
            uint8_t* o = d + (size_t)y * p.w * 4;
            for (UINT x = 0; x < p.w; ++x, s += 4, o += 4) {
                uint8_t a = s[3];
                if (a == 255 || a == 0) o[0] = s[0], o[1] = s[1], o[2] = s[2];
                else o[0] = (uint8_t)(s[0] * 255 / a), o[1] = (uint8_t)(s[1] * 255 / a), o[2] = (uint8_t)(s[2] * 255 / a);
                o[3] = a;
            }
        }
        GlobalUnlock(dib);
    }
    if (!OpenClipboard(owner)) {
        if (dib) GlobalFree(dib);
        return false;
    }
    EmptyClipboard();
    bool ok = false;
    if (dib && SetClipboardData(CF_DIBV5, dib)) ok = true;
    else if (dib) GlobalFree(dib);
    if (!png.empty())
        if (HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, png.size())) {
            memcpy(GlobalLock(g), png.data(), png.size());
            GlobalUnlock(g);
            if (SetClipboardData(RegisterClipboardFormatW(L"PNG"), g)) ok = true; // what browsers, discord and office take first: no quality lost
            else GlobalFree(g);
        }
    CloseClipboard();
    return ok;
}

}
