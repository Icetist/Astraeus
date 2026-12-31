#pragma once
#include <windows.h>
#include <d3d11.h>
#include <dcomp.h>
#include <dxgi1_3.h>
#include <memory>
#include <string>
#include <vector>

#include "access.h"
#include "anim.h"
#include "hud.h"
#include "config.h"
#include "model.h"
#include "clipmark.h"
#include "clipstudio.h"
#include "shot_editor.h"
#include "shot_overlay.h"
#include "stage.h"
#include "sys_scroll.h"
#include "theme.h"
#include "ui.h"

class Board;
class DeskPill;
class LyricFloat;

class Drawer {
public:
    Drawer(const Config& cfg, Model& model);
    ~Drawer();
    Drawer(const Drawer&) = delete;
    Drawer& operator=(const Drawer&) = delete;

    bool Create(HINSTANCE instance);
    HWND Hwnd() const { return hwnd; }
    Theme Shell() const { // current palette for the tray menu and prompts: they're solid windows, so glass lends them its dark twin
        return shellNow.glass ? Theme::From(Seed{shellSeed.hue, shellSeed.chroma, theme::TintIsPale(tintNow) ? 1 : 0}) : shellNow;
    }
    void Toggle();
    void KeyOpen(); // from the shortcut: open on the screen with the mouse and take the keyboard, or close
    bool Peek(const std::wstring& title, const std::wstring& detail, int icon = 0, int page = Model::kPgTools, const std::wstring& cover = {}, const std::wstring& exe = {}, bool force = false); // brief notification drop, 0 = timer icon; cover or exe: a picture in the icon's place; force: over a fullscreen app too (a game's own pills). false when it can't be seen
    bool forcedUp = false; // brought up over a fullscreen app for a game's pill: hidden again once it has gone
    bool CanShowOver() const; // false when a game holds this screen in exclusive fullscreen: nothing can be drawn over it
    void GameEvent(int event); // a game started or closed: its pill, or its sound where the pill can't be seen
    void ClipStarted(int secs, int after); // the clip key pressed: its pill or mark at once. after: the seconds of it still to come
    void ClipDone(bool saved, const std::wstring& text); // the file written, or why not: heard and seen either way
    void RingAlarm(); // interactive alarm island drop (or panel refresh if open)
    bool AskDrink(); // the water reminder in the alarm's banner: drink or snooze; false when nothing's free to show it
    void SetFull(bool on); // fullscreen app present, stay out of the way
    void SyncHide();
    void OnSecond();
    void Repaint() { if (opened) Redraw(); } // the mixer's meters moved
    void ShowSettings(); // the tray's settings item: the panel opens with its settings sheet up
    void Wake(); // launched again while running: whatever kept it hidden is dropped and it shows itself
    void Greet(); // at sign-in: the home page drops down and stays until the mouse moves
    void SayUpdated() { updatedDue = true; } // just updated: the pill says so once someone's at the pc to see it
    void PlayFull(); // the fullscreen player for the playing song, asked for from outside (halobar's cover), panel open or not
    void Reconfig(); // astraeus.ini changed on disk: sizes and corners follow without a restart

    bool Busy() const { return opened || peeking || alarmBanner || dragging || island; } // user is looking, don't restart now
    bool UnderFullscreen() const { return fullApp || overFull || hidden; } // a game or a video has the screen: no restart, no notices, until it's done
    bool NeedsFrame() const { return needsFrame || stage; } // main loop polls this to keep rendering
    HANDLE FrameWait() const { return stage ? stage->Wait() : frameWait; } // swapchain waitable, paces to vsync
    void Frame();
    bool BoardNeeds() const; // the display dashboard has a frame to draw
    HANDLE BoardWait() const; // its own screen's vsync, waited on beside the panel's
    void BoardFrame();
    Theme BoardMedia() const; // the song's look, as a dashboard draws it
    void BoardFocus(); // the keyboard into the dashboard under the mouse
    bool DeskNeeds() const; // the desktop pill has a frame to draw
    bool StudioNeeds() const { return studio && studio->Needs(); } // the clip studio has a frame to draw: only while something moves or plays
    HANDLE StudioWait() const { return studio ? studio->Wait() : nullptr; }
    void StudioFrame();
    HANDLE DeskWait() const;
    void DeskFrame();
    bool FloatNeeds() const; // floating lyrics have a frame to draw
    HANDLE FloatWait() const;
    void FloatFrame();
    void SyncFloat(); // shown or not: music plays, and nothing has the screen
    static bool DeskFront(HWND w);
    bool CapNeeds() const; // the capture overlay or the screenshot editor has a frame to draw
    HANDLE CapWait() const;
    void CapFrame();
    void CapKey(WPARAM which, LPARAM combo); // a capture key pressed, or picked on the page

private:
    // screenshots and recording (drawer_capture.cpp)
    std::unique_ptr<ShotOverlay> shotPick; // the screens held still while an area is picked
    std::unique_ptr<ShotEditor> shotEdit;
    int shotUse = 0, capPending = 0; // what the pick is for; what's asked once the panel has gone
    std::wstring peekShot, peekRec; // a notice's picture or recording: a tap opens it
    void CapSync(); // the keys follow the page: taken while it has them, given back otherwise
    void CapAsk(int what); // from a key or the page: the panel steps aside first
    void CapGrab(); // the screens caught, the overlay up
    void CapPicked(); // what the overlay gave back: saved, copied, edited, read, scrolled or recorded
    void ShotDone(sys::grab::Picture pic, HMONITOR mon, int act, bool longShot = false); // a picture taken: copied, saved or into the editor
    std::unique_ptr<sys::scroll::Capture> scrollShot; // a scrolling capture under way
    HMONITOR scrollMon = nullptr;
    void ScrollStart(const ShotOverlay::Pick& r);
    void ScrollDone(int why); // why: a sys::scroll::End
    void ReadText(sys::grab::Picture pic); // its words onto the clipboard, read off the ui thread
    void TextDone(std::wstring* text);
    void OpenShot(const std::wstring& path); // a saved picture in the editor
    void RecStart(const sys::rec::Scene& scene);
    void RecStop();
    void RecTick(); // once a second while recording: the chip's time, and a stop if the disk gave up
    std::unique_ptr<DeskPill> desk; // the long pill: its own window, on its own edge
    std::unique_ptr<LyricFloat> lyrFloat; // floating lyrics: its own window, in a corner, on the long pill's device
    ClipMark saveMark; // a clip's news while a game has this screen: the panel and its device stay away
    int markSecs = 0; // recording for this long with the game in front
    void MarkTick(); // once a second: its pictures drawn ahead, a moment after recording began
    ClipMark::Look MarkLook() const;
    bool ClipNews(const ClipMark::Words& w, bool mute); // true: a game has the screen and the pill stays down, the mark or the sound said it. mute: no sound of its own was played
    std::vector<std::unique_ptr<DeskPill>> extraDesks; // pills on other monitors when every-screen is on
    int deskEveryNow = -1; // the every-screen option the pills were made for; -1 none yet, so the first second after a start makes them
    void SyncDeskPills();
    void SyncEvery() { // the option changed, or the long pill only now exists: the other screens' pills follow
        if (!desk || deskEveryNow == model.deskEveryScreen) return;
        deskEveryNow = model.deskEveryScreen;
        SyncDeskPills();
    }
    bool pillView = false; // nothing of an app's lies under it
    bool longHeld = false; // it's standing in for the small pill over an app: called by a hover, or held by the stay rules
    bool deskFull = false; // a fullscreen app keeps a long pill away: what it held of the gpu goes at once
    ULONGLONG deskGpuAt = 0; // since when no long pill is on their shared device; 0: one is, or it's still wanted
    void RestDeskGpu(); // no long pill up for a while: their device goes, as the panel's does
    void TidyDesk(); // a long pill is gone or at rest: idle memory back to windows, unless something else is on screen or moving
    void SyncDesk(); // it comes or goes with the desktop, the panel and fullscreen apps
    void WidgetStudio(); // the widgets, tools tiles or pages, arranged and added to over the wallpaper
    void DeskEdit(int from = Model::kEditFromLong); // the editor, on this screen; the panel and the island step aside. from: which pill asked
    bool AppIn(const RECT& area) const; // any app window over that part of the screen
    static constexpr UINT kDeskEditMsg = WM_APP + 63; // settings asked for it, run after the frame
    std::vector<std::unique_ptr<Board>> boards; // a fullscreen dashboard per screen set to one, none on a screen switched back to the desktop
    void SyncBoard(); // once a second: they come, go and follow the screens and their settings
    bool BoardOn(HMONITOR m) const; // a dashboard has that screen now
    static constexpr int kBoardKey = 0x52A3; // ctrl+alt+d: the screen under the mouse between its dashboard and the desktop
    static constexpr int kBoardFocusKey = 0x52A4; // ctrl+alt+shift+d: the keyboard into its dashboard
    static constexpr int kPillKey = 0x52A5; // ctrl+alt+h unless changed in settings: the pill out of sight until pressed again
    void BoardKey();
    int layNow = Model::kLayHorizontal; // the layout the window is built for
    bool pinNow = false, floatNow = false; // and the options
    bool Tall() const { return Side() || layNow == Model::kLayVertical; } // pages in their narrow column, the rail across the top
    bool Pinned() const { return pinNow; } // the panel stays open, the screen makes room for it
    bool WantReserve() const;
    bool Floating() const { return floatNow; } // the panel is a card that glides in clear of the edge
    void FitSize(); // the panel's size for the layout and screen
    static constexpr float kFloatGap = 14; // the floating card's gap from the edge
    static constexpr float kCompactMaxH = 680; // the compact column's height at most
    bool barOn = false; // pinned: the panel's room is reserved, maximized windows end where it starts
    HMONITOR barMon = nullptr; // screen the appbar is registered on
    UINT barEdge = (UINT)-1; // edge the appbar is registered on
    LONG barDepth = 0; // depth in screen pixels
    RECT barRc = {}; // last rect registered with ABM_SETPOS
    void Reserve(bool on, bool force = false); // that reservation, as a shell appbar
    void SyncReserve(bool force = false) { Reserve(WantReserve(), force); }
    static constexpr UINT kBarMsg = WM_APP + 62; // the shell's appbar notices
    enum : UINT_PTR { kHoverTimer = 1, kCloseTimer, kReleaseTimer, kPeekTimer, kDevTimer, kFollowTimer, kTrimTimer = 8, kFullTimer, kGreetTimer, kDeskTimer, kAdoptTimer, kPasteTimer, kLongTimer, kForcedTimer, kCapTimer, kDodgeTimer }; // all one-shot; 7 is the model's
    static constexpr UINT kAdoptMsg = WM_APP + 60; // a hover strip on another screen asks the panel to come over
    static constexpr float kStrip = 3; // idle bezel height in dips, just enough to catch the mouse
    static constexpr UINT kShelfMsg = WM_APP + 61; // the shelf page asked for a drag out, run after the frame: it's modal
    static constexpr int kShelfPage = Model::kPgShelf; // pages go by identity; model.pages holds the rail's order
    static LRESULT CALLBACK Proc(HWND, UINT, WPARAM, LPARAM);
    LRESULT Handle(UINT msg, WPARAM wp, LPARAM lp);

    struct DropSink; // the island as an ole drop target, feeding the shelf
    DropSink* drop = nullptr;
    bool dragSelf = false; // our own drag out is under way: dropping it back on the panel does nothing
    void StartShelf(); // registers the drop target, ole is up on this thread
    void StopShelf();
    bool DropEnter(); // something droppable came over the island: the panel opens on the shelf
    void DropLeave();
    void DropDone(IDataObject* data);
    void ShelfOut(); // the modal drag of one shelf item to wherever the user lets go
    void ShelfPaste(); // a card onto the clipboard, then ctrl+v into the app that was in front
    void ShelfSend(); // a card's files copied, moved, zipped or converted; the folder picker first when there's nowhere to send them
    void ShelfLand(uint64_t id, const std::vector<size_t>& picks, const sys::DropChoice& c); // a drag let go in one of the shelf's own modes: the job runs into the folder under the mouse
    void FileJobNews(); // the job moved on: the bar redrawn; or it finished: cards follow, new files land, a word on how it went
    void ShelfKey(WPARAM ch); // a character for the shelf's search or note field
    HWND pasteTo = nullptr; // where that ctrl+v goes, checked again when it's sent
    HPOWERNOTIFY acNote = nullptr, batNote = nullptr; // plugged in or out, battery percent: laptops only
    int acNow = -1; // -1 until windows' first notice, which only says how things are
    void WatchPower(); // laptops: register for the two power notices
    void OnPower(const POWERBROADCAST_SETTING& s);
    static constexpr float kRailW = 72; // the page rail's width in dips
    static constexpr float kBubble = 30, kBubbleGap = 6; // the live activity bubble beside the pill
    bool Bubble() const; // a timer, stopwatch or focus session sits beside the resting pill
    D2D1_RECT_F BubbleBox() const; // where, in window dips
    bool bubbleNow = false; // the window region was cut with the bubble
    void DrawBubble();
    std::wstring PillSig() const; // what a still pill shows, to redraw only when that changes
    std::wstring pillSig;
    bool pageSet = false; // whoever opens the panel already chose its page
    bool afterGame = false; // a game just ended: the next open lands on what it played
    bool dodging = false; // the pill stepped aside: an empty region, so it neither shows nor takes a click
    bool pillAway = false; // put away with its shortcut: aside until it's pressed again
    ULONGLONG dodgeUntil = 0; // aside at least this long
    RECT dodgeAt{}; // the spot it covered, screen pixels: it comes back once the mouse has left it
    float flick = 0; // a sideways swipe on the pill, gathered until it's a real one
    void Dodge(UINT ms, HWND from = nullptr); // from: the long pill that was asked, its spot is the one to leave
    void AsideDesks(bool on);
    void HoldAwayKey(); // registers the put-away shortcut picked in settings
    static bool AwayKeyOk(int combo);
    void DodgeFrom(bool held, HWND from); // a long pill asked: alt held, or a middle click or a flick
    void DodgeTick();
    void EndDodge();
    bool pageAuto = false; // astraeus went to this page itself (a notice, the bubble, a drop, the greeting, the tour): never the one remembered
    void AutoPage(int p) { if (p != page && model.HasPage(p)) SetPage(p), pageAuto = true; }
    ULONGLONG wheelAt = 0; // last page step from the wheel, a swipe moves one page
    float railWheel = 0; // wheel notches over the rail or pill, a page per whole notch
    void WheelPages(float notches); // the rail or the closed pill: next or previous page
    int zoomNow = 100; // the ui scale the window is built for
    float Zoom() const { return model.ZoomPct() / 100.0f; } // the scale setting and the text size are just a bigger dip: everything follows, hit tests too
    bool KeyNav(WPARAM key, LPARAM lp); // tab, enter and the arrows, in a panel the keyboard opened; true if it was for them
    Access access; // what a screen reader sees
    sys::VolumeWatch volWatch; // these three only while the hud option is on
    sys::BrightWatch brightWatch;
    sys::VolumeKeys volKeys;
    bool hudNow = false;
    void SyncHud();
    void RetryHud();
    void ShowHud(int icon, float level, const wchar_t* title); // the volume or brightness pill, a short drop with a bar
    void OnVolumeKey(UINT vk);
    float peekLevel = -1; // a hud pill's bar 0..1, -1 a plain notice
    ComPtr<ID2D1Bitmap1> coverPrev; // the last cover, for the art's flip

    void Place();
    void Resize(float hDip, bool topmost); // window only as tall as visible shape
    D2D1_POINT_2F ToDip(LPARAM lp) const; // mouse px to dip coords
    D2D1_POINT_2F BodyOrg(float h) const; // where panel space starts in the window at depth h, for drawing and hit tests alike
    D2D1_RECT_F RailBox() const { return Tall() ? D2D1_RECT_F{0, 0, CW(), kTopRail} : D2D1_RECT_F{0, 0, kRailW, H}; } // the rail, in panel space
    void TrackLeave();
    bool MouseIn() const;

    void Open();
    void Close();
    void SetPage(int page);
    void StartDrag(float y);
    void MoveDrag(float y);
    void EndDrag();
    float Rubber(float raw) const; // resist drag past full height
    bool MainShown() const { return opened || dragging || peeking || alarmBanner || island || spring.value > 0.5f; }
    void Redraw() {
        if (MainShown()) needsFrame = true; // skip frames when fully closed
    }

    bool EnsureDev();
    void FreeDev();
    void TrimDev(); // keep the device, drop its caches // drop gpu objects when idle
    bool RenewDev(); // a resting pill: swapped onto a fresh device its own size, what the open panel grew in the driver goes with the old one
    void ReleaseLater(); // schedule FreeDev if the panel stays shut
    UINT ambientSync = 2; // present interval for ambient-only motion, ~30 fps at any refresh rate
    UINT pillSync = 4; // vsyncs per frame for the resting pill's bars, ~15 fps
    double hz = 60; // screen refresh, paces glass frames
    void SyncCover(); // reload album art on track change
    ComPtr<ID2D1Bitmap> Blur(ID2D1Bitmap1* source);
    ComPtr<ID2D1Geometry> Shape(float h, float w); // w = length along the edge incl. shoulders, centered
    bool Side() const { return edgeNow != 0; } // docked to the left or right edge
    float CW() const { return Side() ? kSideW : W - 2 * cfg.fillet; } // content width
    float CH() const { return Side() ? sideH : H; } // content height: on a side edge a tall sidebar
    float Depth() const { return (Side() ? kSideW : H) + (Floating() ? kFloatGap : 0); } // how far the open panel reaches from its edge, a floating card's gap included
    float Span() const { return Side() ? sideH + 2 * cfg.fillet : W; } // its length along the edge, shoulders included
    void DrawRailTop(const Theme& t); // sidebar: page icons in a row along the top
    static constexpr float kSideW = 400, kSideMaxH = 860, kTopRail = 58; // sidebar size, top rail height
    float sideH = kSideMaxH; // fitted to the screen in Place
    float DepthOf(D2D1_POINT_2F p) const; // window point -> distance from the docked edge
    D2D1_MATRIX_3X2_F EdgeXform() const; // the shape is built for the top edge, this turns it to the docked one
    void ApplyPlace(); // edge or screens setting changed: re-dock, rebuild hover strips
    void BuildStrips(); // invisible hover strips on the other screens
    void FreeStrips();
    static LRESULT CALLBACK StripProc(HWND, UINT, WPARAM, LPARAM);
    ComPtr<ID2D1Geometry> BuildShape(float h, float w) const;
    void DrawBody(float h, float dt, float uiDt, double now); // uiDt: the page's own step, the whole gap while its slow motion runs
    void DrawPeek(float h);
    void DrawAlarmRing(float h);
    void EndAlarmBanner();
    void DrawHint(float h); // the page's tip, just outside the panel
    static constexpr float kHintRoom = 40; // extra window depth while a tip shows
    const wchar_t* hintText = nullptr;
    D2D1_RECT_F hintRect{}; // window coords
    float hintFade = 0;
    bool DrawIsland(float h, float dt, double now); // true while its visualizer is moving
    bool DrawIslandSide(float h, float a); // the side edges' vertical pill: art, the song turned sideways, bars
    bool StepIslandBars(float dt, double now); // mini visualizer levels, true while moving
    void PaintShape(ID2D1Geometry* shape, float h); // the panel or pill body: fill, smoked glass, sheen, rim
    D2D1_RECT_F Visible() const; // the corner of the surface the window shows
    bool PillLayer(float h, float shapeWide); // a resting pill's still parts drawn once into a bitmap; false: draw it the normal way
    uint64_t PillKey(float h) const; // everything the still parts depend on
    int pillPass = 0; // 0 the whole pill, 1 only its still parts (into the layer), 2 only the moving bars
    ComPtr<ID2D1Bitmap1> pillLayer; // the resting pill without its bars
    uint64_t pillKey = 0;
    bool SkyLayer(float h, float shapeWide); // starfall, the open panel at rest: the sky's still parts over the orb drawn once into a bitmap
    int skyPass = 0; // 0 the whole sky, 1 only its still parts over the orb (into the layer), 2 the rest around the layer
    ComPtr<ID2D1Bitmap1> skyLayer; // only while the open panel rests: let go as it closes
    uint64_t skyKey = 0;
    uint64_t trimKey = 0; // the resting pill the last cache trim was scheduled for
    bool trimOwed = false; // something was let go since the last trim: without it, a trim only brings page faults. the launch has its own, below
    bool warmTrim = true; // the one after the launch is still to come
    int memTick = 0; // seconds toward the next look at free memory
    bool Settled() const; // nothing open, up full screen, moving or about to open
    void LowMemory(); // memory started running out: what nobody looks at goes
    bool devWide = false; // this device has drawn more than the pill: once a pill rests again it moves to a fresh one
    float IslandSpan() const { return Side() ? kIslandSide : kIslandW; } // pill length along its edge
    void ShowIsland(); // small pill instead of the panel, over maximized apps
    bool AppBelow() const; // an app window lies where the panel would drop
    bool Stays() const; // the resting pill holds still: by itself, or because the desktop is what's under it
    void SyncStay(); // the pill comes back by itself, or goes once nothing holds it up
    void WatchDesk(); // pill on the desktop: the window hooks go on with the option and off without it
    void UnwatchDesk();
    void OnDeskTimer(bool fromWindows = true); // the windows have settled: is the desktop what's under the island now. false: only the periodic recheck
    void HookFront(HWND front); // the front app's own moves: maximize, snap and win+arrows change no focus
    static void CALLBACK DeskEvent(HWINEVENTHOOK, DWORD ev, HWND w, LONG obj, LONG child, DWORD, DWORD);
    HWINEVENTHOOK deskHooks[3] = {}; // focus changed, a move or resize ended, a minimize began or ended
    HWINEVENTHOOK frontHook = nullptr; // location changes, from the front window's thread only
    DWORD frontThread = 0;
    bool deskOn = false; // the hooks are in: the option was on last second
    bool deskView = false; // nothing of an app's under the island, or the desktop has the focus
    bool deskOver = false; // the last answer to whether an app's under the pill
    bool lookAppsOn = false; // the over-apps look was on last second
    bool overFull = false; // staying up over a fullscreen app, by the option
    int deskRecheck = 0; // seconds toward another look at what's under it: a window can open or close with no event worth trusting
    ULONGLONG deskFadeAt = 0; // the long pill's last step of a theme crossfade
    void SyncThemeNow(); // the theme that applies, even with nothing of the panel's on screen to draw it
    RECT Footprint() const; // that area on screen, in pixels
    void DrawRail(const Theme& t);
    void SyncWall();
    void Perf(double drawSec);
    void Log(const wchar_t* what) const; // with perflog on: one line about where the panel is, for multi screen reports
    bool FullOn(HMONITOR m) const; // another app fills that screen
    void StayOnTop(); // a window that came up over the edge strip after us: back over it, as the shortcut does
    std::wstring coverCls; // the last one that did, logged once
    HMONITOR Refuge() const; // every screen mode: where the pill goes when a game takes its screen
    void Hop(HMONITOR to); // move there now
    void Retract(); // panel and hover state dropped instantly
    static bool Overlay(HWND w); // screen sized but never a fullscreen app: an overlay, a click-through layer, a tool window, halobar
    int fullChecks = 0; // the shell said fullscreen: looks left to confirm it, on a short timer
    void OnFullTimer(); // one of those looks
    void OnGreetTimer(); // drops the greeting, then watches the cursor
    void SetShell(const Theme& t);
    Theme Make(Seed s) const; // palette for a seed in the current appearance
    void SyncLook(); // appearance changed: crossfade palettes, swap presentation for glass
    // the look changing as a reveal in its own style, over the open panel (drawer_reveal.cpp): the old look's last frame kept once, cut away as the new one grows in
    ComPtr<ID2D1Bitmap1> revealSnap;
    ComPtr<ID2D1Bitmap> revealBlur; // glass: the same frame softened once, so the old look frosts over as it goes
    std::vector<uint8_t> revealPix; // that frame in memory, not on the gpu: into or out of glass the device is made anew, and it comes along
    UINT revealPxW = 0, revealPxH = 0;
    int revealStage = 0; // 0 idle, 1 this frame still wears the old look and is kept as it's shown, 2 kept: the new look comes in under it
    int revealStyle = 0; // which reveal: the new look's own
    float revealT = 1; // 0 .. 1 through it
    D2D1_POINT_2F revealAt{}; // where it grows from: the pointer
    bool RevealDraw(float dt); // over the frame, true while it runs
    void RevealGrab(); // the frame just drawn, kept for it
    void SyncAccent(); // accent source or custom color changed
    void SyncTyping(); // hex field focused: take the keyboard, give it back after
    struct Glass; // live blur behind the panel, only while the glass appearance is on
    Glass* glass = nullptr;
    bool OpenGlass(const DXGI_SWAP_CHAIN_DESC1& desc); // the frame goes straight into composition, in step with the blur
    bool GlassDev(const DXGI_SWAP_CHAIN_DESC1& desc); // glass device: a plain target bitmap and a frame timer, no swapchain
    void GlassPresent(); // hand this frame to composition, it lands together with the blur outline
    void GlassMask(ID2D1Geometry* shape); // cut the blur to this frame's shape
    void FreeGlass();
    bool GlassResize(UINT w, UINT h); // the composition surface and visuals to a new pixel size, in place
    bool GlassRenew(ID2D1Device* dev); // the same visuals and blur, a new surface on dev to draw into; null lets go of the old one
    void FitSurfaces(); // a pill alone needs a short strip, not the whole panel's surfaces
    UINT surfW = 0, surfH = 0; // the surfaces' size now, pixels
    void GlassBlur(float amount); // 0 clear .. 1 fully frosted
    void SampleBehind(); // glass: how bright the screen under the panel is
    float glassShade = 0; // 0 .. 1, deepens the glass tint over bright backgrounds so white text stays readable
    float glassShadeNow = 0; // what's drawn: eases to glassShade, so the tint follows the page behind without a jump
    int tintNow = -1; // the glass tint in use: the pick, or clear's from the wallpaper
    bool wallLight = false; // clear: the wallpaper is a light one
    std::wstring wallToneKey; // the wallpaper that was read for it
    float clearInk = 0, clearInkGoal = 0; // clear's resting pill: 0 white .. 1 black, eased
    int inkTick = 0; // seconds toward its next look
    bool Clear() const { return lookNow == Model::kLookClear; }
    bool Frosted() const { return lookNow == 2 || Clear(); } // drawn on the live blur
    bool ClearPill() const { return Clear() && islandLook && !peeking && !alarmLook; } // no body at all: only the ink. a peek or alarm brings words to read: glass
    Color Tint(float k) const; // what keeps the ink readable where the page fights it: smoke, or frost, in the tint's color
    float TintFor(float lum) const; // how much of it, over a page this bright
    void SyncWallTone(); // clear: is the wallpaper dark or light
    void SampleInk(); // clear: black or white for the resting pill, from what's right beside it
    bool DrawPillNow(float h, float dt, double now); // the resting pill, in clear's ink when that's the look
    int shadeTick = 0; // seconds toward the next look behind the glass
    void SampleShade(); // glass, while showing: what's behind it now, every half minute
    void SetMedia(const Theme& t);
    void OpenStage(); // fullscreen ambient player, replaces the panel until it's left
    void OpenStudio(const std::wstring& path); // the clip studio over this screen; the panel comes back on the games page when it's left
    std::unique_ptr<Stage> stage;
    std::unique_ptr<ClipStudio> studio; // a clip open full screen, from the games page
    std::unique_ptr<Stage> twin; // two screens: the other half of the pair, paced by the first
    HMONITOR stageHome = nullptr; // the screen fullscreen was opened on
    int twinSplit = -1; // the two screen setting the pair was last built for
    bool twinFailed = false; // the second window couldn't be made: not tried again every frame
    void SyncTwin(); // the second half comes, goes or moves to follow the setting
    HMONITOR TwinScreen() const; // the nearest other screen; null with one screen
    void StageFrame(); // both halves: the second draws when its own screen is ready for it
    bool stageBack = false; // the panel already reopened under a leaving stage
    bool greeting = false; // the sign-in greeting is up: the first move of the mouse puts it away
    void DownloadNews(bool finished); // a download grew or finished: its pill follows it
    std::vector<sys::inuse::User> inuseWas; // who had the mic or camera last time: a pill only for who's new
    bool peekLive = false; // the pill showing is a download as it comes: it follows it
    std::wstring peekFile, dlLast; // a finished download's file, opened in its folder from the pill; the download last given a pill
    bool updatedDue = false; // the update's pill, still to be seen: an automatic one restarts while nobody's looking
    int greetTries = 0;
    POINT greetAt{};
    bool stageHalo = false; // opened from halobar's cover: leaving it opens halobar's own player again
    bool stageAway = false; // opened from outside: leaving it goes straight back to the desktop, no panel
    bool StepTheme(float dt); // crossfade palettes, true while moving

    const Config& cfg;
    Model& model;
    HWND hwnd = nullptr;
    float scale = 1; // dpi / 96
    RECT monitor = {};
    RECT work = {}; // the screen less every taskbar, windows' or halobar's: a side panel keeps within it
    int reachUsed = 0; // halobar's dock height work was cut by, so a change re-places the panel
    float W = 0, H = 0; // panel size in dips
    const float overshoot = 46; // extra room for spring bounce below H
    float winH = 0; // current window height in dips
    float wantH = 0; // the depth last asked for; on the right edge the window stays deeper and a region trims it to this
    bool hidden = false, fullApp = false, tracking = false, armed = false;
    bool keys = false; // opened from the shortcut: the panel holds the keyboard until it closes
    HWND keysFrom = nullptr; // where the keyboard goes back to
    bool pillRgn = false; // the island's window region is on: the window is panel-wide, only the pill is live
    bool rgnOn = false; // any window region: the pill's, or the right edge's trim to the depth in use
    RECT rgnRect{}; // that region, to skip setting it again unchanged
    bool eco = false; // process in efficiency mode
    ULONGLONG bornAt = GetTickCount64(); // efficiency mode waits a little after launch: sign-in is when the full cores are needed
    bool locked = false, screenOff = false; // nobody can see the pill: its bars stop until the screen is back
    HPOWERNOTIFY displayNote = nullptr; // display on/off notices
    bool Unseen() const { return locked || screenOff; }

    static constexpr float kPeekH = 66; // peek banner height in dips
    static constexpr float kPeekSide = 300; // peek reach on a side edge, room for its text
    static constexpr float kAlarmH = 66, kAlarmSide = 300, kAlarmW = 440, kAlarmSideSpan = 148; // ringing alarm banner geometry in dips
    static constexpr ULONGLONG kDrinkShowMs = 120000; // a water reminder nobody answers goes up after two minutes
    static constexpr int kDrinkSnoozeSec = 10 * 60;
    float AlarmSpan() const { return Side() ? (std::min)(Span(), kAlarmSideSpan) : (std::min)(Span(), kAlarmW); }
    static constexpr float kIslandH = 34, kIslandW = 260; // island pill size in dips, width includes the shoulders
    static constexpr float kIslandSide = 240; // on a side edge the song runs along the pill like a book spine
    bool islandHot = false; // mouse over the island: show the expand hint
    bool stayWasAlways = false; // the island was set to always last second, to notice it being switched off
    float islandBars[4] = {}; // mini visualizer levels, eased per frame
    anim::Spring spring;
    bool opened = false, dragging = false, peeking = false, alarmBanner = false;
    int alarmHot = 0; // 0 none, 1 snooze button, 2 dismiss button
    bool meetAsk = false; // that banner is a meeting about to start: dismiss, and join in the other's place when it has a link
    sys::cal::Event meetNow; // the meeting it's about
    std::vector<std::pair<int64_t, std::wstring>> meetSaid; // told already, by start and title: once each
    ULONGLONG meetSynced = 0;
    int meetTick = 0, meetShown = -1; // seconds to the next look; the minutes the banner says, redrawn as they change
    bool AskMeet(const sys::cal::Event& ev);
    void MeetCheck(); // each second: the calendar kept fresh, and a meeting about to start told
    bool drinkAsk = false; // that banner is the water reminder's: snooze, and drink in dismiss's place
    ULONGLONG drinkAt = 0; // when it came down: unanswered, it goes up by itself
    void BannerDown(); // the alarm's banner drops, for whichever is asking
    D2D1_RECT_F alarmSnoozeR{}, alarmDismissR{};
    bool island = false; // island pill is up (or dropping)
    bool islandLook = false, alarmLook = false; // draw the narrow island / alarm pill shape, until it has fully retracted
    bool grow = false; // panel is expanding out of the island, width morphs
    bool islandNext = false; // the pending hover should raise the island, not the panel
    float winW = 0; // current window length along the edge in dips
    int edgeNow = 0, screensNow = 0; // placement the window is built for
    std::wstring screenNow; // the picked screen the window is built for
    bool PlaceStale() const { return model.Edge() != edgeNow || model.screens != screensNow || model.screen != screenNow || model.layout != layNow || (model.pinned != 0) != pinNow || (model.floating != 0) != floatNow; }
    HMONITOR mon = nullptr; // screen we live on, null = primary
    std::vector<HWND> strips; // hover strips on other screens, all-screens mode only
    D2D1_MATRIX_3X2_F shapeXform = D2D1::Matrix3x2F::Identity(); // this frame's shape placement, the glass mask reuses it
    std::wstring peekTitle, peekDetail;
    std::wstring peekCover, peekExe; // a game's picture, drawn where the icon goes
    enum PeekAct { kActNone, kActNotGame, kActRecord };
    int peekAct = kActNone; // a game's pill: its one chip, "not a game" on a start, "record" on a program asked about
    std::wstring peekActId; // the game the chip is about: another may have begun since
    D2D1_RECT_F peekActR{}; // the chip in window dips, for the tap
    bool peekActHot = false;
    void PeekAnswer(); // the chip tapped
    void AskGame(); // a program in no list filled its screen a while: record it?
    int peekIcon = 0;
    float dragOff = 0, dragY0 = 0, dragY = 0, dragVel = 0, pressTo = 0; // drag state, vel for fling
    double dragT = 0;

    Input input;
    Ui ui;
    bool hand = false;
    int page = 0, prevPage = 0;
    float pageT = 1; // page slide progress 0..1
    float railTop = 0, railBot = 0;
    static constexpr int kRailShown = 5; // more pages than this: the rail shows five and scrolls
    float railScroll = 0, railScrollTo = 0; // first shown slot, eased toward where the wheel or the page puts it
    int railSlotSeen = -1; // the active slot last frame: a new one is scrolled into view once
    float RailScroll(int n, int slot); // steps the scroll, keeps a newly picked page in view; 0 with five or fewer
    float RailFade(float pos, float lo, float hi, float n) const; // icon alpha near a clipped end, 1 elsewhere
    bool railHot = false; // this frame the mouse rests on the rail and nothing of ours wants the arrows
    bool railKeys = false; // the arrows are ours while it does
    static constexpr int kRailKeyPrev = 0x52A1, kRailKeyNext = 0x52A2; // hotkey ids, apart from the app's own shortcut
    void SyncRailKeys(bool want); // takes the arrow keys while the rail is hovered, hands them straight back after

    double lastFrame = 0;
    int framesSeen = 0, framesLate = 0; // the governor's window of animation frames
    UINT fastSync = 1; // vsyncs per animation frame: 1 normally, more on a machine that can't keep up
    double typedAt = -10; // the last key into a field: echoes go out at full rate, not the caret's idle pace
    bool lastFast = false, lastAmbient = false; // the last frame was animating, or only had slow motion in it: neither, and the next one comes out of rest
    double syncRetry = 0; // when to try full rate again
    double OnRefresh(double from) const; // the first moment from then on that's just past a screen refresh
    void ArmGlass(UINT refreshes); // books the next glass frame
    void Govern(bool fast, double gap); // steps animation down to a rate the machine holds, and back up
    bool needsFrame = false;
    double perfT0 = 0, perfDraw = 0;
    int perfN = 0;
    int perfWhy[6] = {}; // counts per redraw reason
    ComPtr<ID2D1Geometry> shapeC;
    float shapeH = -1, shapeW = -1; // -1 forces first rebuild

    Theme shellFrom, shellTo, shellNow, mediaFrom, mediaTo, mediaNow; // from/to lerp into now
    Seed shellSeed, mediaSeed; // what the palettes were built from, rebuilt on appearance change
    int lookNow = 0;
    HMONITOR followTo = nullptr; // every screen mode: the screen the open panel is moving to
    bool followCall = false; // a resting pill was called from that screen: once there, it answers like a hover
    HMONITOR adoptTo = nullptr; // a strip on another screen was touched while the pill rests here: moves after a moment's dwell
    void Answer(); // just moved to the screen that called: the panel or the pill, as a hover would
    int railTip = -1, railTipShown = -1; // rail icon under the mouse, and the one whose label is showing or fading
    D2D1_POINT_2F railTipAt{};
    void DrawRailTip(const Theme& t);
    void DrawTour(const Theme& t, float panelW, float panelH); // drawer_tour.cpp: the light, the dim around it and the step's card
    bool TourShows(int i) const; // that step has what it shows on this pc
    void TourGo(int from, int dir); // to the next step this pc has, that way
    void TourStart();
    void TourEnd(); // done or skipped: the last card's switch says whether it comes again
    int tourStep = -1, tourNth = 0, tourRun = 0; // the step showing, -1 none; each step and each run fades in afresh
    bool tourAgain = false, tourSeen = false; // the last card's switch; shown once this launch already
    D2D1_RECT_F tourSpots[4]{}; // where the pages last drew the quick tiles, the cover, add widgets and the settings tile
    void NewsShow(int view); // the update's screen over the whole panel: 1 its hello, 2 the notes
    void NewsEnd(); // carry on: the panel comes back
    void DrawNews(const Theme& t, float panelW, float panelH, float show); // drawer_news.cpp
    void NewsHello(const Theme& t, float panelW, float panelH);
    void NewsNotes(const Theme& t, float panelW, float panelH);
    float NewsPart(int i) const; // how far the screen's i-th part has risen into place
    int newsView = 0, newsLast = 0, newsFrom = 0; // showing: 0 none, 1 hello, 2 notes; the one fading out; where the notes were opened from
    double newsAt = -1; // when the view changed, -1 at the next frame: its parts rise in one after another
    float newsScroll = 0, newsWidth = 0;
    std::vector<ComPtr<IDWriteTextLayout>> newsLays; // the notes, wrapped for newsWidth
    std::vector<float> newsHeights;
    ComPtr<IDWriteTextLayout> newsIntro; // the hello's few words
    float newsIntroW = 0;
    int devTries = 0; // failed device builds in a row, retried on a short timer
    int bgNow = 0; // custom look background the themes were built with
    int pageDrawn = -1; // the page the last frame showed
    int accentModeNow = 0, accentHexNow = 0;
    bool typing = false;
    HWND typingFrom = nullptr; // window that had the keyboard before the hex field took it
    float shellT = 1, mediaT = 1;
    std::wstring wallKey;

    ComPtr<ID3D11Device> d3d;
    ComPtr<ID2D1DeviceContext> ctx;
    ComPtr<IDXGISwapChain2> swap;
    ComPtr<ID2D1Bitmap1> backBuf;
    ComPtr<IDCompositionDesktopDevice> dcomp; // made without a rendering device: a swapchain from a new device can go in its visual
    ComPtr<IDCompositionTarget> target;
    ComPtr<IDCompositionVisual2> visual;
    HANDLE frameWait = nullptr;
    std::unique_ptr<Canvas> canvas;

    uint64_t coverId = 0;
    bool hasCover = false; // the song's cover could be read: the media theme is made from it, whether or not coverSrc is still held
    ComPtr<IWICBitmapSource> coverSrc; // its pixels, for the next device; let go with the device when memory is short
    ComPtr<ID2D1Bitmap1> cover;
    ComPtr<ID2D1Bitmap> coverBlur;
    ComPtr<ID2D1Bitmap> coverBack; // the media page's full-bleed backdrop, baked once per cover while the panel shows

    void SyncMediaLyrics(double now); // the media page's lyrics: asked for as the fullscreen player does, laid out before the frame starts
    LyricView mediaLyr;
    std::wstring medKey;
    std::shared_ptr<const sys::Lyrics> medDoc;
    double medAsked = -1, medPoll = 0, medKeyAt = 0;
    D2D1_RECT_F medAt{}; // where the page last meant them to go
    uint64_t backFailed = 0; // the cover whose backdrop couldn't be baked
};
