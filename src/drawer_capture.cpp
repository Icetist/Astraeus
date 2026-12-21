// Screenshots and screen recording from the drawer's side: the capture keys, the overlay, the editor and the recorder. While
// a recording runs a small chip sits in a corner of the screen with its time, pause and stop; windows keeps it out of
// every capture, so it never shows up in the recording itself.
#include "drawer.h"

#include <d2d1.h>
#include <dwrite.h>
#include <shellapi.h>
#include <wincodec.h>

#include <algorithm>
#include <climits>
#include <cmath>
#include <ctime>
#include <deque>
#include <exception>
#include <functional>
#include <mutex>
#include <new>
#include <thread>
#include <utility>

#include "glyphs.h"
#include "pages.h"
#include "shot_canvas.h"
#include "sys_grab.h"
#include "sys_keys.h"

namespace {

constexpr UINT kCapSettleMs = 220; // the panel has left the screen before it's caught
constexpr UINT kSecMs = 1000;
constexpr int kNameTries = 999;
constexpr wchar_t kChipClass[] = L"AstraeusRecChip";
constexpr wchar_t kOutClass[] = L"AstraeusShotOut";
constexpr float kChipH = 40, kChipPad = 14, kChipBtn = 30, kChipMargin = 18, kChipR = 20, kChipDot = 5;
const wchar_t* const kShotExt[] = {L".png", L".jpg", L".jxr"};
bool fromKey = false; // the capture being asked for came from a key, not the panel's buttons
shot::Marks capMarks; // what was drawn on the capture ShotDone is about to be given
std::vector<std::wstring> capWriting; // files being written: no other picture takes their names
struct Said {
    std::wstring title, detail;
} capLater; // what went wrong while a capture had the screen: said once it has gone

#ifdef SHOT_BENCH // how long a key press takes to be seen, for the debugger's output
LARGE_INTEGER benchAsked{}, benchCaught{};
void BenchSeen() {
    if (!benchAsked.QuadPart) return;
    LARGE_INTEGER at{}, rate{};
    QueryPerformanceCounter(&at), QueryPerformanceFrequency(&rate);
    wchar_t line[96];
    swprintf_s(line, L"capture: key to overlay %.1f ms, pictures to overlay %.1f ms\n", (double)(at.QuadPart - benchAsked.QuadPart) * 1000 / (double)rate.QuadPart,
               (double)(at.QuadPart - benchCaught.QuadPart) * 1000 / (double)rate.QuadPart);
    OutputDebugStringW(line);
    benchAsked.QuadPart = 0;
}
#endif

std::wstring Stamp() { // "2026-11-28 231205": sorts by time, as windows' own screenshots do
    std::time_t t = std::time(nullptr);
    std::tm local{};
    localtime_s(&local, &t);
    wchar_t s[32];
    wcsftime(s, std::size(s), L"%Y-%m-%d %H%M%S", &local);
    return s;
}

std::wstring FreeName(const std::wstring& dir, const std::wstring& base, const std::wstring& ext) {
    std::wstring p = dir + L"\\" + base + ext;
    auto taken = [](const std::wstring& n) { return GetFileAttributesW(n.c_str()) != INVALID_FILE_ATTRIBUTES || std::find(capWriting.begin(), capWriting.end(), n) != capWriting.end(); };
    for (int i = 2; taken(p) && i <= kNameTries; ++i) p = dir + L"\\" + base + L" (" + std::to_wstring(i) + L")" + ext;
    return p;
}

sys::rec::Scene Chosen(const Model& m) { // what the page has picked: one app's window, or the whole screen under the mouse
    sys::rec::Source s;
    if (m.recWindow && IsWindow(m.recWindow)) {
        if (IsIconic(m.recWindow)) ShowWindow(m.recWindow, SW_RESTORE); // a minimised window gives windows' capture nothing to hand over
        s.kind = sys::rec::Source::kWindow, s.window = m.recWindow, s.what = m.recWindowName;
    } else {
        POINT pt{};
        GetCursorPos(&pt);
        MONITORINFOEXW mi = {};
        mi.cbSize = sizeof mi;
        GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY), &mi);
        s.kind = sys::rec::Source::kScreen, s.what = mi.szDevice;
    }
    sys::rec::Scene scene;
    scene.sources.push_back(s);
    return scene;
}

sys::rec::Scene Picked(const ShotOverlay::Pick& r, Model& m) { // what the overlay picked, as the one thing recorded; the page names it while it runs
    sys::rec::Source s;
    m.recWindow = nullptr;
    if (r.mode == ShotOverlay::kWindow && r.window) {
        wchar_t title[256] = {};
        GetWindowTextW(r.window, title, (int)std::size(title));
        s.kind = sys::rec::Source::kWindow, s.window = r.window, s.what = title;
        m.recWindow = r.window, m.recWindowName = title;
    } else if (r.mode == ShotOverlay::kScreen) {
        MONITORINFOEXW mi = {};
        mi.cbSize = sizeof mi;
        GetMonitorInfoW(r.mon, &mi);
        s.kind = sys::rec::Source::kScreen, s.what = mi.szDevice;
        m.recWindowName = L"Whole screen";
    } else {
        s.kind = sys::rec::Source::kArea, s.area = r.rc;
        m.recWindowName = L"An area of the screen";
    }
    sys::rec::Scene scene;
    scene.sources.push_back(s);
    return scene;
}

std::wstring Clock(double s) {
    int t = (int)(std::max)(s, 0.0);
    wchar_t b[16];
    if (t >= 3600) swprintf_s(b, L"%d:%02d:%02d", t / 3600, t / 60 % 60, t % 60);
    else swprintf_s(b, L"%d:%02d", t / 60, t % 60);
    return b;
}

class Chip { // the recording's corner chip: a layered window drawn with direct2d once a second
public:
    enum Hit { kNone, kPause, kStop };
    void Show(HWND notify, UINT msg, const Theme& t) {
        owner = notify, ownerMsg = msg, theme = t;
        static bool registered = [] {
            WNDCLASSW wc = {};
            wc.lpfnWndProc = Proc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = kChipClass;
            wc.hCursor = LoadCursorW(nullptr, IDC_HAND);
            return RegisterClassW(&wc) != 0;
        }();
        if (!registered || hwnd) return;
        hwnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE, kChipClass, L"Recording", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, GetModuleHandleW(nullptr), this);
        if (!hwnd) return;
        SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE); // never in the recording, nor in a screenshot
        D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d.GetAddressOf());
        DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown**)dw.GetAddressOf());
    }
    void Hide() {
        if (hwnd) DestroyWindow(hwnd), hwnd = nullptr;
    }
    void Update(double secs, bool paused) {
        if (!hwnd || !d2d || !dw) return;
        float s = GetDpiForWindow(hwnd) / 96.0f;
        ComPtr<IDWriteTextFormat> f;
        dw->CreateTextFormat(L"Segoe UI Variable Text", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 13 * s, L"", &f);
        if (!f) return;
        std::wstring text = (paused ? L"Paused  " : L"") + Clock(secs);
        float textW = 78 * s, w = (kChipPad * 2 + kChipDot * 2 + 10 + kChipBtn * 2 + 8) * s + textW, h = kChipH * s;
        int W = (int)std::ceil(w), H = (int)std::ceil(h);
        MONITORINFO mi = {sizeof mi};
        GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);
        x = mi.rcWork.right - W - (int)(kChipMargin * s), y = mi.rcWork.top + (int)(kChipMargin * s);
        BITMAPINFO bi = {};
        bi.bmiHeader = {sizeof(BITMAPINFOHEADER), W, -H, 1, 32, BI_RGB};
        void* bits = nullptr;
        HDC screen = GetDC(nullptr), mem = CreateCompatibleDC(screen);
        HBITMAP dib = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        HGDIOBJ old = dib ? SelectObject(mem, dib) : nullptr;
        ComPtr<ID2D1DCRenderTarget> rt;
        D2D1_RENDER_TARGET_PROPERTIES p = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        RECT all = {0, 0, W, H};
        if (dib && SUCCEEDED(d2d->CreateDCRenderTarget(&p, &rt)) && SUCCEEDED(rt->BindDC(mem, &all))) {
            auto brush = [&](Color c) {
                ComPtr<ID2D1SolidColorBrush> b;
                rt->CreateSolidColorBrush(D2D1::ColorF(c.r, c.g, c.b, c.a), &b);
                return b;
            };
            rt->BeginDraw();
            rt->Clear(D2D1::ColorF(0, 0, 0, 0));
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, w - 0.5f, h - 0.5f), kChipR * s, kChipR * s), brush(theme.bg.Mix(theme.cardHi, 0.4f).Alpha(0.97f)).Get());
            float cx = kChipPad * s + kChipDot * s, cy = h / 2;
            Color red = {0.95f, 0.25f, 0.28f, 1};
            rt->FillEllipse(D2D1::Ellipse({cx, cy}, kChipDot * s, kChipDot * s), brush(paused ? theme.textDim : red).Get());
            float tx = cx + kChipDot * s + 10 * s;
            rt->DrawText(text.c_str(), (UINT32)text.size(), f.Get(), D2D1::RectF(tx, cy - 9 * s, tx + textW, cy + 10 * s), brush(theme.text).Get());
            pauseAt = {tx + textW, (h - kChipBtn * s) / 2, tx + textW + kChipBtn * s, (h + kChipBtn * s) / 2};
            stopAt = {pauseAt.right + 4 * s, pauseAt.top, pauseAt.right + 4 * s + kChipBtn * s, pauseAt.bottom};
            auto bt = brush(theme.track);
            rt->FillEllipse(D2D1::Ellipse({(pauseAt.left + pauseAt.right) / 2, cy}, kChipBtn * s / 2, kChipBtn * s / 2), bt.Get());
            rt->FillEllipse(D2D1::Ellipse({(stopAt.left + stopAt.right) / 2, cy}, kChipBtn * s / 2, kChipBtn * s / 2), bt.Get());
            auto ink = brush(theme.text);
            float px = (pauseAt.left + pauseAt.right) / 2;
            if (paused) { // a play triangle: tap to go on
                ComPtr<ID2D1PathGeometry> g;
                ComPtr<ID2D1GeometrySink> sk;
                if (SUCCEEDED(d2d->CreatePathGeometry(&g)) && SUCCEEDED(g->Open(&sk))) {
                    sk->BeginFigure({px - 3.5f * s, cy - 6 * s}, D2D1_FIGURE_BEGIN_FILLED);
                    sk->AddLine({px + 6 * s, cy});
                    sk->AddLine({px - 3.5f * s, cy + 6 * s});
                    sk->EndFigure(D2D1_FIGURE_END_CLOSED);
                    sk->Close();
                    rt->FillGeometry(g.Get(), ink.Get());
                }
            } else {
                rt->FillRectangle(D2D1::RectF(px - 5 * s, cy - 6 * s, px - 1.5f * s, cy + 6 * s), ink.Get());
                rt->FillRectangle(D2D1::RectF(px + 1.5f * s, cy - 6 * s, px + 5 * s, cy + 6 * s), ink.Get());
            }
            float sx = (stopAt.left + stopAt.right) / 2;
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(sx - 5.5f * s, cy - 5.5f * s, sx + 5.5f * s, cy + 5.5f * s), 2 * s, 2 * s), brush(red).Get());
            rt->EndDraw();
            POINT at = {x, y}, zero = {0, 0};
            SIZE size = {W, H};
            BLENDFUNCTION blend = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
            UpdateLayeredWindow(hwnd, screen, &at, &size, mem, &zero, 0, &blend, ULW_ALPHA);
            ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        }
        if (old) SelectObject(mem, old);
        if (dib) DeleteObject(dib);
        DeleteDC(mem);
        ReleaseDC(nullptr, screen);
    }

private:
    static LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
        if (m == WM_NCCREATE) SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        auto* self = reinterpret_cast<Chip*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (self && m == WM_LBUTTONUP) {
            D2D1_POINT_2F p = {(float)(short)LOWORD(lp), (float)(short)HIWORD(lp)};
            auto in = [&](const D2D1_RECT_F& r) { return p.x >= r.left && p.x < r.right && p.y >= r.top && p.y < r.bottom; };
            int hit = in(self->stopAt) ? kStop : in(self->pauseAt) ? kPause : kNone;
            if (hit) PostMessageW(self->owner, self->ownerMsg, hit == kStop ? 2 : 3, 0); // the drawer acts on it, on its own thread
            return 0;
        }
        if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE; // a click never takes focus from what's being recorded
        return DefWindowProcW(h, m, wp, lp);
    }
    HWND hwnd = nullptr, owner = nullptr;
    UINT ownerMsg = 0;
    Theme theme;
    ComPtr<ID2D1Factory> d2d;
    ComPtr<IDWriteFactory> dw;
    D2D1_RECT_F pauseAt{}, stopAt{};
    int x = 0, y = 0;
};

Chip chip;

struct Parcel { // a picture on its way to the clipboard and a file
    std::shared_ptr<const sys::grab::Picture> pic;
    shot::Marks marks; // drawn into what's copied and saved, never into pic
    shot::Type type; // what the marks' numbers are set in: only with marks
    bool copy = false;
    std::wstring path; // empty: no file
    int format = 0, quality = 92;
    std::function<void(const Parcel&)> done; // on the ui thread, once the clipboard has answered and the file is there or not

    std::shared_ptr<const std::vector<uint8_t>> png; // for both, made once
    bool saved = false, copied = false;
    bool written = false, answered = false; // the worker has finished; the clipboard took it, or never will
    int tries = 0;
};

template <class F>
bool Rowed(const std::shared_ptr<const sys::grab::Picture>& pic, const shot::Marks& marks, const shot::Type& type, F&& use) { // the finished picture's rows, handed to use. any thread
    if (marks.empty()) return use(sys::grab::Rows(*pic));
    shot::Snapshot of;
    of.pic = pic, of.type = type;
    of.now.marks = marks;
    for (const bool software : {false, true}) { // the graphics card first; without it when it's what failed
        shot::Print print;
        if (print.Open(of, software) && use(print.Rows())) return true;
        if (!print.Failed()) return false;
    }
    return false;
}

class Outbox { // encodes pictures on one worker, in the order they were taken, and puts them on the clipboard from the ui thread. its window owns what was copied, so the big bitmap is only made when an app asks for it
public:
    Outbox() = default;
    Outbox(const Outbox&) = delete;
    Outbox& operator=(const Outbox&) = delete;
    ~Outbox() { // astraeus is leaving: a file half written is finished first, and what's on the clipboard can still be pasted after
        if (worker.joinable()) worker.join();
        if (hwnd) DestroyWindow(hwnd);
    }
    bool Send(const std::shared_ptr<Parcel>& p) { // false: nothing of it will happen, and done isn't called
        if (!Window()) return false;
        p->answered = !p->copy;
        {
            std::lock_guard<std::mutex> lock(mu);
            todo.push_back(p);
            if (running) return true;
            running = true;
        }
        if (worker.joinable()) worker.join(); // it has nothing left to do: gone in an instant
        try {
            worker = std::thread([this] { Run(); });
        } catch (const std::exception&) {
            std::lock_guard<std::mutex> lock(mu);
            running = false;
            todo.clear();
            return false;
        }
        return true;
    }

private:
    static constexpr UINT kNewsMsg = WM_APP + 1;
    static constexpr UINT_PTR kAgainTimer = 1;
    static constexpr UINT kAgainMs = 60; // another app has the clipboard open: usually for an instant
    static constexpr int kTries = 25;
    struct News {
        std::shared_ptr<Parcel> of;
        bool last; // the file too; else the png is made
    };

    bool Window() {
        static const bool registered = [] {
            WNDCLASSW wc = {};
            wc.lpfnWndProc = Proc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = kOutClass;
            return RegisterClassW(&wc) != 0;
        }();
        if (registered && !hwnd) hwnd = CreateWindowExW(0, kOutClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), this);
        return hwnd != nullptr;
    }

    // on the worker
    void Run() {
        const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
        for (;;) {
            std::shared_ptr<Parcel> p;
            {
                std::lock_guard<std::mutex> lock(mu);
                running = !todo.empty(); // decided together with looking: one sent from here on starts another
                if (!running) break;
                p = std::move(todo.front());
                todo.pop_front();
            }
            try {
                Make(p);
            } catch (const std::exception&) { // no memory for it: what's missing is said at the end
            }
            Tell(p, true);
        }
        if (com) CoUninitialize();
    }
    void Make(const std::shared_ptr<Parcel>& p) {
        const bool png = p->format == sys::grab::kPng;
        if (p->copy || png) {
            auto made = std::make_shared<std::vector<uint8_t>>();
            if (Rowed(p->pic, p->marks, p->type, [&](const sys::grab::Source& s) { return sys::grab::Png(s, *made); })) p->png = std::move(made);
            if (p->copy) Tell(p, false); // the clipboard first: that's what they wait for
        }
        if (p->path.empty()) return;
        if (png) p->saved = p->png && sys::grab::SaveFile(*p->png, p->path, true); // the same bytes, not made again
        else if (p->format == sys::grab::kJxr) p->saved = sys::grab::Save(*p->pic, p->path, p->format, p->quality, true); // whole: it has the hdr
        else p->saved = Rowed(p->pic, p->marks, p->type, [&](const sys::grab::Source& s) { return sys::grab::Save(s, p->path, p->format, p->quality, true); });
    }
    void Tell(const std::shared_ptr<Parcel>& p, bool last) {
        {
            std::lock_guard<std::mutex> lock(mu);
            news.push_back({p, last});
        }
        PostMessageW(hwnd, kNewsMsg, 0, 0);
    }

    // on the ui thread
    void Hear() {
        std::deque<News> got;
        {
            std::lock_guard<std::mutex> lock(mu);
            got.swap(news);
        }
        for (const News& n : got) {
            Parcel& p = *n.of;
            if (n.last) p.written = true, p.pic.reset(); // a big one: not a moment longer than needed
            if (!p.answered && !p.tries) {
                if (waiting) waiting->answered = true, Close(*std::exchange(waiting, nullptr)); // a newer picture: the older one would only be put over it
                Offer(n.of);
            }
            Close(p);
        }
    }
    void Offer(const std::shared_ptr<Parcel>& p) {
        ++p->tries;
        if (p->png && sys::grab::Offer(hwnd, *p->png)) kept = p->png, p->copied = p->answered = true; // after the offer: emptying our own clipboard let go of the last one
        else if (!p->png || p->tries >= kTries || !SetTimer(hwnd, kAgainTimer, kAgainMs, nullptr)) p->answered = true;
        else waiting = p;
    }
    void Again() {
        KillTimer(hwnd, kAgainTimer);
        if (!waiting) return;
        const std::shared_ptr<Parcel> p = std::exchange(waiting, nullptr);
        Offer(p);
        Close(*p);
    }
    static void Close(Parcel& p) {
        if (!p.written || !p.answered || !p.done) return;
        const auto done = std::exchange(p.done, nullptr); // once
        done(p);
    }
    void Render(UINT format) {
        if (!kept) return;
        const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)); // at the very end the app's own is gone already
        sys::grab::Render(format, *kept);
        if (com) CoUninitialize();
    }
    static LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
        if (m == WM_NCCREATE) SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        auto* self = reinterpret_cast<Outbox*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (!self) return DefWindowProcW(h, m, wp, lp);
        switch (m) {
        case kNewsMsg: self->Hear(); return 0;
        case WM_TIMER: self->Again(); return 0;
        case WM_RENDERFORMAT: self->Render((UINT)wp); return 0; // an app asks for the bitmap promised with the png
        case WM_RENDERALLFORMATS: // this window is going: what was promised is made now
            if (self->kept && OpenClipboard(h)) {
                if (GetClipboardOwner() == h) self->Render(CF_DIBV5);
                CloseClipboard();
            }
            return 0;
        case WM_DESTROYCLIPBOARD: self->kept.reset(); return 0; // something else was copied
        }
        return DefWindowProcW(h, m, wp, lp);
    }

    HWND hwnd = nullptr;
    std::thread worker;
    std::mutex mu; // over these three
    std::deque<std::shared_ptr<Parcel>> todo;
    std::deque<News> news;
    bool running = false;
    std::shared_ptr<Parcel> waiting; // for another app to let the clipboard go
    std::shared_ptr<const std::vector<uint8_t>> kept; // on the clipboard, while it's ours
};

Outbox outbox;

void BlackOut(sys::grab::Picture& pic, const shot::Marks& marks) { // what's covered, for reading its words: none may come out that the picture hides
    for (const auto& m : marks) {
        if (!shot::Veil(m->kind) || m->pts.size() < 2) continue;
        const D2D1_RECT_F b = shot::Box(m->pts.front(), m->pts.back());
        const D2D1_RECT_F r = shot::Meet({std::floor(b.left), std::floor(b.top), std::ceil(b.right), std::ceil(b.bottom)}, {0, 0, (float)pic.w, (float)pic.h}); // the same pixels the mark takes
        for (UINT y = (UINT)r.top; y < (UINT)r.bottom; ++y) {
            uint32_t* row = reinterpret_cast<uint32_t*>(pic.px.data() + (size_t)y * pic.w * 4);
            std::fill(row + (UINT)r.left, row + (UINT)r.right, 0xFF000000u);
        }
    }
}

void SayLater(Drawer& d) { // the screen is free again: what went wrong meanwhile
    const Said what = std::exchange(capLater, {});
    if (!what.title.empty()) d.Peek(what.title, what.detail, glyph::Close, Model::kPgCapture);
}

}

void Drawer::CapSync() {
    bool want = model.capOn && model.HasPage(Model::kPgCapture);
    static int was = -1;
    int sig = want ? (model.capKeyShot | model.capKeyRec << 12) : 0;
    if (sig != was) { // the keys taken while the page has them, given back the moment it doesn't
        was = sig;
        std::vector<int> combos;
        if (want) combos = {model.capKeyShot, model.capKeyRec};
        sys::keys::Watch(hwnd, WM_APP_CAPKEY, combos);
    }
    static bool picking = false;
    bool pick = model.capKeyWhich != 0;
    if (pick != picking) {
        picking = pick;
        if (!want) sys::keys::Watch(hwnd, WM_APP_CAPKEY, {}); // picking needs the hook running, even before the page has its keys
        sys::keys::Pick(pick);
    }
}

void Drawer::CapKey(WPARAM which, LPARAM combo) {
    if (which == sys::keys::kPicked) { // a key picked on the page
        if (model.capKeyWhich == 1) model.SetPref(model.capKeyShot, L"CapKeyShot", (int)combo);
        else if (model.capKeyWhich == 2) model.SetPref(model.capKeyRec, L"CapKeyRec", (int)combo);
        model.capKeyWhich = 0;
        Redraw();
        return;
    }
    fromKey = which <= 1; // a key leaves the panel where it is: it may be what they want caught
    if (which == 0) CapAsk(Model::kCapShot);
    else if (which == 1) CapAsk(model.recorder ? Model::kCapStop : Model::kCapRecord); // the same key starts and stops
    else if (which == 2) CapAsk(Model::kCapStop); // the chip's stop
    else if (which == 3 && model.recorder) model.recorder->Pause(!model.recorder->Paused()), RecTick();
    fromKey = false;
}

void Drawer::CapAsk(int what) {
    if (what == Model::kCapStop) return RecStop();
    if (shotPick || shotEdit) return; // one at a time
    if (what == Model::kCapRecord && model.recorder) return;
#ifdef SHOT_BENCH
    QueryPerformanceCounter(&benchAsked);
#endif
    capPending = what;
    UINT wait = what == Model::kCapShot && model.capDelay > 0 ? (UINT)model.capDelay * kSecMs : 0;
    if (opened && !fromKey) Close(), wait = (std::max)(wait, kCapSettleMs); // asked from the panel: it never lands in its own screenshot
    if (wait) SetTimer(hwnd, kCapTimer, wait, nullptr);
    else CapGrab();
}

void Drawer::CapGrab() {
    int what = capPending;
    capPending = 0;
    if (!what || shotPick || shotEdit) return;
    shotUse = what == Model::kCapShot ? ShotOverlay::kShot : ShotOverlay::kRecord; // a recording's window, screen or area is picked on the overlay too
    bool cursor = what == Model::kCapShot && model.capCursor;
    bool keepHdr = what == Model::kCapShot && model.capFormat == sys::grab::kJxr; // nothing else has a use for it
    auto screens = sys::grab::Screens(cursor, keepHdr); // every screen, in the same instant
    if (screens.empty()) {
        Peek(L"Nothing could be caught", L"Windows wouldn't hand the screen over", glyph::Close, Model::kPgCapture);
        return;
    }
#ifdef SHOT_BENCH
    QueryPerformanceCounter(&benchCaught);
#endif
    shotPick = std::make_unique<ShotOverlay>(std::move(screens), shotUse, ShotOverlay::kRegion, cursor);
    if (!shotPick->Ok()) {
        shotPick.reset();
        Peek(L"The screen couldn't be held", L"The graphics card said no", glyph::Close, Model::kPgCapture);
        return;
    }
    Retract(); // the island and the long pill step aside: the overlay is the whole screen
    SyncDesk();
}

bool Drawer::CapNeeds() const { return (shotPick && shotPick->Needs()) || (shotEdit && shotEdit->Needs()); }

HANDLE Drawer::CapWait() const { return shotPick ? shotPick->Wait() : shotEdit ? shotEdit->Wait() : nullptr; }

void Drawer::CapFrame() {
    if (shotPick) {
        shotPick->Frame(Shell());
#ifdef SHOT_BENCH
        BenchSeen();
#endif
        if (!shotPick->Done()) return;
        CapPicked();
        if (!shotPick && !shotEdit) SayLater(*this);
        return;
    }
    if (shotEdit) {
        shotEdit->Frame(Shell());
        if (shotEdit->Done()) {
            const std::wstring saved = shotEdit->Saved(), why = shotEdit->Why();
            peekShot = saved;
            shotEdit.reset();
            gfx::GiveBack();
            SyncDesk(); // the long pill comes back; the island does by itself
            ++model.capEpoch;
            if (!why.empty() && Peek(L"The editor had to close", why, glyph::Close, Model::kPgCapture)) peekShot = saved; // a tap opens what was saved
            if (why.empty()) SayLater(*this);
            if (opened) Redraw();
        }
    }
}

void Drawer::CapPicked() {
    ShotOverlay::Pick r = std::move(shotPick->Result());
    int use = shotUse;
    shotPick.reset();
    gfx::GiveBack();
    if (!r.ok) return;
    if (use == ShotOverlay::kRecord) return RecStart(Picked(r, model));
    if (r.act == ShotOverlay::kActScroll) return ScrollStart(r);
    if (r.pic.Empty()) return;
    if (r.act == ShotOverlay::kActText) return BlackOut(r.pic, r.marks), ReadText(std::move(r.pic));
    capMarks = std::move(r.marks);
    ShotDone(std::move(r.pic), r.mon, r.act);
}

void Drawer::ShotDone(sys::grab::Picture pic, HMONITOR mon, int act, bool longShot) { // nothing here waits: the worker encodes, and the notice comes once it's true
    const shot::Marks marks = std::exchange(capMarks, {});
    int fmt = (std::clamp)(model.capFormat, 0, 2);
    if (fmt == sys::grab::kJxr && !marks.empty()) fmt = sys::grab::kPng; // marks are drawn on what the eye saw, not into the hdr: a png, as the editor makes
    const bool keep = act == ShotOverlay::kActKeep;
    const bool edit = act == ShotOverlay::kActEdit || (model.capEdit && !keep);
    const bool save = model.capSave || act == ShotOverlay::kActSave || keep; // asked for by name: done whatever the settings say
    const bool copy = model.capCopy || act == ShotOverlay::kActCopy || keep; // enter and the copy button always copy
    const std::wstring what = longShot ? L"Long screenshot" : L"Screenshot";
    const auto whole = std::make_shared<sys::grab::Picture>(std::move(pic));
    const auto failed = std::make_shared<std::wstring>(); // why the editor couldn't open
    const auto p = std::make_shared<Parcel>();
    p->pic = whole, p->marks = marks, p->copy = copy, p->format = fmt, p->quality = model.capQuality;
    if (!marks.empty()) p->type = shot::UiType();
    if (save) {
        const std::wstring dir = Model::ShotFolder();
        if (!dir.empty()) p->path = FreeName(dir, what + L" " + Stamp(), kShotExt[fmt]);
    }
    p->done = [this, what, save, edit, failed, shown = edit ? whole : nullptr](const Parcel& d) {
        std::erase(capWriting, d.path);
        if (shown) std::vector<uint16_t>().swap(shown->hdr); // only the file wanted it, and the editor keeps the rest
        ++model.capEpoch; // the page lists what's in the folder now
        if (opened) Redraw();
        if (!failed->empty()) {
            Peek(L"The editor couldn't open", (d.saved ? L"The picture is saved. " : d.copied ? L"The picture is copied. " : L"") + *failed, glyph::Close, Model::kPgCapture);
            return;
        }
        const bool noFile = save && !d.saved, noCopy = d.copy && !d.copied;
        if (edit && !noFile && !noCopy) return; // the picture is in front of them
        std::wstring title = what + (d.copied ? L" copied" : d.saved ? L" saved" : L" not saved");
        std::wstring detail = d.copied && d.saved ? L"Saved too  ·  tap to edit" : d.copied ? L"Paste it anywhere" : L"Tap to edit";
        if (noFile && d.copied) title = what + L" copied, not saved", detail = L"The file couldn't be written to its folder";
        else if (noFile) detail = L"The file couldn't be written to its folder";
        else if (noCopy) detail = d.saved ? L"Another app is holding the clipboard  ·  tap to edit" : L"It couldn't be copied";
        if (shotPick || shotEdit) { // a capture has the screen: only what went wrong is worth saying after it
            if (noFile || noCopy) capLater = {title, detail};
            return;
        }
        if (Peek(title, detail, glyph::Image, Model::kPgCapture, d.saved ? d.path : std::wstring()) && d.saved) peekShot = d.path;
    };
    const bool sent = (copy || !p->path.empty()) && outbox.Send(p); // first: they can paste it while the editor is still opening
    if (sent && !p->path.empty()) capWriting.push_back(p->path);
    if (!edit) {
        if (!sent) p->done(*p);
        return;
    }
    const std::wstring path = fmt == sys::grab::kJxr ? std::wstring() : p->path; // a jxr keeps its hdr: the edit is saved as a new png
    bool isOpen = false;
    try {
        if (!sent) std::vector<uint16_t>().swap(whole->hdr); // no file wants it, and nobody will let it go later
        shotEdit = std::make_unique<ShotEditor>(mon, whole, path, fmt == sys::grab::kJpg ? fmt : sys::grab::kPng, model.capQuality, marks);
        isOpen = shotEdit->Ok();
        if (!isOpen) *failed = shotEdit->Why();
    } catch (const std::bad_alloc&) {
        *failed = L"There isn't enough memory for one this big";
    }
    if (!isOpen) {
        if (!sent) p->copy = true, p->path.clear(); // it's nowhere else: not lost with the editor
        shotEdit.reset();
        if (!sent && !outbox.Send(p)) p->done(*p);
    } else if (save && !sent && p->path.empty()) {
        capLater = {what + L" not saved", L"Its folder couldn't be found"}; // said when the editor goes
    }
    SyncDesk(); // the editor has the screen, or the pill comes back
}

void Drawer::ScrollStart(const ShotOverlay::Pick& r) {
    if (scrollShot) return;
    Dodge(0); // out of the picture while the page moves
    scrollMon = r.mon;
    scrollShot = sys::scroll::Capture::Start(r.mon, r.rc, r.point, hwnd, WM_APP_SCROLLSHOT);
    if (scrollShot) return;
    if (!pillAway) EndDodge();
    Peek(L"Scrolling capture couldn't start", L"This screen couldn't be read", glyph::Close, Model::kPgCapture);
}

void Drawer::ScrollDone(int why) {
    sys::grab::Picture pic;
    bool got = scrollShot && scrollShot->Take(pic);
    scrollShot.reset();
    if (!pillAway) EndDodge();
    if (!got) {
        const wchar_t* detail = why == sys::scroll::kNoScreen ? L"This screen couldn't be read"
                              : why == sys::scroll::kLost     ? L"The page changed too much between views to join them. Try again once it's loaded"
                                                              : L"That part didn't scroll. Click right on the page or list, then try again";
        return void(Peek(why == sys::scroll::kLost ? L"Scrolling capture stopped" : L"Nothing scrolled", detail, glyph::Close, Model::kPgCapture));
    }
    ShotDone(std::move(pic), scrollMon, ShotOverlay::kActCopy, true);
}

void Drawer::ReadText(sys::grab::Picture pic) {
    HWND to = hwnd;
    try {
        std::thread([to, p = std::move(pic)] {
            auto* text = new std::wstring;
            sys::grab::Text(p, *text);
            if (!PostMessageW(to, WM_APP_SHOTTEXT, 0, reinterpret_cast<LPARAM>(text))) delete text;
        }).detach(); // reading takes a moment: the panel never waits on it
    } catch (...) {
    }
}

void Drawer::TextDone(std::wstring* raw) {
    std::unique_ptr<std::wstring> text(raw); // ours to free
    constexpr size_t kFirstMax = 60; // the notice shows the first line, cut to this
    bool copied = text && !text->empty() && sys::grab::CopyText(hwnd, *text);
    std::wstring first = copied ? text->substr(0, text->find(L'\r')) : std::wstring();
    if (first.size() > kFirstMax) first = first.substr(0, kFirstMax - 1) + L"…";
    Peek(copied ? L"Text copied" : L"No text found", copied ? first : L"Nothing in it could be read as words", glyph::Copy, Model::kPgCapture);
}

void Drawer::OpenShot(const std::wstring& path) {
    if (shotPick || shotEdit) return;
    auto no = [&](const std::wstring& detail) { // said on the island: the panel may be the one asking, and it only shows its own pages
        if (opened) Close();
        Peek(L"The picture couldn't open", detail, glyph::Close, Model::kPgCapture);
    };
    constexpr wchar_t kUnread[] = L"Windows couldn't read that file", kNoRoom[] = L"There isn't enough memory for one this big";
    sys::grab::Picture pic;
    ComPtr<IWICImagingFactory> f;
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> fr;
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) ||
        FAILED(f->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) || FAILED(dec->GetFrame(0, &fr)) ||
        FAILED(f->CreateFormatConverter(&conv)) || FAILED(conv->Initialize(fr.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
        return no(kUnread);
    if (FAILED(conv->GetSize(&pic.w, &pic.h)) || !pic.w || !pic.h) return no(kUnread);
    const uint64_t bytes = (uint64_t)pic.w * pic.h * 4;
    if (bytes > UINT_MAX) return no(kNoRoom); // more than one read can hand over
    try {
        pic.px.resize((size_t)bytes);
    } catch (const std::bad_alloc&) {
        return no(kNoRoom);
    }
    if (FAILED(conv->CopyPixels(nullptr, pic.w * 4, (UINT)bytes, pic.px.data()))) return no(kUnread);
    size_t dot = path.find_last_of(L'.');
    std::wstring ext = dot == std::wstring::npos ? L"" : path.substr(dot);
    int fmt = _wcsicmp(ext.c_str(), L".jpg") == 0 || _wcsicmp(ext.c_str(), L".jpeg") == 0 ? sys::grab::kJpg : sys::grab::kPng;
    bool keep = fmt == sys::grab::kJpg || _wcsicmp(ext.c_str(), L".png") == 0; // a jxr is edited into a png beside it: its own file keeps the hdr
    if (opened) Close();
    shotEdit = std::make_unique<ShotEditor>(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), std::move(pic), keep ? path : L"", fmt, model.capQuality);
    if (!shotEdit->Ok()) {
        const std::wstring why = shotEdit->Why();
        shotEdit.reset();
        return no(why);
    }
    Retract(); // the island and the long pill step aside while it's being edited
    SyncDesk();
}

void Drawer::RecStart(const sys::rec::Scene& scene) {
    if (model.recorder) return;
    std::wstring dir = sys::rec::Folder();
    if (dir.empty()) return void(Peek(L"Recording couldn't start", L"There's no Videos folder to keep it in", glyph::Close, Model::kPgCapture));
    sys::rec::Options o;
    o.codec = model.recCodec, o.rate = model.recRate, o.mbps = model.recMbps, o.quality = model.recQuality, o.fps = model.recFps, o.height = model.recHeight;
    o.keySecs = model.recKeySecs, o.fragmented = model.recFrag != 0, o.sound = model.recSound != 0, o.mic = model.recMic != 0, o.cursor = model.recCursor != 0, o.clicks = model.recClicks != 0;
    if (!scene.sources.empty() && scene.sources[0].kind == sys::rec::Source::kWindow) GetWindowThreadProcessId(scene.sources[0].window, &o.soundOf); // one app: its sound alone
    model.recPath = FreeName(dir, L"Recording " + Stamp(), L".mp4");
    model.recWhy.clear();
    model.recorder = sys::rec::Recorder::Start(scene, o, model.recPath, model.recWhy);
    if (!model.recorder) {
        Peek(L"Recording couldn't start", model.recWhy, glyph::Close, Model::kPgCapture);
        return;
    }
    chip.Show(hwnd, WM_APP_CAPKEY, Shell());
    RecTick();
    if (opened) Redraw();
}

void Drawer::RecStop() {
    if (!model.recorder) return;
    double secs = model.recorder->Seconds();
    std::wstring why;
    bool failed = model.recorder->Failed(why);
    model.recorder.reset(); // the file finished here
    chip.Hide();
    ++model.capEpoch;
    if (failed) Peek(L"Recording stopped", why, glyph::Close, Model::kPgCapture);
    else if (Peek(L"Recording saved", Clock(secs) + L"  ·  tap to trim and edit", glyph::Movie, Model::kPgCapture)) peekRec = model.recPath;
    if (opened) Redraw();
}

void Drawer::RecTick() {
    if (!model.recorder) return;
    std::wstring why;
    if (model.recorder->Failed(why)) return RecStop();
    chip.Update(model.recorder->Seconds(), model.recorder->Paused());
    if (opened && page == Model::kPgCapture) Redraw();
}
