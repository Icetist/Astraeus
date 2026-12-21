#pragma once
// The screen held still over every monitor while a screenshot or a recording's area is picked: a region dragged out and
// fine-tuned, a window, or a whole screen. A region can be marked up right there before it's taken. A window per monitor, one
// device for all of them; gone once something is picked.
#include <windows.h>
#include <d2d1_1.h>
#include <d3d11.h>
#include <dcomp.h>
#include <dxgi1_3.h>
#include <wrl/client.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "access.h"
#include "gfx.h"
#include "shot_marks.h"
#include "sys_grab.h"
#include "theme.h"

using Microsoft::WRL::ComPtr;

class ShotOverlay {
public:
    enum Mode { kRegion, kWindow, kScreen, kModes };
    enum Use { kShot, kRecord }; // a picture, or where a recording goes
    enum Act { kActCopy, kActSave, kActEdit, kActText, kActScroll, kActs, kActKeep = kActs }; // what a shot is wanted for; keep (a double click): copied and saved both, whatever the settings
    struct Pick {
        bool ok = false;
        int mode = kRegion;
        RECT rc{}; // on screen, in pixels
        HWND window = nullptr;
        HMONITOR mon = nullptr;
        sys::grab::Picture pic; // a shot's picture; empty for a recording or a scrolling capture
        int act = kActCopy;
        shot::Marks marks; // what was drawn on it, in its own pixels; the picture itself is as it was caught
        POINT point{}; // where the click was: a scrolling capture asks what scrolls right there
    };

    ShotOverlay(std::vector<sys::grab::Screen> screens, int use, int mode, bool cursorInShot);
    ~ShotOverlay();
    ShotOverlay(const ShotOverlay&) = delete;
    ShotOverlay& operator=(const ShotOverlay&) = delete;

    bool Ok() const { return !panes.empty(); }
    bool Done() const { return done; }
    Pick& Result() { return result; }
    bool Needs() const { return dirty || done; }
    HANDLE Wait() const; // what the next frame waits for; null: nothing, draw now. whoever waits on it calls Frame once it's signalled
    void Frame(const Theme& t);

private:
    enum Drag { kDragNone, kDragNew, kDragMove, kDragEdge, kDragMark = kDragEdge + 8 }; // a new region, the region, one of its eight handles, a mark
    enum Piece { kShade, kHandles, kLabel, kActions, kTip, kAcross, kDown, kLoupe, kBar, kHint, kPieces }; // what's laid over a frozen screen
    struct Hot { // something that can be clicked
        D2D1_RECT_F r;
        int id;
        const wchar_t* name;
        bool on = false, hover = false;
    };
    struct Look { // a screen's frame, worked out before any of it is drawn: only the pieces that changed are
        D2D1_RECT_F box[kPieces]{}; // dips; empty: not there
        uint64_t key[kPieces]{}; // another number when it shows something else in the same place
        D2D1_RECT_F lit{}; // what isn't dimmed; empty: nothing
        std::wstring label;
        const wchar_t *tip = nullptr, *hint = nullptr;
        std::vector<Hot> hot;
    };
    struct Pane {
        HWND hwnd = nullptr;
        HMONITOR mon = nullptr;
        RECT rc{}; // screen pixels
        float scale = 1;
        sys::grab::Picture pic;
        ComPtr<IDXGISwapChain2> swap;
        ComPtr<ID2D1Bitmap1> back;
        ComPtr<IDCompositionTarget> target;
        ComPtr<IDCompositionVisual> root, still, over; // the frozen screen, put there once, and a clear surface for all that moves on it
        ComPtr<IDCompositionSurface> frozen;
        HANDLE wait = nullptr;
        bool ready = false; // its turn has come and wasn't used: the signal isn't given twice
        bool fresh = true; // nothing of it can be kept: drawn whole
        Look was; // as it was last drawn
        std::vector<RECT> harmWas; // what that frame changed, pixels: the other buffer hasn't got it yet
        std::unique_ptr<Access> access; // what a screen reader sees of it
    };
    struct Before { // what ctrl+z goes back to
        shot::Marks marks;
        RECT region{};
        bool area = false; // the region too: it was left for another
    };
    struct Spot { // a window that can be picked, front to back
        HWND hwnd;
        RECT rc;
        std::wstring title;
    };
    struct Scroller { // something in a window that scrolls up and down
        HWND owner;
        RECT rc;
    };
    struct Finder { // filled off the ui thread, window by window: a hung app never holds the overlay up
        std::mutex mu;
        std::vector<Scroller> found;
        std::vector<HWND> searched; // windows whose look is finished
    };
    std::shared_ptr<Finder> finder;
    bool scrollPick = false; // l: only what scrolls can be picked, for a scrolling capture
    void FindScrollers();
    bool ScrollHole(RECT& rc) const; // the innermost scrolling part under the mouse, in the window in front there
    static LRESULT CALLBACK Proc(HWND, UINT, WPARAM, LPARAM);
    LRESULT Handle(HWND h, UINT msg, WPARAM wp, LPARAM lp);
    bool MakeDev();
    bool MakePane(Pane& p);
    void FindWindows();
    bool Freeze(Pane& p); // its picture onto the still surface
    bool Turn(Pane& p); // it can be drawn now

    // the mouse
    void Press(int cur);
    void Shape(); // the region follows it
    void Release(int cur);
    void Click(int id);
    LPCWSTR Cursor() const;

    // the marks, in the pixels of the picture the region is on
    int Home() const; // the region's screen
    void Hold(int kind); // a tool taken, or put down when it's the one held
    void StartMark(POINT at);
    void DragMark(POINT to);
    void EndMark();
    void CancelMark();
    void Undo();
    void Leave(); // the region goes, with what was drawn on it; ctrl+z brings both back
    void SameAgain(); // the last region taken
    bool LastArea(RECT& r) const; // false: none yet, or its screen isn't there now
    void Stir(const shot::Mark& m); // it changed there
    bool Marked() const { return mode == kRegion && have && !scrollPick && (!marks.empty() || drag == kDragMark); }

    // drawing
    Look Plan(const Pane& p);
    void PlanActions(const Pane& p, Look& k);
    void PlanBar(const Pane& p, Look& k);
    const wchar_t* Hint() const; // what can be done now
    std::vector<RECT> Harm(const Pane& p, const Look& k) const;
    bool DrawPane(const Theme& t, Pane& p, const Look& k, std::vector<RECT> harm); // false: the card is gone
    void DrawPieces(const Theme& t, const Pane& p, const Look& k, const D2D1_RECT_F& seen);
    void DrawMarks(const Pane& p, const Look& k, const D2D1_RECT_F& seen);
    void DrawShade(const Theme& t, const Pane& p, const Look& k, const D2D1_RECT_F& seen);
    void DrawActions(const Theme& t, const Look& k);
    void DrawBar(const Theme& t, const Look& k);
    void DrawLoupe(const Theme& t, const Pane& p, const Look& k);
    void FillLoupe(const Pane& p);
    void FillUnder(const Pane& p); // a highlighter blends with what's under it, so those parts of the picture come along on the clear surface
    void Tell(const Pane& p, const Look& k) const;
    D2D1_SIZE_F Dips(const Pane& p) const { return {(p.rc.right - p.rc.left) / p.scale, (p.rc.bottom - p.rc.top) / p.scale}; }
    RECT Hole() const; // what's lit: the region, the window under the mouse, or the screen
    int PaneAt(POINT pt) const;
    void Finish(bool take, int act = kActCopy);
    bool Ready() const { return mode != kRegion || have; } // something lit that can be taken
    void Nudge(int dx, int dy);
    D2D1_POINT_2F Local(const Pane& p, POINT pt) const { return {(pt.x - p.rc.left) / p.scale, (pt.y - p.rc.top) / p.scale}; }

    std::vector<Pane> panes;
    std::vector<Spot> spots;
    ComPtr<ID3D11Device> d3d;
    ComPtr<ID2D1DeviceContext> ctx;
    ComPtr<IDCompositionDevice> dcomp;
    std::unique_ptr<Canvas> canvas;
    int use = kShot, mode = kRegion;
    bool cursorInShot = false;
    bool done = false, dirty = true;
    Pick result;

    POINT mouse{}; // screen pixels
    bool down = false, pressed = false, released = false;
    POINT pressAt{};
    int drag = kDragNone; // a Drag, or kDragEdge and on: which handle
    RECT region{}; // screen pixels, normalized
    RECT grabbed{}; // the region as it was when a move or a handle began
    RECT last{}; // the region taken the time before
    bool have = false; // a region is drawn and waits to be taken
    int hoverBtn = -1, pressBtn = -1;
    int fired = -1; // a button a screen reader pressed
    std::vector<std::pair<D2D1_RECT_F, int>> btnsWas, btnsNow; // last frame's hit areas: a press is tested against what was drawn
    size_t drawing = 0; // the pane being drawn
    mutable int asked = -1; // the pane whose turn the caller is waiting for
    int late = -1; // one with something to draw whose turn hadn't come
    Color seenBg{}, seenAccent{}; // the theme it's drawn in

    int tool = shot::kSelect; // the mark in hand; kSelect: none, the mouse adjusts the region
    shot::Marks marks;
    shot::Mark draft; // the one being drawn
    std::vector<Before> before;
    D2D1_RECT_F stir{}; // picture pixels: where marks changed since the last frame
    std::unique_ptr<shot::Painter> painter; // made with the first tool: most shots need none
    ComPtr<ID2D1Bitmap> under, loupe; // the picture under the highlights; the pixels round the mouse
    RECT underAt{}; // picture pixels
};
