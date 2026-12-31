// Floating lyrics: its window, its corner, its two forms and what they show.
#include "lyricfloat.h"

#include <d2d1_1helper.h>
#include <dwmapi.h>
#include <shellscalingapi.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>

#include "glyphs.h"
#include "sys.h"

#pragma comment(lib, "shcore.lib")

namespace {

constexpr wchar_t kClass[] = L"AstraeusLyricFloat";
constexpr float kCardW = 360, kCardH = 164, kCardR = 22; // the card, in dips
constexpr float kRound = 56; // folded: a round cover
constexpr float kEdge = 18; // from the work area's edges
constexpr float kPadX = 16; // the words' column, in from the card's sides
constexpr float kTitleY = 19; // the title bar's middle, from the card's top
constexpr float kLyrTop = 38, kLyrBottom = 12, kLyrType = 17; // the words' column and their size
constexpr int kFloatScaleMax = 115; // the fullscreen player's lyric size, as far as a card that never grows can follow it
constexpr float kMinW = 280, kMaxW = 720, kMinH = 120, kMaxH = 480; // how far it stretches; the model clamps the saved size the same way
constexpr float kGrip = 7; // the free edges' grab band, inside the card
constexpr float kTypeGrowMax = 1.8f; // the words grow with the card, up to this
constexpr float kLight = 12, kLightGap = 8, kLightInset = 13; // the window lights, a mac window's: close, fold, fullscreen
constexpr int kLights = 3;
constexpr float kLightsW = kLight * kLights + kLightGap * (kLights - 1);
constexpr float kLockSize = 11, kLockHit = 24, kLockRest = 0.45f; // the padlock at the bar's other end; kept faint while it's locked
const Color kLightFill[kLights] = {Color::Rgb(0xFF5F57), Color::Rgb(0xFEBC2E), Color::Rgb(0x28C840)};
const Color kLightRim[kLights] = {Color::Rgb(0xE2463F), Color::Rgb(0xE1A116), Color::Rgb(0x1AAB29)};
const Color kLightInk[kLights] = {Color::Rgb(0x4D0000, 0.8f), Color::Rgb(0x995700, 0.8f), Color::Rgb(0x006500, 0.8f)};

ID2D1Geometry* FullMark() { // the green light's two corner triangles, around 0,0: device independent, made once
    static ComPtr<ID2D1PathGeometry> geo = [] {
        ComPtr<ID2D1PathGeometry> g;
        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(gfx::D2D()->CreatePathGeometry(&g)) || FAILED(g->Open(&sink))) return ComPtr<ID2D1PathGeometry>{};
        const D2D1_POINT_2F tris[2][3] = {{{-3.3f, -3.3f}, {1.3f, -3.3f}, {-3.3f, 1.3f}}, {{3.3f, 3.3f}, {-1.3f, 3.3f}, {3.3f, -1.3f}}};
        for (const auto& t : tris) {
            sink->BeginFigure(t[0], D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLines(t + 1, 2);
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        }
        sink->Close();
        return g;
    }();
    return geo.Get();
}
constexpr float kBarInset = 22, kBarH = 2; // the progress line along the card's bottom
constexpr float kRingW = 2.5f; // the round cover's progress
constexpr float kAppearGrow = 0.06f; // it comes up from this much smaller, inside its own window
constexpr int kDragPx = 5; // a press that moves this far is a drag, not a click
constexpr float kGlide = 14; // the corner glide, per second
constexpr float kSingFps = 30; // while only the words light
constexpr UINT_PTR kLineTimer = 1, kHandTimer = 2, kWordTimer = 3;
constexpr UINT kHandMs = 200; // locked: how often it looks for a resting hand, a cursor read and nothing more
constexpr ULONGLONG kRestMs = 600; // a hand resting this long on a locked card gets its buttons
constexpr double kLineSoon = 1.2; // a line or word due sooner than this is waited for on its own timer
constexpr UINT kLineLateMs = 20;
constexpr double kAskAfter = 1.5, kAskAgain = 16, kPollEvery = 0.25, kWaitFor = 12; // as the media page asks for a song's lines, and how long it waits for them
constexpr double kFoldAfter = 8; // paused this long: down to the round cover until it plays again
constexpr float kPausedDim = 0.6f;
constexpr float kButtonsLinger = 1.4f; // the buttons' fade, per second: they stay a moment after the hand leaves
constexpr UINT kCoverPx = 128;
constexpr float kCoverSigma = 9;
constexpr UINT64 kTexMem = 8ull << 20;
constexpr int kNoSpot = -1; // nothing saved yet: the main screen's bottom right
constexpr float kAnchor = 0.2f, kShrink = 0.12f, kLineGap = 0.5f, kHaze = 0.85f; // the column: the sung line near the top, the next one under it

double Seconds() {
    static LARGE_INTEGER freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }();
    LARGE_INTEGER n;
    QueryPerformanceCounter(&n);
    return (double)n.QuadPart / freq.QuadPart;
}

float Lerp(float a, float b, float k) { return a + (b - a) * k; }

float Ease(float k) { // smoothstep: one form's content gives way to the other's without a hard edge
    k = (std::clamp)(k, 0.0f, 1.0f);
    return k * k * (3 - 2 * k);
}

LyricView::Look ColumnLook() {
    LyricView::Look l;
    l.anchor = kAnchor, l.shrink = kShrink, l.gap = kLineGap, l.haze = kHaze, l.align = 0;
    return l;
}

bool Overlap(HWND w, const RECT& me) {
    RECT r{}, both{};
    return GetWindowRect(w, &r) && IntersectRect(&both, &r, &me);
}

}

LyricFloat::LyricFloat(Model& m) : model(m) {
    open.stiff = 260, open.damp = 0.78f;
    appear.stiff = 220, appear.damp = 0.9f;
    view.Style(ColumnLook());
}

LyricFloat::~LyricFloat() {
    FreeDev();
    access.Detach();
    if (hwnd) DestroyWindow(hwnd);
}

bool LyricFloat::Create() {
    static bool registered = [] {
        WNDCLASSEXW wc = {sizeof(wc)};
        wc.lpfnWndProc = Proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = kClass;
        return RegisterClassExW(&wc) != 0;
    }();
    if (!registered) return false;
    CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_NOREDIRECTIONBITMAP, kClass, L"Astraeus lyrics", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr,
                    GetModuleHandleW(nullptr), this); // Proc keeps the handle
    if (!hwnd) return false;
    BOOL off = TRUE;
    DwmSetWindowAttribute(hwnd, DWMWA_TRANSITIONS_FORCEDISABLED, &off, sizeof(off));
    access.Attach(hwnd, L"Astraeus floating lyrics");
    return true;
}

LRESULT CALLBACK LyricFloat::Proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
    auto* self = reinterpret_cast<LyricFloat*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (self && !self->hwnd) self->hwnd = h;
    return self ? self->Handle(msg, wp, lp) : DefWindowProcW(h, msg, wp, lp);
}

LRESULT LyricFloat::Handle(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_TIMER:
        if (wp == kHandTimer) {
            LookForHand();
            return 0;
        }
        if (wp != kLineTimer && wp != kWordTimer) break;
        KillTimer(hwnd, wp);
        if (wp == kLineTimer) lineTimer = 0;
        Poke(); // a new line or word lands between the frames
        return 0;
    case WM_GETOBJECT: {
        LRESULT out = 0;
        if (access.OnGetObject(wp, lp, out)) return out;
        break;
    }
    case Access::kMsg:
        access.Apply(ui, wp, lp);
        Poke();
        return 0;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE; // never the keyboard's: whatever is being typed in keeps it
    case WM_SETCURSOR:
        SetCursor(LoadCursorW(nullptr, cursor));
        return TRUE;
    case WM_MOUSEWHEEL:
        input.wheel += GET_WHEEL_DELTA_WPARAM(wp) / (float)WHEEL_DELTA; // the column scrolls back through the song, then eases home
        Poke();
        return 0;
    case WM_MOUSEMOVE: {
        input.mouse = {GET_X_LPARAM(lp) / scale, GET_Y_LPARAM(lp) / scale};
        if (!tracking) {
            TRACKMOUSEEVENT tm = {sizeof(tm), TME_LEAVE, hwnd, 0};
            tracking = TrackMouseEvent(&tm) != FALSE;
        }
        hot = true;
        if (resizing) {
            POINT p;
            GetCursorPos(&p);
            float dx = (p.x - sizeFrom.x) / scale, dy = (p.y - sizeFrom.y) / scale;
            float maxW = (std::min)(kMaxW, (work.right - work.left) / scale - 2 * kEdge), maxH = (std::min)(kMaxH, (work.bottom - work.top) / scale - 2 * kEdge);
            if (resizing & 1) cardW = (std::clamp)(sizeAt.width + ((corner & 1) ? -dx : dx), kMinW, (std::max)(kMinW, maxW)); // the free side follows the hand; the corner it sits in stays put
            if (resizing & 2) cardH = (std::clamp)(sizeAt.height + ((corner & 2) ? -dy : dy), kMinH, (std::max)(kMinH, maxH));
            FitWindow();
            Poke();
            return 0;
        }
        gripHover = grabbed ? 0 : GripAt(input.mouse);
        if (grabbed && !locked) {
            POINT p;
            GetCursorPos(&p);
            if (!dragging && (std::abs(p.x - grabFrom.x) > kDragPx || std::abs(p.y - grabFrom.y) > kDragPx)) dragging = true, gliding = false, cursor = IDC_SIZEALL, Poke(); // the buttons fade; the drag itself needs no frames
            if (dragging) {
                at = {grabAt.x + p.x - grabFrom.x, grabAt.y + p.y - grabFrom.y};
                SetWindowPos(hwnd, nullptr, at.x, at.y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE); // follows the hand at once, frame or no frame
                return 0;
            }
        }
        Poke();
        return 0;
    }
    case WM_MOUSELEAVE:
        tracking = hot = false;
        input.mouse = {-1e6f, -1e6f};
        Poke();
        return 0;
    case WM_LBUTTONDOWN:
        SetCapture(hwnd);
        if (int g = GripAt({GET_X_LPARAM(lp) / scale, GET_Y_LPARAM(lp) / scale})) { // a free edge: it stretches, nothing under it is pressed
            resizing = g;
            GetCursorPos(&sizeFrom);
            sizeAt = {cardW, cardH};
            return 0;
        }
        grabbed = true, dragging = false;
        GetCursorPos(&grabFrom);
        grabAt = at;
        input.mouse = input.pressPos = {GET_X_LPARAM(lp) / scale, GET_Y_LPARAM(lp) / scale};
        input.pressed = input.down = true;
        Poke();
        return 0;
    case WM_LBUTTONUP: {
        if (resizing) {
            resizing = 0;
            if (GetCapture() == hwnd) ReleaseCapture();
            SaveSize();
            Poke();
            return 0;
        }
        bool dragged = dragging;
        grabbed = dragging = false; // first: losing the capture below must not land it twice
        if (GetCapture() == hwnd) ReleaseCapture();
        cursor = IDC_ARROW;
        input.down = false;
        if (dragged) {
            input.pressPos = {-1e6f, -1e6f}; // a drag is never a click on what it started on
            Land();
        } else {
            input.mouse = {GET_X_LPARAM(lp) / scale, GET_Y_LPARAM(lp) / scale};
            input.released = true;
        }
        Poke();
        return 0;
    }
    case WM_CAPTURECHANGED:
        if (resizing) resizing = 0, SaveSize(); // taken away mid stretch: it keeps the size it got to
        if (dragging) dragging = false, Land(); // taken away mid drag: it still goes to a corner
        grabbed = false;
        input.down = false, cursor = IDC_ARROW; // alt tab or a prompt took the press: nothing stays held
        Poke();
        return 0;
    case WM_RBUTTONUP: // a right click folds it away, or back out
        if (locked && !peek) return 0;
        folded = false;
        open.target = open.target > 50 ? 0.0f : 100.0f;
        if (open.target > 50 && pausedAt >= 0) pausedAt = HUGE_VAL; // opened by hand while paused: it stays open until the song plays again
        model.SetPref(model.lyricFloatMin, L"LyricFloatMin", open.target > 50 ? 0 : 1);
        FitWindow();
        Poke();
        return 0;
    case WM_DPICHANGED:
    case WM_DISPLAYCHANGE:
        if (wantUp) Place(), FitWindow(), Poke();
        return 0;
    case WM_SETTINGCHANGE:
        if (wp == SPI_SETWORKAREA && wantUp) Place(), FitWindow(), Poke();
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void LyricFloat::SetThrough(bool on) {
    constexpr LONG_PTR kThrough = WS_EX_LAYERED | WS_EX_TRANSPARENT; // a top-level window lets the mouse through only with both
    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    LONG_PTR want = on ? (ex | kThrough) : (ex & ~kThrough);
    if (want == ex) return;
    SetWindowLongPtrW(hwnd, GWL_EXSTYLE, want);
    if (on) SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA); // a layered window shows nothing until it's told how
}

void LyricFloat::SetLock(bool on) {
    locked = on, peek = false, restSince = 0;
    SetThrough(on);
    if (on && wantUp) SetTimer(hwnd, kHandTimer, kHandMs, nullptr);
    else KillTimer(hwnd, kHandTimer);
    if (on) hot = false, input.mouse = {-1e6f, -1e6f};
    Poke();
}

void LyricFloat::LookForHand() { // locked, the window sees no mouse at all: the cursor is read instead, a few times a second
    if (!locked || !wantUp) return;
    POINT p;
    RECT wr{};
    GetCursorPos(&p);
    GetWindowRect(hwnd, &wr);
    bool on = PtInRect(&wr, p) != FALSE;
    if (peek) {
        if (!on) peek = false, hot = false, input.mouse = {-1e6f, -1e6f}, SetThrough(true), Poke(); // the hand left: clicks go through again
        return;
    }
    ULONGLONG now = GetTickCount64();
    if (!on) {
        restSince = 0;
        return;
    }
    if (!restSince) restSince = now;
    if (now - restSince < kRestMs) return;
    peek = true; // it rested here: the buttons take clicks now
    SetThrough(false);
    POINT c = p;
    ScreenToClient(hwnd, &c);
    input.mouse = {c.x / scale, c.y / scale}, hot = true; // a still hand gets its buttons now, not on its next move
    if (!tracking) {
        TRACKMOUSEEVENT tm = {sizeof(tm), TME_LEAVE, hwnd, 0};
        tracking = TrackMouseEvent(&tm) != FALSE;
    }
    Poke();
}

void LyricFloat::Place() {
    POINT spot = {model.lyricFloatX, model.lyricFloatY};
    screen = model.lyricFloatX == kNoSpot && model.lyricFloatY == kNoSpot ? MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY) : MonitorFromPoint(spot, MONITOR_DEFAULTTOPRIMARY); // its screen gone: the main one
    MONITORINFOEXW mi = {};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(screen, &mi);
    work = mi.rcWork;
    UINT dx = 96, dy = 96;
    scale = SUCCEEDED(GetDpiForMonitor(screen, MDT_EFFECTIVE_DPI, &dx, &dy)) ? dx / 96.0f : 1.0f;
    DEVMODEW dm = {};
    dm.dmSize = sizeof(dm);
    float hz = EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1 ? (float)dm.dmDisplayFrequency : 60.0f;
    singSync = (UINT)(std::clamp)((int)std::lround(hz / kSingFps), 1, 4); // about 30 a second at any refresh rate; dxgi takes at most 4
    corner = (std::clamp)(model.lyricFloatCorner, 0, 3);
    if (!resizing) cardW = (std::clamp)((float)model.lyricFloatW, kMinW, kMaxW), cardH = (std::clamp)((float)model.lyricFloatH, kMinH, kMaxH);
}

D2D1_SIZE_F LyricFloat::Form(float k) const {
    return {Lerp(kRound, cardW, k), Lerp(kRound, cardH, k)};
}

int LyricFloat::GripAt(D2D1_POINT_2F m) const {
    if (locked || open.target < 50 || std::fabs(open.value - open.target) > 0.5f || m.x < 0 || m.y < 0 || m.x > drawn.width || m.y > drawn.height) return 0;
    bool side = (corner & 1) ? m.x < kGrip : m.x > drawn.width - kGrip; // only the edges facing the screen's middle: the others are against its corner
    bool end = (corner & 2) ? m.y < kGrip : m.y > drawn.height - kGrip;
    return (side ? 1 : 0) | (end ? 2 : 0);
}

void LyricFloat::SaveSize() {
    model.SetPref(model.lyricFloatW, L"LyricFloatW", (int)std::lround(cardW));
    model.SetPref(model.lyricFloatH, L"LyricFloatH", (int)std::lround(cardH));
}

POINT LyricFloat::CornerAt(int c, D2D1_SIZE_F size) const {
    LONG w = (LONG)std::ceil(size.width * scale), h = (LONG)std::ceil(size.height * scale), e = (LONG)std::lround(kEdge * scale);
    return {(c & 1) ? work.right - e - w : work.left + e, (c & 2) ? work.bottom - e - h : work.top + e};
}

int LyricFloat::NearestCorner(POINT center, HMONITOR& on) const {
    on = MonitorFromPoint(center, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = {sizeof(mi)};
    GetMonitorInfoW(on, &mi);
    const RECT& w = mi.rcWork;
    return (center.x > (w.left + w.right) / 2 ? 1 : 0) | (center.y > (w.top + w.bottom) / 2 ? 2 : 0);
}

void LyricFloat::FitWindow() {
    bool changing = std::fabs(open.value - open.target) > 0.5f || std::fabs(open.vel) > 1;
    D2D1_SIZE_F want = changing ? Form(1) : Form(open.target / 100); // changing over: room for the card the whole way
    LONG w = (LONG)std::ceil(want.width * scale), h = (LONG)std::ceil(want.height * scale);
    if (!dragging && !gliding) at = CornerAt(corner, want);
    else if (want.width != drawn.width || want.height != drawn.height) { // the size changed on the way: it keeps the side it's anchored to
        LONG ow = (LONG)std::ceil(drawn.width * scale), oh = (LONG)std::ceil(drawn.height * scale);
        LONG dx = (corner & 1) ? ow - w : 0, dy = (corner & 2) ? oh - h : 0;
        at.x += dx, at.y += dy;
        if (gliding) glideX += dx, glideY += dy, glideTo = CornerAt(corner, want); // on its way: still to the corner, at the new size
    }
    drawn = want;
    SetWindowPos(hwnd, nullptr, at.x, at.y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
    if (ctx && !SizeBuffers((UINT)(std::max)(w, 1L), (UINT)(std::max)(h, 1L))) FreeDev(); // the next frame builds it again at this size
}

void LyricFloat::Land() {
    RECT wr{};
    GetWindowRect(hwnd, &wr);
    POINT center = {(wr.left + wr.right) / 2, (wr.top + wr.bottom) / 2};
    HMONITOR on = nullptr;
    int c = NearestCorner(center, on);
    model.SetPref(model.lyricFloatCorner, L"LyricFloatCorner", c);
    model.SetPref(model.lyricFloatX, L"LyricFloatX", (int)center.x);
    model.SetPref(model.lyricFloatY, L"LyricFloatY", (int)center.y);
    HMONITOR was = screen;
    float wasScale = scale;
    Place();
    gliding = true; // first: a refit for another screen keeps the spot it was let go at, and glides from there
    if (screen != was || scale != wasScale) FitWindow(); // another screen, maybe another scale: the size and the buffers follow
    glideTo = CornerAt(corner, drawn);
    glideX = (float)at.x, glideY = (float)at.y;
    Poke();
}

void LyricFloat::Under(HWND top) {
    if (!hwnd || !wantUp || !IsWindowVisible(hwnd)) return;
    RECT me{};
    GetWindowRect(hwnd, &me);
    DWORD mine = GetCurrentProcessId();
    bool covered = false, belowTop = false;
    for (HWND w = GetWindow(hwnd, GW_HWNDPREV); w; w = GetWindow(w, GW_HWNDPREV)) {
        if (w == top) {
            belowTop = true;
            continue;
        }
        if (covered || !IsWindowVisible(w)) continue;
        DWORD whose = 0;
        GetWindowThreadProcessId(w, &whose);
        if (whose == mine) continue;
        BOOL cloaked = FALSE;
        if (SUCCEEDED(DwmGetWindowAttribute(w, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) continue;
        covered = Overlap(w, me); // another app's window over the card
    }
    bool topUp = top && IsWindowVisible(top) && (GetWindowLongPtrW(top, GWL_EXSTYLE) & WS_EX_TOPMOST);
    if (covered) { // over the other app; astraeus' own lifted back over it only where the two meet
        SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        if (topUp && Overlap(top, me)) SetWindowPos(top, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    } else if (topUp && !belowTop) {
        SetWindowPos(hwnd, top, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE); // above astraeus' panel: back under it
    }
}

void LyricFloat::Want(bool up) {
    if (up == wantUp) return;
    wantUp = up;
    if (!hwnd) return;
    if (up) {
        Place();
        folded = false, pausedAt = -1;
        open.value = open.target = model.lyricFloatMin ? 0.0f : 100.0f;
        open.vel = 0;
        gliding = dragging = grabbed = false;
        FitWindow();
        SetLock(model.lyricFloatLock != 0);
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    } else {
        KillTimer(hwnd, kHandTimer);
    }
    appear.target = up ? 100.0f : 0.0f;
    if (model.reduceMotion) appear.value = appear.target;
    Poke();
}

void LyricFloat::Second() {
    if (!wantUp) return;
    double now = Seconds();
    SyncLyrics(now); // asked for and looked at; laid out on the next frame
    const sys::Track& tr = model.track;
    bool playing = model.hasTrack && tr.playing;
    if (playing) {
        pausedAt = -1;
        if (folded) folded = false, open.target = model.lyricFloatMin ? 0.0f : 100.0f, FitWindow(); // playing again: back as the person left it
        Poke(); // the progress line and the round cover's ring
    } else {
        if (pausedAt < 0) pausedAt = now, Poke(); // dimmed once, then nothing to draw
        if (!folded && !hot && open.target > 50 && now - pausedAt > kFoldAfter) folded = true, open.target = 0, FitWindow(), Poke();
    }
    double wait = model.LyricWait();
    if (wait >= 0 && wait < kLineSoon && !lineTimer) lineTimer = SetTimer(hwnd, kLineTimer, (UINT)(wait * 1000) + kLineLateMs, nullptr);
}

void LyricFloat::SyncLyrics(double now) {
    const sys::Track& tr = model.track;
    bool want = wantUp && model.hasTrack && tr.music && !tr.title.empty();
    std::wstring key = want ? sys::LyricSrc::Key(tr.title, tr.artist) : L"";
    if (key != docKey) {
        docKey = key;
        doc.reset();
        askedAt = -1;
        keyAt = now;
        Poke();
    }
    if (key.empty()) return;
    if ((askedAt < 0 && (tr.duration > 0 || now - keyAt > kAskAfter)) || (!doc && askedAt >= 0 && now - askedAt > kAskAgain)) {
        model.lyrics.Want(tr.title, tr.artist, tr.album, tr.duration / 1e7);
        askedAt = now;
    }
    if ((!doc || doc->interim) && askedAt >= 0 && now - polledAt > kPollEvery) {
        polledAt = now;
        auto got = model.lyrics.Get(key);
        if (got != doc) doc = std::move(got), Poke();
    }
}

bool LyricFloat::SizeBuffers(UINT w, UINT h) {
    if (w == bufW && h == bufH && buf) return true;
    ctx->SetTarget(nullptr);
    buf.Reset();
    ComPtr<IDXGISurface> surface;
    D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96 * scale, 96 * scale);
    if (FAILED(swap->ResizeBuffers(2, w, h, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT)) || FAILED(swap->GetBuffer(0, IID_PPV_ARGS(&surface))) ||
        FAILED(ctx->CreateBitmapFromDxgiSurface(surface.Get(), &bp, &buf)))
        return false;
    bufW = w, bufH = h;
    ctx->SetTarget(buf.Get());
    ctx->SetDpi(96 * scale, 96 * scale);
    return true;
}

bool LyricFloat::MakeDevice() { // the long pill's device, made here when nothing else has made it yet
    ComPtr<IDCompositionDesktopDevice> keep = dev->dcomp;
    dev->Reset();
    dev->dcomp = keep;
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_SINGLETHREADED | D3D11_CREATE_DEVICE_PREVENT_INTERNAL_THREADING_OPTIMIZATIONS;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, nullptr, 0, D3D11_SDK_VERSION, &dev->d3d, nullptr, nullptr)) &&
        FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, nullptr, 0, D3D11_SDK_VERSION, &dev->d3d, nullptr, nullptr))) {
        dev->Reset();
        return false;
    }
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(dev->d3d.As(&dxgi)) || FAILED(gfx::D2D()->CreateDevice(dxgi.Get(), &dev->d2d)) || FAILED(dxgi->GetAdapter(&adapter)) ||
        FAILED(adapter->GetParent(IID_PPV_ARGS(&dev->factory))) || (!dev->dcomp && FAILED(DCompositionCreateDevice2(nullptr, IID_PPV_ARGS(&dev->dcomp))))) {
        dev->Reset();
        return false;
    }
    dev->d2d->SetMaximumTextureMemory(kTexMem);
    dev->gen++;
    return true;
}

bool LyricFloat::MakeSwap() {
    DXGI_SWAP_CHAIN_DESC1 d = {};
    d.Width = (UINT)(std::max)(1L, (LONG)std::ceil(drawn.width * scale));
    d.Height = (UINT)(std::max)(1L, (LONG)std::ceil(drawn.height * scale));
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.BufferCount = 2;
    d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    d.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    d.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    ComPtr<IDXGISwapChain1> sc;
    if (FAILED(dev->d2d->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &ctx)) || FAILED(dev->factory->CreateSwapChainForComposition(dev->d3d.Get(), &d, nullptr, &sc)) ||
        FAILED(sc.As(&swap)))
        return false;
    swap->SetMaximumFrameLatency(1);
    frameWait = swap->GetFrameLatencyWaitableObject();
    bufW = bufH = 0;
    if (!SizeBuffers(d.Width, d.Height)) return false;
    ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    canvas = std::make_unique<Canvas>(ctx.Get());
    return true;
}

bool LyricFloat::EnsureDev() {
    if (!dev) dev = share.lock();
    if (!dev) dev = std::make_shared<DeskPill::SharedDev>(); // no long pill: its own
    if (ctx && devGen != dev->gen) FreeDev(); // the device was let go or lost: everything on it goes
    if (ctx) return true;
    if (!dev->Ok() && !MakeDevice()) return false;
    devGen = dev->gen;
    if (!MakeSwap()) {
        FreeDev();
        return false;
    }
    if (FAILED(dev->dcomp->CreateTargetForHwnd(hwnd, TRUE, &target)) || FAILED(dev->dcomp->CreateVisual(&visual)) || FAILED(visual->SetContent(swap.Get())) ||
        FAILED(target->SetRoot(visual.Get())) || FAILED(dev->dcomp->Commit())) {
        FreeDev();
        return false;
    }
    return true;
}

void LyricFloat::FreeDev() {
    if (ctx) ctx->SetTarget(nullptr);
    ui.Forget();
    view = LyricView{}; // its baked lines live on the device
    view.Style(ColumnLook());
    canvas.reset();
    cover.Reset();
    coverBlur.Reset();
    coverId = ~0ull;
    buf.Reset();
    if (visual) visual->SetContent(nullptr);
    if (dev && dev->dcomp) dev->dcomp->Commit();
    visual.Reset();
    target.Reset();
    swap.Reset();
    if (frameWait) CloseHandle(frameWait), frameWait = nullptr;
    ctx.Reset();
    bufW = bufH = 0;
}

void LyricFloat::SyncCover() {
    uint64_t id = model.hasTrack ? model.track.coverId : 0;
    if (id == coverId || !ctx) return;
    coverId = id;
    cover.Reset();
    coverBlur.Reset();
    const auto& bytes = model.track.cover;
    if (!id || !bytes || bytes->empty()) return;
    ComPtr<IWICBitmapSource> src = gfx::Decode(bytes->data(), bytes->size(), kCoverPx);
    if (src && SUCCEEDED(ctx->CreateBitmapFromWicBitmap(src.Get(), nullptr, &cover))) coverBlur = gfx::BakeBlur(ctx.Get(), cover.Get(), kCoverSigma);
}

void LyricFloat::DrawCard(const Theme& t, const D2D1_RECT_F& r, float a, double songT) {
    Canvas& c = *canvas;
    const sys::Track& tr = model.track;
    bool has = model.hasTrack;
    float rowY = r.top + kTitleY;
    bool reach = hot && !dragging && !resizing && (!locked || peek); // the lights take only a hand that can click them
    float hv = ui.Smooth(Ui::Id("lf.hot"), reach ? 1.0f : 0.0f, reach ? 12 : kButtonsLinger);

    // the title, centred as a window's: the song and who sings it; a click opens the player
    std::wstring head = !has || tr.title.empty() ? L"Nothing playing" : tr.artist.empty() ? tr.title : tr.title + L"  \u00B7  " + tr.artist;
    float side = kLightInset + kLightsW + 10; // the same room both ends, so it stays in the middle
    D2D1_RECT_F title = {r.left + side, rowY - 9, r.right - side, rowY + 9};
    Ui::Hit th = ui.Button(Ui::Id("lf.title"), title);
    ui.Name(L"Open the player");
    float tl = ui.Smooth(Ui::Id("lf.title.h"), th.hover ? 1.0f : 0.0f, 16);
    c.Text(head, title, Weight::Medium, 11.5f, t.text.Alpha(a * (0.6f + 0.3f * tl)), Align::Center);
    if (th.clicked && onOpen) onOpen();

    D2D1_RECT_F lights = {r.left + kLightInset - 4, rowY - kLight / 2 - 4, r.left + kLightInset + kLightsW + 4, rowY + kLight / 2 + 4};
    const D2D1_POINT_2F& mouse = ui.In().mouse;
    bool overLights = reach && mouse.x >= lights.left && mouse.x <= lights.right && mouse.y >= lights.top && mouse.y <= lights.bottom;
    float marks = ui.Smooth(Ui::Id("lf.marks"), overLights ? 1.0f : 0.0f, 14); // their symbols show only with the hand on them, as a window's do
    static const wchar_t* const kNames[kLights] = {L"Close floating lyrics", L"Minimize lyrics", L"Fullscreen player"};
    int clicked = -1;
    for (int i = 0; i < kLights; ++i) {
        D2D1_POINT_2F dot = {r.left + kLightInset + kLight / 2 + i * (kLight + kLightGap), rowY};
        Ui::Hit h = ui.Button(Ui::Id("lf.light", i), Rect(dot.x - kLight / 2 - kLightGap / 2, dot.y - kLight / 2 - 4, kLight + kLightGap, kLight + 8));
        ui.Name(kNames[i]);
        if (hv > 0.01f) { // only under the hand: at rest the card is the words alone
            c.Dot(dot, kLight / 2, kLightFill[i].Alpha(a * hv));
            c.Ring(dot, kLight / 2 - 0.25f, kLightRim[i].Alpha(a * hv), 0.5f);
        }
        float k = a * hv * marks;
        if (k > 0.01f) {
            Color ink = kLightInk[i].Alpha(kLightInk[i].a * k);
            if (i == 0) {
                c.Line({dot.x - 2.5f, dot.y - 2.5f}, {dot.x + 2.5f, dot.y + 2.5f}, ink, 1.2f);
                c.Line({dot.x - 2.5f, dot.y + 2.5f}, {dot.x + 2.5f, dot.y - 2.5f}, ink, 1.2f);
            } else if (i == 1) {
                c.Line({dot.x - 3.2f, dot.y}, {dot.x + 3.2f, dot.y}, ink, 1.3f);
            } else if (ID2D1Geometry* g = FullMark()) {
                D2D1_MATRIX_3X2_F was;
                ctx->GetTransform(&was);
                ctx->SetTransform(D2D1::Matrix3x2F::Translation(dot.x, dot.y) * was);
                c.FillGeometry(g, ink);
                ctx->SetTransform(was);
            }
        }
        if (h.clicked && hv > 0.5f) clicked = i;
    }
    if (clicked == 0) {
        model.SetPref(model.lyricFloat, L"LyricFloat", 0);
        Want(false); // fades now; the drawer agrees on its next look
    } else if (clicked == 1) {
        folded = false, open.target = 0;
        model.SetPref(model.lyricFloatMin, L"LyricFloatMin", 1);
        refit = true;
    } else if (clicked == 2 && onFull) {
        onFull();
    }

    D2D1_POINT_2F lockAt = {r.right - kLightInset - kLockSize / 2, rowY}; // the lock: clicks go through the card
    Ui::Hit lh = ui.Button(Ui::Id("lf.lock"), Rect(lockAt.x - kLockHit / 2, lockAt.y - kLockHit / 2, kLockHit, kLockHit));
    ui.Name(locked ? L"Unlock: let it take clicks" : L"Lock: let clicks through");
    float lockHover = ui.Smooth(Ui::Id("lf.lock.h"), lh.hover ? 1.0f : 0.0f, 16);
    float lockA = locked ? (std::max)(kLockRest, hv) : hv * (0.5f + 0.4f * lockHover);
    if (lockA > 0.01f) c.Icon(glyph::Lock, lockAt, kLockSize, (locked ? t.accentHi : t.text).Alpha(a * lockA));
    if (lh.clicked && hv > 0.5f) {
        model.SetPref(model.lyricFloatLock, L"LyricFloatLock", locked ? 0 : 1);
        SetLock(!locked);
    }
    if (has && !tr.playing) c.Icon(glyph::Pause, {r.right - kPadX - 7, r.bottom - kLyrBottom - 2}, 12, t.textDim.Alpha(a * (1 - hv))); // paused: said once, small

    D2D1_RECT_F col = {r.left + kPadX, r.top + kLyrTop, r.right - kPadX, r.bottom - kLyrBottom};
    c.PushClip({r.left, col.top - 4, r.right, col.bottom + 2}); // the far lines fade at the column's ends, never over the header
    if (view.Has()) {
        double jump = view.Draw(ctx.Get(), c, ui, col, songT, a, t, tr.playing);
        if (jump >= 0 && tr.canSeek && tr.duration > 0) model.media.Seek(jump * 1e7 / tr.duration); // a line clicked: the song goes there
    } else if (!docKey.empty() && !doc && ui.Now() - keyAt < kWaitFor) {
        view.Waiting(c, col, a, t, ui.Now());
        waiting = true; // the dots keep frames coming, at the singing's calm rate
    } else {
        c.Text(has && tr.music ? L"No synced lyrics for this song" : L"Lyrics show here while music plays", col, Weight::Light, 13, t.textDim.Alpha(a), Align::Center);
    }
    c.PopClip();

    if (has && tr.duration > 0) { // how far through the song, a hairline along the bottom
        float y = r.bottom - 6, l = r.left + kBarInset, w = Width(r) - 2 * kBarInset;
        float k = (float)(std::clamp)(tr.Progress(), 0.0, 1.0);
        c.Line({l, y}, {l + w, y}, t.track.Alpha(a * 0.6f), kBarH);
        if (k > 0) c.Line({l, y}, {l + w * k, y}, t.accentHi.Alpha(a * 0.9f), kBarH);
    }
}

void LyricFloat::DrawRound(const Theme& t, const D2D1_RECT_F& r, float a) {
    Canvas& c = *canvas;
    const sys::Track& tr = model.track;
    D2D1_POINT_2F mid = {(r.left + r.right) / 2, (r.top + r.bottom) / 2};
    float rad = Width(r) / 2;
    D2D1_RECT_F art = Inset(r, kRingW + 3, kRingW + 3);
    if (cover) c.Image(cover.Get(), art, Width(art) / 2, a);
    else c.Icon(glyph::Lyrics, mid, 22, t.text.Alpha(a));
    if (model.hasTrack && tr.duration > 0) {
        float k = (float)(std::clamp)(tr.Progress(), 0.0, 1.0);
        c.Ring(mid, rad - kRingW, t.track.Alpha(a * 0.5f), kRingW);
        if (k > 0) c.Arc(mid, rad - kRingW, -90, 360 * k, t.accentHi.Alpha(a), kRingW);
    }
    Ui::Hit h = ui.Button(Ui::Id("lf.round"), r);
    ui.Name(L"Show floating lyrics");
    if (h.clicked && (!locked || peek)) { // locked, a resting hand still opens it: it never gets stuck folded
        folded = false, open.target = 100;
        if (pausedAt >= 0) pausedAt = HUGE_VAL; // opened by hand while paused: it stays open until the song plays again
        model.SetPref(model.lyricFloatMin, L"LyricFloatMin", 0);
        refit = true;
    }
}

void LyricFloat::Frame(const Theme& look) {
    double now = Seconds();
    float dt = lastFrame > 0 ? (float)(std::min)(now - lastFrame, 0.05) : 1 / 60.0f;
    lastFrame = now;
    if (appear.target <= 0 && appear.value <= 0.5f) { // gone: the window and its memory too
        appear.value = appear.vel = 0;
        ShowWindow(hwnd, SW_HIDE);
        if (lineTimer) KillTimer(hwnd, kLineTimer), lineTimer = 0;
        KillTimer(hwnd, kWordTimer);
        FreeDev();
        if (dev && dev.use_count() == 1) dev->Reset(); // its own device, nobody else's: it goes too
        dev.reset(); // the long pill's may be renewed again now
        refit = false;
        dirty = false;
        lastFrame = 0;
        if (onTidy) onTidy();
        return;
    }
    if (refit) refit = false, FitWindow(); // a form picked last frame: never resized mid draw
    if (!EnsureDev()) {
        dirty = false;
        return;
    }
    bool moving = appear.Step(dt);
    bool wasChanging = std::fabs(open.value - open.target) > 0.5f || std::fabs(open.vel) > 1;
    moving = open.Step(dt) || moving;
    bool changing = std::fabs(open.value - open.target) > 0.5f || std::fabs(open.vel) > 1;
    if (wasChanging != changing) FitWindow(); // settled: the window shrinks to the form it rests in
    if (gliding) {
        float k = (std::min)(1.0f, dt * kGlide);
        glideX += (glideTo.x - glideX) * k, glideY += (glideTo.y - glideY) * k;
        if (std::fabs(glideTo.x - glideX) < 0.6f && std::fabs(glideTo.y - glideY) < 0.6f) glideX = (float)glideTo.x, glideY = (float)glideTo.y, gliding = false;
        at = {(LONG)std::lround(glideX), (LONG)std::lround(glideY)};
        SetWindowPos(hwnd, nullptr, at.x, at.y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        moving = true;
    }
    if (!EnsureDev()) { // a resize can drop the buffers
        dirty = false;
        return;
    }
    SyncCover();
    SyncLyrics(now);
    const sys::Track& tr = model.track;
    double songT = tr.Elapsed() / 1e7 - ((doc ? doc->offsetMs : 0) + model.outDelayMs) / 1000.0; // the song's own nudge and the output's, as fullscreen has them
    float grow = (std::clamp)((std::min)(cardW / kCardW, cardH / kCardH), 1.0f, kTypeGrowMax); // a bigger card, bigger words
    float type = kLyrType * grow * (std::min)(model.lyricScale, kFloatScaleMax) / 100.0f;
    view.Sync(ctx.Get(), doc && !doc->lines.empty() ? doc : nullptr, cardW - 2 * kPadX, type); // sized even with nothing yet: the waiting dots need it, and the lines don't lay out again as they land
    float o = anim::Clamp01(open.value / 100);
    if (o > 0.5f || open.target > 50) view.Prepare(ctx.Get()); // a folded card bakes no blur for a column nobody sees

    access.Enable(model.a11yReader != 0);
    bool hear = access.Listening(); // a screen reader is here: this frame says what it draws
    canvas->NewFrame();
    ctx->BeginDraw();
    ctx->SetTransform(D2D1::Matrix3x2F::Identity());
    ctx->Clear(D2D1::ColorF(0, 0, 0, 0));
    ui.Begin(*canvas, input, dt, now);
    waiting = false;
    float alpha = anim::Clamp01(appear.value / 100);
    float dim = ui.Smooth(Ui::Id("lf.paused"), model.hasTrack && !tr.playing ? kPausedDim : 1.0f, 6); // paused: the whole card steps back
    float rise = 1 - kAppearGrow * (1 - alpha); // it comes up from a little smaller, never past its own window
    D2D1_SIZE_F f = Form(o);
    f.width *= rise, f.height *= rise;
    D2D1_RECT_F r = Rect((corner & 1) ? drawn.width - f.width : 0, (corner & 2) ? drawn.height - f.height : 0, f.width, f.height);
    float radius = Lerp(kRound / 2, kCardR, o) * rise;
    canvas->Fill(r, radius, look.card.Alpha(alpha)); // the media card's own body: its fill, the song's art blurred, a wash so the words read, the rim
    if (coverBlur) {
        canvas->Image(coverBlur.Get(), r, radius, 0.75f * alpha);
        canvas->FillH(r, radius, look.veil.Alpha(0.36f * alpha), look.veil.Alpha(0.74f * alpha));
    }
    canvas->StrokeV(r, radius, look.hairTop.Alpha(alpha), look.hairBot.Alpha(alpha), 1);
    float cardIn = Ease((o - 0.55f) / 0.45f), roundIn = Ease((0.45f - o) / 0.45f); // each form's content fades through the change, never both at once
    if (cardIn > 0.01f) DrawCard(look, r, alpha * cardIn * dim, songT);
    if (roundIn > 0.01f) DrawRound(look, r, alpha * roundIn * dim);
    int grip = resizing ? resizing : gripHover;
    bool nwse = corner == 0 || corner == 3; // the free corner, across from the one it sits in
    cursor = grip == 3 ? (nwse ? IDC_SIZENWSE : IDC_SIZENESW) : grip == 1 ? IDC_SIZEWE : grip == 2 ? IDC_SIZENS : dragging ? IDC_SIZEALL : ui.Hand() ? IDC_HAND : IDC_ARROW;
    ui.End();
    HRESULT hr = ctx->EndDraw();
    bool busy = ui.Busy();
    input.pressed = input.released = input.rclick = false;
    input.wheel = 0;
    if (hr == D2DERR_RECREATE_TARGET) {
        if (dev && devGen == dev->gen) dev->Reset(), dev->gen++;
        FreeDev();
        dirty = true;
        return;
    }
    if (hear) access.Publish(ui, *canvas, scale, {0, 0});
    bool lyricsUp = cardIn > 0.01f && view.Has();
    bool viewBusy = lyricsUp && view.Busy(); // a view not drawn this frame never moves
    bool singing = lyricsUp && tr.playing && view.Singing(songT);
    bool calm = !moving && !busy && !viewBusy && !refit; // only the words light, or the dots wait: a fraction of the frames
    hr = swap->Present(calm && (singing || waiting) ? singSync : 1, 0);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        if (dev && devGen == dev->gen) dev->Reset(), dev->gen++;
        FreeDev();
        dirty = true;
        return;
    }
    if (lyricsUp && tr.playing && !singing) { // between words: asleep until the next one starts lighting
        double next = view.NextStart(songT);
        if (next >= 0 && next - songT < kLineSoon) SetTimer(hwnd, kWordTimer, (UINT)((std::max)(0.0, next - songT) * 1000) + kLineLateMs, nullptr);
    }
    dirty = refit || moving || busy || viewBusy || singing || waiting || appear.target <= 0;
}
