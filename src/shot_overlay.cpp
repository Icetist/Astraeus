// The capture overlay. Every monitor is caught first, all in the same instant, then each gets a window showing its frozen
// picture: nothing on screen moves while an area is picked, so a menu or a tooltip stays put to be caught. Around what's
// lit the rest dims; a loupe shows the pixels under the mouse and their colour, and a region stays adjustable by its
// handles until it's taken. One device draws every monitor's window, each at its own dpi.
#include "shot_overlay.h"

#include <d2d1_1helper.h>
#include <dwmapi.h>
#include <shellscalingapi.h>
#include <uiautomation.h>

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <thread>

#include "glyphs.h"

namespace {

constexpr wchar_t kClass[] = L"AstraeusShotOverlay";
constexpr float kDim = 0.48f; // what isn't lit, darkened this much
constexpr float kBracket = 16, kBracketW = 3; // the lit area's corner marks
constexpr float kHandleR = 5.5f, kHandleHit = 11; // a region's handles
constexpr int kLoupeCells = 15; // pixels across the loupe, the middle one the mouse's
constexpr float kLoupeCell = 9, kLoupeGap = 22, kLoupeInfoH = 40, kLoupeR = 14;
constexpr float kBarH = 46, kBarTop = 22, kBarItemW = 98, kBarClose = 46, kBarR = 23, kBarPad = 5;
constexpr float kHintH = 28, kHintGap = 10;
constexpr float kActH = 38, kActW = 98, kActGap = 8, kActDrop = 12;
constexpr float kToolW = 40, kToolH = 48, kToolPad = 4, kToolSep = 9, kToolIcon = 19; // a shot's toolbar at the region's corner
constexpr float kKeepW = 128; // its main button, copy and save, with its words
constexpr float kTipH = 26, kTipGap = 6, kTipPad = 12; // a tool's name and key, over it
constexpr float kSizeH = 26, kSizePad = 10, kSizeGap = 8;
constexpr int kMinRegion = 4; // a drag smaller than this was a click
constexpr float kStroke = 1.7f;
constexpr int kPaneIds = 1000; // a button's id carries its screen: the same button on two screens is two buttons
constexpr bool kScrollReady = false; // the scrolling capture, held back until it's proven: no button, no key, no search
constexpr size_t kScrollWindows = 12; // the windows in front searched for what scrolls; the rest are hidden behind them
constexpr LONG kMinScrollPx = 64; // smaller than this either way: a dropdown or a spinner, not a page
constexpr UINT kFoundMsg = WM_APP + 1; // a window's search finished: drawn again, so it lights up under a mouse that stands still
enum Btn { kBtnRegion = 0, kBtnWindow, kBtnScreen, kBtnClose = 10, kBtnTake = 20, kBtnCancel, kBtnAct = 30 }; // kBtnAct + a shot's Act

void ToolIcon(Canvas& c, int act, D2D1_POINT_2F o, Color ink) { // the toolbar's marks; scroll and text are drawn, the font's subset has neither
    float s = kToolIcon, h = s / 2;
    switch (act) {
    case ShotOverlay::kActKeep: c.Icon(glyph::Check, o, s + 2, ink); break;
    case ShotOverlay::kActCopy: c.Icon(glyph::Copy, o, s, ink); break;
    case ShotOverlay::kActSave: c.Icon(glyph::Drop, o, s, ink); break;
    case ShotOverlay::kActEdit: c.Icon(glyph::Edit, o, s, ink); break;
    case ShotOverlay::kActText: { // a t over two lines of words
        c.Line({o.x - h * 0.7f, o.y - h * 0.75f}, {o.x + h * 0.7f, o.y - h * 0.75f}, ink, kStroke);
        c.Line({o.x, o.y - h * 0.75f}, {o.x, o.y + h * 0.2f}, ink, kStroke);
        c.Line({o.x - h * 0.8f, o.y + h * 0.5f}, {o.x + h * 0.8f, o.y + h * 0.5f}, ink, kStroke * 0.8f);
        c.Line({o.x - h * 0.8f, o.y + h * 0.85f}, {o.x + h * 0.3f, o.y + h * 0.85f}, ink, kStroke * 0.8f);
        break;
    }
    case ShotOverlay::kActScroll: { // a page running on past its frame, an arrow down it
        D2D1_RECT_F r = {o.x - h * 0.62f, o.y - h * 0.9f, o.x + h * 0.62f, o.y + h * 0.35f};
        c.Stroke(r, 2, ink, kStroke);
        c.Line({o.x, o.y - h * 0.5f}, {o.x, o.y + h * 0.95f}, ink, kStroke);
        c.Line({o.x - h * 0.35f, o.y + h * 0.6f}, {o.x, o.y + h * 0.95f}, ink, kStroke);
        c.Line({o.x + h * 0.35f, o.y + h * 0.6f}, {o.x, o.y + h * 0.95f}, ink, kStroke);
        break;
    }
    default: c.Icon(glyph::Close, o, s - 2, ink); break;
    }
}

RECT Norm(POINT a, POINT b) { return {(std::min)(a.x, b.x), (std::min)(a.y, b.y), (std::max)(a.x, b.x), (std::max)(a.y, b.y)}; }
bool In(const D2D1_RECT_F& r, D2D1_POINT_2F p) { return p.x >= r.left && p.x < r.right && p.y >= r.top && p.y < r.bottom; }

void ModeIcon(Canvas& c, int mode, D2D1_POINT_2F o, float s, Color ink) { // drawn, as the font's subset has none of these
    float h = s / 2;
    if (mode == ShotOverlay::kRegion) { // corner marks round a dot
        float k = s * 0.3f;
        D2D1_POINT_2F tl = {o.x - h, o.y - h * 0.8f}, br = {o.x + h, o.y + h * 0.8f};
        c.Line(tl, {tl.x + k, tl.y}, ink, kStroke), c.Line(tl, {tl.x, tl.y + k}, ink, kStroke);
        c.Line({br.x, tl.y}, {br.x - k, tl.y}, ink, kStroke), c.Line({br.x, tl.y}, {br.x, tl.y + k}, ink, kStroke);
        c.Line({tl.x, br.y}, {tl.x + k, br.y}, ink, kStroke), c.Line({tl.x, br.y}, {tl.x, br.y - k}, ink, kStroke);
        c.Line(br, {br.x - k, br.y}, ink, kStroke), c.Line(br, {br.x, br.y - k}, ink, kStroke);
        c.Dot(o, 1.6f, ink);
    } else if (mode == ShotOverlay::kWindow) { // a window with its title bar
        D2D1_RECT_F r = {o.x - h, o.y - h * 0.78f, o.x + h, o.y + h * 0.78f};
        c.Stroke(r, 3, ink, kStroke);
        c.Line({r.left, r.top + s * 0.24f}, {r.right, r.top + s * 0.24f}, ink, kStroke, false);
        c.Dot({r.left + s * 0.14f, r.top + s * 0.12f}, 1.3f, ink);
    } else { // a monitor on its stand
        D2D1_RECT_F r = {o.x - h, o.y - h * 0.8f, o.x + h, o.y + h * 0.42f};
        c.Stroke(r, 2.5f, ink, kStroke);
        c.Line({o.x, r.bottom}, {o.x, r.bottom + s * 0.2f}, ink, kStroke);
        c.Line({o.x - s * 0.22f, r.bottom + s * 0.2f}, {o.x + s * 0.22f, r.bottom + s * 0.2f}, ink, kStroke);
    }
}

}

ShotOverlay::ShotOverlay(std::vector<sys::grab::Screen> screens, int u, int m, bool cursor) : use(u), mode(m), cursorInShot(cursor) {
    static bool registered = [] {
        WNDCLASSEXW wc = {sizeof(wc)};
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = Proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = kClass;
        return RegisterClassExW(&wc) != 0;
    }();
    if (!registered || screens.empty() || !MakeDev()) return;
    GetCursorPos(&mouse);
    for (auto& s : screens) {
        Pane p;
        p.mon = s.mon, p.rc = s.rc, p.pic = std::move(s.pic);
        UINT dx = 96, dy = 96;
        p.scale = SUCCEEDED(GetDpiForMonitor(p.mon, MDT_EFFECTIVE_DPI, &dx, &dy)) ? dx / 96.0f : 1.0f;
        panes.push_back(std::move(p));
    }
    FindWindows();
    for (auto& p : panes)
        if (!MakePane(p)) {
            for (auto& q : panes)
                if (q.hwnd) DestroyWindow(q.hwnd), q.hwnd = nullptr;
            panes.clear();
            return;
        }
    for (auto& p : panes) ShowWindow(p.hwnd, SW_SHOWNOACTIVATE);
    if (use == kShot && kScrollReady) FindScrollers();
    int at = PaneAt(mouse);
    if (at >= 0) SetForegroundWindow(panes[(size_t)at].hwnd); // the keys work at once: esc, enter, space
}

ShotOverlay::~ShotOverlay() {
    canvas.reset();
    for (auto& p : panes) {
        p.shot.Reset(), p.back.Reset(), p.visual.Reset(), p.target.Reset(), p.swap.Reset();
        if (p.wait) CloseHandle(p.wait);
        if (p.hwnd) DestroyWindow(p.hwnd);
    }
    ctx.Reset(), dcomp.Reset();
    if (d3d) gfx::Settle(d3d.Get());
}

bool ShotOverlay::MakeDev() {
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<ID2D1Device> device;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &d3d, nullptr, nullptr)) ||
        FAILED(d3d.As(&dxgi)) || FAILED(gfx::D2D()->CreateDevice(dxgi.Get(), &device)) || FAILED(device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &ctx)) ||
        FAILED(DCompositionCreateDevice(dxgi.Get(), IID_PPV_ARGS(&dcomp))))
        return false;
    ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    canvas = std::make_unique<Canvas>(ctx.Get());
    return true;
}

bool ShotOverlay::MakePane(Pane& p) {
    UINT pw = (UINT)(p.rc.right - p.rc.left), ph = (UINT)(p.rc.bottom - p.rc.top);
    p.hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOREDIRECTIONBITMAP, kClass, L"Astraeus capture", WS_POPUP, p.rc.left, p.rc.top, (int)pw, (int)ph, nullptr,
                             nullptr, GetModuleHandleW(nullptr), this);
    if (!p.hwnd) return false;
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    ComPtr<IDXGISwapChain1> sc;
    ComPtr<IDXGISurface> surface;
    if (FAILED(d3d.As(&dxgi)) || FAILED(dxgi->GetAdapter(&adapter)) || FAILED(adapter->GetParent(IID_PPV_ARGS(&factory)))) return false;
    DXGI_SWAP_CHAIN_DESC1 d = {};
    d.Width = pw, d.Height = ph;
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.BufferCount = 2;
    d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    d.AlphaMode = DXGI_ALPHA_MODE_IGNORE; // the frozen picture covers every pixel
    d.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    if (FAILED(factory->CreateSwapChainForComposition(d3d.Get(), &d, nullptr, &sc)) || FAILED(sc.As(&p.swap))) return false;
    p.swap->SetMaximumFrameLatency(1);
    p.wait = p.swap->GetFrameLatencyWaitableObject();
    float dpi = 96 * p.scale;
    D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dpi, dpi);
    if (FAILED(p.swap->GetBuffer(0, IID_PPV_ARGS(&surface))) || FAILED(ctx->CreateBitmapFromDxgiSurface(surface.Get(), &bp, &p.back))) return false;
    if (FAILED(dcomp->CreateTargetForHwnd(p.hwnd, TRUE, &p.target)) || FAILED(dcomp->CreateVisual(&p.visual)) || FAILED(p.visual->SetContent(p.swap.Get())) ||
        FAILED(p.target->SetRoot(p.visual.Get())))
        return false;
    D2D1_BITMAP_PROPERTIES pic = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dpi, dpi); // one picture pixel to one screen pixel
    if (p.pic.Empty() || FAILED(ctx->CreateBitmap({p.pic.w, p.pic.h}, p.pic.px.data(), p.pic.w * 4, pic, &p.shot))) return false;
    return SUCCEEDED(dcomp->Commit());
}

void ShotOverlay::FindWindows() { // what a click in window mode can take, front to back, as they look on screen
    EnumWindows(
        [](HWND w, LPARAM lp) -> BOOL {
            auto* self = (ShotOverlay*)lp;
            if (!IsWindowVisible(w) || IsIconic(w)) return TRUE;
            BOOL cloaked = FALSE;
            if (SUCCEEDED(DwmGetWindowAttribute(w, DWMWA_CLOAKED, &cloaked, sizeof cloaked)) && cloaked) return TRUE; // on another desktop, or a store app asleep
            wchar_t cls[64] = {};
            GetClassNameW(w, cls, (int)std::size(cls));
            if (!wcscmp(cls, L"Progman") || !wcscmp(cls, L"WorkerW") || !wcscmp(cls, kClass)) return TRUE; // the desktop is a screen, not a window
            LONG ex = GetWindowLongW(w, GWL_EXSTYLE);
            if ((ex & WS_EX_TRANSPARENT) || ((ex & WS_EX_TOOLWINDOW) && (ex & WS_EX_NOACTIVATE))) return TRUE; // bars, pills and overlays: clicked through, never a window one means
            RECT r{};
            if (FAILED(DwmGetWindowAttribute(w, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof r))) GetWindowRect(w, &r); // the edges as drawn, without the invisible resize border
            if (r.right - r.left < kMinRegion * 4 || r.bottom - r.top < kMinRegion * 4) return TRUE;
            wchar_t title[256] = {};
            GetWindowTextW(w, title, (int)std::size(title));
            self->spots.push_back({w, r, title});
            return TRUE;
        },
        (LPARAM)this);
}

void ShotOverlay::FindScrollers() { // asked of windows' accessibility tree, which knows what can scroll without anything being scrolled
    finder = std::make_shared<Finder>();
    HWND tell = panes.empty() ? nullptr : panes[0].hwnd;
    for (size_t i = 0; i < spots.size() && i < kScrollWindows; ++i) {
        HWND w = spots[i].hwnd;
        RECT bound = spots[i].rc;
        try {
            std::thread([f = finder, w, bound, tell] {
                std::vector<Scroller> got;
                auto keep = [&](RECT r) {
                    RECT in = {(std::max)(r.left, bound.left), (std::max)(r.top, bound.top), (std::min)(r.right, bound.right), (std::min)(r.bottom, bound.bottom)};
                    if (in.right - in.left >= kMinScrollPx && in.bottom - in.top >= kMinScrollPx) got.push_back({w, in});
                };
                struct Kids {
                    decltype(keep)* add;
                } kids{&keep};
                EnumChildWindows( // a classic window with its own scrollbar
                    w,
                    [](HWND c, LPARAM lp) -> BOOL {
                        if (IsWindowVisible(c) && (GetWindowLongW(c, GWL_STYLE) & WS_VSCROLL)) {
                            RECT r;
                            if (GetWindowRect(c, &r)) (*reinterpret_cast<Kids*>(lp)->add)(r);
                        }
                        return TRUE;
                    },
                    (LPARAM)&kids);
                if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) { // a browser's page, a pdf, a list: whatever says it scrolls up and down
                    {
                        ComPtr<IUIAutomation> ua;
                        ComPtr<IUIAutomationElement> root;
                        ComPtr<IUIAutomationCondition> can, vert, both;
                        ComPtr<IUIAutomationElementArray> all;
                        VARIANT yes;
                        VariantInit(&yes);
                        yes.vt = VT_BOOL, yes.boolVal = VARIANT_TRUE;
                        if (SUCCEEDED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&ua))) && SUCCEEDED(ua->ElementFromHandle(w, &root)) && root &&
                            SUCCEEDED(ua->CreatePropertyCondition(UIA_IsScrollPatternAvailablePropertyId, yes, &can)) &&
                            SUCCEEDED(ua->CreatePropertyCondition(UIA_ScrollVerticallyScrollablePropertyId, yes, &vert)) && SUCCEEDED(ua->CreateAndCondition(can.Get(), vert.Get(), &both)) &&
                            SUCCEEDED(root->FindAll(TreeScope_Subtree, both.Get(), &all)) && all) {
                            int n = 0;
                            all->get_Length(&n);
                            for (int k = 0; k < n; ++k) {
                                ComPtr<IUIAutomationElement> e;
                                RECT r;
                                if (SUCCEEDED(all->GetElement(k, &e)) && e && SUCCEEDED(e->get_CurrentBoundingRectangle(&r))) keep(r);
                            }
                        }
                    }
                    CoUninitialize();
                }
                {
                    std::lock_guard<std::mutex> lock(f->mu);
                    f->found.insert(f->found.end(), got.begin(), got.end());
                    f->searched.push_back(w);
                }
                if (tell) PostMessageW(tell, kFoundMsg, 0, 0);
            }).detach();
        } catch (...) {
        }
    }
}

bool ShotOverlay::ScrollHole(RECT& rc) const {
    if (!finder) return false;
    HWND front = nullptr;
    RECT whole{};
    for (const Spot& s : spots)
        if (PtInRect(&s.rc, mouse)) {
            front = s.hwnd, whole = s.rc;
            break;
        }
    if (!front) return false;
    std::lock_guard<std::mutex> lock(finder->mu);
    LONGLONG best = -1;
    for (const Scroller& s : finder->found)
        if (s.owner == front && PtInRect(&s.rc, mouse)) { // the innermost: a chat's list rather than the whole app round it
            LONGLONG area = (LONGLONG)(s.rc.right - s.rc.left) * (s.rc.bottom - s.rc.top);
            if (best < 0 || area < best) best = area, rc = s.rc;
        }
    if (best >= 0) return true;
    bool looked = std::find(finder->searched.begin(), finder->searched.end(), front) != finder->searched.end();
    bool any = std::any_of(finder->found.begin(), finder->found.end(), [&](const Scroller& s) { return s.owner == front; });
    if (looked && !any) { // it says nothing about scrolling: the window itself, and the capture finds the part that moves
        rc = whole;
        return true;
    }
    return false;
}

int ShotOverlay::PaneAt(POINT pt) const {
    for (size_t i = 0; i < panes.size(); ++i)
        if (PtInRect(&panes[i].rc, pt)) return (int)i;
    return panes.empty() ? -1 : 0;
}

RECT ShotOverlay::Hole() const {
    if (scrollPick) {
        RECT r{};
        return ScrollHole(r) ? r : RECT{};
    }
    if (mode == kRegion) return have || drag ? region : RECT{};
    if (mode == kWindow) {
        for (const Spot& s : spots)
            if (PtInRect(&s.rc, mouse)) return s.rc;
        return RECT{};
    }
    int at = PaneAt(mouse);
    return at >= 0 ? panes[(size_t)at].rc : RECT{};
}

void ShotOverlay::Nudge(int dx, int dy) { // the arrows move the mouse a pixel: the loupe makes that pixel plain
    POINT p;
    GetCursorPos(&p);
    SetCursorPos(p.x + dx, p.y + dy);
    GetCursorPos(&mouse);
    dirty = true;
}

void ShotOverlay::Finish(bool take, int act) {
    if (done) return; // a key pressed again before the overlay went: the first answer stands
    done = true;
    if (!take) return;
    result.ok = true, result.mode = mode, result.act = act;
    if (act == kActScroll) { // only where: the capture runs once the overlay has gone and the page can move
        result.point = mouse;
        if (scrollPick) {
            if (!ScrollHole(result.rc)) return void(result.ok = false);
        } else if (mode == kWindow) {
            for (const Spot& s : spots)
                if (PtInRect(&s.rc, mouse)) result.window = s.hwnd, result.rc = s.rc;
        } else {
            result.rc = mode == kScreen ? panes[(size_t)(std::max)(0, PaneAt(mouse))].rc : region;
        }
        POINT mid = {(result.rc.left + result.rc.right) / 2, (result.rc.top + result.rc.bottom) / 2};
        const Pane& p = panes[(size_t)(std::max)(0, PaneAt(mid))];
        result.mon = p.mon;
        RECT on = {(std::max)(result.rc.left, p.rc.left), (std::max)(result.rc.top, p.rc.top), (std::min)(result.rc.right, p.rc.right), (std::min)(result.rc.bottom, p.rc.bottom)}; // one screen's part
        result.rc = on;
        result.ok = on.right - on.left >= kMinRegion && on.bottom - on.top >= kMinRegion;
        return;
    }
    int at = PaneAt(mouse);
    if (mode == kWindow) {
        for (const Spot& s : spots)
            if (PtInRect(&s.rc, mouse)) {
                result.window = s.hwnd, result.rc = s.rc;
                break;
            }
        if (!result.window) return void(result.ok = false);
        result.mon = MonitorFromWindow(result.window, MONITOR_DEFAULTTONEAREST);
        if (use == kShot && !sys::grab::Window(result.window, cursorInShot, result.pic)) { // windows wouldn't hand it over alone: as it looked, cut from its screen
            POINT mid = {(result.rc.left + result.rc.right) / 2, (result.rc.top + result.rc.bottom) / 2};
            const Pane& p = panes[(size_t)(std::max)(0, PaneAt(mid))];
            result.pic = sys::grab::Crop(p.pic, {result.rc.left - p.rc.left, result.rc.top - p.rc.top, result.rc.right - p.rc.left, result.rc.bottom - p.rc.top});
        }
        return;
    }
    if (mode == kScreen) {
        const Pane& p = panes[(size_t)(std::max)(at, 0)];
        result.rc = p.rc, result.mon = p.mon;
        if (use == kShot) result.pic = p.pic;
        return;
    }
    POINT mid = {(region.left + region.right) / 2, (region.top + region.bottom) / 2};
    const Pane& p = panes[(size_t)(std::max)(0, PaneAt(mid))];
    result.rc = region, result.mon = p.mon;
    if (use == kShot) result.pic = sys::grab::Crop(p.pic, {region.left - p.rc.left, region.top - p.rc.top, region.right - p.rc.left, region.bottom - p.rc.top});
}

LRESULT CALLBACK ShotOverlay::Proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
    auto* self = reinterpret_cast<ShotOverlay*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    return self ? self->Handle(h, msg, wp, lp) : DefWindowProcW(h, msg, wp, lp);
}

LRESULT ShotOverlay::Handle(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_MOUSEMOVE:
        GetCursorPos(&mouse);
        dirty = true;
        return 0;
    case WM_LBUTTONDOWN:
        SetCapture(h);
        GetCursorPos(&mouse);
        pressAt = mouse;
        down = pressed = true;
        dirty = true;
        return 0;
    case WM_LBUTTONUP:
        ReleaseCapture();
        GetCursorPos(&mouse);
        down = false, released = true;
        dirty = true;
        return 0;
    case WM_LBUTTONDBLCLK: // inside a region: copied and saved at once; anywhere else it's a press like any other
        GetCursorPos(&mouse);
        if (mode == kRegion && have && PtInRect(&region, mouse)) return Finish(true, use == kShot ? kActKeep : kActCopy), 0;
        SetCapture(h);
        pressAt = mouse;
        down = pressed = true;
        dirty = true;
        return 0;
    case kFoundMsg:
        dirty = true;
        return 0;
    case WM_RBUTTONUP: // a right click steps back: picking what scrolls, the region, then the overlay
        if (scrollPick) scrollPick = false;
        else if (have) have = false, region = {};
        else Finish(false);
        dirty = true;
        return 0;
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            SetCursor(LoadCursorW(nullptr, scrollPick ? IDC_HAND : mode == kRegion && hoverBtn < 0 ? IDC_CROSS : IDC_ARROW));
            return TRUE;
        }
        break;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN: {
        bool ctrl = GetKeyState(VK_CONTROL) < 0;
        dirty = true;
        bool shot = use == kShot && Ready();
        switch (wp) {
        case VK_ESCAPE:
            if (scrollPick) scrollPick = false; // back to picking as before
            else Finish(false);
            break;
        case VK_RETURN: // copied and saved, as the main button; ctrl+enter into the editor
            if (Ready()) Finish(true, use != kShot ? kActCopy : ctrl ? kActEdit : kActKeep);
            break;
        case VK_SPACE: mode = (mode + 1) % kModes, have = false, drag = 0; break;
        case 'R': mode = kRegion; break;
        case 'W': mode = kWindow, have = false; break;
        case 'S':
            if (ctrl && shot) Finish(true, kActSave);
            else if (!ctrl) mode = kScreen, have = false;
            break;
        case 'E':
            if (shot) Finish(true, kActEdit);
            break;
        case 'T':
            if (shot) Finish(true, kActText);
            break;
        case 'L': // only what scrolls lights up; l again goes back
            if (use == kShot && kScrollReady) scrollPick = !scrollPick, drag = 0;
            break;
        case 'C': // ctrl+c with something lit: copy it; c alone: the colour under the mouse
            if (ctrl && shot) {
                Finish(true, kActCopy);
                break;
            }
            [[fallthrough]];
        case 'X': { // the colour under the mouse, as hex
            int at = PaneAt(mouse);
            if (at < 0) break;
            const Pane& p = panes[(size_t)at];
            LONG x = mouse.x - p.rc.left, y = mouse.y - p.rc.top;
            if (x < 0 || y < 0 || (UINT)x >= p.pic.w || (UINT)y >= p.pic.h) break;
            const uint8_t* px = p.pic.px.data() + ((size_t)y * p.pic.w + x) * 4;
            wchar_t hex[8];
            swprintf_s(hex, L"#%02X%02X%02X", px[2], px[1], px[0]);
            if (OpenClipboard(h)) {
                EmptyClipboard();
                if (HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, sizeof hex)) {
                    memcpy(GlobalLock(g), hex, sizeof hex);
                    GlobalUnlock(g);
                    if (!SetClipboardData(CF_UNICODETEXT, g)) GlobalFree(g);
                }
                CloseClipboard();
            }
            break;
        }
        case VK_LEFT: Nudge(-1, 0); break;
        case VK_RIGHT: Nudge(1, 0); break;
        case VK_UP: Nudge(0, -1); break;
        case VK_DOWN: Nudge(0, 1); break;
        }
        return 0;
    }
    case WM_CLOSE:
        Finish(false);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

bool ShotOverlay::Button(const D2D1_RECT_F& r, int id) {
    btnsNow.push_back({r, id + (int)drawing * kPaneIds});
    return clickBtn == id + (int)drawing * kPaneIds;
}

void ShotOverlay::Frame(const Theme& t) {
    if (done || panes.empty()) return;
    int cur = PaneAt(mouse);
    D2D1_POINT_2F local = cur >= 0 ? Local(panes[(size_t)cur], mouse) : D2D1_POINT_2F{-1e6f, -1e6f};
    hoverBtn = -1;
    for (const auto& [r, id] : btnsWas)
        if (id / kPaneIds == cur && In(r, local)) hoverBtn = id;
    clickBtn = -1;
    static int pressBtn = -1;
    if (pressed) {
        pressBtn = hoverBtn;
        if (pressBtn < 0 && mode == kRegion && !scrollPick) { // a press outside the buttons: a handle, a move, or a new region
            drag = 1;
            if (have && cur >= 0) {
                const Pane& p = panes[(size_t)cur];
                D2D1_POINT_2F a = Local(p, {region.left, region.top}), b = Local(p, {region.right, region.bottom});
                D2D1_POINT_2F hs[8] = {{a.x, a.y}, {(a.x + b.x) / 2, a.y}, {b.x, a.y}, {b.x, (a.y + b.y) / 2}, {b.x, b.y}, {(a.x + b.x) / 2, b.y}, {a.x, b.y}, {a.x, (a.y + b.y) / 2}};
                for (int i = 0; i < 8; ++i)
                    if (std::hypot(local.x - hs[i].x, local.y - hs[i].y) < kHandleHit) drag = 3 + i;
                if (drag == 1 && PtInRect(&region, mouse)) drag = 2;
            }
            grabbed = region;
            if (drag == 1) have = false, region = {mouse.x, mouse.y, mouse.x, mouse.y};
        }
    }
    if (down && drag && cur >= 0) {
        int home = PaneAt(pressAt);
        const RECT& bound = panes[(size_t)(std::max)(home, 0)].rc; // a region stays on the screen it began on
        POINT m = {(std::clamp)(mouse.x, bound.left, bound.right), (std::clamp)(mouse.y, bound.top, bound.bottom)};
        if (drag == 1) {
            region = Norm(pressAt, m);
        } else if (drag == 2) {
            LONG dx = m.x - pressAt.x, dy = m.y - pressAt.y, w = grabbed.right - grabbed.left, h = grabbed.bottom - grabbed.top;
            LONG l = (std::clamp)(grabbed.left + dx, bound.left, bound.right - w), tp = (std::clamp)(grabbed.top + dy, bound.top, bound.bottom - h);
            region = {l, tp, l + w, tp + h};
        } else {
            int k = drag - 3;
            RECT r = grabbed;
            if (k == 0 || k == 6 || k == 7) r.left = m.x;
            if (k == 2 || k == 3 || k == 4) r.right = m.x;
            if (k == 0 || k == 1 || k == 2) r.top = m.y;
            if (k == 4 || k == 5 || k == 6) r.bottom = m.y;
            region = Norm({r.left, r.top}, {r.right, r.bottom});
        }
    }
    if (released) {
        if (pressBtn >= 0 && pressBtn == hoverBtn) clickBtn = pressBtn;
        if (drag == 1) {
            if (region.right - region.left < kMinRegion || region.bottom - region.top < kMinRegion) { // a click, not a drag: the window under it, framed as a region
                region = {};
                for (const Spot& s : spots)
                    if (PtInRect(&s.rc, mouse)) {
                        const RECT& b = panes[(size_t)(std::max)(cur, 0)].rc;
                        region = {(std::max)(s.rc.left, b.left), (std::max)(s.rc.top, b.top), (std::min)(s.rc.right, b.right), (std::min)(s.rc.bottom, b.bottom)};
                        break;
                    }
                have = region.right > region.left;
            } else {
                have = true;
            }
        } else if (drag) {
            have = region.right - region.left >= kMinRegion && region.bottom - region.top >= kMinRegion;
        } else if (pressBtn < 0 && scrollPick) {
            RECT r;
            if (ScrollHole(r)) Finish(true, kActScroll); // a click on something that scrolls: its capture starts
        } else if (pressBtn < 0 && mode != kRegion) {
            Finish(true); // window and screen: a click takes it
        }
        drag = 0;
        pressBtn = -1;
    }
    if (clickBtn >= 0) {
        int id = clickBtn % kPaneIds;
        if (id <= kBtnScreen) mode = id, have = false, scrollPick = false;
        else if (id == kBtnClose || id == kBtnCancel) Finish(false);
        else if (id == kBtnTake) Finish(true);
        else if (id == kBtnAct + kActScroll) scrollPick = true; // the button picks what scrolls first, as l does
        else if (id >= kBtnAct && id <= kBtnAct + kActKeep) Finish(true, id - kBtnAct);
    }
    pressed = released = false;
    if (done) return;
    btnsNow.clear();
    for (size_t i = 0; i < panes.size(); ++i) {
        drawing = i;
        DrawPane(t, panes[i]);
    }
    btnsWas.swap(btnsNow);
    dirty = drag != 0;
}

void ShotOverlay::DrawPane(const Theme& t, Pane& p) {
    Canvas& c = *canvas;
    float W = (p.rc.right - p.rc.left) / p.scale, H = (p.rc.bottom - p.rc.top) / p.scale;
    ctx->SetTarget(p.back.Get());
    ctx->SetDpi(96 * p.scale, 96 * p.scale);
    canvas->NewFrame();
    ctx->BeginDraw();
    ctx->SetTransform(D2D1::Matrix3x2F::Identity());
    ctx->DrawBitmap(p.shot.Get(), D2D1::RectF(0, 0, W, H), 1, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR); // pixel for pixel
    RECT hole = Hole();
    RECT on = {(std::max)(hole.left, p.rc.left), (std::max)(hole.top, p.rc.top), (std::min)(hole.right, p.rc.right), (std::min)(hole.bottom, p.rc.bottom)};
    bool lit = on.right > on.left && on.bottom > on.top;
    Color shade = {0, 0, 0, kDim};
    if (!lit) {
        c.Fill({0, 0, W, H}, 0, shade);
    } else {
        D2D1_POINT_2F a = Local(p, {on.left, on.top}), b = Local(p, {on.right, on.bottom});
        c.Fill({0, 0, W, a.y}, 0, shade), c.Fill({0, b.y, W, H}, 0, shade);
        c.Fill({0, a.y, a.x, b.y}, 0, shade), c.Fill({b.x, a.y, W, b.y}, 0, shade);
        D2D1_RECT_F r = {a.x, a.y, b.x, b.y};
        c.Stroke(r, 0, Color{1, 1, 1, 0.85f}, 1);
        float k = (std::min)({kBracket, (b.x - a.x) / 3, (b.y - a.y) / 3});
        Color ac = t.accentHi;
        c.Line({a.x, a.y}, {a.x + k, a.y}, ac, kBracketW), c.Line({a.x, a.y}, {a.x, a.y + k}, ac, kBracketW);
        c.Line({b.x, a.y}, {b.x - k, a.y}, ac, kBracketW), c.Line({b.x, a.y}, {b.x, a.y + k}, ac, kBracketW);
        c.Line({a.x, b.y}, {a.x + k, b.y}, ac, kBracketW), c.Line({a.x, b.y}, {a.x, b.y - k}, ac, kBracketW);
        c.Line({b.x, b.y}, {b.x - k, b.y}, ac, kBracketW), c.Line({b.x, b.y}, {b.x, b.y - k}, ac, kBracketW);
        wchar_t size[48];
        swprintf_s(size, L"%ld × %ld", hole.right - hole.left, hole.bottom - hole.top); // its size in real pixels
        std::wstring label = size;
        if (scrollPick) label = L"Scrolls  ·  " + label;
        else if (mode == kWindow)
            for (const Spot& s : spots)
                if (PtInRect(&s.rc, mouse)) {
                    if (!s.title.empty()) label = s.title.substr(0, 48) + L"  ·  " + label;
                    break;
                }
        float lw = c.Measure(label, Weight::Medium, 12) + 2 * kSizePad;
        float ly = a.y - kSizeH - kSizeGap >= 0 ? a.y - kSizeH - kSizeGap : a.y + kSizeGap;
        D2D1_RECT_F lr = {(std::clamp)(a.x, 4.0f, (std::max)(4.0f, W - lw - 4)), ly, 0, ly + kSizeH};
        lr.right = lr.left + lw;
        c.Fill(lr, kSizeH / 2, Color{0.06f, 0.06f, 0.08f, 0.88f});
        c.Text(label, lr, Weight::Medium, 12, Color{1, 1, 1, 0.95f}, Align::Center);
        if (mode == kRegion && have && !drag && !scrollPick) {
            D2D1_POINT_2F hs[8] = {{a.x, a.y}, {(a.x + b.x) / 2, a.y}, {b.x, a.y}, {b.x, (a.y + b.y) / 2}, {b.x, b.y}, {(a.x + b.x) / 2, b.y}, {a.x, b.y}, {a.x, (a.y + b.y) / 2}};
            for (auto& h : hs) c.Dot(h, kHandleR + 1.5f, t.accent), c.Dot(h, kHandleR, Color{1, 1, 1, 1});
            DrawActions(t, p);
        }
    }
    bool here = PaneAt(mouse) == (int)drawing;
    D2D1_POINT_2F m = Local(p, mouse);
    if (here && mode == kRegion && !have && !drag && !scrollPick) { // a crosshair right across, for lining up
        c.Line({0, m.y}, {W, m.y}, Color{1, 1, 1, 0.32f}, 1, false);
        c.Line({m.x, 0}, {m.x, H}, Color{1, 1, 1, 0.32f}, 1, false);
    }
    if (here && mode == kRegion && (!have || drag) && !scrollPick) DrawLoupe(t, p);
    if (here && !drag) DrawBar(t, p);
    ctx->EndDraw();
    p.swap->Present(drawing == 0 ? 1 : 0, 0); // the first screen keeps time; the others don't wait twice
}

void ShotOverlay::DrawBar(const Theme& t, const Pane& p) {
    Canvas& c = *canvas;
    float W = (p.rc.right - p.rc.left) / p.scale;
    static const wchar_t* const kNames[kModes] = {L"Region", L"Window", L"Screen"};
    float bw = (float)kModes * kBarItemW + kBarClose + 2 * kBarPad;
    D2D1_RECT_F bar = {(W - bw) / 2, kBarTop, (W + bw) / 2, kBarTop + kBarH};
    c.Fill({bar.left - 1, bar.top + 2, bar.right + 1, bar.bottom + 4}, kBarR + 1, Color{0, 0, 0, 0.3f}); // a soft drop under it
    c.Fill(bar, kBarR, t.bg.Mix(t.cardHi, 0.4f).Alpha(0.96f));
    c.StrokeV(bar, kBarR, t.hairTop, t.hairBot, 1);
    float x = bar.left + kBarPad;
    D2D1_POINT_2F m = Local(p, mouse);
    for (int i = 0; i < kModes; ++i) {
        D2D1_RECT_F r = {x, bar.top + kBarPad, x + kBarItemW, bar.bottom - kBarPad};
        bool on = mode == i, hover = In(r, m);
        if (on) c.Fill(r, kBarR - kBarPad, t.accent);
        else if (hover) c.Fill(r, kBarR - kBarPad, t.track);
        Color ink = on ? t.onAccent : t.text;
        ModeIcon(c, i, {r.left + 24, (r.top + r.bottom) / 2}, 15, ink);
        c.Text(kNames[i], {r.left + 38, r.top, r.right - 6, r.bottom}, Weight::Medium, 12.5f, ink);
        Button(r, i);
        x += kBarItemW;
    }
    D2D1_RECT_F close = {x, bar.top + kBarPad, x + kBarClose - kBarPad, bar.bottom - kBarPad};
    if (In(close, m)) c.Fill(close, kBarR - kBarPad, t.track);
    c.Icon(glyph::Close, {(close.left + close.right) / 2, (close.top + close.bottom) / 2}, 18, t.textDim);
    Button(close, kBtnClose);
    RECT under{};
    const wchar_t* hint = scrollPick ? (ScrollHole(under) ? L"Click to capture all of it as it scrolls  ·  Esc stops it  ·  L or right click goes back"
                                                          : L"Only what scrolls lights up: point at a page, a document or a list  ·  L goes back")
                          : mode == kWindow ? L"Click a window. Whatever covers it is left out"
                          : mode == kScreen ? L"Click a screen to take all of it"
                          : have ? (use == kShot ? L"Drag the handles to adjust  ·  Enter or a double click copies and saves  ·  E edits  ·  L captures as it scrolls" : L"Drag the handles to adjust  ·  Enter starts recording")
                                 : L"Drag an area, or click a window to frame it  ·  C copies a colour  ·  Space: next mode";
    float hw = c.Measure(hint, Weight::Regular, 11.5f) + 28;
    D2D1_RECT_F hr = {(W - hw) / 2, bar.bottom + kHintGap, (W + hw) / 2, bar.bottom + kHintGap + kHintH};
    c.Fill(hr, kHintH / 2, Color{0.06f, 0.06f, 0.08f, 0.8f});
    c.Text(hint, hr, Weight::Regular, 11.5f, Color{1, 1, 1, 0.88f}, Align::Center);
}

void ShotOverlay::DrawLoupe(const Theme& t, const Pane& p) {
    Canvas& c = *canvas;
    float W = (p.rc.right - p.rc.left) / p.scale, H = (p.rc.bottom - p.rc.top) / p.scale;
    float side = kLoupeCells * kLoupeCell;
    D2D1_POINT_2F m = Local(p, mouse);
    float x = m.x + kLoupeGap, y = m.y + kLoupeGap;
    if (x + side > W - 8) x = m.x - kLoupeGap - side; // never off the screen's edge
    if (y + side + kLoupeInfoH > H - 8) y = m.y - kLoupeGap - side - kLoupeInfoH;
    D2D1_RECT_F box = {x, y, x + side, y + side};
    c.Fill({box.left - 3, box.top - 3, box.right + 3, box.bottom + kLoupeInfoH + 3}, kLoupeR, Color{0.06f, 0.06f, 0.08f, 0.94f});
    LONG px = mouse.x - p.rc.left, py = mouse.y - p.rc.top, half = kLoupeCells / 2;
    D2D1_RECT_F src = {(px - half) / p.scale, (py - half) / p.scale, (px + half + 1) / p.scale, (py + half + 1) / p.scale};
    c.PushClip(box);
    c.Fill(box, 0, Color{0, 0, 0, 1});
    ctx->DrawBitmap(p.shot.Get(), box, 1, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, &src); // every pixel a square: exact edges
    for (int i = 1; i < kLoupeCells; ++i) { // the grid, faint
        c.Line({box.left + i * kLoupeCell, box.top}, {box.left + i * kLoupeCell, box.bottom}, Color{0, 0, 0, 0.18f}, 1, false);
        c.Line({box.left, box.top + i * kLoupeCell}, {box.right, box.top + i * kLoupeCell}, Color{0, 0, 0, 0.18f}, 1, false);
    }
    D2D1_RECT_F mid = {box.left + half * kLoupeCell, box.top + half * kLoupeCell, box.left + (half + 1) * kLoupeCell, box.top + (half + 1) * kLoupeCell};
    c.Stroke(Inset(mid, -1, -1), 0, Color{0, 0, 0, 0.9f}, 1);
    c.Stroke(mid, 0, Color{1, 1, 1, 1}, 1.5f);
    c.PopClip();
    c.Stroke(box, 0, t.accent.Alpha(0.6f), 1);
    wchar_t at[32], hex[12] = {};
    swprintf_s(at, L"%ld, %ld", mouse.x, mouse.y);
    Color col{0, 0, 0, 1};
    if (px >= 0 && py >= 0 && (UINT)px < p.pic.w && (UINT)py < p.pic.h) {
        const uint8_t* s = p.pic.px.data() + ((size_t)py * p.pic.w + px) * 4;
        swprintf_s(hex, L"#%02X%02X%02X", s[2], s[1], s[0]);
        col = {s[2] / 255.0f, s[1] / 255.0f, s[0] / 255.0f, 1};
    }
    float iy = box.bottom + 4;
    c.Fill({box.left + 6, iy + 7, box.left + 22, iy + 23}, 4, col);
    c.Stroke({box.left + 6, iy + 7, box.left + 22, iy + 23}, 4, Color{1, 1, 1, 0.4f}, 1);
    c.Text(hex, {box.left + 30, iy, box.right, iy + 16}, Weight::Medium, 12, Color{1, 1, 1, 0.95f});
    c.Text(at, {box.left + 30, iy + 16, box.right, iy + 32}, Weight::Regular, 11, Color{1, 1, 1, 0.6f});
}

void ShotOverlay::DrawActions(const Theme& t, const Pane& p) { // by a finished region: a shot's tools, or a recording's start
    Canvas& c = *canvas;
    float W = (p.rc.right - p.rc.left) / p.scale, H = (p.rc.bottom - p.rc.top) / p.scale;
    D2D1_POINT_2F a = Local(p, {region.left, region.top}), b = Local(p, {region.right, region.bottom});
    D2D1_POINT_2F m = Local(p, mouse);
    if (use == kShot) { // the corner the drag ended at: the hand is already there. below it, above it, or inside when the region fills the screen
        struct Tool {
            int act;
            const wchar_t* tip;
        };
        static const Tool kTools[] = {{kActKeep, L"Copy and save  ·  Enter"}, {kActCopy, L"Copy only  ·  Ctrl+C"}, {kActSave, L"Save only  ·  Ctrl+S"}, {kActEdit, L"Edit  ·  E"},
                                      {kActText, L"Copy the text  ·  T"}, {kActScroll, L"Scrolling capture  ·  L"}, {-1, L"Cancel  ·  Esc"}};
        constexpr int n = (int)std::size(kTools) - (kScrollReady ? 0 : 1);
        float w = (n - 1) * kToolW + kKeepW + kToolSep + 2 * kToolPad; // the main one wider, with its words
        float y = b.y + kActDrop + kToolH < H - 8 ? b.y + kActDrop : a.y - kActDrop - kToolH >= 8 ? a.y - kActDrop - kToolH : b.y - kActDrop - kToolH;
        float x = (std::clamp)(b.x - w, 8.0f, (std::max)(8.0f, W - w - 8));
        D2D1_RECT_F bar = {x, y, x + w, y + kToolH};
        c.Fill({bar.left - 1, bar.top + 2, bar.right + 1, bar.bottom + 4}, kToolH / 2 + 1, Color{0, 0, 0, 0.3f});
        c.Fill(bar, kToolH / 2, t.bg.Mix(t.cardHi, 0.4f).Alpha(0.97f));
        c.StrokeV(bar, kToolH / 2, t.hairTop, t.hairBot, 1);
        float bx = bar.left + kToolPad;
        const wchar_t* tip = nullptr;
        D2D1_RECT_F tipAt{};
        for (int i = 0; i < (int)std::size(kTools); ++i) {
            if (!kScrollReady && kTools[i].act == kActScroll) continue;
            if (kTools[i].act < 0) { // cancel stands apart
                c.Line({bx + kToolSep / 2, bar.top + 12}, {bx + kToolSep / 2, bar.bottom - 12}, t.textLow.Alpha(0.5f), 1, false);
                bx += kToolSep;
            }
            bool primary = kTools[i].act == kActKeep;
            float tw = primary ? kKeepW : kToolW;
            D2D1_RECT_F r = {bx, bar.top + kToolPad, bx + tw, bar.bottom - kToolPad};
            bool hover = In(r, m);
            if (primary) c.Fill(r, kToolW / 2, hover ? t.accentHi : t.accent);
            else if (hover) c.Fill(r, kToolW / 2, t.track);
            D2D1_POINT_2F at = {primary ? r.left + kToolW / 2 + 2 : (r.left + r.right) / 2, (r.top + r.bottom) / 2};
            ToolIcon(c, kTools[i].act, at, primary ? t.onAccent : hover ? t.text : t.textDim);
            if (primary) c.Text(L"Copy & save", {at.x + kToolIcon / 2 + 6, r.top, r.right - 8, r.bottom}, Weight::Semi, 12.5f, t.onAccent);
            Button(r, kTools[i].act < 0 ? kBtnCancel : kBtnAct + kTools[i].act);
            if (hover && !primary) tip = kTools[i].tip, tipAt = r; // the main one says what it does on it
            bx += tw;
        }
        if (tip) { // its name and key, on the side away from the region
            float tw = c.Measure(tip, Weight::Medium, 11.5f) + 2 * kTipPad;
            bool above = bar.top >= b.y; // the bar sits below the region: its tip goes under the bar, clear of the picture
            float ty = above ? bar.bottom + kTipGap : bar.top - kTipGap - kTipH;
            if (ty < 4 || ty + kTipH > H - 4) ty = above ? bar.top - kTipGap - kTipH : bar.bottom + kTipGap;
            float tx = (std::clamp)((tipAt.left + tipAt.right - tw) / 2, 4.0f, (std::max)(4.0f, W - tw - 4));
            D2D1_RECT_F tr = {tx, ty, tx + tw, ty + kTipH};
            c.Fill(tr, kTipH / 2, Color{0.06f, 0.06f, 0.08f, 0.92f});
            c.Text(tip, tr, Weight::Medium, 11.5f, Color{1, 1, 1, 0.95f}, Align::Center);
        }
        return;
    }
    constexpr int n = 2;
    float w = n * kActW + (n - 1) * kActGap;
    float y = b.y + kActDrop + kActH < H - 8 ? b.y + kActDrop : a.y - kActDrop - kActH >= 8 ? a.y - kActDrop - kActH : b.y - kActDrop - kActH; // below, above, or inside when it fills the screen
    float x = (std::clamp)((a.x + b.x - w) / 2, 8.0f, (std::max)(8.0f, W - w - 8));
    struct Act {
        const wchar_t* label;
        int id;
        bool primary;
    };
    Act acts[n] = {{L"Record", kBtnTake, true}, {L"Cancel", kBtnCancel, false}};
    bool shot = false;
    for (int i = 0; i < n; ++i) {
        D2D1_RECT_F r = {x, y, x + kActW, y + kActH};
        bool hover = In(r, m);
        c.Fill({r.left, r.top + 2, r.right, r.bottom + 3}, kActH / 2, Color{0, 0, 0, 0.28f});
        c.Fill(r, kActH / 2, acts[i].primary ? (hover ? t.accentHi : t.accent) : t.bg.Mix(t.cardHi, hover ? 0.7f : 0.4f).Alpha(0.97f));
        if (acts[i].primary && !shot) c.Dot({r.left + 22, (r.top + r.bottom) / 2}, 5, Color{0.95f, 0.25f, 0.28f, 1}); // the red of a recording
        c.Text(acts[i].label, r, Weight::Medium, 12.5f, acts[i].primary ? t.onAccent : t.text, Align::Center);
        Button(r, acts[i].id);
        x += kActW + kActGap;
    }
}
