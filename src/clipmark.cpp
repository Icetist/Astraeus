#include "clipmark.h"

#include "glyphs.h"

#include <dwmapi.h>
#include <objbase.h>

#include <algorithm>
#include <cmath>
#include <deque>
#include <mutex>
#include <utility>

namespace {

constexpr wchar_t kClass[] = L"AstraeusClipMark";
constexpr UINT kDrawn = WM_APP + 1; // to its own window: the mark asked for is drawn, wparam which
constexpr UINT_PTR kTimer = 1;
constexpr int kSteps = 5; // of the fade, each way: every one is a new picture on the screen
constexpr UINT kStepMs = 16;
constexpr UINT kHoldMs = 1200, kHoldBadMs = 2500; // how long it stays; a failure has a reason to read
constexpr ULONGLONG kLateMs = 1500; // drawn later than this, its moment has gone

constexpr float kLowH = 36, kTallH = 46; // one line, two lines
constexpr float kDotR = 11, kIconSize = 15;
constexpr float kPadL = 8, kGap = 9, kPadR = 18;
constexpr float kTitleSize = 13, kDetailSize = 11;
constexpr float kTitleLine = 18, kDetailLine = 15;
constexpr float kMaxText = 330; // a longer reason ends in dots
constexpr float kEdgeGap = 14; // from the screen's edge

int Glyph(ClipMark::Kind k) { return k == ClipMark::kSaved ? glyph::Check : k == ClipMark::kFailed ? glyph::Close : glyph::Pad; }

}

struct ClipMark::Picture {
    Words words;
    Look look;
    HBITMAP dib = nullptr;
    SIZE size{};

    Picture() = default;
    Picture(const Picture&) = delete;
    Picture& operator=(const Picture&) = delete;
    ~Picture() {
        if (dib) DeleteObject(dib);
    }
};

struct ClipMark::Painter {
    struct Job {
        Words words;
        Look look;
        ComPtr<IDWriteFactory> dw; // shared, so any thread may use it and the formats made by it
        ComPtr<IDWriteTextFormat> title, detail, icon;
        HWND tell = nullptr; // null: drawn ahead, nobody waits for it
        int which = 0;
    };
    std::mutex mu;
    std::deque<Job> jobs;
    std::vector<std::shared_ptr<Picture>> done;
    bool busy = false;

    void Work();
    static std::shared_ptr<Picture> Paint(const Job& j, ID2D1Factory* d2d, IWICImagingFactory* wic);
};

std::shared_ptr<ClipMark::Picture> ClipMark::Painter::Paint(const Job& j, ID2D1Factory* d2d, IWICImagingFactory* wic) {
    if (!j.dw || !j.title || !j.detail || !j.icon) return nullptr;
    const Words& w = j.words;
    const Look& l = j.look;
    const bool two = !w.detail.empty();
    ComPtr<IDWriteTextLayout> title, detail, icon;
    DWRITE_TEXT_METRICS tm{}, dm{};
    const wchar_t mark = (wchar_t)Glyph(w.kind);
    if (FAILED(j.dw->CreateTextLayout(w.title.c_str(), (UINT32)w.title.size(), j.title.Get(), kMaxText, kTitleLine, &title)) || FAILED(title->GetMetrics(&tm)) ||
        FAILED(j.dw->CreateTextLayout(&mark, 1, j.icon.Get(), 2 * kDotR, 2 * kDotR, &icon)))
        return nullptr;
    if (two && (FAILED(j.dw->CreateTextLayout(w.detail.c_str(), (UINT32)w.detail.size(), j.detail.Get(), kMaxText, kDetailLine, &detail)) || FAILED(detail->GetMetrics(&dm)))) return nullptr;
    const float textX = kPadL + 2 * kDotR + kGap, textW = (std::min)((std::max)(tm.width, dm.width), kMaxText);
    const float width = std::ceil(textX + textW + kPadR), height = two ? kTallH : kLowH;
    const UINT pxW = (UINT)std::ceil(width * l.scale), pxH = (UINT)std::ceil(height * l.scale);
    ComPtr<IWICBitmap> bmp;
    ComPtr<ID2D1RenderTarget> rt;
    ComPtr<ID2D1SolidColorBrush> brush;
    const D2D1_RENDER_TARGET_PROPERTIES how = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96 * l.scale, 96 * l.scale); // the processor's: no graphics device is made for it
    if (FAILED(wic->CreateBitmap(pxW, pxH, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp)) || FAILED(d2d->CreateWicBitmapRenderTarget(bmp.Get(), how, &rt)) ||
        FAILED(rt->CreateSolidColorBrush(l.fill.D2D(), &brush)))
        return nullptr;
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE); // cleartype breaks on transparent bg
    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));
    const float r = height / 2;
    rt->FillRoundedRectangle({{0, 0, width, height}, r, r}, brush.Get());
    brush->SetColor(l.edge.D2D());
    rt->DrawRoundedRectangle({{0.5f, 0.5f, width - 0.5f, height - 0.5f}, r - 0.5f, r - 0.5f}, brush.Get(), 1);
    brush->SetColor(l.dot.D2D());
    rt->FillEllipse({{kPadL + kDotR, r}, kDotR, kDotR}, brush.Get());
    brush->SetColor(l.icon.D2D());
    rt->DrawTextLayout({kPadL, r - kDotR}, icon.Get(), brush.Get());
    const float textY = r - (two ? kTitleLine + kDetailLine : kTitleLine) / 2;
    brush->SetColor(l.text.D2D());
    rt->DrawTextLayout({textX, textY}, title.Get(), brush.Get());
    if (two) {
        brush->SetColor(l.dim.D2D());
        rt->DrawTextLayout({textX, textY + kTitleLine}, detail.Get(), brush.Get());
    }
    if (FAILED(rt->EndDraw())) return nullptr;

    auto p = std::make_shared<Picture>();
    BITMAPINFO bi{};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), (LONG)pxW, -(LONG)pxH, 1, 32, BI_RGB}; // top-down rows
    void* bits = nullptr;
    p->dib = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!p->dib || !bits || FAILED(bmp->CopyPixels(nullptr, pxW * 4, pxW * pxH * 4, static_cast<BYTE*>(bits)))) return nullptr;
    p->words = w, p->look = l, p->size = {(LONG)pxW, (LONG)pxH};
    return p;
}

void ClipMark::Painter::Work() {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    {
        ComPtr<ID2D1Factory> d2d; // its own: the app's belongs to the ui thread
        ComPtr<IWICImagingFactory> wic;
        const bool able = SUCCEEDED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d.GetAddressOf())) &&
                          SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)));
        for (;;) {
            Job job;
            {
                std::lock_guard<std::mutex> lock(mu);
                if (jobs.empty()) {
                    busy = false;
                    break;
                }
                job = std::move(jobs.front());
                jobs.pop_front();
            }
            std::shared_ptr<Picture> p = able ? Paint(job, d2d.Get(), wic.Get()) : nullptr;
            if (p) {
                std::lock_guard<std::mutex> lock(mu);
                done.push_back(std::move(p));
            }
            if (job.tell) PostMessageW(job.tell, kDrawn, (WPARAM)job.which, 0); // also when it couldn't be: then only the sound says it
        }
    }
    if (SUCCEEDED(com)) CoUninitialize();
}

ClipMark::ClipMark() : painter(std::make_unique<Painter>()) {}

ClipMark::~ClipMark() {
    {
        std::lock_guard<std::mutex> lock(painter->mu);
        painter->jobs.clear();
    }
    if (thread.joinable()) thread.join();
    if (window) DestroyWindow(window);
}

void ClipMark::Push(const Words& w, const Look& l, bool now) {
    Painter::Job job;
    job.words = w, job.look = l;
    job.dw = gfx::DWrite(); // the app's formats are looked up here, on the ui thread; the other one only reads them
    job.title = gfx::TextFmt(Weight::Medium, kTitleSize, Align::Left);
    job.detail = gfx::TextFmt(Weight::Regular, kDetailSize, Align::Left);
    job.icon = gfx::IconFmt(kIconSize, true);
    if (now) job.tell = window, job.which = asked;
    bool idle = false;
    {
        std::lock_guard<std::mutex> lock(painter->mu);
        if (now) painter->jobs.push_front(std::move(job));
        else painter->jobs.push_back(std::move(job));
        idle = !painter->busy;
        painter->busy = true;
    }
    if (idle) {
        if (thread.joinable()) thread.join(); // out of work, so at its end
        thread = std::thread([p = painter.get()] { p->Work(); });
    }
    if (idle || now) SetThreadPriority(thread.native_handle(), now ? THREAD_PRIORITY_NORMAL : THREAD_PRIORITY_BELOW_NORMAL); // ahead of time it never gets in the game's way
}

void ClipMark::Collect() {
    std::lock_guard<std::mutex> lock(painter->mu);
    for (auto& p : painter->done) pictures.push_back(std::move(p));
    painter->done.clear();
}

void ClipMark::Prune() {
    std::erase_if(pictures, [this](const std::shared_ptr<Picture>& p) { return !(p->look == look) || std::find(wanted.begin(), wanted.end(), p->words) == wanted.end(); });
}

std::shared_ptr<ClipMark::Picture> ClipMark::Find(const Words& w, const Look& l) const {
    for (const auto& p : pictures)
        if (p->words == w && p->look == l) return p;
    return nullptr;
}

void ClipMark::Ready(std::vector<Words> all, const Look& l) {
    if (all == wanted && l == look) return;
    wanted = std::move(all), look = l;
    {
        std::lock_guard<std::mutex> lock(painter->mu);
        std::erase_if(painter->jobs, [](const Painter::Job& j) { return !j.tell; }); // for the look or the length before
    }
    Collect();
    Prune();
    for (const Words& w : wanted)
        if (!Find(w, look)) Push(w, look, false);
}

void ClipMark::Rest() {
    if (wanted.empty()) return;
    wanted.clear();
    Collect();
    Prune();
}

void ClipMark::Show(const Words& w, const Look& l, HMONITOR on, int edge, bool calm) {
    place = on, side = edge, still = calm;
    ++asked;
    waiting = false;
    Collect();
    if (auto p = Find(w, l)) return Present(std::move(p));
    if (!Window()) return;
    askedWords = w, askedLook = l, askedAt = GetTickCount64();
    waiting = true;
    Push(w, l, true);
}

void ClipMark::Drawn(int which) {
    Collect();
    if (!waiting || which != asked) return; // a newer one is on its way
    waiting = false;
    auto p = GetTickCount64() - askedAt <= kLateMs ? Find(askedWords, askedLook) : nullptr;
    if (p) Present(std::move(p));
    else if (!shown) Leave();
}

bool ClipMark::Window() {
    if (window) return true;
    const HINSTANCE inst = GetModuleHandleW(nullptr);
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc = {sizeof(wc)};
        wc.lpfnWndProc = Proc;
        wc.hInstance = inst;
        wc.lpszClassName = kClass;
        registered = RegisterClassExW(&wc) != 0;
    }
    window = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, // seen and nothing else: no focus, no clicks, no taskbar button
                             kClass, L"Clip", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, inst, this);
    if (!window) return false;
    const BOOL off = TRUE;
    DwmSetWindowAttribute(window, DWMWA_TRANSITIONS_FORCEDISABLED, &off, sizeof(off)); // its own few steps, not dwm's
    return true;
}

void ClipMark::Present(std::shared_ptr<Picture> p) {
    MONITORINFO mi = {sizeof(mi)};
    if (!Window() || !GetMonitorInfoW(place, &mi)) return Leave();
    const RECT& s = mi.rcMonitor;
    const LONG gap = std::lround(kEdgeGap * p->look.scale);
    at.x = side == 1 ? s.left + gap : side == 2 ? s.right - gap - p->size.cx : s.left + (s.right - s.left - p->size.cx) / 2;
    at.y = s.top + gap;
    up = std::move(p);
    out = false;
    step = still ? kSteps : (std::max)(step, 1); // one that's already up only changes its words
    if (!Blend()) return Leave();
    const std::wstring said = up->words.detail.empty() ? up->words.title : up->words.title + L", " + up->words.detail;
    SetWindowTextW(window, said.c_str()); // what a screen reader says
    if (!shown) SetWindowPos(window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW); // once as it comes: whatever comes up over it later stays there
    shown = true;
    NotifyWinEvent(EVENT_SYSTEM_ALERT, window, OBJID_ALERT, CHILDID_SELF);
    SetTimer(window, kTimer, step < kSteps ? kStepMs : up->words.kind == kFailed ? kHoldBadMs : kHoldMs, nullptr);
}

bool ClipMark::Blend() {
    HDC dc = CreateCompatibleDC(nullptr);
    if (!dc) return false;
    HGDIOBJ old = SelectObject(dc, up->dib);
    SIZE size = up->size;
    POINT from{};
    BLENDFUNCTION blend = {AC_SRC_OVER, 0, (BYTE)(255 * step / kSteps), AC_SRC_ALPHA};
    const BOOL ok = UpdateLayeredWindow(window, nullptr, &at, &size, dc, &from, 0, &blend, ULW_ALPHA);
    SelectObject(dc, old);
    DeleteDC(dc);
    return ok != FALSE;
}

void ClipMark::Tick() {
    if (!up) return Leave();
    if (!out && step < kSteps) ++step; // coming
    else {
        out = true; // it has been up long enough
        if (still || --step <= 0) return Leave();
    }
    if (!Blend()) return Leave();
    SetTimer(window, kTimer, out || step < kSteps ? kStepMs : up->words.kind == kFailed ? kHoldBadMs : kHoldMs, nullptr);
}

void ClipMark::Leave() { // off the game at once; the window itself goes too, unless the next mark is being drawn for it
    if (window && waiting) KillTimer(window, kTimer), ShowWindow(window, SW_HIDE);
    else if (window) DestroyWindow(window);
    up.reset();
    step = 0;
    shown = out = false;
    Prune();
}

LRESULT CALLBACK ClipMark::Proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
    auto* self = reinterpret_cast<ClipMark*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    switch (msg) {
    case WM_NCHITTEST: return HTTRANSPARENT;
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_DPICHANGED: return 0; // drawn for the screen it's on
    case WM_TIMER:
        KillTimer(h, wp);
        if (self) self->Tick();
        return 0;
    case kDrawn:
        if (self) self->Drawn((int)wp);
        return 0;
    case WM_DISPLAYCHANGE: // the game took another mode: its place isn't there any more
        if (self && self->shown) self->Leave();
        return 0;
    case WM_NCDESTROY:
        SetWindowLongPtrW(h, GWLP_USERDATA, 0);
        if (self) self->window = nullptr;
        break;
    }
    return DefWindowProcW(h, msg, wp, lp);
}
