// The screenshot editor's window. Made like the clip studio's: its own device and composition, torn down on leaving. The
// picture has one surface and each bar a small clear one over it, so the mouse over a bar never redraws the picture and a
// mark being drawn never redraws a bar. What the mouse does to the picture happens as its messages come, not once a frame: a
// slow frame loses no point, and a drag starts where the button went down.
#include "shot_editor.h"

#include <d2d1_1helper.h>
#include <shellscalingapi.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <utility>

#include "sys.h"

using namespace shot;

namespace {

constexpr wchar_t kClass[] = L"AstraeusShotEditor";
constexpr float kWheelZoom = 1.15f, kZoomMin = 0.05f, kZoomMax = 32;
constexpr float kFitMax = 2; // a tiny shot is shown at most this many times its size, more on a screen with small pixels
constexpr double kZoomSecs = 0.12; // a step of the wheel, eased
constexpr float kMinShape = 2; // screen pixels: a press without a drag draws nothing
constexpr UINT kSaidMs = 2600;
constexpr UINT kFineMs = 100; // at rest this long before the slow, sharp filter
constexpr UINT kRetryMs = 500; // a reset graphics driver takes a moment to come back
constexpr UINT_PTR kCaretTimer = 1, kSaidTimer = 2, kRetryTimer = 3, kFineTimer = 4;
constexpr int kMostMisses = 6; // failed frames in a row before it gives up: closing costs the marks, and a driver being updated is away for seconds
constexpr int kTrailMax = 64; // what windows remembers of the mouse
constexpr float kStripAir = 4; // dips of nothing past what a bar's surface holds
constexpr double kMostStep = 0.1, kFirstStep = 1 / 60.0; // seconds a bar's motion may jump, and its first step after a rest
constexpr float kWidths[] = {3, 6, 11}; // pen, line and shape strokes, for a picture of the usual size on a plain screen
constexpr float kTextSizes[] = {20, 32, 52};
constexpr float kNumberR[] = {13, 18, 26};
constexpr float kBlurSigma[] = {12, 18, 28};
constexpr float kPixelBlock[] = {14, 20, 32};
constexpr float kUsual = 1200; // that size: the square root of its area, dips
constexpr float kLongest = 2; // a long shot counts as this many times as tall as it's wide
constexpr float kUnitMin = 0.6f, kUnitMax = 3;
constexpr float kSlack = 7, kHandleHit = 11; // dips round a mark, and round a handle's middle, that still take it
constexpr float kHandle = 5, kHandleRoom = 36; // a handle's radius; a side shorter than this has none in its middle
constexpr float kNoBend = 6; // dips from straight that still count as it
constexpr float kAside = 16; // dips a copy is set off by
constexpr float kNudgeBig = 10; // picture pixels with shift, instead of one
const wchar_t* const kToolVal = L"ShotTool"; // kept from one screenshot to the next
const wchar_t* const kColourVal = L"ShotColour";
const wchar_t* const kSizeVal = L"ShotSize";
constexpr int kOwnColour = 1 << 24; // the saved colour is one taken off a picture, not a place in the palette
const wchar_t* const kMarkNames[kTools] = {L"", L"", L"Pen stroke", L"Highlight", L"Arrow", L"Line", L"Rectangle", L"Ellipse", L"Text", L"Blur", L"Pixelated part", L"Step", L"Spotlight", L"Cover"};

double Seconds() {
    static LARGE_INTEGER freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / freq.QuadPart;
}

bool Calm() { // windows' own "animation effects" switch is off
    BOOL on = TRUE;
    return SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &on, 0) && !on;
}

bool Same(Color a, Color b) { return a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a; }

bool Freehand(int kind) { return kind == kPen || kind == kMarker; }

bool Placed(int kind) { return kind == kText || kind == kNumber; } // by a click, not a drag

uint32_t MarkId(int i) { return Ui::Id("se.mark", i); } // to a screen reader

bool ArrowDown() {
    return GetKeyState(VK_LEFT) < 0 || GetKeyState(VK_RIGHT) < 0 || GetKeyState(VK_UP) < 0 || GetKeyState(VK_DOWN) < 0;
}

}

ShotEditor::ShotEditor(HMONITOR mon, sys::grab::Picture p, const std::wstring& to, int fmt, int q) : ShotEditor(mon, std::make_shared<sys::grab::Picture>(std::move(p)), to, fmt, q, Marks{}) {
    std::vector<uint16_t>().swap(pic->hdr); // only a jxr keeps it, and none is saved from here
}

ShotEditor::ShotEditor(HMONITOR mon, std::shared_ptr<sys::grab::Picture> p, const std::wstring& to, int fmt, int q, Marks marks) : pic(std::move(p)), path(to), format(fmt), quality(q) {
    static bool registered = [] {
        WNDCLASSEXW wc = {sizeof(wc)};
        wc.lpfnWndProc = Proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = kClass;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        return RegisterClassExW(&wc) != 0;
    }();
    why = L"Windows wouldn't make room for it"; // until it's open
    if (!registered || pic->Empty()) return;
    MONITORINFO mi = {sizeof(mi)};
    if (!mon) mon = MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
    GetMonitorInfoW(mon, &mi);
    UINT dx = 96, dy = 96;
    scale = SUCCEEDED(GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dx, &dy)) ? dx / 96.0f : 1.0f;
    const RECT& r = mi.rcMonitor;
    pxW = (UINT)(r.right - r.left), pxH = (UINT)(r.bottom - r.top);
    W = pxW / scale, H = pxH / scale;
    hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOREDIRECTIONBITMAP, kClass, L"Astraeus screenshot editor", WS_POPUP, r.left, r.top, (int)pxW, (int)pxH, nullptr, nullptr,
                           GetModuleHandleW(nullptr), this);
    if (!hwnd) return;
    if (!MakeDev()) {
        FreeDev();
        return;
    }
    keys = sys::ReadNum(L"A11yKeys", 1) != 0;
    access.Attach(hwnd, L"Astraeus screenshot editor");
    access.Enable(sys::ReadNum(L"A11yReader", 1) != 0);
    const int last = sys::ReadNum(kToolVal, kArrow), ink = sys::ReadNum(kColourVal, 0); // as they were left last time
    if (last > kCrop && last < kTools) tool = last;
    size = (std::clamp)(sys::ReadNum(kSizeVal, 1), 0, kSizes - 1);
    if (ink >= kOwnColour) picked = Color::Rgb((uint32_t)ink & 0xFFFFFF), hasPicked = true, colour = kColours;
    else colour = (std::clamp)(ink, 0, kColours - 1);
    if (!marks.empty()) { // a step of their own: ctrl+z takes them off
        now.marks = std::move(marks);
        steps.Commit(now);
        if (!path.empty()) steps.Wrote(now.rev);
    }
    ShowWindow(hwnd, SW_SHOW);
    SetForegroundWindow(hwnd);
}

ShotEditor::~ShotEditor() {
    if (worker.joinable()) worker.join(); // a file half written is finished first
    FreeDev();
    access.Detach(); // while its window is still there
    if (hwnd) DestroyWindow(hwnd); // a bitmap promised to the clipboard is made on the way out: WM_RENDERALLFORMATS
}

void ShotEditor::FreeDev() {
    easel.reset();
    canvas.reset();
    light.Drop();
    if (ctx) ctx->SetTarget(nullptr);
    for (Surface& s : face) {
        HANDLE wait = s.wait;
        s = Surface{};
        if (wait) CloseHandle(wait);
    }
    asked = -1;
    root.Reset(), target.Reset(), dcomp.Reset(), ctx.Reset();
    if (d3d) gfx::Settle(d3d.Get());
    d3d.Reset();
}

void ShotEditor::Lost() {
    FreeDev();
    if (++misses >= kMostMisses) {
        why = L"The graphics card stopped answering";
        done = true;
        return;
    }
    resting = SetTimer(hwnd, kRetryTimer, kRetryMs, nullptr) != 0; // no timer: straight away
}

void ShotEditor::Refit() {
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = {sizeof(mi)};
    RECT at{};
    if (!GetMonitorInfoW(mon, &mi) || !GetWindowRect(hwnd, &at)) return;
    UINT dx = 96, dy = 96;
    float s = SUCCEEDED(GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dx, &dy)) ? dx / 96.0f : scale;
    const RECT& r = mi.rcMonitor;
    UINT w = (UINT)(r.right - r.left), h = (UINT)(r.bottom - r.top);
    if (!w || !h) return; // between two screens
    bool same = w == pxW && h == pxH && s == scale;
    pxW = w, pxH = h, scale = s; // before it moves: moving may bring this message again
    W = w / scale, H = h / scale;
    if (!EqualRect(&at, &r)) SetWindowPos(hwnd, nullptr, r.left, r.top, (int)w, (int)h, SWP_NOZORDER | SWP_NOACTIVATE);
    Touch();
    if (!same) FreeDev(); // every surface has another size now: the next frame makes them all again
}

bool ShotEditor::MakeFace(Surface& s, IDXGIFactory2* factory, UINT w, UINT h, bool clear) {
    ComPtr<IDXGISwapChain1> sc;
    ComPtr<IDXGISurface> surface;
    DXGI_SWAP_CHAIN_DESC1 d = {};
    d.Width = w, d.Height = h;
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.BufferCount = 2;
    d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    d.AlphaMode = clear ? DXGI_ALPHA_MODE_PREMULTIPLIED : DXGI_ALPHA_MODE_IGNORE;
    d.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    if (FAILED(factory->CreateSwapChainForComposition(d3d.Get(), &d, nullptr, &sc)) || FAILED(sc.As(&s.swap))) return false;
    s.swap->SetMaximumFrameLatency(1);
    s.wait = s.swap->GetFrameLatencyWaitableObject();
    const D2D1_BITMAP_PROPERTIES1 bp =
        D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
    return SUCCEEDED(s.swap->GetBuffer(0, IID_PPV_ARGS(&surface))) && SUCCEEDED(ctx->CreateBitmapFromDxgiSurface(surface.Get(), &bp, &s.buf)) && SUCCEEDED(dcomp->CreateVisual(&s.visual)) &&
           SUCCEEDED(s.visual->SetContent(s.swap.Get())) && SUCCEEDED(s.visual->SetOffsetX((float)s.left)) && SUCCEEDED(s.visual->SetOffsetY((float)s.top));
}

D2D1_RECT_F ShotEditor::PanelAt() const { // by the right edge, half way between the bars
    const float top = kToolBarTop + kToolBarH + kPanelEdge, bottom = H - kStyleBottom - kStyleH - kPanelEdge;
    const float tall = LightPanel::Tall((std::max)(bottom - top, 1.0f)), y = top + (bottom - top - tall) / 2;
    return Rect(W - kPanelEdge - LightPanel::kWide, y, LightPanel::kWide, tall);
}

bool ShotEditor::MakePanel() {
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    Surface& s = face[kPanel];
    const D2D1_RECT_F r = Inset(PanelAt(), -kPanelAir, -kPanelAir);
    s.left = std::lround(r.left * scale), s.top = std::lround(r.top * scale);
    return SUCCEEDED(d3d.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&adapter)) && SUCCEEDED(adapter->GetParent(IID_PPV_ARGS(&factory))) &&
           MakeFace(s, factory.Get(), (UINT)std::ceil(Width(r) * scale), (UINT)std::ceil(Height(r) * scale), true) && SUCCEEDED(root->AddVisual(s.visual.Get(), TRUE, face[kLow].visual.Get())) &&
           SUCCEEDED(dcomp->Commit());
}

bool ShotEditor::MakeDev() {
    why = L"The graphics card said no";
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<ID2D1Device> device;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &d3d, nullptr, nullptr)) ||
        FAILED(d3d.As(&dxgi)) || FAILED(gfx::D2D()->CreateDevice(dxgi.Get(), &device)) || FAILED(device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &ctx)) ||
        FAILED(dxgi->GetAdapter(&adapter)) || FAILED(adapter->GetParent(IID_PPV_ARGS(&factory))) || FAILED(DCompositionCreateDevice(dxgi.Get(), IID_PPV_ARGS(&dcomp))) ||
        FAILED(dcomp->CreateTargetForHwnd(hwnd, TRUE, &target)) || FAILED(dcomp->CreateVisual(&root)))
        return false;
    const UINT topH = (std::min)(pxH, (UINT)std::ceil((kToolBarTop + kToolBarH + kTipGap + kTipH + kStripAir) * scale));
    const UINT lowH = (std::min)(pxH, (UINT)std::ceil((kStyleBottom + kStyleH + kSaidGap + kSaidH + kStripAir) * scale));
    face[kLow].top = (LONG)(pxH - lowH);
    if (!MakeFace(face[kRoom], factory.Get(), pxW, pxH, false) || !MakeFace(face[kTop], factory.Get(), pxW, topH, true) || !MakeFace(face[kLow], factory.Get(), pxW, lowH, true)) return false;
    if (FAILED(root->AddVisual(face[kRoom].visual.Get(), TRUE, nullptr)) || FAILED(root->AddVisual(face[kTop].visual.Get(), TRUE, face[kRoom].visual.Get())) ||
        FAILED(root->AddVisual(face[kLow].visual.Get(), TRUE, face[kTop].visual.Get())) || FAILED(target->SetRoot(root.Get())) || FAILED(dcomp->Commit()))
        return false;
    ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    canvas = std::make_unique<Canvas>(ctx.Get());
    easel = std::make_unique<Easel>(ctx.Get(), gfx::D2D(), UiType(), pic, pxW, pxH);
    why.clear();
    return true;
}

HANDLE ShotEditor::Wait() const {
    asked = -1;
    if (done || !d3d || FAILED(d3d->GetDeviceRemovedReason())) return nullptr; // a lost device never signals: the frame finds out instead
    for (int i = 0; i < kFaces; ++i)
        if (There(i) && face[i].dirty && (face[i].ready || !face[i].wait)) return nullptr;
    for (int i = 0; i < kFaces; ++i)
        if (There(i) && face[i].dirty) {
            asked = i;
            return face[i].wait;
        }
    return nullptr;
}

bool ShotEditor::Ready(Surface& s) {
    if (!s.ready) s.ready = !s.wait || WaitForSingleObject(s.wait, 0) == WAIT_OBJECT_0;
    return s.ready;
}

bool ShotEditor::Present(Surface& s) {
    s.ready = false;
    return SUCCEEDED(s.swap->Present(1, 0));
}

// ---- the view

D2D1_RECT_F ShotEditor::Shown() const { return tool == kCrop ? D2D1_RECT_F{0, 0, (float)pic->w, (float)pic->h} : shot::Kept(now, *pic); } // cropping shows all of it, to crop from

View ShotEditor::FitView() const {
    const D2D1_RECT_F v = Shown(), room = {kSide * scale, kTopRoom * scale, (float)pxW - (lightOpen ? 2 * kPanelEdge + LightPanel::kWide : kSide) * scale, (float)pxH - kBottomRoom * scale};
    const float w = v.right - v.left, h = v.bottom - v.top, bp = now.backdrop && tool != kCrop ? BackPad(w, h) : 0; // the backdrop's room, picture pixels
    float z = (std::min)({(room.right - room.left) / (w + 2 * bp), (room.bottom - room.top) / (h + 2 * bp), kFitMax * (std::max)(1.0f, std::round(scale))});
    if (z > 1) z = std::floor(z); // a little larger than life would only be blurred
    View f;
    f.zoom = (std::max)(z, 0.001f);
    f.at = {(room.left + room.right) / 2 - (v.left + v.right) / 2 * f.zoom, (room.top + room.bottom) / 2 - (v.top + v.bottom) / 2 * f.zoom};
    f.Snap();
    return f;
}

void ShotEditor::Moved() {
    face[kRoom].dirty = true;
    if ((int)std::lround(goal.zoom * 100) != shownPct) face[kLow].dirty = true;
    if (opened) fine = SetTimer(hwnd, kFineTimer, kFineMs, nullptr) == 0; // no timer: sharp at once
}

void ShotEditor::GoTo(View v, bool ease) {
    v.Snap();
    if (v == goal && (easing || v == view)) return;
    wheelZoom = 0;
    from = view, goal = v;
    easing = ease && opened && !Calm();
    if (easing) easeAt = Seconds();
    else view = goal;
    Moved();
}

void ShotEditor::Halt() {
    easing = fitted = false;
    wheelZoom = 0;
    view.Snap();
    goal = view;
}

void ShotEditor::Step(double nowS) {
    if (fitted) GoTo(FitView(), true); // the crop, the backdrop or the window may have changed
    if (!easing) return;
    const float t = (float)((nowS - easeAt) / kZoomSecs);
    if (t >= 1) {
        easing = false;
        view = goal;
        return Moved();
    }
    const float e = 1 - (1 - t) * (1 - t) * (1 - t), z = from.zoom * std::pow(goal.zoom / from.zoom, e);
    const float span = goal.zoom - from.zoom, k = std::fabs(span) > 1e-5f * goal.zoom ? (z - from.zoom) / span : e; // in step with the zoom: what's under the mouse stays under it
    view = {z, {from.at.x + (goal.at.x - from.at.x) * k, from.at.y + (goal.at.y - from.at.y) * k}};
    Moved();
}

void ShotEditor::Wheel(float notches) {
    if (!OnStage()) return;
    const float least = (std::min)(kZoomMin, FitView().zoom), asks = (std::clamp)((wheelZoom > 0 ? wheelZoom : goal.zoom) * std::pow(kWheelZoom, notches), least, kZoomMax);
    const D2D1_POINT_2F p = view.ToPic(mousePx);
    View v;
    v.zoom = WholeZoom(asks);
    v.at = {mousePx.x - p.x * v.zoom, mousePx.y - p.y * v.zoom}; // the pixel under the mouse stays under it
    fitted = false;
    GoTo(v, true);
    wheelZoom = asks; // kept as asked: a touchpad's small steps still get away from a whole ratio
}

// ---- the mouse

bool ShotEditor::OnStage() const { return mouse.y > kToolBarTop + kToolBarH && mouse.y < H - kStyleBottom - kStyleH && !OverPanel(mouse); }

bool ShotEditor::InBar() const {
    return std::any_of(std::begin(bar), std::end(bar), [](const Bar& b) { return b.ui.Focused() != 0; });
}

bool ShotEditor::HandleShows(int handle, int count, const Mark& m) const {
    const D2D1_POINT_2F a = m.pts.front(), b = m.pts.back();
    const float room = kHandleRoom * scale / view.zoom;
    if (Straight(m.kind)) return handle < 2 || m.pts.size() > 2 || std::hypot(b.x - a.x, b.y - a.y) >= room; // two ends, then the bend
    if (count < kMostHandles || handle % 2 == 0) return true; // a corner
    return handle % 4 == 1 ? std::fabs(b.x - a.x) >= room : std::fabs(b.y - a.y) >= room; // the middle of the top or bottom, or of a side
}

int ShotEditor::HandleAt(D2D1_POINT_2F p) const {
    if (!Picked()) return -1;
    const Mark& m = *now.marks[(size_t)selected];
    D2D1_POINT_2F at[kMostHandles];
    const int n = Handles(m, at);
    int best = -1;
    float least = kHandleHit * scale / view.zoom;
    for (int i = 0; i < n; ++i) {
        const float d = std::hypot(p.x - at[i].x, p.y - at[i].y);
        if (d < least && HandleShows(i, n, m)) best = i, least = d;
    }
    return best;
}

void ShotEditor::Hold(D2D1_POINT_2F p, int handle) {
    moving = true, lifted = false, pull = handle, grabAt = p;
    draft = *now.marks[(size_t)selected];
    if (pull < 0) return;
    D2D1_POINT_2F at[kMostHandles] = {};
    Handles(draft, at);
    grabAt = {p.x - at[pull].x, p.y - at[pull].y};
}

bool ShotEditor::Grab(D2D1_POINT_2F p) {
    if (!easel) return false;
    Painter& k = easel->Marker();
    const float slack = kSlack * scale / view.zoom;
    const bool copy = GetKeyState(VK_MENU) < 0;
    const int handle = copy ? -1 : HandleAt(p);
    if (handle >= 0) {
        Hold(p, handle);
        return true;
    }
    const bool again = Picked() && k.Touches(*now.marks[(size_t)selected], p, slack); // the one that's picked comes before any over it
    const int hit = again ? selected : k.Hit(now.marks, p, slack, Placed(tool)); // words and steps can go on a cover
    face[kLow].dirty = true; // it's about what's picked
    if (hit >= 0 && (again || copy || tool == kSelect || Placed(tool))) {
        selected = hit;
        Hold(p, -1);
        doubling = copy;
        return true;
    }
    selected = -1;
    beneath = hit;
    return false;
}

void ShotEditor::Press() {
    const D2D1_POINT_2F p = view.ToPic(mousePx);
    leaving = false; // they went on working
    face[kRoom].dirty = true;
    beneath = -1;
    if (spaceDown) {
        Halt();
        panning = true;
        return;
    }
    if (typing) return EndText(true);
    if ((tool != kCrop && Grab(p)) || tool == kSelect) return;
    if (tool == kText) {
        draft = {kText, {p}, Ink(), WidthOf(kText, size), L""};
        typing = true;
        BlinkCaret();
    } else if (tool == kNumber) {
        now.marks.push_back(std::make_shared<const Mark>(Mark{kNumber, {p}, Ink(), WidthOf(kNumber, size), L""}));
        Commit();
    } else {
        draft = {tool, {p}, Ink(), WidthOf(tool, size), L""};
        if (!Freehand(tool)) draft.pts.push_back(p);
        penTime = (DWORD)GetMessageTime();
        drawing = true;
    }
}

void ShotEditor::Move(POINT to) {
    const D2D1_POINT_2F was = mousePx;
    mousePx = {(float)to.x, (float)to.y};
    mouse = {mousePx.x / scale, mousePx.y / scale};
    for (int i = 0; i < kBars; ++i) {
        bar[i].in.mouse = i == kPanel - kTop || !OverPanel(mouse) ? mouse : D2D1_POINT_2F{-1e6f, -1e6f};
        if (bar[i].ui.Captured() || bar[i].ui.HitAt(mouse) != bar[i].ui.Hovered()) face[kTop + i].dirty = true; // only when another tile is under it
    }
    if (panning || midDown) {
        if (mousePx.x == was.x && mousePx.y == was.y) return;
        view.at = {view.at.x + mousePx.x - was.x, view.at.y + mousePx.y - was.y};
        goal = view;
        Moved();
    } else if (drawing && Freehand(draft.kind)) {
        Trail(to);
    } else if (drawing || moving) {
        Drag(view.ToPic(mousePx));
    }
}

void ShotEditor::Trail(POINT to) {
    auto add = [&](POINT p) {
        const D2D1_POINT_2F q = view.ToPic({(float)p.x, (float)p.y});
        if (Extend(draft, {(std::clamp)(q.x, 0.0f, (float)pic->w), (std::clamp)(q.y, 0.0f, (float)pic->h)}, view.zoom)) face[kRoom].dirty = true;
    };
    POINT s = to;
    ClientToScreen(hwnd, &s);
    MOUSEMOVEPOINT here = {}, got[kTrailMax];
    here.x = s.x & 0xFFFF, here.y = s.y & 0xFFFF, here.time = (DWORD)GetMessageTime(); // cut to a word: how windows keeps a point left of the first screen
    const int n = GetMouseMovePointsEx(sizeof here, &here, got, kTrailMax, GMMP_USE_DISPLAY_POINTS); // newest first, this one leading; -1: it doesn't know this one
    int last = 0;
    while (last + 1 < n && (LONG)(got[last + 1].time - penTime) > 0) ++last;
    for (int i = last; i >= 1; --i) {
        POINT p = {(short)got[i].x, (short)got[i].y};
        ScreenToClient(hwnd, &p);
        add(p);
    }
    add(to);
    penTime = here.time;
}

void ShotEditor::Drag(D2D1_POINT_2F p) {
    face[kRoom].dirty = true;
    const bool shift = GetKeyState(VK_SHIFT) < 0;
    auto inside = [&](D2D1_POINT_2F q) { return D2D1_POINT_2F{(std::clamp)(q.x, 0.0f, (float)pic->w), (std::clamp)(q.y, 0.0f, (float)pic->h)}; };
    if (moving && Picked()) {
        const Mark& was = *now.marks[(size_t)selected];
        if (pull >= 0) {
            const D2D1_POINT_2F to = {p.x - grabAt.x, p.y - grabAt.y};
            D2D1_POINT_2F at[kMostHandles] = {};
            Handles(was, at);
            lifted = lifted || to.x != at[pull].x || to.y != at[pull].y;
            if (lifted) draft = Pulled(was, pull, inside(to), shift, kNoBend * scale / view.zoom);
            return;
        }
        const float dx = p.x - grabAt.x, dy = p.y - grabAt.y;
        lifted = lifted || dx != 0 || dy != 0;
        for (size_t i = 0; i < draft.pts.size() && i < was.pts.size(); ++i) draft.pts[i] = {was.pts[i].x + dx, was.pts[i].y + dy};
        return;
    }
    if (!drawing || Freehand(draft.kind) || draft.pts.size() < 2) return;
    const D2D1_POINT_2F q = inside(p);
    draft.pts[1] = shift ? Evened(draft.pts[0], q, draft.kind) : q; // straight lines snap to 45 degrees, boxes and ellipses go square
}

void ShotEditor::Drop() {
    if (moving) {
        if (lifted && Picked()) {
            if (doubling) now.marks.push_back(std::make_shared<const Mark>(std::move(draft))), selected = (int)now.marks.size() - 1;
            else now.marks[(size_t)selected] = std::make_shared<const Mark>(std::move(draft));
            Commit();
        }
    } else if (drawing) {
        D2D1_RECT_F b = draft.pts.size() >= 2 ? Box(draft.pts.front(), draft.pts.back()) : D2D1_RECT_F{};
        if (Freehand(draft.kind) && easel) b = easel->Marker().Bounds(draft);
        const bool went = (b.right - b.left) * view.zoom >= kMinShape || (b.bottom - b.top) * view.zoom >= kMinShape;
        const bool big = went || (Freehand(draft.kind) && beneath < 0); // a pen's dot is a mark too, but on another mark it's a click on that
        if (draft.kind == kCrop) { // inside the picture and on whole pixels: the saved file is exactly what's shown
            b = {std::floor((std::max)(b.left, 0.0f)), std::floor((std::max)(b.top, 0.0f)), std::ceil((std::min)(b.right, (float)pic->w)), std::ceil((std::min)(b.bottom, (float)pic->h))};
            if (big && b.right - b.left >= 2 && b.bottom - b.top >= 2) now.crop = b, Commit();
        } else if (big) {
            now.marks.push_back(std::make_shared<const Mark>(std::move(draft)));
            Commit();
        } else if (beneath >= 0 && beneath < (int)now.marks.size()) {
            selected = beneath;
            Touch();
        }
    }
    Cancel();
}

void ShotEditor::Cancel() {
    if (moving || drawing) draft = {}, face[kRoom].dirty = true;
    moving = lifted = drawing = doubling = false;
    pull = beneath = -1;
}

void ShotEditor::Up() {
    down = panning = false;
    for (int i = 0; i < kBars; ++i)
        if (bar[i].in.down) bar[i].in.down = false, bar[i].in.released = true, face[kTop + i].dirty = true;
    Drop();
}

// ---- the marks

void ShotEditor::Commit() {
    steps.Commit(now);
    leaveAsked = nudging = lightHand = false;
    Touch();
}

void ShotEditor::Settle() {
    if (nudging) Commit();
}

void ShotEditor::Undo() {
    if (typing) return EndText(false);
    if (lightHand && down) return; // a slider is in hand: that's no step yet, and it would take the one before
    Settle();
    Cancel();
    if (!steps.Undo(now)) return;
    selected = -1, lightHand = false;
    leaveAsked = false; // these aren't the marks they were asked about
    Touch();
}

void ShotEditor::Redo() {
    if (typing || (lightHand && down)) return;
    Settle();
    Cancel();
    if (!steps.Redo(now)) return;
    selected = -1, lightHand = false;
    leaveAsked = false;
    Touch();
}

void ShotEditor::Remove() {
    if (!Picked()) return;
    Cancel();
    now.marks.erase(now.marks.begin() + selected);
    selected = -1;
    Commit();
}

void ShotEditor::Double() {
    if (!Picked() || moving || drawing) return;
    const float by = (std::max)(std::round(kAside * scale / view.zoom), 1.0f);
    Mark m = *now.marks[(size_t)selected];
    for (D2D1_POINT_2F& p : m.pts) p.x += by, p.y += by;
    now.marks.push_back(std::make_shared<const Mark>(std::move(m)));
    selected = (int)now.marks.size() - 1;
    Commit();
}

void ShotEditor::Nudge(float dx, float dy) {
    if (!Picked() || moving || drawing) return;
    Mark m = *now.marks[(size_t)selected];
    for (D2D1_POINT_2F& p : m.pts) p.x += dx, p.y += dy;
    now.marks[(size_t)selected] = std::make_shared<const Mark>(std::move(m));
    nudging = true;
    face[kRoom].dirty = true;
}

void ShotEditor::Swap(Mark m) {
    now.marks[(size_t)selected] = std::make_shared<const Mark>(std::move(m));
    Commit();
}

float ShotEditor::WidthOf(int kind, int which) const {
    const D2D1_RECT_F k = shot::Kept(now, *pic);
    const float w = k.right - k.left, h = k.bottom - k.top, a = (std::min)(w, h), b = (std::min)((std::max)(w, h), a * kLongest);
    const float unit = scale * (std::clamp)(std::sqrt(a * b) / (kUsual * scale), kUnitMin, kUnitMax); // a small crop gets finer marks, a big screen's shot bolder ones
    const float* table = kind == kText ? kTextSizes : kind == kNumber ? kNumberR : kind == kBlur ? kBlurSigma : kind == kPixel ? kPixelBlock : kWidths;
    return table[which] * unit;
}

int ShotEditor::SizeOf(const Mark& m) const {
    int best = 0;
    for (int i = 1; i < kSizes; ++i)
        if (std::fabs(WidthOf(m.kind, i) - m.width) < std::fabs(WidthOf(m.kind, best) - m.width)) best = i;
    return best;
}

void ShotEditor::Choose(int which) {
    EndText(true);
    Settle();
    Cancel();
    if (which > kCrop && which != tool) sys::SaveNum(kToolVal, which); // the next screenshot starts with it
    tool = which, selected = -1;
    Touch();
}

void ShotEditor::Kind(int kind) {
    if (!Picked()) return Choose(kind);
    Mark m = *now.marks[(size_t)selected];
    if (m.kind == kind) return;
    if (!Inked(m.kind)) m.col = Ink(); // its own was never seen
    m.width = WidthOf(kind, SizeOf(m));
    m.kind = kind;
    if (tool != kSelect && tool != kind) tool = kind, sys::SaveNum(kToolVal, kind);
    Swap(std::move(m));
}

void ShotEditor::NextBackdrop() {
    now.backdrop = (now.backdrop + 1) % (kBackdropN + 1), fitted = true;
    Commit();
}

void ShotEditor::OpenLight(bool on) {
    if (on == lightOpen) return;
    if (lightHand) Commit(); // a drag cut short is a change too
    Settle();
    if (!on) {
        light.Finish(false), light.Drop();
        Surface& s = face[kPanel];
        if (s.visual && root && SUCCEEDED(root->RemoveVisual(s.visual.Get()))) dcomp->Commit();
        if (s.wait) CloseHandle(s.wait);
        s = Surface{}; // its memory goes back
        if (asked == kPanel) asked = -1;
        bar[kPanel - kTop] = Bar{};
        lightLosing = 0;
    }
    lightOpen = on;
    bar[kPanel - kTop].in.mouse = mouse;
    Touch(); // the picture makes room, or takes it back
}

void ShotEditor::Relight(int did) {
    if (light.Losing() != lightLosing) lightLosing = light.Losing(), face[kRoom].dirty = true;
    if (did == LightPanel::kNothing) return;
    face[kRoom].dirty = true;
    if (did == LightPanel::kSet || (did == LightPanel::kStepped && !ArrowDown())) return Commit(); // a screen reader's, or a key let go before this frame: nothing is left to end the run
    lightHand = did != LightPanel::kRest;
    if (did == LightPanel::kStepped) nudging = true; // a run of them is one undo step, as with a mark
}

void ShotEditor::AsItCame(bool on) {
    if (on == lightOff) return;
    lightOff = on;
    if (!grade::Plain(now.light)) face[kRoom].dirty = true;
}

bool ShotEditor::PanelKey(WPARAM key) {
    Ui& ui = bar[kPanel - kTop].ui;
    if (!lightOpen || !ui.SliderFocused()) return false;
    if (key == VK_LEFT || key == VK_DOWN) ui.StepFocus(-1);
    else if (key == VK_RIGHT || key == VK_UP) ui.StepFocus(1);
    else return false;
    face[kPanel].dirty = true;
    return true;
}

void ShotEditor::Colour(int which) {
    colour = which;
    const Color c = Ink();
    const int own = (int)std::lround(c.r * 255) << 16 | (int)std::lround(c.g * 255) << 8 | (int)std::lround(c.b * 255);
    sys::SaveNum(kColourVal, which < kColours ? which : kOwnColour | own);
    if (typing || moving) draft.col = c;
    Touch();
    if (!Picked() || !Inked(now.marks[(size_t)selected]->kind)) return;
    Mark m = *now.marks[(size_t)selected]; // a picked mark takes the colour too
    if (Same(m.col, c)) return; // no undo step that changes nothing
    m.col = c;
    Swap(std::move(m));
}

void ShotEditor::Size(int which) {
    size = which;
    sys::SaveNum(kSizeVal, which);
    if (typing) draft.width = WidthOf(kText, which);
    Touch();
    if (!Picked()) return;
    Mark m = *now.marks[(size_t)selected];
    const float to = WidthOf(m.kind, which);
    if (m.width == to) return;
    m.width = to;
    Swap(std::move(m));
}

void ShotEditor::PickColour(D2D1_POINT_2F p) {
    LONG x = (LONG)std::floor(p.x), y = (LONG)std::floor(p.y);
    if (x < 0 || y < 0 || (UINT)x >= pic->w || (UINT)y >= pic->h) return;
    if (!easel) return;
    picked = easel->ColourAt((UINT)x, (UINT)y); // as it's shown
    hasPicked = true;
    Colour(kColours);
    wchar_t hex[40];
    swprintf_s(hex, L"Picked #%02X%02X%02X", (int)std::lround(picked.r * 255), (int)std::lround(picked.g * 255), (int)std::lround(picked.b * 255));
    Say(hex);
}

void ShotEditor::EndText(bool keep) {
    if (!typing) return;
    typing = false;
    KillTimer(hwnd, kCaretTimer);
    if (keep && !draft.text.empty()) {
        now.marks.push_back(std::make_shared<const Mark>(std::move(draft)));
        Commit();
    }
    draft = {};
    face[kRoom].dirty = true;
}

void ShotEditor::BlinkCaret() {
    caretOn = true;
    UINT ms = GetCaretBlinkTime();
    if (ms && ms != INFINITE) SetTimer(hwnd, kCaretTimer, ms, nullptr); // nothing is drawn between two blinks
    face[kRoom].dirty = true;
}

void ShotEditor::Leave() {
    EndText(true); // half-typed words are work too
    Settle();
    if (job || pending) { // the file first: closing now would stop the whole app until it's written
        leaving = true;
        return;
    }
    if ((steps.Unsaved(now) || drawing || moving || lightHand) && !leaveAsked) {
        leaveAsked = true;
        return Say(L"Your changes aren't saved. Once more to leave without them");
    }
    why.clear(); // their doing, even if the graphics card had just failed
    done = true;
}

void ShotEditor::Say(const std::wstring& s, bool stay) {
    said = s;
    if (stay) KillTimer(hwnd, kSaidTimer);
    else SetTimer(hwnd, kSaidTimer, kSaidMs, nullptr); // one redraw takes it away
    face[kLow].dirty = true;
}

// ---- drawing

void ShotEditor::Frame(const Theme& t) {
    if (done) return;
    if (asked >= 0) face[asked].ready = true; // the caller waited for its turn
    asked = -1;
    if (ctx && FAILED(d3d->GetDeviceRemovedReason())) return Lost();
    if (!ctx && !MakeDev()) return Lost();
    if (lightOpen && !face[kPanel].swap && !MakePanel()) return Lost();
    if (!Same(t.bg, seenBg) || !Same(t.accent, seenAccent)) seenBg = t.bg, seenAccent = t.accent, Touch(); // never half in the old look
    const double nowS = Seconds();
    Step(nowS);
    canvas->NewFrame();
    const bool hear = access.Listening();
    for (Bar& b : bar) b.ui.Listen(hear), b.ui.Keyboard(keys);
    if (lightOpen && face[kPanel].dirty && Ready(face[kPanel]) && !DrawBar(kPanel, t, nowS)) return Lost(); // first: what a hand did there is in the picture in the same frame
    if (face[kRoom].dirty && Ready(face[kRoom]) && !DrawRoom(t)) return Lost(); // what a button asked for waits for the next good frame
    for (int i = kTop; i <= kLow; ++i)
        if (face[i].dirty && Ready(face[i]) && !DrawBar(i, t, nowS)) return Lost();
    misses = 0;
    opened = true;
    if (hear) Tell();
    if (pending) Settle();
    if (pending != kPendDone && (!pending || job)) return;
    Run(std::exchange(pending, (int)kPendNone)); // now the frame is finished
    if (!job && std::exchange(leaving, false)) Leave(); // what they waited for needed no worker
}

bool ShotEditor::DrawRoom(const Theme& t) {
    Surface& s = face[kRoom];
    s.dirty = easing; // whatever else changes from here on asks for another
    ctx->SetTarget(s.buf.Get());
    ctx->SetDpi(96, 96); // a dip is a screen pixel here
    ctx->BeginDraw();
    Scene e;
    e.now = &now, e.view = view, e.shown = Shown();
    e.backdrop = tool == kCrop ? 0 : now.backdrop;
    e.room = {0, std::lround((kToolBarTop + kToolBarH) * scale), (LONG)pxW, (LONG)pxH - std::lround((kStyleBottom + kStyleH) * scale)}; // it can pan up to the bars, never past them
    if ((drawing || typing || lifted) && draft.kind != kCrop) e.hand = &draft;
    if (lifted && !doubling) e.held = selected; // a copy goes on top of them all
    e.moving = !fine, e.scale = scale;
    if (!lightOff) e.light = &now.light;
    e.quick = lightHand, e.losing = lightLosing;
    e.bg = {t.bg.r, t.bg.g, t.bg.b, 1}, e.tint = t.accent.Alpha(0.03f);
    easel->Draw(e);
    ctx->PushAxisAlignedClip({0, (float)e.room.top, (float)e.room.right, (float)e.room.bottom}, D2D1_ANTIALIAS_MODE_ALIASED);
    ctx->SetTransform(view.Matrix());
    DrawOver(t);
    ctx->SetTransform(D2D1::Matrix3x2F::Identity());
    ctx->PopAxisAlignedClip();
    return SUCCEEDED(ctx->EndDraw()) && Present(s);
}

void ShotEditor::DrawOver(const Theme& t) { // in picture pixels
    Canvas& c = *canvas;
    const float px = scale / view.zoom; // one screen dip
    if (typing && caretOn && !draft.pts.empty()) { // the caret after the last letter
        const size_t nl = draft.text.find_last_of(L'\n');
        const std::wstring last = nl == std::wstring::npos ? draft.text : draft.text.substr(nl + 1);
        const float rows = (float)std::count(draft.text.begin(), draft.text.end(), L'\n');
        const float x = draft.pts[0].x + easel->Marker().TextWidth(last, draft.width) + 2, y = draft.pts[0].y + rows * draft.width * kTextLine;
        c.Line({x, y + draft.width * 0.15f}, {x, y + draft.width * 1.2f}, t.accentHi, (std::max)(1.5f, 2 * px));
    }
    if (drawing && !Inked(draft.kind) && draft.kind != kCrop && draft.pts.size() >= 2) c.Stroke(Box(draft.pts.front(), draft.pts.back()), 0, Color{1, 1, 1, 0.8f}, 1.5f * px);
    if (Picked()) DrawPick(t);
    if (tool != kCrop) return;
    const D2D1_RECT_F k = drawing && draft.pts.size() >= 2 ? Box(draft.pts.front(), draft.pts.back()) : shot::Kept(now, *pic); // the kept part bright, the rest dim, its edges marked
    const Color dim = {0, 0, 0, 0.55f};
    const float w = (float)pic->w, h = (float)pic->h;
    c.Fill({0, 0, w, k.top}, 0, dim), c.Fill({0, k.bottom, w, h}, 0, dim), c.Fill({0, k.top, k.left, k.bottom}, 0, dim), c.Fill({k.right, k.top, w, k.bottom}, 0, dim);
    c.Stroke(k, 0, Color{1, 1, 1, 0.9f}, 1.5f * px);
    for (int i = 1; i < 3; ++i) { // thirds, as a camera's guide has them
        const float gx = k.left + (k.right - k.left) * (float)i / 3, gy = k.top + (k.bottom - k.top) * (float)i / 3;
        c.Line({gx, k.top}, {gx, k.bottom}, Color{1, 1, 1, 0.3f}, px, false);
        c.Line({k.left, gy}, {k.right, gy}, Color{1, 1, 1, 0.3f}, px, false);
    }
}

void ShotEditor::DrawPick(const Theme& t) {
    Canvas& c = *canvas;
    const float px = scale / view.zoom;
    const Mark& m = moving ? draft : *now.marks[(size_t)selected];
    D2D1_POINT_2F at[kMostHandles] = {};
    const int n = Handles(m, at);
    if (!Straight(m.kind)) {
        float pad = 4 * px; // a box's frame runs through its handles, the others' a little way off
        if (n) pad = 0;
        else if (m.kind != kText) pad += m.width;
        const D2D1_RECT_F b = Inset(easel->Marker().Bounds(m), -pad, -pad);
        c.Stroke(b, 2 * px, Color{0, 0, 0, 0.5f}, 3 * px);
        c.Stroke(b, 2 * px, t.accentHi, 1.5f * px);
    }
    for (int i = 0; i < n; ++i) {
        if (!HandleShows(i, n, m)) continue;
        c.Dot(at[i], (kHandle + 1.5f) * px, Color{0, 0, 0, 0.35f});
        c.Dot(at[i], kHandle * px, Color{1, 1, 1, 1});
        c.Ring(at[i], kHandle * px, t.accent, 1.5f * px);
    }
}

bool ShotEditor::DrawBar(int which, const Theme& t, double nowS) {
    Surface& s = face[which];
    Bar& b = bar[which - kTop];
    const float dt = (float)(b.busy ? (std::min)(nowS - b.last, kMostStep) : kFirstStep); // the time it spent at rest isn't time it was moving
    b.last = nowS;
    s.dirty = false; // whatever changes while it's drawn asks for another
    ctx->SetTarget(s.buf.Get());
    ctx->SetDpi(96 * scale, 96 * scale);
    ctx->BeginDraw();
    ctx->Clear(D2D1::ColorF(0, 0, 0, 0));
    ctx->SetTransform(D2D1::Matrix3x2F::Translation(-(float)s.left / scale, -(float)s.top / scale)); // drawn and pressed in the window's own dips
    b.tipNow.clear();
    b.ui.Begin(*canvas, b.in, dt, nowS);
    if (which == kTop) {
        DrawTools(b, t);
    } else if (which == kPanel) {
        DrawPanel(b, t);
    } else {
        DrawStyle(b, t);
        DrawSaid(t);
    }
    if (which != kPanel) DrawTip(b, t, which == kTop); // over the rest; the panel has its own
    b.ui.DrawFocus(t.accentHi, t.onAccent);
    b.ui.End();
    ctx->SetTransform(D2D1::Matrix3x2F::Identity());
    const HRESULT hr = ctx->EndDraw();
    const bool edge = b.in.pressed || b.in.released; // a press may have changed what was drawn before it was heard
    b.in.pressed = b.in.released = false;
    b.busy = b.ui.Busy();
    s.dirty = s.dirty || edge || b.busy;
    return SUCCEEDED(hr) && Present(s);
}

// ---- the window

LRESULT CALLBACK ShotEditor::Proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
    auto* self = reinterpret_cast<ShotEditor*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (self && !self->hwnd) self->hwnd = h;
    return self ? self->Handle(msg, wp, lp) : DefWindowProcW(h, msg, wp, lp);
}

void ShotEditor::Letter(wchar_t c) {
    if (c == 8) {
        if (!draft.text.empty()) {
            const wchar_t last = draft.text.back();
            draft.text.pop_back();
            if (IS_LOW_SURROGATE(last) && !draft.text.empty() && IS_HIGH_SURROGATE(draft.text.back())) draft.text.pop_back(); // an emoji is two: half of one is a box
        }
    } else if (c == 13) {
        if (GetKeyState(VK_SHIFT) < 0) draft.text += L'\n';
        else EndText(true);
    } else if (c >= 32 && c != 127) {
        draft.text += c;
    }
    if (typing) BlinkCaret(); // lit while the words come
}

void ShotEditor::ControlKey(WPARAM key) {
    const bool shift = GetKeyState(VK_SHIFT) < 0;
    Settle();
    switch (key) {
    case 'Z':
        if (shift) Redo();
        else Undo();
        return;
    case 'Y': return Redo();
    case 'C': return Run(kPendCopy);
    case 'D': return Double();
    case 'S': return Run(shift ? kPendSaveAs : kPendSave);
    case '0':
        fitted = true, face[kRoom].dirty = true;
        return;
    case '1': { // real pixels, about the middle of what's on show
        const D2D1_POINT_2F mid = {(float)pxW / 2, (float)pxH / 2}, p = view.ToPic(mid);
        fitted = false;
        return GoTo({1, {mid.x - p.x, mid.y - p.y}}, true);
    }
    }
}

bool ShotEditor::BarKey(WPARAM key) {
    for (int i = 0; i < kBars; ++i) {
        Ui& ui = bar[i].ui;
        if (!ui.Focused()) continue;
        if (key == VK_ESCAPE) ui.Unfocus();
        else if (key == VK_RETURN || key == VK_SPACE) ui.FireFocus(), ui.KeyHold(true);
        else return false;
        face[kTop + i].dirty = true;
        return true;
    }
    return false;
}

void ShotEditor::Tab(int dir) {
    struct Stop {
        int where; // the bar it's in, or -1 for a mark
        uint32_t id; // the control, or the mark's place
    };
    std::vector<Stop> stops;
    auto controls = [&](int i) {
        for (const Ui::Item& it : bar[i].ui.Items())
            if (it.stop) stops.push_back({i, it.id});
    };
    controls(0);
    for (int i = 0; i < (int)now.marks.size() && tool != kCrop; ++i) stops.push_back({-1, (uint32_t)i});
    controls(kPanel - kTop);
    controls(1);
    const int n = (int)stops.size();
    if (!n || moving || drawing) return;
    const bool inBar = InBar();
    int at = -1;
    for (int i = 0; i < n; ++i) {
        const Stop& k = stops[(size_t)i];
        const bool here = k.where >= 0 ? bar[k.where].ui.Focused() == k.id : (!inBar && (int)k.id == selected);
        if (here) at = i;
    }
    at = at < 0 ? (dir > 0 ? 0 : n - 1) : (at + dir + n) % n; // from the ends, and round again
    Settle();
    for (Bar& b : bar) b.ui.Unfocus();
    const Stop& to = stops[(size_t)at];
    if (to.where >= 0) bar[to.where].ui.FocusOn(to.id); // what's picked stays picked: the bars are where it's changed
    else selected = (int)to.id;
    Touch();
}

void ShotEditor::Heed(WPARAM wp, LPARAM lp) {
    uint32_t id = 0;
    float value = 0;
    const int act = access.Request(wp, lp, id, value);
    Touch(); // a frame, so there's news of it
    if (act != Access::kFire && act != Access::kFocus && act != Access::kSet) return;
    for (int i = 0; act != Access::kSet && i < (int)now.marks.size(); ++i) {
        if (MarkId(i) != id) continue;
        if (typing || moving || drawing) return;
        Settle();
        for (Bar& b : bar) b.ui.Unfocus();
        selected = i;
        return;
    }
    for (Bar& b : bar) {
        const auto& items = b.ui.Items();
        if (std::none_of(items.begin(), items.end(), [&](const Ui::Item& it) { return it.id == id; })) continue;
        if (act == Access::kFire) {
            b.ui.Fire(id);
        } else if (act == Access::kSet) {
            b.ui.SetValue(id, value);
        } else {
            for (Bar& o : bar) o.ui.Unfocus();
            b.ui.FocusOn(id);
        }
        return;
    }
}

void ShotEditor::Tell() {
    POINT o{};
    ClientToScreen(hwnd, &o);
    auto onScreen = [&](const D2D1_RECT_F& r, float by) { return RECT{o.x + std::lround(r.left * by), o.y + std::lround(r.top * by), o.x + std::lround(r.right * by), o.y + std::lround(r.bottom * by)}; };
    std::vector<Access::Item> items;
    uint32_t focus = 0;
    auto controls = [&](const Ui& ui) { // their places are the window's dips already
        for (const Ui::Item& it : ui.Items()) {
            if (!it.stop) continue;
            Access::Item a;
            a.id = it.id, a.role = it.role == Ui::Role::Toggle ? Access::kToggle : it.role == Ui::Role::Slider ? Access::kSlider : Access::kButton;
            a.name = it.name, a.value = it.valueText, a.on = it.on, a.num = it.value, a.px = onScreen(it.r, scale);
            if (ui.Focused() == it.id) focus = it.id;
            items.push_back(std::move(a));
        }
    };
    const bool inBar = InBar();
    controls(bar[0].ui);
    for (int i = 0; i < (int)now.marks.size() && tool != kCrop; ++i) {
        const Mark& m = *now.marks[(size_t)i];
        const D2D1_RECT_F b = easel->Marker().Bounds(m);
        const D2D1_RECT_F r = {b.left * view.zoom + view.at.x, b.top * view.zoom + view.at.y, b.right * view.zoom + view.at.x, b.bottom * view.zoom + view.at.y};
        Access::Item a;
        a.id = MarkId(i), a.role = Access::kToggle, a.on = selected == i;
        a.name = kMarkNames[m.kind];
        if (m.kind == kText) a.name += L": " + m.text;
        else if (m.kind == kNumber) a.name += L" " + std::to_wstring(NumberAt(now.marks, i));
        a.px = onScreen(r, 1);
        a.away = r.right <= 0 || r.bottom <= 0 || r.left >= (float)pxW || r.top >= (float)pxH;
        if (a.on && !inBar) focus = a.id;
        items.push_back(std::move(a));
    }
    if (lightOpen) controls(bar[kPanel - kTop].ui);
    controls(bar[1].ui);
    if (!said.empty()) {
        Access::Item a;
        a.id = Ui::Id("se.said"), a.name = said;
        items.push_back(std::move(a));
    }
    access.Publish(std::move(items), focus);
}

void ShotEditor::Key(WPARAM key) {
    if (typing) {
        if (key == VK_ESCAPE) EndText(false);
        else if ((key == 'S' || key == 'C') && GetKeyState(VK_CONTROL) < 0 && GetKeyState(VK_MENU) >= 0) ControlKey(key); // with the words so far. alt too is altgr: a letter
        return; // the letters come as characters
    }
    if (light.Typing() && GetKeyState(VK_CONTROL) >= 0) { // and a number's
        light.Key(key);
        face[kPanel].dirty = true;
        return;
    }
    if (GetKeyState(VK_CONTROL) < 0) return ControlKey(key);
    const bool shift = GetKeyState(VK_SHIFT) < 0;
    if (keys && key == VK_TAB) return Tab(shift ? -1 : 1);
    if (BarKey(key) || PanelKey(key)) return;
    if (key == VK_OEM_5 || MapVirtualKeyW((UINT)key, MAPVK_VK_TO_CHAR) == (UINT)kAsItCame) return AsItCame(true); // wherever this keyboard has it, or where most do
    const float by = shift ? kNudgeBig : 1;
    switch (key) {
    case VK_LEFT: return Nudge(-by, 0);
    case VK_RIGHT: return Nudge(by, 0);
    case VK_UP: return Nudge(0, -by);
    case VK_DOWN: return Nudge(0, by);
    case VK_SPACE: spaceDown = true; return;
    case VK_SHIFT:
        if ((drawing && !Freehand(draft.kind)) || pull >= 0) Drag(view.ToPic(mousePx)); // it straightens without another move
        return;
    case VK_DELETE:
    case VK_BACK: return Remove();
    case VK_RETURN:
        if (tool == kCrop) return Choose(kSelect);
        if (keys && Picked() && !bar[1].ui.Items().empty()) bar[1].ui.FocusOn(bar[1].ui.Items().front().id), Touch(); // on to what can be changed about it
        return;
    case 'I': return PickColour(view.ToPic(mousePx)); // the colour under the mouse becomes the ink
    case 'G': return NextBackdrop(); // the next backdrop, or none
    case kLightKey: return OpenLight(!lightOpen);
    case VK_ESCAPE:
        if (drawing || moving) Cancel();
        else if (selected >= 0) Settle(), selected = -1, Touch();
        else if (tool == kCrop) Choose(kSelect);
        else if (lightOpen) OpenLight(false);
        else Leave();
        return;
    }
    for (int i = 0; i < kTools; ++i)
        if ((WPARAM)kToolKeys[i] == key) return Choose(i);
}

void ShotEditor::Tick(WPARAM timer) {
    if (timer == kCaretTimer) {
        caretOn = typing && !caretOn;
        face[kRoom].dirty = true;
        return;
    }
    KillTimer(hwnd, timer); // the rest ring once
    if (timer == kSaidTimer) {
        said.clear();
        face[kLow].dirty = true;
    } else if (timer == kRetryTimer) {
        resting = false;
    } else if (timer == kFineTimer) {
        if (easing) SetTimer(hwnd, kFineTimer, kFineMs, nullptr); // a slow frame: not there yet
        else fine = true, face[kRoom].dirty = true;
    }
}

LPCWSTR ShotEditor::Cursor() {
    POINT p{};
    GetCursorPos(&p); // asked for before the move itself is heard of
    ScreenToClient(hwnd, &p);
    const D2D1_POINT_2F m = {(float)p.x / scale, (float)p.y / scale};
    if (panning || spaceDown || midDown) return IDC_SIZEALL;
    if (OverPanel(m)) return bar[kPanel - kTop].ui.HitAt(m) ? IDC_HAND : IDC_ARROW;
    if (bar[0].ui.HitAt(m) || bar[1].ui.HitAt(m)) return IDC_HAND;
    if (!OnStage()) return IDC_ARROW;
    if (easel && !drawing && !typing && tool != kCrop) {
        const D2D1_POINT_2F at = view.ToPic({(float)p.x, (float)p.y});
        const int handle = pull >= 0 ? pull : HandleAt(at);
        if (handle >= 0 && Picked()) {
            if (Straight(now.marks[(size_t)selected]->kind)) return IDC_CROSS;
            const LPCWSTR ways[] = {IDC_SIZENWSE, IDC_SIZENS, IDC_SIZENESW, IDC_SIZEWE}; // a box's handles, and the same again for the other half
            return ways[handle % 4];
        }
        const float slack = kSlack * scale / view.zoom;
        if (moving || (Picked() && easel->Marker().Touches(*now.marks[(size_t)selected], at, slack)) || (tool == kSelect && easel->Marker().Hit(now.marks, at, slack) >= 0)) return IDC_SIZEALL;
    }
    if (tool == kSelect) return IDC_ARROW;
    return tool == kText ? IDC_IBEAM : IDC_CROSS;
}

LRESULT ShotEditor::Handle(UINT msg, WPARAM wp, LPARAM lp) {
    const POINT at = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}; // for the mouse messages that carry one
    switch (msg) {
    case WM_MOUSEMOVE: Move(at); return 0;
    case WM_MOUSEWHEEL: Wheel(GET_WHEEL_DELTA_WPARAM(wp) / (float)WHEEL_DELTA); return 0;
    case WM_LBUTTONDOWN:
        Move(at);
        SetCapture(hwnd);
        down = true;
        Settle();
        if (light.Typing() && !OverPanel(mouse)) light.Finish(true), face[kPanel].dirty = true;
        for (int i = 0; i < kBars; ++i)
            if (bar[i].ui.Focused()) bar[i].ui.Unfocus(), face[kTop + i].dirty = true; // the mouse has it now
        if (OnStage()) {
            if (!midDown) Press();
        } else {
            const int i = BarAt();
            bar[i].in.pressPos = mouse;
            bar[i].in.pressed = bar[i].in.down = true;
            face[kTop + i].dirty = true;
        }
        return 0;
    case WM_LBUTTONUP:
        Move(at);
        Up();
        if (!midDown) ReleaseCapture();
        return 0;
    case WM_MBUTTONDOWN:
        if (down) return 0; // a drag goes on as it was
        Move(at);
        if (!OnStage()) return 0;
        SetCapture(hwnd);
        Halt();
        midDown = true;
        return 0;
    case WM_MBUTTONUP:
        if (!midDown) return 0;
        midDown = false;
        if (!down) ReleaseCapture();
        return 0;
    case WM_CAPTURECHANGED: // the mouse taken away mid-drag counts as letting go: nothing is left half-drawn
        if (reinterpret_cast<HWND>(lp) == hwnd) return 0; // the other button took it: still ours
        if (down) Up();
        midDown = false;
        return 0;
    case WM_KILLFOCUS: // the key or button let go over another window is never heard of here
        spaceDown = panning = false;
        AsItCame(false);
        Settle();
        if (light.Typing()) light.Finish(true), face[kPanel].dirty = true;
        for (Bar& b : bar) b.ui.KeyHold(false);
        if (drawing) Cancel();
        if (GetCapture() == hwnd) ReleaseCapture(); // a mark being moved is dropped where it is
        KillTimer(hwnd, kCaretTimer);
        caretOn = false;
        face[kRoom].dirty = true;
        return 0;
    case WM_SETFOCUS:
        if (typing) BlinkCaret();
        return 0;
    case WM_DISPLAYCHANGE:
    case WM_DPICHANGED: Refit(); return 0;
    case WM_TIMER: Tick(wp); return 0;
    case WM_SETCURSOR:
        if (LOWORD(lp) != HTCLIENT) break;
        SetCursor(LoadCursorW(nullptr, Cursor()));
        return TRUE;
    case WM_CHAR:
        if (typing) Letter((wchar_t)wp);
        else if (light.Typing()) light.Char((wchar_t)wp), face[kPanel].dirty = true;
        return 0;
    case WM_SYSKEYUP: // with alt held: let go all the same
        if (wp == VK_MENU) { // alt held for a copy is no way into a menu
            face[kPanel].dirty = true; // it showed what's lost
            return 0;
        }
        [[fallthrough]];
    case WM_KEYUP:
        if (wp == VK_SPACE) spaceDown = false;
        if (lightOff && (wp == VK_OEM_5 || MapVirtualKeyW((UINT)wp, MAPVK_VK_TO_CHAR) == (UINT)kAsItCame)) AsItCame(false);
        if (wp == VK_SHIFT && ((drawing && !Freehand(draft.kind)) || pull >= 0)) Drag(view.ToPic(mousePx));
        if (wp == VK_LEFT || wp == VK_RIGHT || wp == VK_UP || wp == VK_DOWN) Settle(); // however long it was held, one step back undoes it
        if (wp == VK_RETURN || wp == VK_SPACE)
            for (int i = 0; i < kBars; ++i)
                if (bar[i].ui.Focused()) bar[i].ui.KeyHold(false), face[kTop + i].dirty = true;
        return 0;
    case WM_SYSKEYDOWN:
        if (wp == VK_F4) break; // windows turns it into a close
        if (wp == VK_MENU) face[kPanel].dirty = true; // on a slider it shows what's lost
        Key(wp);
        return 0;
    case WM_KEYDOWN:
        if (wp == kLightKey && (HIWORD(lp) & KF_REPEAT)) return 0; // held down it would open and close over and over
        Key(wp);
        return 0;
    case kMsgJob: JobDone(); return 0;
    case Access::kMsg: Heed(wp, lp); return 0;
    case WM_GETOBJECT: {
        LRESULT out = 0;
        if (access.OnGetObject(wp, lp, out)) return out;
        break;
    }
    case WM_RENDERFORMAT: // an app asks for the bitmap promised with the png
        if (png) sys::grab::Render((UINT)wp, *png);
        return 0;
    case WM_RENDERALLFORMATS: // this window is going: what was promised is made now, or nothing could be pasted after
        if (png && OpenClipboard(hwnd)) {
            if (GetClipboardOwner() == hwnd) sys::grab::Render(CF_DIBV5, *png);
            CloseClipboard();
        }
        return 0;
    case WM_DESTROYCLIPBOARD: // something else was copied
        png.reset();
        return 0;
    case WM_CLOSE: Leave(); return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
