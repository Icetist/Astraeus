#include "drawer.h"
#include "deskpill.h"
#include "lyricfloat.h"
#include "board.h"
#include "cues.h"
#include "entry.h"

#include "faces.h"
#include "faces_state.h"
#include "glyphs.h"
#include "mem.h"
#include "chrome.h"
#include "starfall.h"
#include "version.h"

#include <dwmapi.h>
#include <shellapi.h>
#include <shellscalingapi.h>
#include <windowsx.h>
#include <wtsapi32.h>

#include <algorithm>
#include <cmath>
#include <ctime>

#pragma comment(lib, "shcore.lib")
#pragma comment(lib, "wtsapi32.lib")

namespace {

constexpr UINT kGreetDelayMs = 1500, kGreetPollMs = 100; // the desktop settles before the greeting drops; then a cheap look at the cursor while it's up
constexpr UINT kForcedCheckMs = 600; // how soon a pill brought up over a game is checked for having gone
constexpr int kGreetTries = 20; // the gpu or the shell not ready yet: a few more seconds of tries
constexpr LONG kGreetSlack = 2; // pixels the cursor may drift (a touchpad's jitter) before it counts as moving
constexpr UINT kTrimMs = 3000; // a resting pill this long after its last whole frame: hand back what startup and the drop left behind
constexpr int kMemSecs = 10; // how often to look whether memory is running out
constexpr UINT kFollowMs = 120; // every screen mode, open: how often to look which screen the cursor is on
constexpr float kBarsWake = 0.02f; // the visualizer's level that counts as sound
constexpr UINT kDodgeMs = 4000; // a middle click or a flick: the pill aside at least this long
constexpr UINT kDodgeHoldMs = 400; // alt held: aside while it's held, and a moment after
constexpr UINT kDodgeTickMs = 150; // while aside: is the mouse still on its spot, is alt still down
constexpr int kDodgeSlackPx = 24; // around its spot: the mouse still counts as there
constexpr ULONGLONG kWheelRestMs = 350; // a pause this long and a sideways swipe starts over
constexpr double kTypeHold = 0.4; // seconds after a key that frames stay at full rate: a word typed in a burst never waits on a slow frame
constexpr int kDevTries = 30; // windows lets go of an old composition target a moment later: ~3 seconds of retries, 100 ms apart
constexpr GUID kDisplayState = {0x6fe69556, 0x704a, 0x47a0, {0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47}}; // GUID_CONSOLE_DISPLAY_STATE, without pulling in initguid

bool PillStays(const Model& m) { // the pill holds still by itself
    if (m.pillAlways) return true; // always shown, with the clock
    if (m.activityBubble && m.Activity() != Model::kActNone) return true; // a running timer lives beside it
    return m.IslandAlways() && m.pillMusic && m.hasTrack && m.track.playing; // always means: while something is playing
}
constexpr int kCityMax = 60; // the weather city field
constexpr float kFling = 800; // dips/s, fast flick decides open/close
constexpr float kOpenAt = 0.4f; // slow drag past 40% height opens
constexpr float kTap = 4; // moved less than this = click, not drag
constexpr int kShadeSecs = 30; // glass: how often what's behind it is looked at again, as halobar does
constexpr int kDeskRecheckSecs = 2; // only with an over-apps theme or body in use: a walk of the top windows
constexpr int kInkSecs = 2; // clear: its ink has more riding on it, and a thin band is a cheap read
constexpr float kShadeBand = 8, kShadeGap = 4; // the band read just past the open panel, dips
constexpr float kShadeStep = 0.04f; // smaller changes keep the tint as it is
constexpr float kShadeRate = 5; // the tint eases over in about a second
constexpr double kSkyWrap = 100000; // seconds before the sky's clock wraps: float keeps ~10 ms precision that far
constexpr float kOrbFps = 20; // starfall's drifting orb: frames per second while it's the only thing moving

double QpcSeconds(double ticks) {
    static const double freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return (double)f.QuadPart; }();
    return ticks / freq;
}

double Seconds() {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return QpcSeconds((double)now.QuadPart);
}

}

Drawer::Drawer(const Config& c, Model& m) : cfg(c), model(m) {
    page = prevPage = model.OpenPage(); // where it left off, or the page picked in settings
    zoomNow = model.ZoomPct();
    W = cfg.panW + 2 * cfg.fillet; // room for curved shoulders on both sides
    H = cfg.panH;
    accentModeNow = model.AccentMode();
    accentHexNow = model.AccentHex();
    shellSeed = mediaSeed = accentModeNow ? theme::FromCol(Color::Rgb((uint32_t)accentHexNow)) : Seed{}; // wallpaper theme fills in later
    lookNow = model.Look();
    bgNow = model.CustomBg();
    edgeNow = model.Edge();
    screensNow = model.screens;
    screenNow = model.screen;
    layNow = model.layout;
    pinNow = model.pinned != 0;
    floatNow = model.floating != 0;
    shellFrom = shellTo = shellNow = mediaFrom = mediaTo = mediaNow = Make(shellSeed);
}

Drawer::~Drawer() {
    UnregisterHotKey(hwnd, kBoardKey);
    boards.clear();
    Reserve(false); // the screen's room goes back to the windows
    UnwatchDesk();
    StopShelf();
    volKeys.Stop(); // the volume keys go back to windows at once
    if (acNote) UnregisterPowerSettingNotification(acNote);
    if (batNote) UnregisterPowerSettingNotification(batNote);
    FreeStrips();
    FreeDev();
    if (displayNote) UnregisterPowerSettingNotification(displayNote);
    if (hwnd) {
        WTSUnRegisterSessionNotification(hwnd);
        DestroyWindow(hwnd);
    }
}

bool Drawer::Create(HINSTANCE instance) {
    WNDCLASSEXW wc = {sizeof(wc)};
    wc.lpfnWndProc = Proc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"AstraeusDrawer";
    RegisterClassExW(&wc);
    hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_NOREDIRECTIONBITMAP, // no focus steal, no gdi surface (dcomp only)
                           wc.lpszClassName, L"Astraeus", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, instance, this); // this -> WM_NCCREATE
    if (!hwnd) return false;
    access.Attach(hwnd, L"Astraeus panel");
    BOOL off = TRUE;
    DwmSetWindowAttribute(hwnd, DWMWA_TRANSITIONS_FORCEDISABLED, &off, sizeof(off)); // no dwm fade, we animate ourselves
    WTSRegisterSessionNotification(hwnd, NOTIFY_FOR_THIS_SESSION); // locked: the pill's bars rest, nobody sees them
    displayNote = RegisterPowerSettingNotification(hwnd, &kDisplayState, DEVICE_NOTIFY_WINDOW_HANDLE); // and the same while the screen is off
    StartShelf(); // files and text dropped on the island land on the shelf
    if (!RegisterHotKey(hwnd, kBoardKey, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'D')) // a dashboard's screen back to the desktop and again; win+alt+d is windows' own date flyout
        Log(L"ctrl+alt+d is taken by another app: the dashboard's own button still switches it");
    RegisterHotKey(hwnd, kBoardFocusKey, MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_NOREPEAT, 'D'); // the keyboard into a dashboard; taken: it stays mouse only
    HoldAwayKey();
    WatchPower(); // plugged in, unplugged, running low: windows says so, nothing polls
    SyncHud();
    if (!screensNow) mon = sys::FindScreen(screenNow); // the picked screen, primary if none or unplugged
    Place();
    BuildStrips();
    SyncWall();
    shellNow = shellTo; // start on final colors, no fade at boot
    mediaNow = mediaTo;
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    desk = std::make_unique<DeskPill>(model);
    if (desk->Create()) {
        desk->onOpen = [this] { Open(); };
        desk->onTidy = [this] {
            if (!desk->Up()) trimOwed = true; // it has gone, its buffers too
            TidyDesk();
        };
        desk->onDrag = [this] { DropEnter(); }; // a file dragged over it: down onto the shelf
        desk->onEdit = [this] { DeskEdit(); };
        desk->onDodge = [this](bool held) { DodgeFrom(held, desk->Window()); };
        desk->onDone = [this] {
            trimOwed = true; // the editor's full-screen buffers
            SyncHide();
            if (deskOn != model.WatchesDesk()) WatchDesk();
            else OnDeskTimer();
        };
        desk->onLook = [this] { SyncThemeNow(); };
        desk->onStudioDone = [this] { // back to the panel it was opened from
            SyncHide();
            if (deskOn) OnDeskTimer();
            int back = model.studioKind == Model::kStudioTiles ? Model::kPgTools : model.studioKind == Model::kStudioWidgets ? Model::kPgWidgets : model.studioKind == Model::kStudioHome ? Model::kPgHome : page; // the rail's was opened over any page
            if (page != back) prevPage = page, page = back, pageT = 1;
            pageSet = true;
            Open();
            if (model.studioToSettings) model.studioToSettings = false, model.OpenSettings(), Redraw();
        };
    } else {
        desk.reset();
    }
    lyrFloat = std::make_unique<LyricFloat>(model);
    if (lyrFloat->Create()) {
        if (desk) lyrFloat->SetShared(desk->Shared()); // one device for both: a second would cost its own memory
        lyrFloat->onOpen = [this] { // the cover clicked: the panel, on the player
            if (page != Model::kPgMedia) prevPage = page, page = Model::kPgMedia, pageT = 1;
            pageSet = true;
            Open();
        };
        lyrFloat->onFull = [this] { // fullscreen from the card: leaving it comes back to the card, not the panel
            if (stage || hidden || !model.hasTrack) return;
            stageAway = true;
            OpenStage();
            SyncDesk(); // the card steps aside at once
        };
        lyrFloat->onTidy = [this] {
            trimOwed = true; // it has gone, its buffers too
            TidyDesk();
        };
    } else {
        lyrFloat.reset();
    }
    Log(L"started");
    return true;
}

void Drawer::ShowIsland() {
    if (alarmBanner) return;
    if (desk && model.deskApps && !(deskView && !model.LongPill()) && !hidden && !opened && !peeking) { // over apps the long pill takes this call: the small one never drops. the desktop keeps its own form
        longHeld = true;
        SyncDesk();
        SetTimer(hwnd, kLongTimer, model.IslandLingerMs((UINT)cfg.closeMs), nullptr);
        return;
    }
    if (model.Glassy()) SampleBehind();
    SampleInk();
    if (hidden || opened || peeking || alarmBanner || !EnsureDev()) return;
    KillTimer(hwnd, kReleaseTimer); // keep gpu alive
    KillTimer(hwnd, kCloseTimer);
    island = islandLook = true;
    model.meter.Refresh(); // bind the level meter to the current output for the mini visualizer
    Resize(kIslandH + overshoot, true); // room for the bounce, trimmed once it settles
    spring.target = kIslandH;
    spring.damp = 0.6f; // a little bounce, island style
    Redraw();
}

void Drawer::SampleBehind() {
    RECT r = Footprint(); // the panel's full open footprint
    glassShade = TintFor(sys::Brightness(r)); // dark and colorful stay clear, pages that fight the ink get a deeper tint
    if (spring.value < 0.5f) glassShadeNow = glassShade; // nothing showing yet: it opens on the right tint, no fade
    shadeTick = 0;
}

void Drawer::SampleInk() {
    if (!Clear() || hidden || fullApp || overFull || stage || Unseen()) return; // staying up over a game: no screen reads under it
    constexpr float kToBlack = 0.52f, kToWhite = 0.42f; // apart, so a mid gray page doesn't flip it back and forth
    RECT f = Footprint();
    LONG half = (LONG)(IslandSpan() * scale / 2), deep = (LONG)(kIslandH * scale), band = (LONG)(kShadeBand * scale + 0.5f), gap = (LONG)(kShadeGap * scale + 0.5f);
    LONG cx = (f.left + f.right) / 2, cy = (f.top + f.bottom) / 2;
    RECT r = edgeNow == 0 ? RECT{cx - half, f.top + deep + gap, cx + half, f.top + deep + gap + band} // along the pill, on its open side
           : edgeNow == 1 ? RECT{f.left + deep + gap, cy - half, f.left + deep + gap + band, cy + half}
                          : RECT{f.right - deep - gap - band, cy - half, f.right - deep - gap, cy + half};
    float lum = sys::Brightness(r), to = clearInkGoal > 0.5f ? (lum < kToWhite ? 0.0f : 1.0f) : (lum > kToBlack ? 1.0f : 0.0f);
    if (spring.value < 0.5f) clearInk = to; // nothing showing yet: it drops in the right ink
    if (to != clearInkGoal) clearInkGoal = to, Redraw();
}

void Drawer::SampleShade() { // a page can scroll from dark to white without anything moving; a screen read is costly, so only every half minute
    if (!model.Glassy() || hidden || fullApp || overFull || stage || Unseen() || (!opened && !island)) return; // never while nothing of it shows
    RECT f = Footprint();
    LONG band = (LONG)(kShadeBand * scale + 0.5f), gap = (LONG)(kShadeGap * scale + 0.5f);
    RECT r = f; // open: a thin band just past the panel, in its middle half, never under it
    if (opened && edgeNow == 0) r = {f.left + (f.right - f.left) / 4, f.bottom + gap, f.right - (f.right - f.left) / 4, f.bottom + gap + band};
    else if (opened && edgeNow == 1) r = {f.right + gap, f.top + (f.bottom - f.top) / 4, f.right + gap + band, f.bottom - (f.bottom - f.top) / 4};
    else if (opened) r = {f.left - gap - band, f.top + (f.bottom - f.top) / 4, f.left - gap, f.bottom - (f.bottom - f.top) / 4};
    float to = TintFor(sys::Brightness(r)); // the pill alone covers little of the footprint: that's read whole
    if (std::fabs(to - glassShade) > kShadeStep) glassShade = to, Redraw(); // the tint eases over in the frames that follow
}

float Drawer::DepthOf(D2D1_POINT_2F p) const {
    return edgeNow == 0 ? p.y : edgeNow == 1 ? p.x : winH - p.x; // right edge: measured from the window's right side
}

D2D1_RECT_F Drawer::Visible() const { // the window's part of the surface, in dips: the top left corner, as big as the window
    if (pillRgn) { // the island: only the pill's slice of the full-width window, and its bubble
        float a = alarmLook ? AlarmSpan() : IslandSpan(), o = (winW - a) / 2, b = !alarmLook && bubbleNow ? kBubbleGap + kBubble + 2 : 0;
        return Side() ? D2D1_RECT_F{0, o, winH, o + a + b} : D2D1_RECT_F{o, 0, o + a + b, winH};
    }
    return Side() ? D2D1_RECT_F{0, 0, winH, winW} : D2D1_RECT_F{0, 0, winW, winH};
}

D2D1_MATRIX_3X2_F Drawer::EdgeXform() const {
    float off = -(Span() - winW) / 2; // the window may be shorter than the panel (strip, island), the shape stays centered in it
    if (edgeNow == 1) return D2D1::Matrix3x2F(0, 1, 1, 0, 0, off); // left: depth runs along x
    if (edgeNow == 2) return D2D1::Matrix3x2F(0, 1, -1, 0, winH, off); // right: depth runs leftwards from the window's right side
    return D2D1::Matrix3x2F::Translation(off, 0);
}

constexpr ULONGLONG kWarmMs = 20000; // no efficiency mode this long after launch: the first frames and sign-in's rush get full cores

void Drawer::ReleaseLater() {
    if (!opened && !peeking && !alarmBanner && spring.value <= 0 && cfg.gpuIdleSec > 0)
        SetTimer(hwnd, kReleaseTimer, (UINT)cfg.gpuIdleSec * 1000, nullptr); // timer handler re-checks state
}

void Drawer::Resize(float hDip, bool topmost) {
    wantH = hDip;
    bool idle = hDip <= kStrip + 0.01f;
    bool slow = idle && GetTickCount64() - bornAt >= kWarmMs; // just launched: full speed until the first moments are past
    if (slow != eco) sys::SetEco(eco = slow); // throttle only while fully closed
    // the right edge grows leftwards: each change of depth moves the window's left side, and for a frame the last picture shows shifted with it.
    // so while anything shows it keeps its full depth, nothing drawn ever moves, and a region trims what takes the mouse to the depth in use
    winH = edgeNow == 2 && !idle ? (std::max)(hDip, Depth() + overshoot) : hDip;
    float along = idle ? (std::min)(Span(), cfg.hoverW) : Span(); // closed: small hot zone; the island keeps the full width, a region trims it to the pill
    winW = along;
    int a = (int)(along * scale + 0.5f);
    int d = (std::max)(2, (int)(winH * scale + 0.5f)); // min 2px so strip stays hoverable
    int live = (std::clamp)((int)(hDip * scale + 0.5f), 2, d); // the depth really in use, measured from the docked edge
    int x, y, w, h;
    if (edgeNow == 0) { // top: along = width, depth = height
        w = a, h = d;
        x = monitor.left + (monitor.right - monitor.left - w) / 2;
        y = monitor.top;
    } else { // left or right: along = height, depth = width, centered vertically
        w = d, h = a;
        x = edgeNow == 1 ? monitor.left : monitor.right - w;
        y = work.top + (work.bottom - work.top - h) / 2; // centered where no taskbar is, windows' or halobar's
    }
    SetWindowPos(hwnd, topmost ? HWND_TOPMOST : nullptr, x, y, w, h,
                 SWP_NOACTIVATE | (topmost ? 0 : SWP_NOZORDER)); // only re-raise z-order when opening
    // a narrower window for the pill would move what's on screen when it grows into the panel: the pill would jump aside for a frame.
    // so the window keeps its width and a region makes everything beside the pill click-through; opening just lifts the region
    if (dodging && !opened && !alarmBanner) { // an alarm's banner still comes down. stepped aside: nothing of it shows, and every click goes to what's under it
        if (!rgnOn || !IsRectEmpty(&rgnRect)) {
            HRGN rg = CreateRectRgn(0, 0, 0, 0);
            if (rg && SetWindowRgn(hwnd, rg, TRUE)) rgnOn = true, rgnRect = {};
            else if (rg) DeleteObject(rg);
        }
        pillRgn = false;
        return;
    }
    bool pill = (islandLook || alarmLook) && !opened && !idle;
    int inner = edgeNow == 2 ? w - live : 0; // side edges: the live part's inner side; the left edge's window is only that deep anyway
    RECT want = {inner, 0, edgeNow == 0 ? w : inner + live, h}; // the right edge's trim, when nothing narrower is wanted
    if (pill) {
        int pa = (int)((alarmLook ? AlarmSpan() : IslandSpan()) * scale + 0.5f);
        bubbleNow = alarmLook ? false : Bubble();
        int extra = !alarmLook && bubbleNow ? (int)((kBubbleGap + kBubble + 2) * scale + 0.5f) : 0; // the bubble beside it is live too
        want = edgeNow == 0 ? RECT{(w - pa) / 2, 0, (w + pa) / 2 + extra, h} : RECT{inner, (h - pa) / 2, inner + live, (h + pa) / 2 + extra};
    }
    if (pill || live < d) {
        if (!rgnOn || !EqualRect(&want, &rgnRect)) { // only when it changed: resizes come often
            HRGN rg = CreateRectRgnIndirect(&want);
            if (rg && SetWindowRgn(hwnd, rg, FALSE)) rgnOn = true, rgnRect = want; // the system owns rg now
            else if (rg) DeleteObject(rg);
        }
    } else if (rgnOn) {
        SetWindowRgn(hwnd, nullptr, FALSE);
        rgnOn = false;
    }
    pillRgn = pill && rgnOn;
}

D2D1_POINT_2F Drawer::ToDip(LPARAM lp) const {
    return {GET_X_LPARAM(lp) / scale, GET_Y_LPARAM(lp) / scale};
}

void Drawer::TrackLeave() {
    if (tracking) return;
    TRACKMOUSEEVENT t = {sizeof(t), TME_LEAVE, hwnd, 0};
    tracking = TrackMouseEvent(&t) != FALSE;
}

bool Drawer::MouseIn() const {
    POINT p;
    RECT r;
    GetCursorPos(&p);
    GetWindowRect(hwnd, &r);
    if (!PtInRect(&r, p)) return false; // real cursor check, leave msgs can lie
    if (!rgnOn) return true;
    HRGN rg = CreateRectRgn(0, 0, 0, 0); // the island or the right edge's trim: inside the live part, not just the window
    bool in = rg && GetWindowRgn(hwnd, rg) != ERROR && PtInRegion(rg, p.x - r.left, p.y - r.top);
    if (rg) DeleteObject(rg);
    return in;
}

void Drawer::Open() {
    if (hidden || (overFull && !model.pillFullOpen)) return; // over a fullscreen app, the panel only if that's allowed
    if (dodging) pillAway = false, EndDodge(); // asked for the panel: the pill is wanted back too
    if (!opened && !pageSet && (!model.rememberPage || !model.HasPage(page) || pageAuto) && page != model.OpenPage()) prevPage = page, page = model.OpenPage(), pageT = 1; // the page picked in settings, or one still shown, without a slide
    if (!opened && !pageSet) pageAuto = false; // back on the user's own page
    if (!opened && !pageSet && afterGame && page != Model::kPgGames && model.HasPage(Model::kPgGames)) prevPage = page, page = Model::kPgGames, pageT = 1, pageAuto = true; // fresh out of a game: its summary, not whatever page was last about
    afterGame = false;
    pageSet = false;
    if (model.Glassy() && spring.value < 1) SampleBehind(); // read the background before the panel covers it
    grow = grow || islandLook || alarmLook; // expanding out of the island/pill: width morphs as it drops
    island = islandLook = alarmLook = false;
    if (!EnsureDev()) return; // gpu may have been freed while idle
    KillTimer(hwnd, kReleaseTimer); // keep gpu alive
    KillTimer(hwnd, kCloseTimer);
    KillTimer(hwnd, kPeekTimer);
    peeking = false; // peek upgrades to full open
    alarmBanner = drinkAsk = meetAsk = false;
    alarmHot = 0;
    for (sys::Toast t; model.notifyWatch.Pop(t);) {} // the rest of a notification queue would only show stale once it closes
    if (!opened) {
        opened = true;
        SyncDesk(); // the long pill makes way
        SyncWall(); // wallpaper may have changed while closed
        if (Clear()) SyncWallTone();
        model.OnOpen();
        model.SetLive(true, page == Model::kPgSystem, page == Model::kPgNetwork); // fast polling only while visible, the process list only on the system page, latency only on the network page
        if (model.newsDue && !newsView) NewsShow(1); // the first open after an update: its screen, over everything
    }
    else if (!tourSeen && model.tourNext && tourStep < 0 && !newsView) TourStart(); // the first time the panel opens this launch, while its switch is on
    Resize(Depth() + overshoot, true); // grow first so bounce isn't clipped
    spring.target = Depth();
    spring.damp = model.reduceMotion ? 1.0f : 0.62f; // underdamped, drips open with a bounce; calm: it just arrives
    if (screensNow == 1 && !strips.empty()) SetTimer(hwnd, kFollowTimer, kFollowMs, nullptr); // every screen: follow the cursor to another one
    Redraw();
}

void Drawer::Greet() {
    greetTries = 0;
    SetTimer(hwnd, kGreetTimer, kGreetDelayMs, nullptr);
}

void Drawer::OnGreetTimer() {
    if (!greeting) { // first: drop the home page down
        if (opened || stage || fullApp) return; // the user got there first, or a game has the screen
        if (hidden || !EnsureDev()) {
            if (++greetTries < kGreetTries) SetTimer(hwnd, kGreetTimer, kGreetDelayMs / 3, nullptr);
            return;
        }
        AutoPage(Model::kPgHome);
        pageSet = true; // home, even with another opening page picked in settings
        Open();
        if (!opened) return;
        greeting = true;
        GetCursorPos(&greetAt);
        SetTimer(hwnd, kGreetTimer, kGreetPollMs, nullptr);
        return;
    }
    POINT pt;
    GetCursorPos(&pt);
    bool moved = std::abs(pt.x - greetAt.x) > kGreetSlack || std::abs(pt.y - greetAt.y) > kGreetSlack;
    if (!opened) greeting = false; // closed some other way
    else if (moved) greeting = false, Pinned() ? void() : Close(); // the mouse woke up: back up it goes, unless it's pinned open
    else SetTimer(hwnd, kGreetTimer, kGreetPollMs, nullptr);
}

void Drawer::KeyOpen() {
    if (opened && !Pinned()) {
        Close();
        return;
    }
    if (opened) { // pinned: the shortcut only takes the keyboard, the panel stays
        keys = true;
        keysFrom = GetForegroundWindow();
        SetForegroundWindow(hwnd);
        SetFocus(hwnd);
        return;
    }
    if (hidden) return;
    if (screensNow == 1) { // every screen: open on the one with the mouse
        POINT pt;
        GetCursorPos(&pt);
        HMONITOR m = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        if (m != mon && !dragging && spring.value <= 0.5f) {
            mon = m;
            FreeDev();
            Place();
            BuildStrips();
            SyncHide();
        }
    }
    Open();
    keys = true;
    keysFrom = GetForegroundWindow();
    SetForegroundWindow(hwnd); // the shortcut lets us take the keyboard: arrows, numbers and esc work at once
    SetFocus(hwnd);
}

void Drawer::Close() {
    SyncRailKeys(false);
    if (forcedUp) SetTimer(hwnd, kForcedTimer, kForcedCheckMs, nullptr); // brought up over a game: hidden again once it has gone up
    if (keys) { // the keyboard goes back where it was
        keys = false;
        if (GetForegroundWindow() == hwnd && keysFrom && IsWindow(keysFrom)) SetForegroundWindow(keysFrom);
    }
    ui.Unfocus();
    if (opened) trimOwed = true; // the pages' leftovers
    KillTimer(hwnd, kFollowTimer);
    if (cfg.gpuIdleSec > 0) SetTimer(hwnd, kReleaseTimer, (UINT)cfg.gpuIdleSec * 1000 + 1000, nullptr); // freed, or trimmed if the pill stays
    KillTimer(hwnd, kCloseTimer);
    KillTimer(hwnd, kPeekTimer);
    peeking = false;
    alarmBanner = drinkAsk = meetAsk = false;
    alarmHot = 0;
    alarmSnoozeR = alarmDismissR = {};
    opened = false;
    island = false; // the island retracts with the same spring, its shape stays until it's gone
    model.hexFocus = model.cityFocus = model.faceSearch = model.setSearch = false;
    ++model.pageVisit;
    model.nameFor = -1;
    model.field = Model::kFieldNone;
    model.fieldEdit.clear();
    model.alarmEditId = -1;
    model.CloseFace(); // what was typed in a widget is kept
    if (model.shelfField == Model::kShelfNote) model.CommitShelfNote(); // a note half typed is kept, like a city
    model.shelfField = Model::kShelfNone; // the search text stays for next time, the keyboard goes back
    ShelfClosed();
    Entry::Get().Drop(); // whatever was typed goes with the panel
    StagePrefs::Get().capture = 0; // a fullscreen key half picked is dropped with the panel
    model.clipKeyWhich = 0; // and a clip key
    model.CancelPass();
    SyncTyping(); // hand the keyboard back right away
    if (model.rememberPage && !pageAuto && page != model.lastPage) model.SetPref(model.lastPage, L"LastPage", page); // the next launch opens here too
    model.CloseBt(); // menus die with the panel
    model.CloseWifi();
    model.CloseSettings();
    model.CloseCal();
    model.SetLive(false, false);
    spring.target = 0;
    spring.damp = 0.92f; // near critical, retract without bounce
    Redraw();
}

void Drawer::ShowSettings() {
    Open();
    model.OpenSettings();
    Redraw();
}

void Drawer::Toggle() {
    if (opened && Pinned()) return; // pinned: it stays where it is
    if (opened) Close();
    else Open();
}

bool Drawer::Stays() const { return PillStays(model) || (model.pillDesk && deskView); }

void Drawer::SyncStay() {
    if (desk && desk->Up()) { // the long pill is the desktop's: no second one beside it
        if (island && !opened && !peeking && !MouseIn()) Close();
        stayWasAlways = false;
        SyncReserve();
        return;
    }
    bool always = Stays();
    if (always && !island && !peeking && !alarmBanner && !dragging && !hidden && !stage && !studio && !shotPick && !shotEdit && spring.value <= 0.5f) ShowIsland(); // the pill comes back by itself; not over the clip studio or a capture
    else if (!always && stayWasAlways && island && !MouseIn()) Close(); // always was just turned off, or an app came under it
    stayWasAlways = always;
    SyncReserve();
}

void Drawer::Answer() {
    if (hidden) return; // a game has this screen
    if (MouseIn()) { // still at the edge: what a hover there brings
        islandNext = AppBelow();
        if (!model.keyOnly && !(islandNext && model.appKeyOnly)) { // shortcut only, everywhere or over an app: a hover brings nothing, as below
            if (islandNext) ShowIsland();
            else Open();
            return;
        }
    }
    stayWasAlways = false; // the mouse moved on: the pill comes back here if something holds it up, without closing anything
    SyncStay();
}

bool Drawer::Settled() const {
    return !opened && !peeking && !alarmBanner && !dragging && !armed && !stage && !studio && !shotPick && !shotEdit && !(desk && desk->Editing()) && spring.value == spring.target;
}

void Drawer::LowMemory() {
    Log(L"memory is running low");
    model.clip.LowMemory(); // what a game's recording keeps goes to the disk from here
    if (!Settled()) return; // never under an open panel: it lets go as it closes
    if (!MainShown()) {
        if (ctx) FreeDev();
    } else if (!(devWide && RenewDev())) {
        TrimDev(); // the resting pill stays, as after a panel
    }
}

void Drawer::OnSecond() {
    RecTick(); // a recording's chip counts up
    if (!eco && wantH <= kStrip + 0.01f && GetTickCount64() - bornAt >= kWarmMs) sys::SetEco(eco = true); // the launch rush is over: closed, it goes back to the efficient cores
    if (alarmBanner && (drinkAsk || meetAsk)) {
        constexpr int64_t kMeetAfterSec = 120; // a meeting's banner goes this long after it started
        if (model.alarms.Ringing()) RingAlarm(); // an alarm outranks it, in the same banner
        else if (drinkAsk && GetTickCount64() - drinkAt > kDrinkShowMs) EndAlarmBanner();
        else if (meetAsk && std::time(nullptr) > meetNow.start + kMeetAfterSec) EndAlarmBanner();
        else if (meetAsk) { // its minutes count down
            int mins = (int)((meetNow.start - std::time(nullptr) + 59) / 60);
            if (mins != meetShown) meetShown = mins, Redraw();
        }
    } else if (alarmBanner && !model.alarms.Ringing()) EndAlarmBanner();
    else if (!opened && !alarmBanner && model.alarms.Ringing()) RingAlarm();
    MeetCheck();
    if (model.facesDue) {
        model.facesDue = false; // set again only if the page draws again
        Redraw();
    }
    SyncBoard();
    if (updatedDue && !opened && !peeking && !alarmBanner && !dragging && !stage && !studio && !greeting && !UnderFullscreen() && !Unseen() && !model.alarms.Ringing()) {
        constexpr DWORD kHereMs = 2000; // touched the mouse or keys this recently: someone's there to see it
        LASTINPUTINFO li = {sizeof(li)};
        if (GetLastInputInfo(&li) && GetTickCount() - li.dwTime < kHereMs && Peek(L"Astraeus updated", L"Now on version " APP_VER_W, glyph::Sparkle)) updatedDue = false;
    }
    if (Pinned() && !overFull && !opened && !hidden && !stage && !studio && !dragging && !peeking && !alarmBanner && !PlaceStale() && spring.value <= 0.5f) Open(); // pinned: back open after fullscreen, a re-dock or the player
    if (fullApp && !FullOn(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY))) fullApp = false; // the shell's "it's over" can go missing: never stay hidden on its word alone
    SyncHide(); // a fullscreen app on the panel's screen, or gone from it
    StayOnTop();
    if (++shadeTick >= kShadeSecs) shadeTick = 0, SampleShade();
    if (Clear() && island && !opened && ++inkTick >= kInkSecs) inkTick = 0, SampleInk();
    model.IdleSpectrum();
    if (model.PollShared()) Redraw(); // halobar changed the theme we wear: a showing pill or panel repaints, SyncLook crossfades
    if (model.haloReach != reachUsed && !opened && !dragging) Place(); // halobar's dock grew, shrank, came or went: the sidebar refits, never under the mouse
    SyncHud();
    RetryHud();
    if (deskOn != model.WatchesDesk()) WatchDesk(); // the switch in settings was flipped
    if (deskOn && (model.appsTheme != 0) != lookAppsOn) lookAppsOn = model.appsTheme != 0, OnDeskTimer(); // the over-apps theme: on now, not at the next window event
    if (deskOn && (model.appsTheme || model.AnyLong()) && !Unseen() && ++deskRecheck >= kDeskRecheckSecs) deskRecheck = 0, OnDeskTimer(false);
    SyncThemeNow();
    SyncEvery();
    MarkTick();
    SyncDesk();
    if (desk && !Unseen()) desk->Second(); // locked or dark: no screen reads and no refreshes for nobody
    for (auto& d : extraDesks) if (d && !Unseen()) d->Second();
    bool smallUp = island && model.pillAlways, longUp = desk && desk->Up();
    auto onPill = [&](int kind) { return (smallUp && (model.pillLeft == kind || model.pillRight == kind)) || (longUp && std::find(model.deskItems.begin(), model.deskItems.end(), kind) != model.deskItems.end()); };
    model.SetPillMeters(!Unseen() && onPill(Model::kWGpu), !Unseen() && (onPill(Model::kWCpu) || onPill(Model::kWRam))); // only while one shows: the gpu counter closes the moment none does
    if (++memTick >= kMemSecs) {
        memTick = 0;
        if (mem::Look()) LowMemory();
    }
    if (warmTrim && GetTickCount64() - bornAt >= kWarmMs && Settled()) warmTrim = trimOwed = false, gfx::GiveBack(); // what the launch left behind, once its rush is over: any sooner and the first frames fault it all back in
    if (!opened) {
        SyncStay();
        if (island && Bubble() != bubbleNow) Resize(wantH, false); // the bubble came or went: the live region follows
        if (island && !Unseen()) { // a still pill redraws only when what it shows changed: the minute, a widget, the bubble's time
            std::wstring sig = PillSig();
            if (sig != pillSig) {
                pillSig = std::move(sig);
                Redraw();
            } else if (model.pillMusic && model.vizOn && model.hasTrack && model.track.playing && *std::max_element(std::begin(islandBars), std::end(islandBars)) < kBarsWake) { // a silence let the bars rest: is the sound back
                float l = 0, r = 0;
                model.Levels(l, r);
                if (std::sqrt((l + r) / 2) > kBarsWake) Redraw();
            }
        }
        if (island && model.pillAlways && (model.pillLeft == Model::kWWeather || model.pillRight == Model::kWWeather)) model.Prefetch(); // a no-op while the forecast is fresh
        return;
    }
    model.ReadAudio(); // volume only matters when visible
    Redraw();
}

void Drawer::Dodge(UINT ms, HWND from) { // the pill steps out from under the mouse: a click lands on what it covered
    if (opened || dragging || stage) return;
    GetWindowRect(from ? from : hwnd, &dodgeAt);
    InflateRect(&dodgeAt, kDodgeSlackPx, kDodgeSlackPx);
    dodgeUntil = GetTickCount64() + ms;
    if (!dodging) {
        dodging = true;
        if (GetCapture() == hwnd) ReleaseCapture();
        KillTimer(hwnd, kHoverTimer);
        KillTimer(hwnd, kCloseTimer);
        armed = false;
        Resize(wantH, false); // the empty region
        AsideDesks(true); // the long pill too, on the desktop or over a maximized app
    }
    if (pillAway) KillTimer(hwnd, kDodgeTimer); // the shortcut brings it back, nothing else
    else SetTimer(hwnd, kDodgeTimer, kDodgeTickMs, nullptr); // ticks only while it's aside
}

void Drawer::DodgeTick() {
    if (!dodging || pillAway || scrollShot) return; // put away, or out of a scrolling capture's picture: it waits to be called back
    POINT p;
    GetCursorPos(&p);
    bool held = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
    if (held || GetTickCount64() < dodgeUntil || PtInRect(&dodgeAt, p)) { // still wanted out of the way
        SetTimer(hwnd, kDodgeTimer, kDodgeTickMs, nullptr);
        return;
    }
    EndDodge();
}

void Drawer::EndDodge() {
    KillTimer(hwnd, kDodgeTimer);
    if (!dodging) return;
    dodging = false;
    Resize(wantH, false); // its own region again
    AsideDesks(false);
    Redraw();
}

void Drawer::HoldAwayKey() { // the shortcut that puts the pill away, as picked in settings
    UnregisterHotKey(hwnd, kPillKey);
    model.awayKeyClash = false;
    int combo = model.awayKey;
    if (!(combo & 0xFF)) return; // none
    UINT mods = MOD_NOREPEAT | (combo & 0x100 ? MOD_CONTROL : 0) | (combo & 0x200 ? MOD_ALT : 0) | (combo & 0x400 ? MOD_SHIFT : 0);
    if (RegisterHotKey(hwnd, kPillKey, mods, combo & 0xFF)) return;
    model.awayKeyClash = true; // settings says so
    Log(L"the put-away shortcut is taken by another app: a middle click still puts the pill aside");
}

bool Drawer::AwayKeyOk(int combo) { // held everywhere, so never a key that's typed: ctrl or alt with it, or an f key
    UINT vk = combo & 0xFF;
    return (combo & 0x300) || (vk >= VK_F1 && vk <= VK_F24);
}

void Drawer::DodgeFrom(bool held, HWND from) {
    Dodge(held ? kDodgeHoldMs : kDodgeMs, from);
}

void Drawer::AsideDesks(bool on) {
    if (desk) desk->Aside(on);
    for (auto& p : extraDesks)
        if (p) p->Aside(on);
}

void Drawer::SetPage(int p) {
    pageAuto = false; // picked by hand, AutoPage marks its own after
    if (p == page || !model.HasPage(p)) return; // a page taken off the rail can't be gone to
    model.CloseBt();
    model.CloseWifi();
    model.CloseSettings();
    model.CloseCal();
    model.alarmEditId = -1;
    if (model.field == Model::kFieldAlarmLabel || model.field == Model::kFieldGameName || model.field == Model::kFieldClipName || model.field == Model::kFieldClipPhrase) { // its field is on the page being left
        model.field = Model::kFieldNone;
        model.fieldEdit.clear();
    }
    prevPage = page;
    page = p;
    pageT = 0;
    model.SetLive(opened, page == Model::kPgSystem, page == Model::kPgNetwork);
    Redraw();
}

bool Drawer::CanShowOver() const {
    QUERY_USER_NOTIFICATION_STATE state{};
    if (FAILED(SHQueryUserNotificationState(&state)) || state != QUNS_RUNNING_D3D_FULL_SCREEN) return true;
    HWND game = model.games.Window();
    return game && MonitorFromWindow(game, MONITOR_DEFAULTTONEAREST) != mon; // exclusive fullscreen owns its screen; another screen is free
}

bool Drawer::Peek(const std::wstring& title, const std::wstring& detail, int icon, int toPage, const std::wstring& art, const std::wstring& exe, bool force) {
    if ((overFull && !force) || alarmBanner) return false; // over a fullscreen app or active alarm, don't override; a game's own pill may
    if (force && (overFull || hidden) && !opened) { // a fullscreen app or video has this screen: brought up over it, without taking focus
        if (!CanShowOver()) return false; // the sound says it instead
        if (hidden && stage) return false; // the fullscreen player is astraeus' own: never covered
        if (hidden) {
            ShowWindow(hwnd, SW_SHOWNOACTIVATE);
            forcedUp = true;
        }
        SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    peekLevel = -1; // a notice, not the hud's bar
    peekLive = false, peekFile.clear(), peekShot.clear(), peekRec.clear(); // a download's pill says so after
    peekAct = kActNone, peekActHot = false, peekActR = {}; // a chip belongs to the pill it came with
    peekIcon = icon;
    peekTitle = title;
    peekDetail = detail;
    peekCover = art, peekExe = exe;
    if (opened) {
        if (!Pinned()) AutoPage(toPage); // already open, jump to notice page; pinned, it would yank the page from under you all day
        return true;
    }
    if ((hidden && !forcedUp) || !EnsureDev()) return false;
    island = islandLook = grow = false; // a notice replaces the island
    peeking = true;
    float reach = Side() ? kPeekSide : kPeekH; // on a side edge the banner needs room for its text
    Resize(reach + overshoot, true);
    spring.target = reach; // drop only a short banner
    spring.damp = model.reduceMotion ? 1.0f : 0.55f; // extra bouncy to catch the eye
    SetTimer(hwnd, kPeekTimer, model.notifyWatch.More() ? 3500 : 6000, nullptr); // auto retract after 6s, quicker when more are waiting
    Redraw();
    return true;
}

constexpr int kGameCueDelayMs = 1500; // the start sound waits for the game's own audio to come up

namespace {
constexpr wchar_t kClipRetry[] = L"Clip not saved: tap to try again";
constexpr UINT kClipRetryMs = 15000; // that pill stays longer: there's something to do about it

std::wstring ClipLength(int secs) { return secs >= 60 && secs % 60 == 0 ? std::to_wstring(secs / 60) + L" min" : std::to_wstring(secs) + L" s"; }

std::wstring ClipGame(const std::wstring& file) { // its folder has the game's name
    const size_t end = file.find_last_of(L'\\');
    if (end == std::wstring::npos || end == 0) return L"the game";
    const size_t from = file.find_last_of(L'\\', end - 1);
    return file.substr(from == std::wstring::npos ? 0 : from + 1, end - (from == std::wstring::npos ? 0 : from + 1));
}
}

ClipMark::Look Drawer::MarkLook() const {
    constexpr float kFill = 0.94f, kDot = 0.18f;
    const Theme t = Shell(); // solid under glass too: nothing is blurred over a game
    ClipMark::Look l;
    l.fill = t.bg, l.fill.a = kFill;
    l.edge = t.hairTop, l.dot = t.accent.Alpha(kDot), l.icon = t.accentHi, l.text = t.text, l.dim = t.textDim;
    l.scale = scale;
    return l;
}

namespace {
ClipMark::Words SavingMark(int secs, int after) { // secs: all of the clip, the after ones too
    if (after) return {ClipMark::kSaving, L"Clip on its way", L"Recording " + std::to_wstring(after) + L" s more"};
    return {ClipMark::kSaving, L"Saving the last " + ClipLength(secs), {}};
}

ClipMark::Words SavedMark(int secs) { return {ClipMark::kSaved, L"Clip saved  ·  " + ClipLength(secs), {}}; }
}

void Drawer::MarkTick() {
    constexpr int kMarkAfterSecs = 5; // recording has just begun and the game is busy: not then
    if (!model.clip || !model.clipMark) {
        markSecs = 0;
        return saveMark.Rest();
    }
    if (!(overFull || hidden) || ++markSecs < kMarkAfterSecs) return; // the pill can be seen: it says it
    markSecs = kMarkAfterSecs;
    const int secs = model.clipSecs + model.clipAfter;
    std::vector<ClipMark::Words> all = {SavingMark(secs, model.clipAfter), SavedMark(secs)};
    if (const int most = model.ClipKeep() + model.clipAfter; most != secs) { // the long clip's key is set
        if (!model.clipAfter) all.push_back(SavingMark(most, 0)); // else it's the same words
        all.push_back(SavedMark(most));
    }
    saveMark.Ready(std::move(all), MarkLook());
}

bool Drawer::ClipNews(const ClipMark::Words& w, bool mute) {
    if (opened || peeking || alarmBanner || !(overFull || hidden)) return false; // the pill can be seen, or is up already
    if (hidden && stage) return true; // the fullscreen player is astraeus' own: never covered
    if (model.clipMark && CanShowOver()) saveMark.Show(w, MarkLook(), mon, edgeNow, model.reduceMotion != 0);
    else if (mute) sys::cues::Play(sys::cues::kFailed, model.cueStyle, model.cueVol); // it can't be seen: heard instead
    return true;
}

void Drawer::ClipStarted(int secs, int after) { // the key was heard. nothing is called saved before the file is there
    const GameLog::Session& s = model.games.Now();
    const std::wstring& name = model.clip.FromLast() ? model.clip.LastName() : s.name; // another game may have begun since the one it's of
    const std::wstring of = name.empty() ? std::wstring(L"the game") : name;
    const bool same = name == s.name;
    if (ClipNews(SavingMark(secs, after), false)) return; // the saved clip is heard
    Peek(after ? std::wstring(L"Clip on its way") : L"Saving the last " + ClipLength(secs), after ? L"Recording " + std::to_wstring(after) + L" s more, then " + ClipLength(secs) + L" of " + of : of, glyph::Pad, Model::kPgGames, same ? s.cover : std::wstring(), same ? s.exe : std::wstring(), true);
}

void Drawer::ClipDone(bool saved, const std::wstring& text) {
    model.clipsSaving = (std::max)(model.clipsSaving - 1, 0);
    if (saved) { // the finished file is on the disk
        model.lastClip = text;
        model.clipSavedAt = GetTickCount64();
        ++model.clipsEpoch;
        constexpr double kNearly = 0.25; // a clip opens on a keyframe, a little before what was asked for
        const int secs = (std::max)((int)(sys::clip::SavedSecs(text) + kNearly), 1);
        const std::wstring game = ClipGame(text);
        const GameLog::Session& s = model.games.Now();
        const bool same = sys::clips::SafeName(s.name) == game;
        if (same) model.games.AddClip(); // not the game that began since
        model.clipNot.clear();
        sys::cues::Play(sys::cues::kClipSaved, model.cueStyle, model.cueVol); // always: in a game the pill may not be seen
        if (!ClipNews(SavedMark(secs), false))
            Peek(L"Clip saved", ClipLength(secs) + L" of " + game + (sys::clip::SavedMute(text) ? L", the game gave no sound" : L""), glyph::Pad, Model::kPgGames, same ? s.cover : std::wstring(), same ? s.exe : std::wstring(), true); // takes the place of the one that said it was being saved
    } else {
        model.clipNot = L"Clip not saved. " + text, model.clipNotAt = GetTickCount64();
        const bool held = sys::clip::Held() > 0, again = held && !model.keyOnly; // there a tap does nothing
        sys::cues::Play(sys::cues::kFailed, model.cueStyle, model.cueVol);
        if (ClipNews({ClipMark::kFailed, held ? L"Not saved: the next save tries again" : L"Clip not saved", text}, false)) {} // a mark can't be tapped, but the key writes the kept ones too
        else if (Peek(again ? kClipRetry : L"Clip not saved", text, glyph::Pad, Model::kPgGames, {}, {}, true) && again && !opened) SetTimer(hwnd, kPeekTimer, kClipRetryMs, nullptr);
    }
    if (opened && page == Model::kPgGames) Redraw();
}

void Drawer::AskGame() {
    const std::wstring& exe = model.games.AskExe();
    if (!model.gamePill || exe.empty()) return;
    if (Peek(model.games.AskName(), L"Record clips of this?", glyph::Pad, Model::kPgGames, {}, exe, true)) peekAct = kActRecord, peekActId = exe; // never by itself: only the chip marks it
}

void Drawer::PeekAnswer() {
    const int act = peekAct;
    const std::wstring id = peekActId;
    peekAct = kActNone, peekActHot = false, peekActR = {};
    if (act == kActNotGame) {
        const std::wstring name = peekTitle;
        model.NotAGame(id);
        Peek(name, L"Not a game: it won't be recorded", glyph::Close, Model::kPgGames, {}, {}, true); // the games page lists it as hidden, to bring back
    } else if (act == kActRecord && id == model.games.AskExe()) {
        model.games.Mark(id, model.games.AskName()); // the next second starts its session and its own pill
        Peek(model.games.AskName(), L"Its clips are recorded from now on", glyph::Pad, Model::kPgGames, {}, id, true);
    }
    Redraw();
}

void Drawer::GameEvent(int event) {
    if (event == GameLog::kAsk) {
        AskGame();
        return;
    }
    bool started = event == GameLog::kStarted;
    if (!started && !opened) afterGame = true;
    const GameLog::Session& s = started ? model.games.Now() : model.games.Last();
    bool seen = false;
    if (started ? model.gamePill : model.gameSummary) seen = Peek(s.name, started ? L"Game detected" : L"Played " + GameLog::Span(s.secs), glyph::Pad, Model::kPgGames, s.cover, s.exe, true); // over a fullscreen app too: it's the game's own news
    if (started && seen) peekAct = kActNotGame, peekActId = s.id; // a program taken for a game by mistake is put right from its own pill
    if ((started ? model.cueOn : model.cueOff) && (model.cueAlways || !seen)) // a game holding the whole screen hides the pill: the sound says it instead
        sys::cues::Play(started ? sys::cues::kGameOn : sys::cues::kGameOff, model.cueStyle, model.cueVol, started ? kGameCueDelayMs : 0); // a game opening its audio as it starts can cut off a sound already playing: this one waits for it
    if (opened && page == Model::kPgGames) Redraw();
}

void Drawer::RingAlarm() {
    if (!model.alarms.Ringing()) return;
    SyncHide(); // make sure fullscreen apps don't keep hwnd hidden
    if (opened) {
        SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        Redraw();
        return;
    }
    if (!EnsureDev()) return;
    drinkAsk = meetAsk = false;
    BannerDown();
}

namespace {
std::wstring Bytes(double b) { // 845 KB, 12.4 MB, 1.21 GB
    constexpr double kK = 1024;
    wchar_t s[32];
    if (b < kK * kK) swprintf_s(s, L"%.0f KB", b / kK);
    else if (b < kK * kK * kK) swprintf_s(s, b < 10 * kK * kK ? L"%.1f MB" : L"%.0f MB", b / (kK * kK));
    else swprintf_s(s, L"%.2f GB", b / (kK * kK * kK));
    return s;
}
}

void Drawer::DownloadNews(bool finished) {
    constexpr UINT kLiveMs = 2500; // its pill stays while the download keeps coming, and goes this long after it stops
    if (!model.downloadPill || model.quiet || opened || model.HaloHas(Model::kLiveDownload)) return; // open, the panel isn't pulled to another page for it
    sys::downloads::Done d;
    if (finished && model.downloads.TakeDone(d)) {
        if (Peek(L"Downloaded", d.name, glyph::DownloadDone)) peekFile = d.path; // a tap shows it in its folder
        return;
    }
    std::vector<sys::downloads::Going> going = model.downloads.Now();
    if (going.empty()) return;
    const sys::downloads::Going& g = *std::max_element(going.begin(), going.end(), [](const auto& a, const auto& b) { return a.perSec < b.perSec; }); // the one coming fastest
    std::wstring detail = Bytes((double)g.bytes);
    if (g.perSec > 0) detail += L"  ·  " + Bytes(g.perSec) + L"/s";
    if (going.size() > 1) detail += L"  ·  " + std::to_wstring(going.size()) + L" downloads";
    if (peeking && peekLive) { // already up: it follows along
        peekTitle = g.name, peekDetail = detail;
        SetTimer(hwnd, kPeekTimer, kLiveMs, nullptr);
        Redraw();
    } else if (g.name != dlLast && Peek(g.name, detail, glyph::Drop)) { // once per download: put away, it doesn't come back
        dlLast = g.name, peekLive = true;
        SetTimer(hwnd, kPeekTimer, kLiveMs, nullptr);
    }
}

bool Drawer::AskMeet(const sys::cal::Event& ev) {
    if (alarmBanner || opened || peeking || dragging || stage || studio || shotPick || shotEdit || UnderFullscreen() || Unseen() || model.alarms.Ringing() || !EnsureDev()) return false; // busy, away, or something else has the screen: asked again shortly
    drinkAsk = false, meetAsk = true;
    meetNow = ev;
    meetShown = -1;
    BannerDown();
    return true;
}

void Drawer::MeetCheck() {
    constexpr int64_t kLeadSec = 5 * 60, kLateSec = 60; // told this long before it starts, and still told if it began a moment ago
    constexpr int kLookEvery = 10; // seconds between looks
    constexpr size_t kSaidMost = 64;
    if (!model.meetPill || model.HaloHas(Model::kLiveMeet)) return;
    ULONGLONG tick = GetTickCount64();
    if (model.cals.Linked() && tick - meetSynced > (ULONGLONG)sys::cal::Calendars::kEvery * 1000) { // kept fresh in the background while reminders are on
        meetSynced = tick;
        model.cals.Sync(hwnd, WM_APP_CAL, sys::cal::Calendars::kEvery);
    }
    if (++meetTick < kLookEvery) return;
    meetTick = 0;
    int64_t now = std::time(nullptr);
    for (const sys::cal::Event& ev : model.cals.Upcoming(now - kLateSec, now + kLeadSec)) {
        std::pair<int64_t, std::wstring> key{ev.start, ev.title};
        if (std::find(meetSaid.begin(), meetSaid.end(), key) != meetSaid.end()) continue;
        if (!model.quiet && !AskMeet(ev)) break; // can't show now: the next look tries again; do not disturb lets it pass
        meetSaid.push_back(std::move(key));
        if (meetSaid.size() > kSaidMost) meetSaid.erase(meetSaid.begin());
        break;
    }
}

bool Drawer::AskDrink() {
    if (alarmBanner || opened || peeking || dragging || stage || studio || shotPick || shotEdit || UnderFullscreen() || Unseen() || model.alarms.Ringing() || !EnsureDev()) return false; // busy, away, or something else has the screen
    drinkAsk = true;
    drinkAt = GetTickCount64();
    BannerDown();
    return true;
}

void Drawer::BannerDown() {
    island = islandLook = grow = peeking = false;
    alarmBanner = alarmLook = true;
    alarmHot = 0;
    alarmSnoozeR = alarmDismissR = {};
    KillTimer(hwnd, kHoverTimer);
    KillTimer(hwnd, kCloseTimer);
    KillTimer(hwnd, kReleaseTimer);
    KillTimer(hwnd, kPeekTimer);
    if (model.Glassy()) SampleBehind();
    SampleInk();
    float reach = Side() ? kAlarmSide : kAlarmH;
    Resize(reach + overshoot, true);
    spring.target = reach;
    spring.damp = model.reduceMotion ? 1.0f : 0.55f;
    SyncDesk();
    Redraw();
}

void Drawer::EndAlarmBanner() {
    alarmBanner = drinkAsk = meetAsk = false;
    alarmHot = 0;
    alarmSnoozeR = alarmDismissR = {};
    Close();
    SyncHide();
    SyncStay();
    SyncDesk();
}

void Drawer::StartDrag(float y) {
    if (!EnsureDev()) return;
    dragging = true;
    pressTo = spring.target; // remember if it was closed, for tap-to-open
    dragOff = (std::max)(spring.value, 0.0f) - y; // grab point offset so panel doesn't jump
    dragY0 = dragY = y;
    dragT = Seconds();
    dragVel = 0;
    spring.vel = 0; // finger takes over from spring
    KillTimer(hwnd, kCloseTimer);
    KillTimer(hwnd, kHoverTimer); // the hover's pending open would fight the drag; armed stays, no re-arm until the mouse leaves
    Resize(Depth() + overshoot, true); // full size so drag isn't clipped
    Redraw();
}

void Drawer::MoveDrag(float y) {
    double now = Seconds();
    double dt = now - dragT;
    if (dt > 0) dragVel = dragVel * 0.3f + (float)((y - dragY) / dt) * 0.7f; // smoothed velocity, favors latest sample
    dragY = y;
    dragT = now;
    spring.value = Rubber(dragOff + y); // panel follows cursor directly
    Redraw();
}

void Drawer::EndDrag() {
    if (!dragging) return;
    dragging = false;
    if (std::fabs(dragY - dragY0) < kTap) { // barely moved, treat as click
        if (pressTo <= 0) Open(); // click on strip opens
        Redraw();
        return;
    }
    if (Seconds() - dragT > 0.12) dragVel = 0; // paused before release, no fling
    bool open = dragVel > kFling || (dragVel > -kFling && spring.value > Depth() * kOpenAt); // fling wins, else by position
    spring.vel = dragVel; // hand off momentum to spring
    if (open) Open();
    else Close();
}

namespace {
void PerfWrite(const wchar_t* line) { // perf.log beside the exe
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring path(exe);
    path = path.substr(0, path.find_last_of(L'\\')) + L"\\perf.log";
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"a, ccs=UTF-8") == 0 && f) {
        fputws(line, f);
        fclose(f);
    }
}
}

void Drawer::Log(const wchar_t* what) const {
    if (!cfg.perfLog) return;
    MONITORINFOEXW mi = {};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);
    RECT w = {};
    GetWindowRect(hwnd, &w);
    wchar_t line[512];
    _snwprintf_s(line, _TRUNCATE, L"[screen] %s: on %s (%ld,%ld %ldx%ld) scale %.2f, mode %s '%s', window %ld,%ld %ldx%ld, %s%s%s, %zu strips\n", what,
               mi.szDevice, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
               scale, screensNow ? L"every" : L"one", screenNow.c_str(), w.left, w.top, w.right - w.left, w.bottom - w.top,
               IsWindowVisible(hwnd) ? L"visible" : L"HIDDEN", fullApp ? L", fullscreen notice" : L"", hidden ? L", hidden for fullscreen" : L"",
               strips.size());
    OutputDebugStringW(line);
    PerfWrite(line);
}

double Drawer::OnRefresh(double from) const {
    constexpr double kPast = 0.001; // just after the refresh: the whole of it is left to draw in
    double period = 1 / hz, base = lastFrame;
    DWM_TIMING_INFO ti = {sizeof(ti)};
    if (SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &ti)) && ti.qpcRefreshPeriod > 0 && ti.qpcVBlank > 0)
        period = QpcSeconds((double)ti.qpcRefreshPeriod), base = QpcSeconds((double)ti.qpcVBlank) + kPast;
    return base + std::ceil((from - base) / period) * period;
}

void Drawer::ArmGlass(UINT refreshes) { // counted from the frame's start: timed from its end, each one lasted its refreshes and its own drawing, and slid against the screen
    double want = lastFrame + (refreshes - 0.5) / hz; // half a refresh early: a late wake-up doesn't push it on to the next one
    double at = OnRefresh((std::max)(want, Seconds()));
    LARGE_INTEGER due;
    due.QuadPart = -(LONGLONG)((std::max)(0.0, at - Seconds()) * 1e7); // relative, 100 ns units; zero is already due
    SetWaitableTimer(frameWait, &due, 0, nullptr, nullptr, FALSE);
}

void Drawer::Govern(bool fast, double gap) {
    bool steady = fast && lastFast && gap > 0 && gap < 3.5 * fastSync / hz; // unbroken animation only; one long stall (a disk hiccup, a drag) isn't the machine's pace
    lastFast = fast;
    if (!steady || hz < 50) return;
    ++framesSeen;
    if (gap > 1.5 * fastSync / hz) ++framesLate;
    if (framesSeen < 90) return; // judge a window of frames, not one
    double now = Seconds();
    if (fastSync == 1 && framesLate * 2 > framesSeen) { // most frames late: a steady lower rate looks smoother than a stuttering high one
        fastSync = hz > 100 ? (UINT)std::lround(hz / 60) : 2;
        syncRetry = now + 30;
        Log(L"animation stepped down, frames were landing late");
    } else if (fastSync > 1 && now > syncRetry) { // a while on: maybe it was only busy, try full rate again
        fastSync = 1;
    }
    framesSeen = framesLate = 0;
}

void Drawer::Perf(double drawSec) {
    double now = Seconds();
    ++perfN;
    perfDraw += drawSec;
    if (perfT0 == 0) perfT0 = now;
    if (now - perfT0 < 5) return;
    wchar_t line[256];
    swprintf_s(line, L"%.0f frames/s, %.2f ms avg draw, %.1f%% of a core | why: spring %d drag %d ui %d theme %d ambient %d input %d\n",
               perfN / (now - perfT0), perfDraw * 1000 / perfN, perfDraw * 100 / (now - perfT0),
               perfWhy[0], perfWhy[1], perfWhy[2], perfWhy[3], perfWhy[4], perfWhy[5]);
    for (int& n : perfWhy) n = 0;
    OutputDebugStringW(line);
    PerfWrite(line);
    perfT0 = now;
    perfN = 0;
    perfDraw = 0;
}

float Drawer::Rubber(float raw) const {
    if (raw <= 0) return 0;
    float full = Depth();
    if (raw <= full) return raw;
    float over = raw - full;
    return full + overshoot * 0.8f * (1 - std::exp(-over / (overshoot * 2))); // rubber band past full height, caps at 80% of overshoot
}

LRESULT CALLBACK Drawer::Proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) { // stash this ptr from CreateWindowEx
        auto* self = (Drawer*)((CREATESTRUCTW*)lp)->lpCreateParams;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)self);
        self->hwnd = hwnd; // set early, msgs arrive before Create returns
    }
    auto* self = (Drawer*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    return self ? self->Handle(msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT Drawer::Handle(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE; // clicks never steal focus from user's app
    case WM_MOUSEMOVE: {
        D2D1_POINT_2F p = ToDip(lp);
        TrackLeave();
        if (dragging) {
            MoveDrag(DepthOf(p));
            return 0;
        }
        if (alarmBanner && !opened) {
            int nextHot = Inside(alarmSnoozeR, p) ? 1 : Inside(alarmDismissR, p) ? 2 : 0;
            if (nextHot != alarmHot) alarmHot = nextHot, Redraw();
            return 0;
        }
        if (!opened && (island || peeking) && (GetAsyncKeyState(VK_MENU) & 0x8000)) { // alt held over the pill: it steps aside for a click on what it covers
            Dodge(kDodgeHoldMs);
            return 0;
        }
        if (peeking) { // a notification pill: a click opens the panel, hovering only lights it
            TrackLeave();
            if (const bool hot = peekAct != kActNone && !opened && Inside(peekActR, p); hot != peekActHot) peekActHot = hot, Redraw();
            return 0;
        }
        if (!opened && !islandLook && spring.value < 1) { // on the closed strip; the island handles its own hover
            if (cfg.hoverOpen && !armed) {
                armed = true; // once per hover, even when nothing is going to open
                islandNext = AppBelow(); // one check per hover, nothing polls
                if (model.keyOnly || (islandNext && model.appKeyOnly)) return 0; // only the shortcut opens it: everywhere, or over an app
                EnsureDev(); // warm up gpu during hover delay
                SetTimer(hwnd, kHoverTimer, islandNext ? (UINT)model.appHoverMs : (UINT)cfg.hoverMs, nullptr); // open only if mouse lingers
            }
            return 0;
        }
        KillTimer(hwnd, kCloseTimer); // back inside, cancel pending close
        if (islandLook && !islandHot) { // entering the island: light up its expand hint
            islandHot = true;
            Redraw();
        }
        // while a pill shows, the panel only ever opens on a click: hovering the pill never drops it
        input.mouse = p;
        D2D1_POINT_2F org = BodyOrg((std::clamp)(spring.value, 0.0f, Depth() + overshoot)); // panel space as the frame draws it, on every edge
        D2D1_POINT_2F local = {p.x - org.x, p.y - org.y};
        bool onRail = opened && Inside(RailBox(), local);
        if (ui.Captured() || ui.HitAt(local) != ui.Hovered() || onRail != railHot) Redraw(); // hover target changed, or the rail's arrow keys come or go
        return 0;
    }
    case WM_MOUSELEAVE:
        tracking = false;
        KillTimer(hwnd, kHoverTimer);
        armed = false;
        islandHot = false;
        alarmHot = 0;
        if (peekActHot) peekActHot = false, Redraw();
        input.mouse = {-1e6f, -1e6f}; // park offscreen to clear hover
        SyncRailKeys(false); // off the panel: the arrows go back at once, not on the next frame
        if ((opened || island) && !dragging && GetCapture() != hwnd && !(opened && Pinned())) { // pinned: it stays open
            bool pill = island && !opened;
            if (!(pill && Stays())) // always: the pill stays put
                SetTimer(hwnd, kCloseTimer, pill ? model.IslandLingerMs((UINT)cfg.closeMs) : (UINT)cfg.closeMs, nullptr); // close after grace period, the pill can linger
        }
        ReleaseLater(); // brushed the strip without opening: the hover warm-up made a device
        Redraw();
        return 0;
    case WM_TIMER:
        KillTimer(hwnd, wp); // all timers are one-shot
        if (wp == kCapTimer) { // the panel has gone, or a screenshot's delay ran out: the screens are caught now
            CapGrab();
            return 0;
        }
        if (wp == kDodgeTimer) {
            DodgeTick();
            return 0;
        }
        if (wp == kFollowTimer) { // open, every screen mode: the cursor crossed to another screen, the panel goes with it
            POINT pt;
            GetCursorPos(&pt);
            HMONITOR m = MonitorFromPoint(pt, MONITOR_DEFAULTTONULL);
            if (opened && !dragging && m && m != mon) {
                followTo = m;
                Close(); // up here, then down there once it's out of sight
            } else if (opened) {
                SetTimer(hwnd, kFollowTimer, kFollowMs, nullptr);
            }
            return 0;
        }
        if (wp == kPasteTimer) { // the app in front has the keyboard back: send it ctrl+v
            HWND to = pasteTo;
            pasteTo = nullptr;
            if (to && GetForegroundWindow() == to) { // moved on meanwhile: it stays on the clipboard, nothing is typed elsewhere
                INPUT in[4] = {};
                for (INPUT& i : in) i.type = INPUT_KEYBOARD;
                in[0].ki.wVk = in[3].ki.wVk = VK_CONTROL;
                in[1].ki.wVk = in[2].ki.wVk = 'V';
                in[2].ki.dwFlags = in[3].ki.dwFlags = KEYEVENTF_KEYUP;
                SendInput(4, in, sizeof(INPUT));
            }
            return 0;
        }
        if (wp == kAdoptTimer) { // the strip on another screen was held: is the mouse still at that screen's edge
            HMONITOR m = adoptTo;
            adoptTo = nullptr;
            POINT pt;
            GetCursorPos(&pt);
            bool there = false;
            for (HWND s : strips) {
                RECT r;
                if (GetWindowRect(s, &r) && MonitorFromWindow(s, MONITOR_DEFAULTTONULL) == m && (InflateRect(&r, 2, 2), PtInRect(&r, pt))) there = true; // brushed past and gone: stays put
            }
            if (there && island && !opened && !dragging && !peeking && !stage) {
                followTo = m;
                followCall = true;
                Close(); // up on this screen, then it answers on that one
                Log(L"pill called from another screen");
            }
            return 0;
        }
        if (wp == Model::kCalWaitTimer) { // the calendar link never came
            model.StopCalWait();
            Redraw();
            return 0;
        }
        if (wp == kLongTimer) { // lingers as the small pill would, for as long as the mouse is on it or something holds it up
            bool onAnyDesk = (desk && desk->MouseOn()) || std::any_of(extraDesks.begin(), extraDesks.end(), [](const auto& p) { return p && p->MouseOn(); });
            if (longHeld && (Stays() || onAnyDesk || MouseIn())) SetTimer(hwnd, kLongTimer, model.IslandLingerMs((UINT)cfg.closeMs), nullptr);
            else longHeld = false, SyncDesk();
            return 0;
        }
        if (wp == kDeskTimer) {
            OnDeskTimer();
            return 0;
        }
        if (wp == kGreetTimer) {
            OnGreetTimer();
            return 0;
        }
        if (wp == kFullTimer) { // the shell said fullscreen: is there really one in front?
            OnFullTimer();
            return 0;
        }
        if (wp == kDevTimer) { // try the device again: the frame picks up where it left off
            needsFrame = true;
            return 0;
        }
        if (wp == kHoverTimer) {
            armed = false;
            if (dragging || alarmBanner || GetCapture() == hwnd) {} // a press on the strip or active alarm holds priority
            else if (!MouseIn()) ReleaseLater();
            else if (islandNext) ShowIsland(); // an app below: the pill first, a tap opens the panel
            else Open();
        } else if (wp == kCloseTimer) {
            if (!dragging && GetCapture() != hwnd && !MouseIn() && !(island && !opened && Stays()) && !(opened && Pinned()) && !(alarmBanner && !opened) && tourStep < 0) Close(); // the tour keeps it open until it's done
        } else if (wp == kTrimTimer) {
            if (island && !opened && !peeking && !alarmBanner && !dragging && !(devWide && RenewDev()) && trimOwed) trimOwed = false, gfx::GiveBack(); // a resting pill, only its bars move: idle pages go back; after the panel, a fresh device too. d2d's caches stay: cleared under live brushes, the media page's glows came back flat
        } else if (wp == kReleaseTimer) {
            if (!opened && !peeking && !alarmBanner && spring.value <= 0) FreeDev(); // free gpu after idle
            else if (!opened && !peeking && !alarmBanner && !dragging && !(devWide && RenewDev())) TrimDev(); // the pill keeps drawing on a fresh device; if one can't be made, the old one just drops its caches
        } else if (wp == kForcedTimer) {
            if (forcedUp && hidden && !opened && !peeking && spring.value <= 0.02f) { // the game's pill has gone up: the game has its screen back
                forcedUp = false;
                ShowWindow(hwnd, SW_HIDE);
                FreeDev();
            } else if (forcedUp && hidden) {
                SetTimer(hwnd, kForcedTimer, kForcedCheckMs, nullptr); // still showing: looked at again shortly
            } else {
                forcedUp = false;
            }
        } else if (wp == kPeekTimer) {
            if (peeking) Close();
            if (forcedUp) SetTimer(hwnd, kForcedTimer, kForcedCheckMs, nullptr);
            if (model.notifyWatch.More()) PostMessageW(hwnd, WM_APP_NOTIFY, 0, 0); // next in line
        }
        return 0;
    case WM_LBUTTONDOWN: {
        if (alarmBanner && !opened) { // ringing alarm banner buttons always work, even with keyOnly active
            D2D1_POINT_2F p = ToDip(lp);
            if (meetAsk) {
                if (Inside(alarmSnoozeR, p)) EndAlarmBanner();
                else if (Inside(alarmDismissR, p)) {
                    if (!meetNow.link.empty()) sys::OpenUri(meetNow.link.c_str());// the call opens in its own app or the browser
                    EndAlarmBanner();
                }
            } else if (drinkAsk) {
                if (Inside(alarmSnoozeR, p)) faces::state::WaterLater(kDrinkSnoozeSec), EndAlarmBanner();
                else if (Inside(alarmDismissR, p)) faces::state::WaterAdd(1), EndAlarmBanner();
            } else if (Inside(alarmSnoozeR, p) && model.SnoozeAlarm()) EndAlarmBanner();
            else if (Inside(alarmDismissR, p) && model.DismissAlarm()) EndAlarmBanner();
            return 0;
        }
        if (peeking && !opened && peekAct != kActNone && Inside(peekActR, ToDip(lp))) { // the pill's chip answers it, like the alarm's buttons: even with the shortcut only
            PeekAnswer();
            return 0;
        }
        if (!opened && model.keyOnly) return 0; // only the shortcut opens it: a click on the strip, the pill or a notification does nothing
        if (peeking && !opened && (!peekShot.empty() || !peekRec.empty())) { // a capture's pill: the picture into the editor, the recording into the studio
            std::wstring shot = peekShot, rec = peekRec;
            peekShot.clear(), peekRec.clear();
            Close();
            if (!shot.empty()) OpenShot(shot);
            else OpenStudio(rec);
            return 0;
        }
        if (peeking && !opened && peekTitle == kClipRetry) { // a clip that couldn't be written: once more, it's kept for a minute
            if (const int n = sys::clip::Again(); n > 0) {
                model.clipsSaving += n;
                Peek(L"Saving clip", L"Trying again", glyph::Pad, Model::kPgGames, {}, {}, true);
            } else {
                Peek(L"Clip not saved", L"It couldn't be kept any longer", glyph::Pad, Model::kPgGames, {}, {}, true);
            }
            return 0;
        }
        if (peeking && !opened && !peekFile.empty()) { // a finished download's pill: its file, picked out in its folder
            std::wstring arg = L"/select,\"" + peekFile + L"\"";
            ShellExecuteW(nullptr, L"open", L"explorer.exe", arg.c_str(), nullptr, SW_SHOWNORMAL);
            Close();
            return 0;
        }
        if ((island || peeking) && !opened) { // tap a pill: the full panel grows out of it
            if (island && Bubble() && Inside(BubbleBox(), ToDip(lp))) { // the bubble: straight to the tool that runs
                int act = model.Activity();
                model.toolTab = act == Model::kActWatch ? 1 : act == Model::kActFocus ? 2 : 0;
                if (page != Model::kPgTools && model.HasPage(Model::kPgTools)) prevPage = page, page = Model::kPgTools, pageT = 1, pageAuto = true;
                pageSet = true;
            }
            Open();
            return 0;
        }
        D2D1_POINT_2F p = ToDip(lp);
        if (!opened && spring.value < 1 && model.appKeyOnly && AppBelow()) return 0; // over an app with shortcut only: the bare strip opens nothing
        SetCapture(hwnd); // keep getting moves outside window while held
        if (!opened && spring.value < 1) {
            StartDrag(DepthOf(p)); // pull out from the strip
            return 0;
        }
        if (input.released && !dragging) Frame(); // the last release hasn't had its frame yet: deliver it first, or its widget still holds the mouse and this press goes nowhere
        input.mouse = p;
        input.pressPos = p;
        input.pressed = true;
        input.down = true;
        Frame(); // run ui now to see what was hit
        if (ui.FreePress() && !Pinned()) StartDrag(DepthOf(p)); // press on empty area drags panel; pinned, it doesn't move
        return 0;
    }
    case WM_LBUTTONUP:
        if (dragging) {
            ReleaseCapture();
            EndDrag();
            return 0;
        }
        input.mouse = ToDip(lp);
        input.released = true;
        input.down = false;
        ReleaseCapture();
        Redraw();
        if (!MouseIn() && opened && !Pinned()) SetTimer(hwnd, kCloseTimer, (UINT)cfg.closeMs, nullptr); // released outside, leave was suppressed by capture
        return 0;
    case WM_CAPTURECHANGED:
        if (dragging) EndDrag(); // capture stolen, finish drag cleanly
        if (input.down) { // synthesize release so widgets don't stick
            input.down = false;
            input.released = true;
            Redraw();
        }
        return 0;
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL: {
        float notches = GET_WHEEL_DELTA_WPARAM(wp) / (float)WHEEL_DELTA; // in notches
        POINT sp = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}; // wheel messages carry screen coordinates
        ScreenToClient(hwnd, &sp);
        D2D1_POINT_2F p = {sp.x / scale, sp.y / scale};
        D2D1_POINT_2F org = BodyOrg((std::clamp)(spring.value, 0.0f, Depth() + overshoot));
        bool rail = opened && Inside(RailBox(), {p.x - org.x, p.y - org.y}); // the rail as the frame draws it, any edge or layout
        if (msg == WM_MOUSEHWHEEL && opened && !rail) return 0; // a sideways swipe means pages only over the rail
        if (msg == WM_MOUSEHWHEEL && !opened && (island || peeking)) { // flicked sideways: a notice is put away, the pill steps aside
            ULONGLONG now = GetTickCount64();
            if (now - wheelAt > kWheelRestMs) flick = 0; // a new swipe
            wheelAt = now;
            flick += notches;
            if (std::fabs(flick) < 1) return 0; // a trackpad sends slivers
            flick = 0;
            if (peeking) Close();
            else Dodge(kDodgeMs);
            return 0;
        }
        if (rail || (island && !opened)) {
            WheelPages(msg == WM_MOUSEHWHEEL ? notches : -notches); // wheel down or swipe right: the next page
            return 0;
        }
        input.wheel += notches; // accumulates till next frame
        Redraw();
        return 0;
    }
    case WM_SETCURSOR:
        SetCursor(LoadCursorW(nullptr, hand ? IDC_HAND : IDC_ARROW)); // hand set by ui over clickables
        return TRUE;
    case kBarMsg: // pinned: the shell moved bars around, or a fullscreen app came
        if (wp == ABN_POSCHANGED && barOn) Reserve(true, true);
        return 0;
    case WM_DPICHANGED:
    case WM_DISPLAYCHANGE:
        boards.clear(); // the dashboards are rebuilt for the new screens on the next second
        sys::ForgetScreenIds();
        FreeDev(); // swapchain size/dpi stale, rebuild lazily
        twinSplit = -1; // a fullscreen pair looks again for its other screen
        if (!screensNow) mon = sys::FindScreen(screenNow); // the picked screen may have just been plugged back in
        model.screenList.clear(); // settings re-reads the monitors next frame
        Place();
        BuildStrips(); // screens may have come or gone
        SyncDeskPills();
        if (desk) desk->OnDisplayChange(model.deskEveryScreen ? MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY) : mon);
        for (auto& d : extraDesks) if (d) d->OnDisplayChange(d->Screen());
        Log(msg == WM_DPICHANGED ? L"dpi changed" : L"displays changed");
        return 0;
    case WM_SETTINGCHANGE:
        if (wp == SPI_SETWORKAREA) {
            Place();
            if (desk) desk->OnDisplayChange(model.deskEveryScreen ? MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY) : mon);
            for (auto& d : extraDesks) if (d) d->OnDisplayChange(d->Screen());
            Redraw(); // a taskbar came, went or changed size: the sidebar fits the new room
        }
        model.ReadAccess(); // high contrast or the text size may be what changed
        if (model.HighContrast() != theme::Contrast() || model.ZoomPct() != zoomNow) Redraw();
        if (wp == SPI_SETDESKWALLPAPER) {
            if (Clear()) SyncWallTone(), Redraw();
            if (desk) desk->LookBehind();
            for (auto& d : extraDesks) if (d) d->LookBehind();
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    case WM_THEMECHANGED: // high contrast's colors themselves
        if (theme::Contrast()) theme::SetContrast(false), Redraw(); // read afresh next frame
        return 0;
    case WM_GETOBJECT: {
        LRESULT out = 0;
        if (access.OnGetObject(wp, lp, out)) return out;
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    case Access::kMsg:
        access.Apply(ui, wp, lp);
        Redraw();
        return 0;
    case WM_KEYUP:
        if (wp == VK_RETURN || wp == VK_SPACE) ui.KeyHold(false), Redraw();
        return 0;
    case WM_APP_CAL:
        if (wp == 1) model.cals.Sync(hwnd, WM_APP_CAL, 0); // a link came in while the last fetch ran: fetched now
        if (model.calOpen) Redraw();
        return 0;
    case WM_CLIPBOARDUPDATE:
        if (model.OnClipboard()) Redraw(); // connected: the calendar shows its events as they arrive
        return 0;
    case WM_APP_MEDIA:
        model.OnMedia();
        Redraw();
        return 0;
    case WM_APP_FEEDS:
        if (opened && page == Model::kPgWidgets) Redraw();
        return 0;
    case WM_APP_GAMES:
        model.games.OnLibrary();
        if (opened && page == Model::kPgGames) Redraw();
        return 0;
    case WM_APP_GAME:
        GameEvent((int)wp);
        return 0;
    case WM_APP_CLIPS: // a clip's picture is ready, the list was read again, or (wparam 1) the clips folder changed outside
        if (wp == 1) ++model.clipsEpoch;
        if (opened && page == Model::kPgGames) Redraw();
        return 0;
    case WM_APP_CLIP: {
        if (wp == kClipAnswered) { // a start was answered: the recorder is taken in now, not at the next second
            model.ClipSync();
            if (opened && page == Model::kPgGames) Redraw();
            return 0;
        }
        if (wp == kClipSaving) { // the shortcut was just pressed: heard and seen at once
            ClipStarted(LOWORD(lp), HIWORD(lp));
            return 0;
        }
        if (wp == kClipKeyTaken) { // the game started and a clip key couldn't be held: said now, not found out when the moment's gone
            if (model.clipKeyClash && !ClipNews({ClipMark::kFailed, L"Clip shortcut taken", model.ClipKeysTaken() + L": pick another in Games"}, true))
                Peek(L"Clip shortcut taken", model.ClipKeysTaken() + L": pick another in Games", glyph::Pad, Model::kPgGames, {}, {}, true);
            return 0;
        }
        std::unique_ptr<std::wstring> text(reinterpret_cast<std::wstring*>(lp)); // ours to free
        if (wp == kClipNothing || wp == kClipTrouble) { // a key that can't do anything says why, and so does a game that can't be recorded
            if (wp == kClipNothing) model.clipNot = L"No clip saved. " + (text ? *text : std::wstring()), model.clipNotAt = GetTickCount64();
            if (wp == kClipNothing) sys::cues::Play(sys::cues::kFailed, model.cueStyle, model.cueVol); // in a game the pill may not be seen
            if (!ClipNews({ClipMark::kFailed, wp == kClipNothing ? L"No clip saved" : L"Not recording", text ? *text : std::wstring()}, wp == kClipTrouble))
                Peek(wp == kClipNothing ? L"No clip saved" : L"Not recording", text ? *text : std::wstring(), glyph::Pad, Model::kPgGames, {}, {}, true);
            if (opened && page == Model::kPgGames) Redraw();
            return 0;
        }
        ClipDone(wp == kClipWritten, text ? *text : std::wstring());
        return 0;
    }
    case WM_APP_SHOTTEXT:
        TextDone(reinterpret_cast<std::wstring*>(lp));
        return 0;
    case WM_APP_SCROLLSHOT:
        ScrollDone((int)wp);
        return 0;
    case WM_APP_STUDIOSAVED: { // the clip studio was left while it saved: its news comes here
        std::unique_ptr<std::wstring> text(reinterpret_cast<std::wstring*>(lp)); // ours to free
        std::wstring said = text ? *text : std::wstring();
        model.clipsSaving = (std::max)(model.clipsSaving - 1, 0);
        ++model.clipsEpoch;
        if (wp == 2) { // a small copy for a chat: onto the clipboard from here, as the studio would have
            bool copied = sys::clips::Copy(hwnd, said);
            Peek(copied ? L"Small copy ready" : L"It couldn't be copied", copied ? L"Copied. Paste it into a chat" : L"Open the clip again to try once more", glyph::Pad, Model::kPgGames);
        } else if (wp == 3) {
            Peek(L"Small copy not made", said.empty() ? L"Open the clip again to try once more" : said, glyph::Pad, Model::kPgGames);
        } else {
            Peek(wp ? L"Clip saved" : L"Clip not saved", said, glyph::Pad, Model::kPgGames);
        }
        if (opened && page == Model::kPgGames) Redraw();
        return 0;
    }
    case WM_APP_PHRASE: // the phrase was heard: as the shortcut does, with its sound and pill
        if (model.clip && !model.clip->Paused()) model.ClipSave(false, (int)wp); // reaching back to before the words
        return 0;
    case WM_APP_INUSE: { // an app took the mic or the camera: a pill as it starts, a dot on the pill while it lasts
        std::vector<sys::inuse::User> now = model.inuse.Now();
        for (const sys::inuse::User& u : now) {
            auto was = std::find_if(inuseWas.begin(), inuseWas.end(), [&](const sys::inuse::User& w) { return w.name == u.name; });
            bool fresh = (u.mic && (was == inuseWas.end() || !was->mic)) || (u.cam && (was == inuseWas.end() || !was->cam));
            if (!fresh || !model.inusePill || model.quiet || opened || model.HaloHas(Model::kLiveInUse)) continue; // open, the panel isn't pulled to another page for it
            Peek(u.name, u.cam && u.mic ? L"Using your camera and microphone" : u.cam ? L"Using your camera" : L"Using your microphone", u.cam ? glyph::Camera : glyph::Mic);
            break; // one at a time
        }
        inuseWas = std::move(now);
        Redraw();
        return 0;
    }
    case WM_APP_DOWNLOADS: DownloadNews(wp == 1); return 0;
    case WM_APP_GAMEPICK: { // after the frame: the picker is modal
        if (wp == GameLog::kPickCover) { // a game's own cover: lparam its id
            std::unique_ptr<std::wstring> id(reinterpret_cast<std::wstring*>(lp));
            std::wstring file = GameLog::PickPicture(hwnd);
            if (!file.empty() && !model.games.OwnCover(*id, file)) Peek(L"That picture couldn't be used", L"Pick a JPG, PNG, WebP, BMP or GIF under 20 MB", glyph::Close);
            Redraw();
            return 0;
        }
        std::wstring exe = GameLog::PickProgram(hwnd);
        if (!exe.empty()) model.games.Mark(exe);
        Redraw();
        return 0;
    }
    case WM_APP_BRIGHT:
        model.OnBright(wp);
        Redraw();
        return 0;
    case WM_APP_WEATHER:
        model.OnWx();
        Redraw();
        return 0;
    case WM_APP_WS: // the workspaces changed: the pill shows it even closed
        model.wsNow = model.ws.Snap();
        Redraw();
        return 0;
    case WM_APP_UPDATES:
        model.updateNow = model.updates.Get();
        Redraw();
        return 0;
    case WM_APP_PING:
        model.hostNow = model.pinger.Results();
        if (opened) Redraw();
        return 0;
    case WM_APP_STATS:
        model.OnStats();
        Redraw();
        return 0;
    case WM_APP_BT:
        model.OnBt();
        Redraw();
        return 0;
    case WM_APP_WIFI:
        model.OnWifi();
        Redraw();
        return 0;
    case kAdoptMsg: { // hovered the strip on another screen
        HMONITOR m = (HMONITOR)wp;
        if (model.keyOnly) return 0; // only the shortcut opens it: another screen's strip brings nothing either
        if (island && !opened && !dragging && !peeking && !alarmBanner && !stage && m != mon) { // a resting pill here: after a moment's dwell it goes up and comes down there
            if (adoptTo != m) adoptTo = m, SetTimer(hwnd, kAdoptTimer, (UINT)cfg.hoverMs, nullptr);
            return 0;
        }
        if (!opened && !dragging && !peeking && !alarmBanner && !followTo && spring.value <= 0.5f && m != mon) { // a pill already on its way over moves itself
            mon = m;
            FreeDev(); // other screen, maybe other dpi
            Place();
            BuildStrips();
            SyncHide();
            Log(L"moved to the hovered screen");
        }
        return 0;
    }
    case WM_APP_PICKED: // the color picker finished
        if (lp) {
            wchar_t hex[8];
            swprintf_s(hex, L"#%06X", (unsigned)wp);
            Peek(std::wstring(L"Copied ") + hex, L"Picked from the screen", glyph::Copy);
        }
        return 0;
    case WM_APP_NOTIFY: { // a windows notification arrived and pills are on, ours or handed over by halobar
        sys::Toast toast;
        if (peeking || alarmBanner) return 0; // one is showing: the rest wait their turn
        if (opened || model.quiet || hidden) { // open panel: don't interrupt; do not disturb or a game: dropped, all of them, never shown stale later
            while (model.notifyWatch.Pop(toast)) {}
            return 0;
        }
        if (model.notifyWatch.Pop(toast)) Peek(toast.title.empty() ? toast.app : toast.title, toast.body.empty() ? toast.app : toast.body, glyph::Sparkle);
        return 0;
    }
    case WM_APP_SHARE:
        model.OnShare();
        Redraw();
        return 0;
    case WM_APP_ACCENT: // windows' accent changed: the next frame crossfades to it
        model.winAccentHex = model.winAccent.Read();
        Redraw();
        return 0;
    case WM_APP_HUDVOL:
        if (model.hud && !opened) ShowHud(lp || wp == 0 ? glyph::VolumeOff : wp < 500 ? glyph::VolumeDown : glyph::VolumeUp, lp ? 0.0f : wp / 1000.0f, lp ? L"Muted" : L"Volume");
        return 0;
    case WM_APP_HUDBRIGHT:
        if (model.hud && !opened) ShowHud(glyph::Bright, (float)wp / 100, L"Brightness");
        return 0;
    case WM_APP_VOLKEY:
        OnVolumeKey((UINT)wp);
        return 0;
    case WM_APP_SHELF: // a preview came in, an image was kept, or the clipboard brought something
        model.shelf.OnWork();
        Redraw();
        return 0;
    case kDeskEditMsg:
        if (wp) model.studioKind = (int)wp, WidgetStudio();
        else DeskEdit((int)lp);
        return 0;
    case kShelfMsg:
        if (wp == 2) ShelfSend();
        else if (wp == 1) ShelfPaste();
        else ShelfOut();
        return 0;
    case WM_APP_FILEJOB: FileJobNews(); return 0;
    case WM_APP_CAPKEY: CapKey(wp, lp); return 0;
    case WM_CHAR: // only reaches us while a field holds the keyboard
        typedAt = Seconds();
        if (model.setSearch) { // settings' search
            wchar_t ch = (wchar_t)wp;
            constexpr wchar_t kCtrlBack = 0x7F;
            if (ch == VK_ESCAPE) {
                if (model.setQuery.empty()) model.setSearch = false;
                else model.setQuery.clear();
            } else if (ch == VK_RETURN) {
                model.setPick = !model.setQuery.empty();
            } else if (ch == VK_BACK) {
                if (!model.setQuery.empty()) model.setQuery.pop_back();
            } else if (ch == kCtrlBack) { // the last word
                while (!model.setQuery.empty() && model.setQuery.back() == L' ') model.setQuery.pop_back();
                while (!model.setQuery.empty() && model.setQuery.back() != L' ') model.setQuery.pop_back();
            } else if (ch >= 32 && model.setQuery.size() < Model::kSetQueryMax) {
                model.setQuery += ch;
            }
            Redraw();
            return 0;
        }
        if (model.faceSearch) { // the widget gallery's search
            wchar_t ch = (wchar_t)wp;
            if (ch == VK_ESCAPE) {
                if (model.faceQuery.empty()) model.faceSearch = false;
                else model.faceQuery.clear();
            } else if (ch == VK_BACK) {
                if (!model.faceQuery.empty()) model.faceQuery.pop_back();
            } else if (ch >= 32 && model.faceQuery.size() < Model::kFaceQueryMax) {
                model.faceQuery += ch;
            }
            Redraw();
            return 0;
        }
        if (model.faceKeys) {
            if (!faces::Char(model.facePanel, (wchar_t)wp) && wp == VK_ESCAPE) model.CloseFace();
            Redraw();
            return 0;
        }
        if (model.passFocus) {
            wchar_t ch = (wchar_t)wp;
            if (ch == 22) { // ctrl+v, first line only, appended in place
                std::wstring clip = sys::ClipText();
                for (wchar_t c : clip) {
                    if (c == L'\r' || c == L'\n') break;
                    if (c >= 32 && c < 127 && model.passEdit.size() < 63) model.passEdit += c;
                }
                SecureZeroMemory(clip.data(), clip.size() * sizeof(wchar_t));
            } else if (ch == 8) {
                if (!model.passEdit.empty()) model.passEdit.back() = 0, model.passEdit.pop_back();
            } else if (ch >= 32 && ch < 127 && model.passEdit.size() < 63) { // wpa passphrases are printable ascii, 63 at most
                model.passEdit += ch;
            }
            model.passWrong = false;
            Redraw();
            return 0;
        }
        if (Entry::Get().focus) {
            Entry::Get().Type((wchar_t)wp);
            Redraw();
            return 0;
        }
        if (model.shelfField != Model::kShelfNone) {
            ShelfKey(wp);
            Redraw();
            return 0;
        }
        if (model.field != Model::kFieldNone) { // a to-do, server, or alarm label being typed
            wchar_t ch = (wchar_t)wp;
            constexpr size_t kPhraseLen = 21; // two short words after astra
            bool phrase = model.field == Model::kFieldClipPhrase;
            size_t maxLen = model.field == Model::kFieldAlarmLabel ? AlarmStore::kMaxLabelLen : phrase ? kPhraseLen : Model::kFieldMax;
            if (phrase && ch >= 32 && ch != 127 && !iswalpha(ch) && ch != L' ' && ch != L'\'') return 0; // words only: what can be said
            if (ch == 22) { // ctrl+v, the first line
                for (wchar_t c : sys::ClipText()) {
                    if (c == L'\r' || c == L'\n') break;
                    if (c >= 32 && model.fieldEdit.size() < maxLen) model.fieldEdit += c;
                }
            } else if (ch == 8) {
                if (!model.fieldEdit.empty()) model.fieldEdit.pop_back();
            } else if (ch >= 32 && ch != 127 && model.fieldEdit.size() < maxLen) {
                model.fieldEdit += ch;
            }
            Redraw();
            return 0;
        }
        if (model.nameFor >= 0) { // a mixer group's name
            wchar_t ch = (wchar_t)wp;
            if (ch == 8) {
                if (!model.nameEdit.empty()) model.nameEdit.pop_back();
            } else if (ch >= 32 && ch != 127 && model.nameEdit.size() < Model::kNameMax) {
                model.nameEdit += ch;
            }
            Redraw();
            return 0;
        }
        if (model.cityFocus) {
            wchar_t ch = (wchar_t)wp;
            if (ch == 22) { // ctrl+v, the first line
                for (wchar_t c : sys::ClipText()) {
                    if (c == L'\r' || c == L'\n') break;
                    if (c >= 32 && model.cityEdit.size() < kCityMax) model.cityEdit += c;
                }
            } else if (ch == 8) {
                if (!model.cityEdit.empty()) model.cityEdit.pop_back();
            } else if (ch >= 32 && ch != 127 && model.cityEdit.size() < kCityMax) {
                model.cityEdit += ch;
            }
            Redraw();
            return 0;
        }
        if (model.hexFocus) {
            wchar_t ch = (wchar_t)wp;
            if (ch == 22) { // ctrl+v
                int rgb = 0;
                if (Model::ParseHex(sys::ClipText(), rgb)) {
                    wchar_t buf[8];
                    swprintf_s(buf, L"%06X", rgb);
                    model.hexEdit = buf;
                }
            } else if (ch == 8) {
                if (!model.hexEdit.empty()) model.hexEdit.pop_back();
            } else if (iswxdigit(ch) && model.hexEdit.size() < 6) {
                model.hexEdit += (wchar_t)towupper(ch);
            }
            Redraw();
            return 0;
        }
        break;
    case WM_ACTIVATE:
        if (LOWORD(wp) == WA_INACTIVE && keys && opened && !model.Typing() && !Entry::Get().focus) { // clicked away from a panel opened by the keyboard: it goes too
            keys = false;
            if (!Pinned()) Close(); // pinned: only the keyboard goes back
        }
        return 0;
    case WM_SYSKEYDOWN: // alt held: only a key being picked wants it
        if (!StagePrefs::Get().capture && !model.clipKeyWhich) break;
        [[fallthrough]];
    case WM_KEYDOWN:
        if (model.clipKeyWhich == Model::kAwayPick) { // settings waits for the put-away key: esc keeps the old one, backspace clears it
            if (wp == VK_SHIFT || wp == VK_CONTROL || wp == VK_MENU || wp == VK_LWIN || wp == VK_RWIN) return 0;
            int combo = wp == VK_BACK ? 0 : (int)StagePrefs::Combo((UINT)wp);
            if (wp != VK_ESCAPE && combo && !AwayKeyOk(combo)) return 0; // a key that's typed: it waits for a better one, the note says why
            if (wp != VK_ESCAPE) model.SetPref(model.awayKey, L"PillAwayKey", combo), HoldAwayKey();
            model.clipKeyWhich = 0;
            Redraw();
            return 0;
        }
        if (model.clipKeyWhich) { // the games page waits for a clip key: any key, alone or with modifiers; esc keeps the old one, backspace clears pause's
            if (wp == VK_SHIFT || wp == VK_CONTROL || wp == VK_MENU || wp == VK_LWIN || wp == VK_RWIN) return 0;
            int combo = wp == VK_BACK && model.clipKeyWhich >= 2 ? 0 : (int)StagePrefs::Combo((UINT)wp);
            if (wp != VK_ESCAPE) {
                if (model.clipKeyWhich == 1) model.SetPref(model.clipKey, L"ClipKey", combo);
                else if (model.clipKeyWhich == 2) model.SetPref(model.clipKeyPause, L"ClipKeyPause", combo);
                else model.SetPref(model.clipKeyLong, L"ClipKeyLong", combo); // set or cleared, memory follows: the recorder starts again with it
                if (model.clipKeysOn) model.ClipKeys(true);
            }
            model.clipKeyWhich = 0;
            Redraw();
            return 0;
        }
        if (int which = StagePrefs::Get().capture) { // settings is waiting for a fullscreen key: the next real key is it, esc keeps the old one
            StagePrefs& sp = StagePrefs::Get();
            if (wp == VK_SHIFT || wp == VK_CONTROL || wp == VK_MENU || wp == VK_LWIN || wp == VK_RWIN) return 0; // a modifier alone: wait for the key with it
            UINT combo = StagePrefs::Combo((UINT)wp);
            if (wp != VK_ESCAPE && !sp.Free(combo, which)) { // taken: it keeps waiting for another, and the note says why
                sp.clash = true;
                Redraw();
                return 0;
            }
            if (wp != VK_ESCAPE) sp.Pick(which, combo);
            sp.capture = 0, sp.clash = false;
            Redraw();
            return 0;
        }
        if (keys && !model.Typing() && !Entry::Get().focus) { // a panel opened from the shortcut: move with the keys
            if (KeyNav(wp, lp)) {
                Redraw();
                return 0;
            }
            if (wp == VK_ESCAPE && Pinned()) { // pinned: esc hands the keyboard back, the panel stays
                keys = false;
                if (keysFrom && IsWindow(keysFrom)) SetForegroundWindow(keysFrom);
            } else if (wp == VK_ESCAPE) Close();
            else if (wp == VK_RIGHT || wp == VK_DOWN) SetPage(model.PageAt(model.SlotOf(page) + 1)); // the rail's order, not the pages' numbers
            else if (wp == VK_LEFT || wp == VK_UP) SetPage(model.PageAt(model.SlotOf(page) - 1));
            else if (wp >= '1' && wp < '1' + (WPARAM)model.pages.size()) SetPage(model.PageAt((int)(wp - '1')));
            Redraw();
            return 0;
        }
        if (model.passFocus) {
            if (wp == VK_RETURN) model.SubmitPass();
            else if (wp == VK_ESCAPE) model.CancelPass();
            Redraw();
            return 0;
        }
        if (Entry::Get().focus) {
            if (wp == VK_RETURN) Entry::Get().Submit();
            else if (wp == VK_ESCAPE) Entry::Get().Drop();
            Redraw();
            return 0;
        }
        if (model.shelfField != Model::kShelfNone) {
            if (model.shelfField == Model::kShelfNote && wp == VK_RETURN) model.CommitShelfNote();
            else if (model.shelfField == Model::kShelfNote && wp == VK_ESCAPE) model.shelfField = Model::kShelfNone, model.shelfNoteFor = 0, model.shelfEdit.clear(); // the note stays as it was
            else if (wp == VK_RETURN || wp == VK_ESCAPE) { // the search: enter keeps it, esc empties it first
                if (wp == VK_ESCAPE && !model.shelfQuery.empty()) model.shelfQuery.clear();
                else model.shelfField = Model::kShelfNone;
            }
            Redraw();
            return 0;
        }
        if (model.setSearch && (wp == VK_UP || wp == VK_DOWN)) { // through the results
            model.setSel += wp == VK_DOWN ? 1 : -1;
            Redraw();
            return 0;
        }
        if (model.settingsOpen && !model.Typing() && wp == 'F' && GetKeyState(VK_CONTROL) < 0) { // ctrl+f: into the search
            model.setSearch = true;
            SyncTyping();
            Redraw();
            return 0;
        }
        if (model.faceKeys || model.faceSearch || model.setSearch) return 0; // their enter and esc arrive as characters
        if (model.field != Model::kFieldNone) {
            if (wp == VK_RETURN) model.CommitField();
            else if (wp == VK_ESCAPE) model.field = Model::kFieldNone, model.fieldEdit.clear();
            Redraw();
            return 0;
        }
        if (model.nameFor >= 0) {
            if (wp == VK_RETURN) model.CommitName();
            else if (wp == VK_ESCAPE) model.nameFor = -1;
            Redraw();
            return 0;
        }
        if (model.cityFocus) {
            if (wp == VK_RETURN) model.CommitCity();
            else if (wp == VK_ESCAPE) model.cityFocus = false;
            Redraw();
            return 0;
        }
        if (model.hexFocus) {
            if (wp == VK_RETURN) model.CommitHex();
            else if (wp == VK_ESCAPE) model.hexFocus = false;
            Redraw();
            return 0;
        }
        break;
    case WM_HOTKEY: // the arrows, held only while the mouse rests on the rail: the next or previous page, scrolled into view
        if ((int)wp == kBoardKey) { // ctrl+alt+d: the screen under the mouse, dashboard or desktop
            BoardKey();
            return 0;
        }
        if ((int)wp == Model::kClipHotId) { // the clip shortcut, held only while recording
            model.ClipSave();
            return 0;
        }
        if ((int)wp == Model::kClipLongId) { // the long clip shortcut: two minutes, whatever the usual length
            model.ClipSave(true);
            return 0;
        }
        if ((int)wp == Model::kClipPauseId) { // pause or go on recording
            if (model.clip) model.clip.Pause(!model.clip->Paused());
            else model.ClipNothing();
            Redraw();
            return 0;
        }
        if ((int)wp == kBoardFocusKey) {
            if (model.a11yKeys) BoardFocus();
            return 0;
        }
        if ((int)wp == kPillKey) { // the pill away, or back
            if (model.clipKeyWhich == Model::kAwayPick) { // the same key pressed while picking: it stays
                model.clipKeyWhich = 0;
                Redraw();
                return 0;
            }
            if (dodging && pillAway) {
                pillAway = false;
                EndDodge();
            } else { // read by Dodge: nothing but the shortcut brings it back
                pillAway = true;
                Dodge(0);
                pillAway = dodging; // refused while the panel, a drag or the player is up: then it isn't put away
            }
            return 0;
        }
        if ((int)wp != kRailKeyPrev && (int)wp != kRailKeyNext) break;
        if (opened) SetPage(model.PageAt(model.SlotOf(page) + ((int)wp == kRailKeyNext ? 1 : -1)));
        Redraw();
        return 0;
    case WM_RBUTTONDOWN:
        return 0;
    case WM_MBUTTONDOWN:
        if (!opened && (island || peeking)) Dodge(kDodgeMs); // a middle click: out of the way for a few seconds
        return 0;
    case WM_MBUTTONUP:
        return 0;
    case WM_RBUTTONUP:
        if (opened) { // right click only means something inside the open panel
            input.mouse = ToDip(lp);
            input.rclick = true;
            Redraw();
        } else if (island && !peeking && !dragging && desk && !stage) { // the regular pill: into the long pill's editor, which asks first if neither place wears it
            PostMessageW(hwnd, kDeskEditMsg, 0, deskView ? Model::kEditFromDesk : Model::kEditFromApps);
        }
        return 0;
    case WM_APP_RADIOS:
    case WM_APP_WANIP:
        Redraw();
        return 0;
    case WM_WTSSESSION_CHANGE:
        if (wp == WTS_SESSION_LOCK) {
            locked = true;
            model.clip.Suspend(sys::clip::kLocked, true); // nor is the microphone heard meanwhile
        } else if (wp == WTS_SESSION_UNLOCK) {
            locked = false;
            model.clip.Suspend(sys::clip::kLocked, false);
            Place();
            if (desk) desk->OnDisplayChange(mon);
            for (auto& d : extraDesks) if (d) d->OnDisplayChange(d->Screen());
            Redraw(); // the bars pick up where the music is
        }
        return 0;
    case WM_POWERBROADCAST:
        if (wp == PBT_APMSUSPEND || wp == PBT_APMRESUMEAUTOMATIC || wp == PBT_APMRESUMESUSPEND) model.clip.Suspend(sys::clip::kAsleep, wp == PBT_APMSUSPEND); // the time asleep is no part of a clip
        if (wp == PBT_POWERSETTINGCHANGE) {
            const auto* s = reinterpret_cast<const POWERBROADCAST_SETTING*>(lp);
            if (s) OnPower(*s); // plugged in or out, battery percent; it ignores the rest
            if (s && s->PowerSetting == kDisplayState && s->DataLength >= sizeof(DWORD)) {
                screenOff = *reinterpret_cast<const DWORD*>(s->Data) == 0; // 0 off, 1 on, 2 dimmed: dimmed still shows
                model.clip.Suspend(sys::clip::kDark, screenOff);
                if (!screenOff) {
                    Place();
                    if (desk) desk->OnDisplayChange(mon);
                    for (auto& d : extraDesks) if (d) d->OnDisplayChange(d->Screen());
                    Redraw();
                }
            }
        }
        break; // the rest are windows' own business
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void Drawer::PaintShape(ID2D1Geometry* shape, float h) {
    if (!shape || ClearPill()) return; // clear's pill: the ink, straight on what's behind it
    Color body = shellNow.bg;
    if (!shellNow.glass) body.a *= model.BgOpacity() / 100.0f; // the solid looks can let the desktop through a little
    if (skyPass != 1) canvas->FillGeometry(shape, body, true); // dark mode: black, blends with screen bezel. kept: a shape at rest is tessellated once
    D2D1_RECT_F sky{};
    if (shellNow.stars && SUCCEEDED(shape->GetBounds(nullptr, &sky))) { // starfall: the pill and the panel both wear the sky; a resting pill bakes it once into its layer
        bool alive = opened && !islandLook && !model.reduceMotion; // the open panel's orb drifts and its dust breathes; the pill and calm motion hold still
        float t = alive ? (float)std::fmod(lastFrame, kSkyWrap) + 0.001f : 0;
        D2D1_RECT_F r = {sky.left + cfg.fillet, sky.top, sky.right - cfg.fillet, sky.bottom};
        if (skyPass == 0) {
            starfall::Sky(*canvas, r, 0, shellNow, t, body.a, 0, shape, 1, alive);
        } else if (Width(r) >= 4 && Height(r) >= 4 && body.a >= 0.01f) { // Sky's own guard
            if (skyPass == 1) {
                starfall::SkyOver(*canvas, r, 0, shellNow, t, body.a, 0, shape, 1, starfall::kStill);
            } else { // the orb drifts between the wash and the still parts' layer, the breathing motes go on top
                starfall::SkyUnder(*canvas, r, 0, shellNow, body.a, 0, shape);
                starfall::SkyOrb(*canvas, r, 0, shellNow, t, body.a, 0, shape, alive);
                D2D1_MATRIX_3X2_F was;
                ctx->GetTransform(&was);
                ctx->SetTransform(D2D1::Matrix3x2F::Identity()); // the layer is the whole surface, pixel for pixel
                ctx->DrawImage(skyLayer.Get());
                ctx->SetTransform(was);
                starfall::SkyOver(*canvas, r, 0, shellNow, t, body.a, 0, shape, 1, starfall::kTwinkle);
            }
        }
    }
    D2D1_RECT_F metal{};
    if (shellNow.chrome && SUCCEEDED(shape->GetBounds(nullptr, &metal))) { // chrome: the same passes as the sky, the flowing metal in place of the orb
        bool alive = opened && !islandLook && !model.reduceMotion; // the metal flows only over the open panel; the pill and calm motion hold still
        float t = alive ? (float)std::fmod(lastFrame, kSkyWrap) + 0.001f : 0;
        D2D1_RECT_F r = metal; // the whole shape, its fillets too: the metal's brush must cover every pixel the outline does
        if (skyPass == 0) {
            chrome::Metal(*canvas, r, 0, t, body.a, shape);
        } else if (Width(r) >= 4 && Height(r) >= 4 && body.a >= 0.01f) { // Metal's own guard
            if (skyPass == 1) {
                chrome::MetalOver(*canvas, r, 0, body.a, shape);
            } else { // the metal and its bright ring flow under the still band's layer
                chrome::MetalUnder(*canvas, r, 0, t, body.a, shape);
                chrome::MetalShine(*canvas, r, 0, t, body.a, shape);
                D2D1_MATRIX_3X2_F was;
                ctx->GetTransform(&was);
                ctx->SetTransform(D2D1::Matrix3x2F::Identity());
                ctx->DrawImage(skyLayer.Get());
                ctx->SetTransform(was);
            }
        }
    }
    if (shellNow.glass && glassShadeNow > 0.01f) canvas->FillGeometry(shape, Tint(glassShadeNow), true); // over a page that fights the ink
    if (shellNow.glass) { // liquid glass: glossy light from above and a bright specular rim
        canvas->FillGeoV(shape, {0, 0, W, (std::min)(h, 90.0f)}, shellNow.sheen, shellNow.sheen.Alpha(0), true);
        canvas->FillGeoV(shape, {0, h - (std::min)(h * 0.5f, 34.0f), W, h}, Color{1, 1, 1, 0}, Color{1, 1, 1, 0.09f}, true); // light caught in the lower lip, like a drop of glass
        canvas->StrokeGeo(shape, Color{1, 1, 1, 0.26f}, 1.2f, true);
    }
}

void Drawer::Frame() {
    if (stage) { // stage paces the loop while it's up, the panel only draws if it's still retracting
        StageFrame();
        if (!needsFrame) return;
    }
    double now = Seconds();
    double gap = lastFrame > 0 ? now - lastFrame : 0; // the real interval, for the governor
    double passed = lastFrame > 0 ? (std::min)(gap, 0.05) : 1 / 60.0; // clamp so a stall doesn't jump the spring; first frame, assume 60hz
    if (glass) { // its frames are shown whole refreshes apart, however late each one woke
        constexpr double kOffBeat = 0.25; // further off than this, it wasn't waiting for the refresh
        double shown = std::round(passed * hz);
        if (shown >= 1 && std::fabs(passed * hz - shown) < kOffBeat) passed = shown / hz;
    }
    float dt = (float)(lastFast ? passed : (std::min)(passed, 1 / hz)); // out of rest: one refresh's step, or everything starts with a jump
    float uiDt = lastAmbient || model.mixerOpen ? (float)passed : dt; // the page's own glows and the mixer's meters run on slow frames: those aren't rest
    lastFrame = now;

    bool moving = !dragging && spring.Step(dt); // drag drives value directly
    if (!moving && !dragging) { // spring settled
        grow = false; // expansion finished, or retracted
        if (spring.target <= 0 && winH > kStrip) {
            islandLook = alarmLook = hand = false; // fully retracted, back to the plain strip and arrow cursor
            pageT = 1; // a page slide cut short by closing only advances while the body draws: left behind, it kept the closed strip at full frame rate
            Resize(kStrip, false); // shrink window so it can't block clicks
            ui.Forget();
            SyncDesk(); // the desktop again: the long pill comes back now, not on the next second
            if (model.pickPending) { // the color picker waited for the panel to be gone
                model.pickPending = false;
                model.StartPicker();
            }
            if (followTo) { // retracted on the old screen: move over and drop open on the new one
                mon = followTo;
                followTo = nullptr;
                FreeDev(); // other screen, maybe other dpi
                Place();
                BuildStrips();
                SyncHide();
                Log(L"followed the mouse");
                if (followCall) Answer(); // called from there: the pill or the panel, as a hover would bring
                else Open();
                followCall = false;
                return;
            }
            if (cfg.gpuIdleSec > 0) SetTimer(hwnd, kReleaseTimer, (UINT)cfg.gpuIdleSec * 1000, nullptr); // schedule gpu release
        } else if (spring.target > 0) {
            float room = spring.target + (hintFade > 0.01f ? kHintRoom : 0); // a tip outside the panel needs a little window
            if (std::fabs(wantH - room) > 1) Resize(room, false); // otherwise drop the overshoot margin once at rest
        }
    }
    if (PlaceStale() && opened) Close(); // re-dock once it has retracted
    if (model.ZoomPct() != zoomNow) { // a new size: every dip is bigger or smaller, the window and surfaces are rebuilt for it
        zoomNow = model.ZoomPct();
        FreeDev();
        Place();
        BuildStrips();
    }
    SyncEvery(); // switched in settings: the pills come or go now, not at the next second
    SyncReserve();
    SyncHud();
    model.SyncThemeSet(); // the desktop's theme or the over-apps one; settings previews whichever it's editing
    SyncLook(); // before the device: switching to or from glass rebuilds it
    SyncAccent();
    SyncTyping();
    if (!EnsureDev()) {
        needsFrame = false; // no device, stop loop instead of spinning
        if (devTries++ < kDevTries) SetTimer(hwnd, kDevTimer, 100, nullptr); // often just the old glass target still being released: try again shortly
        return;
    }
    devTries = 0;
    bool themes = StepTheme(dt);
    themes = anim::Approach(glassShadeNow, glassShade, kShadeRate, dt, 0.004f) || themes; // the glass tint fading to what's behind it now
    themes = anim::Approach(clearInk, clearInkGoal, kShadeRate, dt, 0.004f) || themes; // clear's ink crosses over, it doesn't snap
    if (themes) {
        if (desk) desk->Refresh();
        for (auto& d : extraDesks) if (d) d->Refresh();
        if (lyrFloat) lyrFloat->Refresh();
    }
    SyncCover();

    float h = (std::max)(0.0f, (std::min)(spring.value, Depth() + overshoot)); // clamp to window room
    double drawT0 = Seconds();
    FitSurfaces(); // before drawing: a pill alone keeps a small strip, the panel gets its full size back
    if (!ctx || !canvas) return; // resizing failed and dropped the device: the next frame rebuilds it
    canvas->NewFrame();
    bool hear = access.Listening(); // a screen reader is here: this frame says what it draws
    canvas->Listen(hear);
    ui.Listen(hear);
    ui.Keyboard(keys && model.a11yKeys);
    bool pillCached = false, skyCached = false;
    if (islandLook && !opened && !peeking && !Side() && !moving && !dragging && !themes && h > 0.5f && std::fabs(h - spring.target) < 0.01f) { // resting pill
        shapeXform = EdgeXform();
        pillCached = PillLayer(h, IslandSpan());
    }
    if ((shellNow.stars || shellNow.chrome) && opened && !islandLook && !grow && !peeking && !moving && !dragging && !themes && h > 24 && std::fabs(h - spring.target) < 0.01f) { // starfall or chrome, the panel at rest
        shapeXform = EdgeXform();
        skyCached = SkyLayer(h, Span());
    } else if (skyLayer && !opened) {
        skyLayer.Reset(); // the panel went: its gpu memory goes too
        skyKey = 0;
    }
    SyncMediaLyrics(now); // their lines and blur, made before the frame opens
    ctx->BeginDraw();
    ctx->SetTransform(D2D1::Matrix3x2F::Identity());
    D2D1_RECT_F vis = Visible();
    ctx->PushAxisAlignedClip(vis, D2D1_ANTIALIAS_MODE_ALIASED); // the surface is panel-sized, the window shows only this corner: work only there
    ctx->Clear(D2D1::ColorF(0, 0, 0, 0)); // transparent, desktop shows through via dcomp
    bool uiBusy = false, ambient = false;
    railHot = false; // the body sets it again while the mouse stays on the rail
    ComPtr<ID2D1Geometry> outline; // this frame's shape, the glass blur is cut to it
    if (h > 0.5f) {
        float shapeWide = Span();
        if (islandLook) shapeWide = IslandSpan();
        else if (alarmLook) shapeWide = AlarmSpan();
        auto wideAt = [&](float at) { return IslandSpan() + (Span() - IslandSpan()) * anim::Clamp01((at - kIslandH) / (Depth() * 0.3f - kIslandH)); };
        if (!islandLook && !alarmLook && grow) shapeWide = wideAt(h); // pill widens into the panel
        shapeXform = EdgeXform();
        ctx->SetTransform(shapeXform); // turned to the docked edge, centered in the window
        ComPtr<ID2D1Geometry> shape = Shape(h, shapeWide);
        if (pillCached) { // a resting pill: its still parts come from the layer, only the bars are drawn fresh
            ctx->SetTransform(D2D1::Matrix3x2F::Identity());
            ctx->DrawImage(pillLayer.Get());
            ctx->SetTransform(shapeXform);
        } else {
            skyPass = skyCached ? 2 : 0;
            PaintShape(shape.Get(), h);
            skyPass = 0;
        }
        outline = shape;
        if (glass && std::fabs(spring.vel) > 1 && !dragging) { // composition applies the blur's outline a few frames late: cut it where the glass will be, both ways
            bool closing = spring.target < h - overshoot; // really going away, not the bounce settling back after a drop
            float frames = closing ? 3.0f : 1.5f; // dropping and its bounce: a shorter lead, any more and the blur runs ahead of the glass
            anim::Spring ahead = spring; // where the spring will really be, not a straight line: that overshot the bounce's peak
            ahead.Step(dt * frames);
            float lead = (std::clamp)(ahead.value, 0.0f, Depth() + overshoot);
            outline = lead > 0.5f ? BuildShape(lead, !islandLook && !alarmLook && grow ? wideAt(lead) : shapeWide) : nullptr;
        }
        if (ClearPill()) outline = nullptr; // nothing to frost
        ctx->SetTransform(Side() ? D2D1::Matrix3x2F::Identity() : shapeXform);
        if (alarmBanner || alarmLook) DrawAlarmRing(h);
        else if (peeking) DrawPeek(h);
        else if (islandLook) { // bars bounce only while it shows and music plays
            pillPass = pillCached ? 2 : 0;
            ambient = DrawPillNow(h, (float)passed, now); // the bars follow the music in real time, on slow frames too
            pillPass = 0;
        }
        else if (h > 24) { // too short for content, just shape
            DrawBody(h, dt, uiDt, now);
            uiBusy = ui.Busy();
            ambient = ui.Ambient();
        }
    }
    ctx->SetTransform(D2D1::Matrix3x2F::Identity());
    if (RevealDraw(dt)) uiBusy = true; // a new look coming in: every frame while it does, under a second
    ctx->PopAxisAlignedClip();
    HRESULT hr = ctx->EndDraw();
    if (SUCCEEDED(hr)) RevealGrab(); // the old look's last frame, kept as it's shown
    if (hear) access.Publish(ui, *canvas, scale, {0, 0}, opened);
    input.pressed = input.released = input.rclick = false;
    input.wheel = 0;
    SyncRailKeys(railHot);
    if (FAILED(hr)) { // device lost, or a frame that failed some other way: rebuild next frame, never keep showing a broken one
        static HRESULT lastBad = S_OK;
        if (hr != D2DERR_RECREATE_TARGET && hr != lastBad) {
            wchar_t note[64];
            swprintf_s(note, L"A frame failed (0x%08X), rebuilding", (unsigned)hr);
            Log(note);
        }
        lastBad = hr;
        FreeDev();
        needsFrame = true;
        return;
    }
    if (glass) {
        GlassBlur(model.GlassBlur() / 100.0f);
        GlassMask(outline.Get());
    }
    bool typing = Seconds() - typedAt < kTypeHold; // keys landing: each one shows on the next vsync, not behind the caret's slow blink frames
    bool fast = moving || dragging || uiBusy || themes || pageT < 1 || typing; // anything actively animating
    if (cfg.perfLog) {
        int why = moving ? 0 : dragging ? 1 : uiBusy ? 2 : (themes || pageT < 1) ? 3 : ambient ? 4 : 5;
        ++perfWhy[why];
        Perf(Seconds() - drawT0);
    }
    Govern(fast, gap);
    bool orb = (shellNow.stars || shellNow.chrome) && opened && !islandLook && !model.reduceMotion && h > 24; // starfall's orb and chrome's lights drift only while the open panel shows
    UINT orbSync = (UINT)(std::clamp)((int)std::lround(hz / kOrbFps), 1, 4); // ~20 fps; dxgi caps the interval at 4
    UINT calm = islandLook && !opened ? pillSync : orb && !ambient ? (std::max)(ambientSync, orbSync) : ambientSync; // ambient motion at ~30 fps, the orb alone ~20, the resting pill's little bars ~15
    if (glass) { // no swapchain: the frame lands with the blur outline, a timer on the screen's beat paces the next one
        GlassPresent();
        ArmGlass(typing ? 1 : fast ? fastSync : calm);
        hr = S_OK;
    } else {
        hr = swap->Present(typing ? 1 : fast ? fastSync : (std::min)(calm, 4u), 0); // ambient-only motion runs at ~30 fps, the pill at ~15; a whole present: with dirty rects, a frame shown while the window is a sliver is never retired and the loop stalls
    }
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) { // driver reset / gpu switch
        FreeDev();
        needsFrame = true;
        return;
    }
    needsFrame = fast || ((ambient || orb) && h > 0.5f && !Unseen()); // otherwise go idle until next input; locked or dark: ambient motion waits too
    lastAmbient = ambient && needsFrame;
    if (pillCached && islandLook && pillKey != trimKey) { // a new resting pill: tidy up once it has settled
        trimKey = pillKey;
        SetTimer(hwnd, kTrimTimer, kTrimMs, nullptr);
    }
    if (PlaceStale() && !opened && !dragging && !peeking && !alarmBanner && (spring.value <= 0.5f || island)) ApplyPlace(); // a pill that always stays would otherwise keep the old edge forever
    if (model.deskEditAsk) model.deskEditAsk = false, PostMessageW(hwnd, kDeskEditMsg, 0, 0); // never inside a frame: it takes the panel away
    if (model.tourAsk) model.tourAsk = false, TourStart(); // asked for in settings: they close for it
    if (model.notesAsk) model.notesAsk = false, NewsShow(2); // asked for in settings: over them, and back to them after
    if (model.studioAsk) PostMessageW(hwnd, kDeskEditMsg, model.studioAsk, 0), model.studioAsk = Model::kStudioNone;
    if (model.shelfDrag) PostMessageW(hwnd, kShelfMsg, 0, 0); // the drag runs its own loop: never inside a frame
    if (model.shelfPaste) PostMessageW(hwnd, kShelfMsg, 1, 0); // nor a paste: it hands the keyboard around
    if (model.shelfSend.id) PostMessageW(hwnd, kShelfMsg, 2, 0); // nor a send: the folder picker is modal
    CapSync();
    if (model.capAsk) { // the capture page's buttons: after the frame, as they take the screen
        int ask = model.capAsk;
        model.capAsk = Model::kCapNone;
        CapAsk(ask);
    }
    if (!model.capOpen.empty()) {
        std::wstring path = std::move(model.capOpen);
        model.capOpen.clear();
        OpenShot(path);
    }
}

