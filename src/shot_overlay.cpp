// The capture overlay. Every monitor is caught first, all in the same instant, then each gets a window showing its frozen
// picture: nothing on screen moves while an area is picked, so a menu or a tooltip stays put to be caught. Around what's
// lit the rest dims; a loupe shows the pixels under the mouse and their colour, and a region stays adjustable by its
// handles until it's taken. An arrow, a highlight, a step or a cover can be put on it first. One device draws every
// monitor's window, each at its own dpi. The picture is put on the screen once and never drawn again: whatever moves is on
// a clear surface over it, and of that only the parts that changed are drawn, on the screens where something did.
#include "shot_overlay.h"

#include <d2d1_1helper.h>
#include <dwmapi.h>
#include <shellscalingapi.h>
#include <uiautomation.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cwchar>
#include <functional>
#include <thread>
#include <utility>

#include "glyphs.h"
#include "sys.h"

namespace {

constexpr wchar_t kClass[] = L"AstraeusShotOverlay";
constexpr float kDim = 0.48f; // what isn't lit, darkened this much
constexpr float kBracket = 16, kBracketW = 3; // the lit area's corner marks
constexpr float kHandleR = 5.5f, kHandleHit = 11; // a region's handles
constexpr int kLoupeCells = 15; // pixels across the loupe, the middle one the mouse's
constexpr float kLoupeCell = 9, kLoupeGap = 22, kLoupeInfoH = 40, kLoupeR = 14, kLoupeRim = 3;
constexpr float kBarH = 46, kBarTop = 22, kBarItemW = 98, kBarClose = 46, kBarR = 23, kBarPad = 5;
constexpr float kBarLast = 46; // the last area's tile
constexpr float kDropH = 4; // a bar's shadow, below it
constexpr float kHintH = 28, kHintGap = 10;
constexpr float kActH = 38, kActW = 98, kActGap = 8, kActDrop = 12;
constexpr float kToolW = 40, kToolH = 48, kToolPad = 4, kToolSep = 9, kToolIcon = 19; // a shot's toolbar at the region's corner
constexpr float kKeepW = 128; // its main button, copy and save, with its words
constexpr float kTipH = 26, kTipGap = 6, kTipPad = 12; // a tool's name and key, over it
constexpr float kSizeH = 26, kSizePad = 10, kSizeGap = 8;
constexpr int kMinRegion = 4; // a drag smaller than this was a click
constexpr float kStroke = 1.7f;
constexpr int kPaneIds = 1000; // a button's id carries its screen: the same button on two screens is two buttons
constexpr bool kScrollReady = true; // the scrolling capture: its button, l, and the search for what scrolls
constexpr size_t kScrollWindows = 12; // the windows in front searched for what scrolls; the rest are hidden behind them
constexpr LONG kMinScrollPx = 64; // smaller than this either way: a dropdown or a spinner, not a page
constexpr UINT kFoundMsg = WM_APP + 1; // a window's search finished: drawn again, so it lights up under a mouse that stands still
constexpr int kBtnLast = 9, kBtnClose = 10, kBtnTake = 20, kBtnCancel = 21, kBtnAct = 30, kBtnMark = 40, kBtnSolid = 90, kBtnWords = 100; // below them the modes. kBtnAct + a shot's Act, kBtnMark + a place in kMarkKinds; solid: a bar's own ground, which takes a click and does nothing
constexpr int kMarkKinds[] = {shot::kArrow, shot::kMarker, shot::kNumber, shot::kCover};
constexpr int kMarkTiles = (int)std::size(kMarkKinds);
struct ActTile {
    int id;
    const wchar_t* tip;
};
constexpr ActTile kActTiles[] = {{kBtnAct + ShotOverlay::kActKeep, L"Copy and save  ·  Enter"}, {kBtnAct + ShotOverlay::kActCopy, L"Copy only  ·  Ctrl+C"}, {kBtnAct + ShotOverlay::kActSave, L"Save only  ·  Ctrl+S"},
                                 {kBtnAct + ShotOverlay::kActEdit, L"Edit  ·  E"}, {kBtnAct + ShotOverlay::kActText, L"Copy the text  ·  T"}, {kBtnAct + ShotOverlay::kActScroll, L"Scrolling capture  ·  L"},
                                 {kBtnMark, L"Arrow  ·  A"}, {kBtnMark + 1, L"Highlighter  ·  H"}, {kBtnMark + 2, L"Step  ·  N"}, {kBtnMark + 3, L"Cover  ·  K"}, {kBtnCancel, L"Cancel  ·  Esc"}};
constexpr int kMainTiles = (int)std::size(kActTiles) - kMarkTiles - 1 - (kScrollReady ? 0 : 1);
constexpr uint32_t kMarkInk = 0xFF453A, kMarkerInk = 0xFFD60A, kCoverInk = 0x1C1C1E; // red, yellow and near black, from the editor's palette: other colours are picked there
constexpr float kMarkW = 6, kStepR = 18; // the editor's middle sizes, and below them how it fits them to a picture: one drawn here looks the same there
constexpr float kUsual = 1200, kLongest = 2, kUnitMin = 0.6f, kUnitMax = 3;
constexpr float kMinMark = 3; // pixels: a shorter drag was a click
constexpr LONG kUnderGrid = 256; // what lies under the highlights is copied out in steps of this
constexpr int kSides = 8; // a region's handles
constexpr uint64_t kKeyMix = 1099511628211ull; // a prime: what each tile shows, folded into one number
constexpr size_t kMostHarm = 10; // parts drawn one by one; more than this and it's one part round them all
constexpr float kMergeLoss = 1.25f; // two parts become one when that's at most this much more to draw
const wchar_t* const kLastVal = L"ShotArea"; // the last region, kept for the next time

bool Same(Color a, Color b) { return a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a; }

D2D1_POINT_2F HandleOf(const D2D1_RECT_F& r, int i) { // round from the top left
    constexpr float kX[kSides] = {0, 0.5f, 1, 1, 1, 0.5f, 0, 0}, kY[kSides] = {0, 0, 0, 0.5f, 1, 1, 1, 0.5f};
    return {r.left + (r.right - r.left) * kX[i], r.top + (r.bottom - r.top) * kY[i]};
}

float Area(const RECT& r) { return (float)(r.right - r.left) * (float)(r.bottom - r.top); }

void AddRect(std::vector<RECT>& to, const RECT& r) { // a part to draw: joined to one it nearly shares, so a loupe that moved a little is one, and the crosshair's two lines never become the whole screen
    for (RECT& has : to) {
        RECT both{};
        UnionRect(&both, &has, &r);
        if (Area(both) <= (Area(has) + Area(r)) * kMergeLoss) {
            has = both;
            return;
        }
    }
    to.push_back(r);
    if (to.size() <= kMostHarm) return;
    RECT all = to[0];
    for (const RECT& one : to) {
        const RECT so = all;
        UnionRect(&all, &so, &one);
    }
    to = {all};
}

RECT ReadArea() {
    RECT r{};
    const std::wstring s = sys::ReadText(kLastVal);
    return swscanf_s(s.c_str(), L"%ld,%ld,%ld,%ld", &r.left, &r.top, &r.right, &r.bottom) == 4 ? r : RECT{};
}

void SaveArea(const RECT& r) {
    wchar_t s[64];
    swprintf_s(s, L"%ld,%ld,%ld,%ld", r.left, r.top, r.right, r.bottom);
    sys::SaveText(kLastVal, s);
}

void ToolIcon(Canvas& c, int id, D2D1_POINT_2F o, Color ink) { // a tile's, by its button; most are drawn, the font's subset hasn't got them
    float s = kToolIcon, h = s / 2;
    switch (id) {
    case kBtnAct + ShotOverlay::kActKeep: c.Icon(glyph::Check, o, s + 2, ink); break;
    case kBtnAct + ShotOverlay::kActCopy: c.Icon(glyph::Copy, o, s, ink); break;
    case kBtnAct + ShotOverlay::kActSave: c.Icon(glyph::Drop, o, s, ink); break;
    case kBtnAct + ShotOverlay::kActEdit: c.Icon(glyph::Edit, o, s, ink); break;
    case kBtnAct + ShotOverlay::kActText: { // a t over two lines of words
        c.Line({o.x - h * 0.7f, o.y - h * 0.75f}, {o.x + h * 0.7f, o.y - h * 0.75f}, ink, kStroke);
        c.Line({o.x, o.y - h * 0.75f}, {o.x, o.y + h * 0.2f}, ink, kStroke);
        c.Line({o.x - h * 0.8f, o.y + h * 0.5f}, {o.x + h * 0.8f, o.y + h * 0.5f}, ink, kStroke * 0.8f);
        c.Line({o.x - h * 0.8f, o.y + h * 0.85f}, {o.x + h * 0.3f, o.y + h * 0.85f}, ink, kStroke * 0.8f);
        break;
    }
    case kBtnAct + ShotOverlay::kActScroll: { // a page running on past its frame, an arrow down it
        D2D1_RECT_F r = {o.x - h * 0.62f, o.y - h * 0.9f, o.x + h * 0.62f, o.y + h * 0.35f};
        c.Stroke(r, 2, ink, kStroke);
        c.Line({o.x, o.y - h * 0.5f}, {o.x, o.y + h * 0.95f}, ink, kStroke);
        c.Line({o.x - h * 0.35f, o.y + h * 0.6f}, {o.x, o.y + h * 0.95f}, ink, kStroke);
        c.Line({o.x + h * 0.35f, o.y + h * 0.6f}, {o.x, o.y + h * 0.95f}, ink, kStroke);
        break;
    }
    case kBtnMark: // an arrow
        c.Line({o.x - h * 0.8f, o.y + h * 0.8f}, {o.x + h * 0.75f, o.y - h * 0.75f}, ink, kStroke);
        c.Line({o.x + h * 0.8f, o.y - h * 0.8f}, {o.x + h * 0.8f, o.y - h * 0.05f}, ink, kStroke);
        c.Line({o.x + h * 0.8f, o.y - h * 0.8f}, {o.x + h * 0.05f, o.y - h * 0.8f}, ink, kStroke);
        break;
    case kBtnMark + 1: // a highlighter's stroke over a line
        c.Line({o.x - h * 0.7f, o.y + h * 0.3f}, {o.x + h * 0.7f, o.y - h * 0.3f}, ink.Alpha(0.55f), s * 0.36f);
        c.Line({o.x - h * 0.9f, o.y + h * 0.95f}, {o.x + h * 0.9f, o.y + h * 0.95f}, ink, kStroke);
        break;
    case kBtnMark + 2: // a numbered step
        c.Ring(o, h * 0.9f, ink, kStroke);
        c.Text(L"1", {o.x - h, o.y - h, o.x + h, o.y + h}, Weight::Semi, s * 0.7f, ink, Align::Center);
        break;
    case kBtnMark + 3: c.Fill({o.x - h * 0.9f, o.y - h * 0.6f, o.x + h * 0.9f, o.y + h * 0.6f}, 2.5f, ink); break; // a cover
    default: c.Icon(glyph::Close, o, s - 2, ink); break;
    }
}

RECT Norm(POINT a, POINT b) { return {(std::min)(a.x, b.x), (std::min)(a.y, b.y), (std::max)(a.x, b.x), (std::max)(a.y, b.y)}; }
bool In(const D2D1_RECT_F& r, D2D1_POINT_2F p) { return p.x >= r.left && p.x < r.right && p.y >= r.top && p.y < r.bottom; }

void ModeIcon(Canvas& c, int mode, D2D1_POINT_2F o, float s, Color ink, bool dot = true) { // drawn, as the font's subset has none of these
    float h = s / 2;
    if (mode == ShotOverlay::kRegion) { // corner marks round a dot
        float k = s * 0.3f;
        D2D1_POINT_2F tl = {o.x - h, o.y - h * 0.8f}, br = {o.x + h, o.y + h * 0.8f};
        c.Line(tl, {tl.x + k, tl.y}, ink, kStroke), c.Line(tl, {tl.x, tl.y + k}, ink, kStroke);
        c.Line({br.x, tl.y}, {br.x - k, tl.y}, ink, kStroke), c.Line({br.x, tl.y}, {br.x, tl.y + k}, ink, kStroke);
        c.Line({tl.x, br.y}, {tl.x + k, br.y}, ink, kStroke), c.Line({tl.x, br.y}, {tl.x, br.y - k}, ink, kStroke);
        c.Line(br, {br.x - k, br.y}, ink, kStroke), c.Line(br, {br.x, br.y - k}, ink, kStroke);
        if (dot) c.Dot(o, 1.6f, ink);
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
    last = ReadArea();
    const bool reader = sys::ReadNum(L"A11yReader", 1) != 0;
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
    for (auto& p : panes) {
        p.access = std::make_unique<Access>();
        p.access->Attach(p.hwnd, L"Astraeus capture");
        p.access->Enable(reader);
        ShowWindow(p.hwnd, SW_SHOWNOACTIVATE); // the frozen picture is on it already
    }
    if (use == kShot && kScrollReady) FindScrollers();
    int at = PaneAt(mouse);
    if (at >= 0) SetForegroundWindow(panes[(size_t)at].hwnd); // the keys work at once: esc, enter, space
}

ShotOverlay::~ShotOverlay() {
    painter.reset();
    canvas.reset();
    under.Reset(), loupe.Reset();
    if (ctx) ctx->SetTarget(nullptr);
    for (auto& p : panes) {
        p.back.Reset(), p.frozen.Reset(), p.still.Reset(), p.over.Reset(), p.root.Reset(), p.target.Reset(), p.swap.Reset();
        if (p.wait) CloseHandle(p.wait);
        p.access.reset(); // while its window is still there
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
    d.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED; // clear: the frozen picture is under it
    d.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    if (FAILED(factory->CreateSwapChainForComposition(d3d.Get(), &d, nullptr, &sc)) || FAILED(sc.As(&p.swap))) return false;
    p.swap->SetMaximumFrameLatency(1);
    p.wait = p.swap->GetFrameLatencyWaitableObject();
    const D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
    if (FAILED(p.swap->GetBuffer(0, IID_PPV_ARGS(&surface))) || FAILED(ctx->CreateBitmapFromDxgiSurface(surface.Get(), &bp, &p.back))) return false;
    if (FAILED(dcomp->CreateTargetForHwnd(p.hwnd, TRUE, &p.target)) || FAILED(dcomp->CreateVisual(&p.root)) || FAILED(dcomp->CreateVisual(&p.still)) || FAILED(dcomp->CreateVisual(&p.over)) ||
        !Freeze(p) || FAILED(p.still->SetContent(p.frozen.Get())) || FAILED(p.over->SetContent(p.swap.Get())) || FAILED(p.root->AddVisual(p.still.Get(), TRUE, nullptr)) ||
        FAILED(p.root->AddVisual(p.over.Get(), TRUE, p.still.Get())) || FAILED(p.target->SetRoot(p.root.Get())))
        return false;
    return SUCCEEDED(dcomp->Commit());
}

bool ShotOverlay::Freeze(Pane& p) { // one buffer, filled once: it costs half of what a swapchain would, and nothing after this
    if (p.pic.Empty()) return false;
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11DeviceContext> now;
    POINT at{}; // windows may hand out a corner of a larger one
    if (FAILED(dcomp->CreateSurface(p.pic.w, p.pic.h, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_ALPHA_MODE_IGNORE, &p.frozen)) && // it covers every pixel: nothing behind it to blend with
        FAILED(dcomp->CreateSurface(p.pic.w, p.pic.h, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_ALPHA_MODE_PREMULTIPLIED, &p.frozen)))
        return false;
    if (FAILED(p.frozen->BeginDraw(nullptr, IID_PPV_ARGS(&tex), &at))) return false;
    d3d->GetImmediateContext(&now);
    const D3D11_BOX box = {(UINT)at.x, (UINT)at.y, 0, (UINT)at.x + p.pic.w, (UINT)at.y + p.pic.h, 1};
    now->UpdateSubresource(tex.Get(), 0, &box, p.pic.px.data(), p.pic.w * 4, 0);
    return SUCCEEDED(p.frozen->EndDraw());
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
    if (take) EndMark(); // one still being drawn counts
    drag = kDragNone;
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
        Pane& p = panes[(size_t)(std::max)(at, 0)];
        result.rc = p.rc, result.mon = p.mon;
        if (use == kShot) result.pic = std::exchange(p.pic, {}); // handed over, not copied. its size goes to nothing with it: a colour key pressed before the overlay goes finds no pixels
        return;
    }
    POINT mid = {(region.left + region.right) / 2, (region.top + region.bottom) / 2};
    const Pane& p = panes[(size_t)(std::max)(0, PaneAt(mid))];
    result.rc = region, result.mon = p.mon;
    SaveArea(region);
    if (use != kShot) return;
    const RECT in = {region.left - p.rc.left, region.top - p.rc.top, region.right - p.rc.left, region.bottom - p.rc.top};
    result.pic = sys::grab::Crop(p.pic, in);
    for (const auto& m : marks) {
        shot::Mark moved = *m;
        for (D2D1_POINT_2F& q : moved.pts) q.x -= (float)in.left, q.y -= (float)in.top; // into the picture's own pixels
        result.marks.push_back(std::make_shared<const shot::Mark>(std::move(moved)));
    }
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
        if (down) DragMark(mouse); // now, not at the next frame: a highlight keeps every point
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
        GetCursorPos(&mouse);
        down = false, released = true; // before the capture goes: losing it is heard of as well
        ReleaseCapture();
        dirty = true;
        return 0;
    case WM_CAPTURECHANGED: // the mouse taken away mid-drag counts as letting go
        if (!down || reinterpret_cast<HWND>(lp) == h) return 0;
        down = false, released = true;
        dirty = true;
        return 0;
    case WM_LBUTTONDBLCLK: // inside a region: copied and saved at once; anywhere else it's a press like any other
        GetCursorPos(&mouse);
        if (mode == kRegion && have && tool == shot::kSelect && hoverBtn < 0 && PtInRect(&region, mouse)) return Finish(true, use == kShot ? kActKeep : kActCopy), 0;
        SetCapture(h);
        pressAt = mouse;
        down = pressed = true;
        dirty = true;
        return 0;
    case kFoundMsg:
        dirty = true;
        return 0;
    case WM_RBUTTONUP: // a right click steps back: picking what scrolls, the tool, the region, then the overlay
        if (scrollPick) scrollPick = false;
        else if (drag == kDragMark) CancelMark();
        else if (tool != shot::kSelect) tool = shot::kSelect;
        else if (have) Leave(), region = {};
        else Finish(false);
        dirty = true;
        return 0;
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            SetCursor(LoadCursorW(nullptr, Cursor()));
            return TRUE;
        }
        break;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN: {
        bool ctrl = GetKeyState(VK_CONTROL) < 0;
        dirty = true;
        const bool lit = use == kShot && Ready(); // there's something to take
        if ((HIWORD(lp) & KF_REPEAT) && (wp == 'A' || wp == 'H' || wp == 'N' || wp == 'K' || wp == 'L')) return 0; // these turn on and off: held down they'd flicker
        if (down && (wp == VK_SPACE || wp == 'W' || wp == 'S' || wp == 'L')) return 0; // a press belongs to the mode it began in: letting go must not take something else
        switch (wp) {
        case VK_ESCAPE:
            if (scrollPick) scrollPick = false; // back to picking as before
            else if (drag == kDragMark) CancelMark();
            else if (tool != shot::kSelect) tool = shot::kSelect; // the tool is put down first
            else Finish(false);
            break;
        case VK_RETURN: // copied and saved, as the main button; ctrl+enter into the editor
            if (Ready()) Finish(true, use != kShot ? kActCopy : ctrl ? kActEdit : kActKeep);
            break;
        case VK_SPACE: Leave(), mode = (mode + 1) % kModes, drag = kDragNone; break;
        case 'R': mode = kRegion; break;
        case 'W': Leave(), mode = kWindow; break;
        case 'S':
            if (ctrl && lit) Finish(true, kActSave);
            else if (!ctrl) Leave(), mode = kScreen;
            break;
        case 'E':
            if (lit) Finish(true, kActEdit);
            break;
        case 'T':
            if (lit) Finish(true, kActText);
            break;
        case 'L': // only what scrolls lights up; l again goes back
            if (use == kShot && kScrollReady) CancelMark(), tool = shot::kSelect, scrollPick = !scrollPick, drag = kDragNone;
            break;
        case 'A':
        case 'H':
        case 'N':
        case 'K': // a mark's tool, once there's an area to mark; the same key puts it down
            if (lit && !ctrl && mode == kRegion && !scrollPick && (!drag || drag == kDragMark)) Hold(wp == 'A' ? shot::kArrow : wp == 'H' ? shot::kMarker : wp == 'N' ? shot::kNumber : shot::kCover);
            break;
        case 'D':
            if (!ctrl) SameAgain();
            break;
        case 'Z':
            if (ctrl) Undo();
            break;
        case VK_SHIFT: DragMark(mouse); break; // it straightens without another move
        case 'C': // ctrl+c with something lit: copy it; c alone: the colour under the mouse
            if (ctrl && lit) {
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
    case WM_KEYUP:
        if (wp == VK_SHIFT) DragMark(mouse);
        return 0;
    case Access::kMsg:
        for (const Pane& p : panes) {
            uint32_t id = 0;
            float value = 0;
            if (p.hwnd == h && p.access && p.access->Request(wp, lp, id, value) == Access::kFire && id) fired = (int)id - 1;
        }
        dirty = true;
        return 0;
    case WM_GETOBJECT:
        for (const Pane& p : panes) {
            LRESULT out = 0;
            if (p.hwnd == h && p.access && p.access->OnGetObject(wp, lp, out)) return out;
        }
        break;
    case WM_CLOSE:
        Finish(false);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

// ---- the marks

int ShotOverlay::Home() const { return (std::max)(0, PaneAt({(region.left + region.right) / 2, (region.top + region.bottom) / 2})); }

void ShotOverlay::Hold(int kind) {
    CancelMark();
    tool = tool == kind ? (int)shot::kSelect : kind;
    if (tool != shot::kSelect && !painter) painter = std::make_unique<shot::Painter>(ctx.Get(), gfx::D2D(), shot::UiType());
    dirty = true;
}

void ShotOverlay::Stir(const shot::Mark& m) {
    if (m.pts.empty() || !painter) return;
    const float pad = shot::Reach(m);
    const D2D1_RECT_F r = Inset(painter->Bounds(m), -pad, -pad);
    stir = shot::Empty(stir) ? r : D2D1_RECT_F{(std::min)(stir.left, r.left), (std::min)(stir.top, r.top), (std::max)(stir.right, r.right), (std::max)(stir.bottom, r.bottom)};
}

void ShotOverlay::StartMark(POINT at) {
    const Pane& p = panes[(size_t)Home()];
    const float wide = (float)(region.right - region.left), tall = (float)(region.bottom - region.top), a = (std::min)(wide, tall), b = (std::min)((std::max)(wide, tall), a * kLongest);
    const float unit = p.scale * (std::clamp)(std::sqrt(a * b) / (kUsual * p.scale), kUnitMin, kUnitMax); // a small area gets finer marks
    draft = {};
    draft.kind = tool, draft.width = (tool == shot::kNumber ? kStepR : kMarkW) * unit;
    draft.col = Color::Rgb(tool == shot::kMarker ? kMarkerInk : tool == shot::kCover ? kCoverInk : kMarkInk);
    const D2D1_POINT_2F q = {(float)(at.x - p.rc.left), (float)(at.y - p.rc.top)};
    draft.pts.push_back(q);
    if (tool == shot::kArrow || tool == shot::kCover) draft.pts.push_back(q);
    drag = kDragMark;
    Stir(draft);
}

void ShotOverlay::DragMark(POINT to) {
    if (drag != kDragMark || draft.pts.empty()) return;
    const RECT& on = panes[(size_t)Home()].rc;
    const D2D1_POINT_2F q = {(float)((std::clamp)(to.x, region.left, region.right) - on.left), (float)((std::clamp)(to.y, region.top, region.bottom) - on.top)}; // never past what's taken
    Stir(draft);
    if (draft.kind == shot::kMarker) shot::Extend(draft, q, 1);
    else if (draft.kind == shot::kNumber) draft.pts[0] = q;
    else draft.pts.back() = GetKeyState(VK_SHIFT) < 0 ? shot::Evened(draft.pts[0], q, draft.kind) : q;
    Stir(draft);
    dirty = true;
}

void ShotOverlay::EndMark() {
    if (drag != kDragMark) return;
    const D2D1_RECT_F b = draft.pts.empty() ? D2D1_RECT_F{} : shot::Box(draft.pts.front(), draft.pts.back());
    const bool went = b.right - b.left >= kMinMark || b.bottom - b.top >= kMinMark, needs = draft.kind == shot::kArrow || draft.kind == shot::kCover;
    if (needs && !went) return CancelMark(); // a click with an arrow or a cover draws nothing
    Stir(draft);
    before.push_back({marks, {}, false});
    marks.push_back(std::make_shared<const shot::Mark>(std::move(draft)));
    draft = {};
    drag = kDragNone;
    dirty = true;
}

void ShotOverlay::CancelMark() {
    if (drag != kDragMark) return;
    Stir(draft);
    draft = {};
    drag = kDragNone;
    dirty = true;
}

void ShotOverlay::Undo() {
    if (drag == kDragMark) return CancelMark();
    if (drag || before.empty() || scrollPick) return;
    for (const auto& m : marks) Stir(*m);
    Before b = std::move(before.back());
    before.pop_back();
    marks = std::move(b.marks);
    if (b.area) region = b.region, have = true, mode = kRegion, under.Reset();
    dirty = true;
}

void ShotOverlay::Leave() {
    CancelMark();
    if (!marks.empty()) before.push_back({std::move(marks), region, true});
    marks.clear();
    under.Reset();
    tool = shot::kSelect;
    have = false;
    dirty = true;
}

bool ShotOverlay::LastArea(RECT& r) const {
    if (last.right <= last.left || last.bottom <= last.top) return false;
    const POINT mid = {last.left + (last.right - last.left) / 2, last.top + (last.bottom - last.top) / 2};
    for (const Pane& p : panes)
        if (PtInRect(&p.rc, mid)) return IntersectRect(&r, &last, &p.rc) && r.right - r.left >= kMinRegion && r.bottom - r.top >= kMinRegion;
    return false;
}

void ShotOverlay::SameAgain() {
    RECT r{};
    if (drag || !LastArea(r)) return;
    if (!have || !EqualRect(&r, &region)) Leave(); // already there: what's drawn on it stays
    region = r, have = true;
    mode = kRegion, scrollPick = false;
    dirty = true;
}

// ---- the mouse

void ShotOverlay::Press(int cur) {
    pressBtn = hoverBtn;
    if (pressBtn >= 0 || mode != kRegion || scrollPick) return; // outside the buttons: a mark, a handle, a move, or a new region
    if (have && tool != shot::kSelect) { // beside the area it does nothing: a slip never throws the marks away
        if (PtInRect(&region, pressAt)) StartMark(pressAt);
        return;
    }
    drag = kDragNew;
    if (have && cur >= 0) {
        const Pane& p = panes[(size_t)cur];
        const D2D1_POINT_2F local = Local(p, pressAt), a = Local(p, {region.left, region.top}), b = Local(p, {region.right, region.bottom});
        for (int i = 0; i < kSides; ++i) {
            const D2D1_POINT_2F h = HandleOf({a.x, a.y, b.x, b.y}, i);
            if (std::hypot(local.x - h.x, local.y - h.y) < kHandleHit) drag = kDragEdge + i;
        }
        if (drag == kDragNew && PtInRect(&region, pressAt)) drag = kDragMove;
    }
    grabbed = region;
    if (drag == kDragNew) Leave(), region = {pressAt.x, pressAt.y, pressAt.x, pressAt.y};
}

void ShotOverlay::Shape() {
    const RECT& bound = panes[(size_t)(std::max)(PaneAt(pressAt), 0)].rc; // a region stays on the screen it began on
    const POINT m = {(std::clamp)(mouse.x, bound.left, bound.right), (std::clamp)(mouse.y, bound.top, bound.bottom)};
    if (drag == kDragNew) {
        region = Norm(pressAt, m);
    } else if (drag == kDragMove) {
        const LONG dx = m.x - pressAt.x, dy = m.y - pressAt.y, wide = grabbed.right - grabbed.left, tall = grabbed.bottom - grabbed.top;
        const LONG l = (std::clamp)(grabbed.left + dx, bound.left, bound.right - wide), tp = (std::clamp)(grabbed.top + dy, bound.top, bound.bottom - tall);
        region = {l, tp, l + wide, tp + tall};
    } else {
        const int k = drag - kDragEdge;
        RECT r = grabbed;
        if (k == 0 || k == 6 || k == 7) r.left = m.x;
        if (k == 2 || k == 3 || k == 4) r.right = m.x;
        if (k == 0 || k == 1 || k == 2) r.top = m.y;
        if (k == 4 || k == 5 || k == 6) r.bottom = m.y;
        region = Norm({r.left, r.top}, {r.right, r.bottom});
    }
}

void ShotOverlay::Release(int cur) {
    if (pressBtn >= 0 && pressBtn == hoverBtn) fired = pressBtn;
    if (drag == kDragMark) {
        DragMark(mouse);
        EndMark();
    } else if (drag == kDragNew) {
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
    drag = kDragNone;
    pressBtn = -1;
}

void ShotOverlay::Click(int id) {
    if (id >= 0 && id < kModes) Leave(), mode = id, scrollPick = false;
    else if (id == kBtnClose || id == kBtnCancel) Finish(false);
    else if (id == kBtnLast) SameAgain();
    else if (id == kBtnTake) Finish(true);
    else if (id >= kBtnMark && id < kBtnMark + kMarkTiles) Hold(kMarkKinds[id - kBtnMark]);
    else if (id == kBtnAct + kActScroll) tool = shot::kSelect, scrollPick = true; // the button picks what scrolls first, as l does
    else if (id >= kBtnAct && id <= kBtnAct + kActKeep) Finish(true, id - kBtnAct);
}

LPCWSTR ShotOverlay::Cursor() const {
    if (scrollPick) return IDC_HAND;
    if (mode != kRegion || hoverBtn >= 0) return IDC_ARROW;
    POINT at{};
    GetCursorPos(&at); // asked for before the move itself is heard of
    return tool == shot::kSelect || drag == kDragMark || PtInRect(&region, at) ? IDC_CROSS : IDC_ARROW;
}

// ---- the frame

HANDLE ShotOverlay::Wait() const {
    asked = -1;
    if (done || panes.empty() || FAILED(d3d->GetDeviceRemovedReason())) return nullptr; // a lost device never signals: the frame finds out instead
    const int at = late >= 0 ? late : (std::max)(PaneAt(mouse), 0);
    const Pane& p = panes[(size_t)at];
    if (p.ready || !p.wait) return nullptr;
    asked = at;
    return p.wait;
}

bool ShotOverlay::Turn(Pane& p) {
    if (!p.ready) p.ready = !p.wait || WaitForSingleObject(p.wait, 0) == WAIT_OBJECT_0;
    return p.ready;
}

void ShotOverlay::Frame(const Theme& t) {
    if (done || panes.empty()) return;
    if (asked >= 0) panes[(size_t)asked].ready = true; // the caller waited for its turn
    asked = -1;
    if (FAILED(d3d->GetDeviceRemovedReason())) return Finish(false);
    dirty = false;
    const int cur = PaneAt(mouse);
    const D2D1_POINT_2F local = cur >= 0 ? Local(panes[(size_t)cur], mouse) : D2D1_POINT_2F{-1e6f, -1e6f};
    hoverBtn = -1;
    for (const auto& [r, id] : btnsWas)
        if (id / kPaneIds == cur && In(r, local)) hoverBtn = id; // the last one drawn is on top
    if (pressed) Press(cur);
    if ((down || released) && drag && drag != kDragMark && cur >= 0) Shape(); // also as it's let go: a quick flick ends where the hand did
    if (released) Release(cur);
    pressed = released = false;
    if (!done && fired >= 0) Click(std::exchange(fired, -1) % kPaneIds);
    if (done) return;
    if (!Same(t.bg, seenBg) || !Same(t.accent, seenAccent)) { // never half in the old look
        seenBg = t.bg, seenAccent = t.accent;
        for (Pane& p : panes) p.fresh = true;
    }
    canvas->NewFrame();
    btnsNow.clear();
    late = -1;
    for (size_t i = 0; i < panes.size(); ++i) { // only a screen where something changed is drawn: the one the mouse is on, or has just left
        drawing = i;
        Pane& p = panes[i];
        Look k = Plan(p);
        for (const Hot& b : k.hot) btnsNow.push_back({b.r, b.id + (int)i * kPaneIds});
        if (p.access && p.access->Listening()) Tell(p, k);
        std::vector<RECT> harm = Harm(p, k);
        if (harm.empty()) continue;
        if (!Turn(p)) {
            late = (int)i;
            dirty = true;
            continue;
        }
        if (!DrawPane(t, p, k, std::move(harm))) return Finish(false);
        if (have && (int)i == Home()) stir = {};
        p.was = std::move(k);
    }
    btnsWas.swap(btnsNow);
}

void ShotOverlay::PlanActions(const Pane& p, Look& k) { // by a finished region: a shot's tools, or a recording's start
    const D2D1_SIZE_F room = Dips(p);
    const D2D1_POINT_2F a = {k.lit.left, k.lit.top}, b = {k.lit.right, k.lit.bottom}, m = Local(p, mouse);
    const bool tools = use == kShot;
    const float high = tools ? kToolH : kActH;
    const float wide = tools ? kKeepW + (kMainTiles - 1) * kToolW + kToolSep + kMarkTiles * kToolW + kToolSep + kToolW + 2 * kToolPad : 2 * kActW + kActGap; // a shot's main one is wider, with its words
    const float y = b.y + kActDrop + high < room.height - 8 ? b.y + kActDrop : a.y - kActDrop - high >= 8 ? a.y - kActDrop - high : b.y - kActDrop - high; // below, above, or inside when the region fills the screen
    const float x = (std::clamp)(tools ? b.x - wide : (a.x + b.x - wide) / 2, 8.0f, (std::max)(8.0f, room.width - wide - 8)); // a shot's at the corner the drag ended at: the hand is already there
    const D2D1_RECT_F bar = {x, y, x + wide, y + high};
    const size_t first = k.hot.size();
    if (!tools) {
        k.hot.push_back({{x, y, x + kActW, y + high}, kBtnTake, L"Record"});
        k.hot.push_back({{x + kActW + kActGap, y, x + wide, y + high}, kBtnCancel, L"Cancel"});
    } else {
        k.hot.push_back({bar, kBtnSolid, nullptr}); // between two tiles is still the bar, not the picture under it
        float bx = x + kToolPad;
        for (const ActTile& i : kActTiles) {
            if (!kScrollReady && i.id == kBtnAct + kActScroll) continue;
            if (i.id == kBtnMark || i.id == kBtnCancel) bx += kToolSep; // the marks and cancel stand apart
            const float tw = i.id == kBtnAct + kActKeep ? kKeepW : kToolW;
            const bool on = i.id >= kBtnMark && i.id < kBtnMark + kMarkTiles && kMarkKinds[i.id - kBtnMark] == tool;
            k.hot.push_back({{bx, y + kToolPad, bx + tw, y + high - kToolPad}, i.id, i.tip, on});
            bx += tw;
        }
    }
    k.box[kActions] = {bar.left - 1, bar.top, bar.right + 1, bar.bottom + kDropH}; // and the soft drop under it
    const Hot* over = nullptr;
    for (size_t i = first; i < k.hot.size(); ++i) {
        Hot& h = k.hot[i];
        h.hover = h.id != kBtnSolid && In(h.r, m);
        k.key[kActions] = k.key[kActions] * kKeyMix + (uint64_t)(h.id * 4 + (h.on ? 2 : 0) + (h.hover ? 1 : 0));
        if (h.hover) over = &h;
    }
    if (!tools || !over || over->id == kBtnAct + kActKeep || drag) return; // the main one says what it does on it
    k.tip = over->name; // its name and key, on the side away from the region
    const float tipW = canvas->Measure(k.tip, Weight::Medium, 11.5f) + 2 * kTipPad;
    const bool below = bar.top >= b.y; // the bar sits below the region: its tip goes under the bar, clear of the picture
    float ty = below ? bar.bottom + kTipGap : bar.top - kTipGap - kTipH;
    if (ty < 4 || ty + kTipH > room.height - 4) ty = below ? bar.top - kTipGap - kTipH : bar.bottom + kTipGap;
    const float tx = (std::clamp)((over->r.left + over->r.right - tipW) / 2, 4.0f, (std::max)(4.0f, room.width - tipW - 4));
    k.box[kTip] = {tx, ty, tx + tipW, ty + kTipH};
    k.key[kTip] = (uint64_t)over->id;
}

const wchar_t* ShotOverlay::Hint() const {
    if (scrollPick) {
        RECT r{};
        return ScrollHole(r) ? L"Click to capture all of it as it scrolls  ·  Esc stops it  ·  L or right click goes back" : L"Only what scrolls lights up: point at a page, a document or a list  ·  L goes back";
    }
    if (mode == kWindow) return L"Click a window. Whatever covers it is left out";
    if (mode == kScreen) return L"Click a screen to take all of it";
    if (!have) return L"Drag an area, or click a window to frame it  ·  C copies a colour  ·  Space: next mode";
    switch (tool) {
    case shot::kArrow: return L"Drag from where it starts to what it points at  ·  Ctrl+Z undoes  ·  Esc puts it down";
    case shot::kMarker: return L"Paint over what matters  ·  Ctrl+Z undoes  ·  Esc puts it down";
    case shot::kNumber: return L"Click to place 1, 2, 3 in order  ·  Ctrl+Z undoes  ·  Esc puts it down";
    case shot::kCover: return L"Drag over anything private. Nothing under it is left in the picture  ·  Ctrl+Z undoes  ·  Esc puts it down";
    default: break;
    }
    return use == kShot ? L"Drag the handles to adjust  ·  Enter or a double click copies and saves  ·  E edits  ·  L captures as it scrolls" : L"Drag the handles to adjust  ·  Enter starts recording";
}

void ShotOverlay::PlanBar(const Pane& p, Look& k) { // what to take, across the top
    static const wchar_t* const kNames[kModes] = {L"Region", L"Window", L"Screen"};
    const float room = Dips(p).width;
    const D2D1_POINT_2F m = Local(p, mouse);
    RECT r{};
    const bool again = LastArea(r);
    const float wide = (float)kModes * kBarItemW + (again ? kBarLast : 0) + kBarClose + 2 * kBarPad, top = kBarTop + kBarPad, low = kBarTop + kBarH - kBarPad;
    const D2D1_RECT_F bar = {(room - wide) / 2, kBarTop, (room + wide) / 2, kBarTop + kBarH};
    k.hot.push_back({bar, kBtnSolid, nullptr});
    const size_t first = k.hot.size();
    float x = bar.left + kBarPad;
    for (int i = 0; i < kModes; ++i, x += kBarItemW) k.hot.push_back({{x, top, x + kBarItemW, low}, i, kNames[i], mode == i});
    if (again) k.hot.push_back({{x, top, x + kBarLast, low}, kBtnLast, L"The same area as last time  ·  D"}), x += kBarLast;
    k.hot.push_back({{x, top, x + kBarClose - kBarPad, low}, kBtnClose, L"Close  ·  Esc"});
    k.box[kBar] = {bar.left - 1, bar.top, bar.right + 1, bar.bottom + kDropH};
    for (size_t i = first; i < k.hot.size(); ++i) {
        Hot& h = k.hot[i];
        h.hover = In(h.r, m);
        k.key[kBar] = k.key[kBar] * kKeyMix + (uint64_t)(h.id * 4 + (h.on ? 2 : 0) + (h.hover ? 1 : 0));
        if (h.hover && h.id >= kModes) k.hint = h.name; // the tiles with no words on them
    }
    if (!k.hint) k.hint = Hint();
    const float hintW = canvas->Measure(k.hint, Weight::Regular, 11.5f) + 28;
    k.box[kHint] = {(room - hintW) / 2, bar.bottom + kHintGap, (room + hintW) / 2, bar.bottom + kHintGap + kHintH};
    k.key[kHint] = (uint64_t) reinterpret_cast<uintptr_t>(k.hint); // always one of these same words
}

ShotOverlay::Look ShotOverlay::Plan(const Pane& p) {
    Look k;
    const D2D1_SIZE_F room = Dips(p);
    const RECT hole = Hole();
    RECT on{};
    const bool shaping = drag && drag != kDragMark;
    if (IntersectRect(&on, &hole, &p.rc)) {
        const D2D1_POINT_2F a = Local(p, {on.left, on.top}), b = Local(p, {on.right, on.bottom});
        k.lit = {a.x, a.y, b.x, b.y};
        k.box[kShade] = Inset(k.lit, -kBracketW, -kBracketW);
        k.key[kShade] = Marked() && (int)drawing == Home(); // marks left behind go from the screen too, even when a window just as big is lit next
        wchar_t size[48];
        swprintf_s(size, L"%ld × %ld", hole.right - hole.left, hole.bottom - hole.top); // its size in real pixels
        k.label = size;
        if (scrollPick) k.label = L"Scrolls  ·  " + k.label;
        else if (mode == kWindow)
            for (const Spot& s : spots)
                if (PtInRect(&s.rc, mouse)) {
                    if (!s.title.empty()) k.label = s.title.substr(0, 48) + L"  ·  " + k.label;
                    break;
                }
        const float lw = canvas->Measure(k.label, Weight::Medium, 12) + 2 * kSizePad;
        const float lx = (std::clamp)(a.x, 4.0f, (std::max)(4.0f, room.width - lw - 4)), ly = a.y - kSizeH - kSizeGap >= 0 ? a.y - kSizeH - kSizeGap : a.y + kSizeGap;
        k.box[kLabel] = {lx, ly, lx + lw, ly + kSizeH};
        k.key[kLabel] = std::hash<std::wstring>{}(k.label);
        if (mode == kRegion && have && !scrollPick && !shaping) {
            if (tool == shot::kSelect) k.box[kHandles] = Inset(k.lit, -kHandleR - 2, -kHandleR - 2);
            PlanActions(p, k);
        }
    }
    if (PaneAt(mouse) != (int)drawing) return k;
    const D2D1_POINT_2F m = Local(p, mouse);
    if (mode == kRegion && !have && !drag && !scrollPick) { // a crosshair right across, for lining up
        k.box[kAcross] = {0, m.y - 1, room.width, m.y + 1};
        k.box[kDown] = {m.x - 1, 0, m.x + 1, room.height};
    }
    if (mode == kRegion && (!have || shaping) && !scrollPick) {
        const float side = kLoupeCells * kLoupeCell;
        float x = m.x + kLoupeGap, y = m.y + kLoupeGap;
        if (x + side > room.width - 8) x = m.x - kLoupeGap - side; // never off the screen's edge
        if (y + side + kLoupeInfoH > room.height - 8) y = m.y - kLoupeGap - side - kLoupeInfoH;
        k.box[kLoupe] = {x - kLoupeRim, y - kLoupeRim, x + side + kLoupeRim, y + side + kLoupeInfoH + kLoupeRim};
        k.key[kLoupe] = (uint64_t)(uint32_t)mouse.x << 32 | (uint32_t)mouse.y;
    }
    if (!shaping) PlanBar(p, k);
    return k;
}

std::vector<RECT> ShotOverlay::Harm(const Pane& p, const Look& k) const {
    const RECT all = {0, 0, p.rc.right - p.rc.left, p.rc.bottom - p.rc.top};
    if (p.fresh) return {all};
    std::vector<RECT> out;
    auto add = [&](const D2D1_RECT_F& r, float by) {
        if (shot::Empty(r)) return;
        const RECT px = {(LONG)std::floor(r.left * by) - 1, (LONG)std::floor(r.top * by) - 1, (LONG)std::ceil(r.right * by) + 1, (LONG)std::ceil(r.bottom * by) + 1}; // a pixel more: soft edges
        RECT in{};
        if (IntersectRect(&in, &px, &all)) AddRect(out, in);
    };
    for (int i = 0; i < kPieces; ++i) {
        const D2D1_RECT_F &a = p.was.box[i], &b = k.box[i];
        if (a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom && p.was.key[i] == k.key[i]) continue;
        add(a, p.scale), add(b, p.scale);
    }
    if (have && (int)drawing == Home()) add(stir, 1); // these are pixels already
    return out;
}

// ---- drawing

bool ShotOverlay::DrawPane(const Theme& t, Pane& p, const Look& k, std::vector<RECT> harm) {
    std::vector<RECT> paint = harm;
    for (const RECT& r : p.harmWas) AddRect(paint, r); // this buffer sat out the last frame
    p.harmWas = std::move(harm);
    const bool marked = Marked() && (int)drawing == Home();
    if (!shot::Empty(k.box[kLoupe])) FillLoupe(p); // before the drawing starts: what's on the card can't change half way through
    if (marked) FillUnder(p);
    ctx->SetTarget(p.back.Get());
    ctx->SetDpi(96, 96); // a dip of the target is a pixel; the screen's own scale is a transform
    ctx->BeginDraw();
    for (const RECT& r : paint) {
        const D2D1_RECT_F px = {(float)r.left, (float)r.top, (float)r.right, (float)r.bottom};
        ctx->SetTransform(D2D1::Matrix3x2F::Identity());
        ctx->PushAxisAlignedClip(px, D2D1_ANTIALIAS_MODE_ALIASED);
        ctx->Clear(D2D1::ColorF(0, 0, 0, 0));
        if (marked) DrawMarks(p, k, px);
        ctx->SetTransform(D2D1::Matrix3x2F::Scale(p.scale, p.scale));
        DrawPieces(t, p, k, {px.left / p.scale, px.top / p.scale, px.right / p.scale, px.bottom / p.scale});
        ctx->SetTransform(D2D1::Matrix3x2F::Identity());
        ctx->PopAxisAlignedClip();
    }
    DXGI_PRESENT_PARAMETERS how = {}; // no rectangles: all of it
    if (!p.fresh) how.DirtyRectsCount = (UINT)paint.size(), how.pDirtyRects = paint.data();
    p.fresh = p.ready = false;
    return SUCCEEDED(ctx->EndDraw()) && SUCCEEDED(p.swap->Present1(1, 0, &how));
}

void ShotOverlay::DrawPieces(const Theme& t, const Pane& p, const Look& k, const D2D1_RECT_F& seen) { // whatever reaches into that part, back to front
    Canvas& c = *canvas;
    const D2D1_SIZE_F room = Dips(p);
    auto sees = [&](int i) { return !shot::Empty(shot::Meet(k.box[i], seen)); };
    DrawShade(t, p, k, seen);
    if (sees(kLabel)) {
        c.Fill(k.box[kLabel], kSizeH / 2, Color{0.06f, 0.06f, 0.08f, 0.88f});
        c.Text(k.label, k.box[kLabel], Weight::Medium, 12, Color{1, 1, 1, 0.95f}, Align::Center);
    }
    if (sees(kHandles))
        for (int i = 0; i < kSides; ++i) c.Dot(HandleOf(k.lit, i), kHandleR + 1.5f, t.accent), c.Dot(HandleOf(k.lit, i), kHandleR, Color{1, 1, 1, 1});
    if (sees(kActions)) DrawActions(t, k);
    if (sees(kTip)) {
        c.Fill(k.box[kTip], kTipH / 2, Color{0.06f, 0.06f, 0.08f, 0.92f});
        c.Text(k.tip, k.box[kTip], Weight::Medium, 11.5f, Color{1, 1, 1, 0.95f}, Align::Center);
    }
    const D2D1_POINT_2F m = Local(p, mouse);
    if (sees(kAcross)) c.Line({0, m.y}, {room.width, m.y}, Color{1, 1, 1, 0.32f}, 1, false);
    if (sees(kDown)) c.Line({m.x, 0}, {m.x, room.height}, Color{1, 1, 1, 0.32f}, 1, false);
    if (sees(kLoupe)) DrawLoupe(t, p, k);
    if (sees(kBar)) DrawBar(t, k);
    if (sees(kHint)) {
        c.Fill(k.box[kHint], kHintH / 2, Color{0.06f, 0.06f, 0.08f, 0.8f});
        c.Text(k.hint, k.box[kHint], Weight::Regular, 11.5f, Color{1, 1, 1, 0.88f}, Align::Center);
    }
}

void ShotOverlay::DrawShade(const Theme& t, const Pane& p, const Look& k, const D2D1_RECT_F& seen) {
    Canvas& c = *canvas;
    const D2D1_SIZE_F room = Dips(p);
    const D2D1_RECT_F r = k.lit;
    const Color shade = {0, 0, 0, kDim};
    if (shot::Empty(r)) return c.Fill({0, 0, room.width, room.height}, 0, shade);
    c.Fill({0, 0, room.width, r.top}, 0, shade), c.Fill({0, r.bottom, room.width, room.height}, 0, shade);
    c.Fill({0, r.top, r.left, r.bottom}, 0, shade), c.Fill({r.right, r.top, room.width, r.bottom}, 0, shade);
    if (shot::Empty(shot::Meet(k.box[kShade], seen))) return;
    c.Stroke(r, 0, Color{1, 1, 1, 0.85f}, 1);
    const float len = (std::min)({kBracket, (r.right - r.left) / 3, (r.bottom - r.top) / 3});
    for (int i = 0; i < 4; ++i) { // the corner marks
        const bool right = i % 2 == 1, low = i >= 2;
        const D2D1_POINT_2F o = {right ? r.right : r.left, low ? r.bottom : r.top};
        c.Line(o, {o.x + (right ? -len : len), o.y}, t.accentHi, kBracketW);
        c.Line(o, {o.x, o.y + (low ? -len : len)}, t.accentHi, kBracketW);
    }
}

void ShotOverlay::DrawMarks(const Pane& p, const Look& k, const D2D1_RECT_F& px) { // in the picture's pixels, which are this screen's. only inside what's taken
    const D2D1_RECT_F in = {std::round(k.lit.left * p.scale), std::round(k.lit.top * p.scale), std::round(k.lit.right * p.scale), std::round(k.lit.bottom * p.scale)}, seen = shot::Meet(in, px);
    if (shot::Empty(seen) || !painter) return;
    ctx->PushAxisAlignedClip(in, D2D1_ANTIALIAS_MODE_ALIASED);
    if (under) ctx->DrawBitmap(under.Get(), D2D1::RectF((float)underAt.left, (float)underAt.top, (float)underAt.right, (float)underAt.bottom), 1, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
    shot::Marks all = marks;
    if (drag == kDragMark) all.push_back(std::shared_ptr<const shot::Mark>(std::shared_ptr<const void>(), &draft)); // not owned: it's only here for this call
    painter->Paint(p.pic, all, 0, all.size(), seen);
    ctx->PopAxisAlignedClip();
}

void ShotOverlay::FillUnder(const Pane& p) {
    if (!painter) return;
    RECT want{};
    auto add = [&](const shot::Mark& m) {
        if (m.kind != shot::kMarker || m.pts.empty()) return;
        const float pad = shot::Reach(m);
        const D2D1_RECT_F b = Inset(painter->Bounds(m), -pad, -pad);
        const RECT r = {(LONG)std::floor(b.left), (LONG)std::floor(b.top), (LONG)std::ceil(b.right), (LONG)std::ceil(b.bottom)}, was = want;
        UnionRect(&want, &was, &r);
    };
    for (const auto& m : marks) add(*m);
    if (drag == kDragMark) add(draft);
    const RECT pic = {0, 0, (LONG)p.pic.w, (LONG)p.pic.h};
    RECT part{};
    if (!IntersectRect(&part, &want, &pic)) return (void)under.Reset();
    if (under) {
        RECT both{};
        UnionRect(&both, &underAt, &part);
        if (EqualRect(&both, &underAt)) return;
        part = both;
    }
    part = {part.left / kUnderGrid * kUnderGrid, part.top / kUnderGrid * kUnderGrid, (std::min)((part.right + kUnderGrid - 1) / kUnderGrid * kUnderGrid, pic.right),
            (std::min)((part.bottom + kUnderGrid - 1) / kUnderGrid * kUnderGrid, pic.bottom)}; // some to spare: a long stroke doesn't make it anew at every move
    const D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
    const D2D1_SIZE_U size = {(UINT32)(part.right - part.left), (UINT32)(part.bottom - part.top)};
    under.Reset(); // the old one first: never two of them
    underAt = part;
    ctx->CreateBitmap(size, p.pic.px.data() + ((size_t)part.top * p.pic.w + (size_t)part.left) * 4, p.pic.w * 4, bp, &under);
}

void ShotOverlay::DrawBar(const Theme& t, const Look& k) {
    Canvas& c = *canvas;
    const D2D1_RECT_F b = k.box[kBar], bar = {b.left + 1, b.top, b.right - 1, b.bottom - kDropH};
    c.Fill({bar.left - 1, bar.top + 2, bar.right + 1, bar.bottom + kDropH}, kBarR + 1, Color{0, 0, 0, 0.3f}); // a soft drop under it
    c.Fill(bar, kBarR, t.bg.Mix(t.cardHi, 0.4f).Alpha(0.96f));
    c.StrokeV(bar, kBarR, t.hairTop, t.hairBot, 1);
    for (const Hot& i : k.hot) {
        if (i.id > kBtnClose) continue; // the actions' own
        const D2D1_RECT_F r = i.r;
        const D2D1_POINT_2F mid = {(r.left + r.right) / 2, (r.top + r.bottom) / 2};
        if (i.on) c.Fill(r, kBarR - kBarPad, t.accent);
        else if (i.hover) c.Fill(r, kBarR - kBarPad, t.track);
        const Color ink = i.on ? t.onAccent : t.text;
        if (i.id == kBtnClose) {
            c.Icon(glyph::Close, mid, 18, t.textDim);
        } else if (i.id == kBtnLast) { // the region's corner marks round a turning arrow
            ModeIcon(c, kRegion, mid, 20, ink, false);
            c.Icon(glyph::Restart, mid, 12, ink);
        } else {
            ModeIcon(c, i.id, {r.left + 24, mid.y}, 15, ink);
            c.Text(i.name, {r.left + 38, r.top, r.right - 6, r.bottom}, Weight::Medium, 12.5f, ink);
        }
    }
}

void ShotOverlay::DrawActions(const Theme& t, const Look& k) {
    Canvas& c = *canvas;
    if (use == kShot) {
        const D2D1_RECT_F b = k.box[kActions], bar = {b.left + 1, b.top, b.right - 1, b.bottom - kDropH};
        c.Fill({bar.left - 1, bar.top + 2, bar.right + 1, bar.bottom + kDropH}, kToolH / 2 + 1, Color{0, 0, 0, 0.3f});
        c.Fill(bar, kToolH / 2, t.bg.Mix(t.cardHi, 0.4f).Alpha(0.97f));
        c.StrokeV(bar, kToolH / 2, t.hairTop, t.hairBot, 1);
    }
    for (const Hot& i : k.hot) {
        if (i.id < kBtnTake || i.id == kBtnSolid) continue; // the top bar's
        const D2D1_RECT_F r = i.r;
        const float cy = (r.top + r.bottom) / 2;
        if (use != kShot) {
            const bool start = i.id == kBtnTake;
            c.Fill({r.left, r.top + 2, r.right, r.bottom + 3}, kActH / 2, Color{0, 0, 0, 0.28f});
            c.Fill(r, kActH / 2, start ? (i.hover ? t.accentHi : t.accent) : t.bg.Mix(t.cardHi, i.hover ? 0.7f : 0.4f).Alpha(0.97f));
            if (start) c.Dot({r.left + 22, cy}, 5, Color{0.95f, 0.25f, 0.28f, 1}); // the red of a recording
            c.Text(i.name, r, Weight::Medium, 12.5f, start ? t.onAccent : t.text, Align::Center);
            continue;
        }
        const bool primary = i.id == kBtnAct + kActKeep;
        if (i.id == kBtnMark || i.id == kBtnCancel) c.Line({r.left - kToolSep / 2, r.top + 8}, {r.left - kToolSep / 2, r.bottom - 8}, t.textLow.Alpha(0.5f), 1, false);
        if (primary) c.Fill(r, kToolW / 2, i.hover ? t.accentHi : t.accent);
        else if (i.on) c.Fill(r, kToolW / 2, t.accent);
        else if (i.hover) c.Fill(r, kToolW / 2, t.track);
        const D2D1_POINT_2F at = {primary ? r.left + kToolW / 2 + 2 : (r.left + r.right) / 2, cy};
        ToolIcon(c, i.id, at, primary || i.on ? t.onAccent : i.hover ? t.text : t.textDim);
        if (primary) c.Text(L"Copy & save", {at.x + kToolIcon / 2 + 6, r.top, r.right - 8, r.bottom}, Weight::Semi, 12.5f, t.onAccent);
    }
}

void ShotOverlay::FillLoupe(const Pane& p) { // the pixels round the mouse, straight from the picture: no second copy of the screen on the card for them
    uint32_t px[kLoupeCells * kLoupeCells];
    const LONG half = kLoupeCells / 2, mx = mouse.x - p.rc.left, my = mouse.y - p.rc.top;
    for (LONG y = 0; y < kLoupeCells; ++y)
        for (LONG x = 0; x < kLoupeCells; ++x) {
            const LONG sx = mx - half + x, sy = my - half + y;
            uint32_t& to = px[y * kLoupeCells + x];
            to = 0xFF000000; // past the screen's edge
            if (sx >= 0 && sy >= 0 && sx < (LONG)p.pic.w && sy < (LONG)p.pic.h) memcpy(&to, p.pic.px.data() + ((size_t)sy * p.pic.w + (size_t)sx) * 4, 4);
        }
    constexpr UINT32 kPitch = kLoupeCells * 4;
    if (loupe) {
        loupe->CopyFromMemory(nullptr, px, kPitch);
        return;
    }
    const D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
    const D2D1_SIZE_U size = {(UINT32)kLoupeCells, (UINT32)kLoupeCells};
    ctx->CreateBitmap(size, px, kPitch, bp, &loupe);
}

void ShotOverlay::DrawLoupe(const Theme& t, const Pane& p, const Look& k) {
    Canvas& c = *canvas;
    const D2D1_RECT_F whole = k.box[kLoupe], box = {whole.left + kLoupeRim, whole.top + kLoupeRim, whole.right - kLoupeRim, whole.bottom - kLoupeRim - kLoupeInfoH};
    c.Fill(whole, kLoupeR, Color{0.06f, 0.06f, 0.08f, 0.94f});
    const LONG px = mouse.x - p.rc.left, py = mouse.y - p.rc.top, half = kLoupeCells / 2;
    c.PushClip(box);
    c.Fill(box, 0, Color{0, 0, 0, 1});
    if (loupe) ctx->DrawBitmap(loupe.Get(), box, 1, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR); // every pixel a square: exact edges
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

void ShotOverlay::Tell(const Pane& p, const Look& k) const {
    auto onScreen = [&](const D2D1_RECT_F& r) {
        return RECT{p.rc.left + std::lround(r.left * p.scale), p.rc.top + std::lround(r.top * p.scale), p.rc.left + std::lround(r.right * p.scale), p.rc.top + std::lround(r.bottom * p.scale)};
    };
    std::vector<Access::Item> items;
    for (const Hot& i : k.hot) {
        if (!i.name) continue;
        Access::Item a;
        const bool turns = i.id < kModes || (i.id >= kBtnMark && i.id < kBtnMark + kMarkTiles);
        a.id = (uint32_t)i.id + 1, a.role = turns ? Access::kToggle : Access::kButton; // 0 is the window itself
        a.name = i.name, a.on = i.on, a.px = onScreen(i.r);
        items.push_back(std::move(a));
    }
    for (const int i : {(int)kLabel, (int)kHint}) { // the size of what's lit, and what to do
        if (shot::Empty(k.box[i])) continue;
        Access::Item a;
        a.id = (uint32_t)(kBtnWords + i), a.name = i == kLabel ? k.label : std::wstring(k.hint), a.px = onScreen(k.box[i]);
        items.push_back(std::move(a));
    }
    p.access->Publish(std::move(items), 0);
}
