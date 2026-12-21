#pragma once
// The screenshot editor: the picture big over a quiet room, marked up with arrows, shapes, text, numbered steps, a pen and a
// highlighter, parts covered, blurred, pixelated or spotlit, and cropped, its light and colour changed. Marks can be picked, moved, pulled about and
// restyled for as long as it's open; everything is drawn again at the picture's own resolution for the file, never at the screen's.
// The window, its device and the mouse are in shot_editor.cpp, the bars in shot_bars.cpp, saving and copying in shot_save.cpp.
#include <windows.h>
#include <d2d1_1.h>
#include <d3d11.h>
#include <dcomp.h>
#include <dxgi1_3.h>
#include <wrl/client.h>

#include <iterator>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "access.h"
#include "gfx.h"
#include "lightpanel.h"
#include "shot_canvas.h"
#include "shot_marks.h"
#include "shot_steps.h"
#include "sys_grab.h"
#include "theme.h"
#include "ui.h"

using Microsoft::WRL::ComPtr;

class ShotEditor {
public:
    ShotEditor(HMONITOR mon, sys::grab::Picture pic, const std::wstring& path, int format, int quality); // path: where it was saved, empty when it wasn't
    ShotEditor(HMONITOR mon, std::shared_ptr<sys::grab::Picture> pic, const std::wstring& path, int format, int quality, shot::Marks marks); // shared: a worker may still be reading it, so it's never changed here. marks: on it already, and in the file at path
    ~ShotEditor();
    ShotEditor(const ShotEditor&) = delete;
    ShotEditor& operator=(const ShotEditor&) = delete;

    bool Ok() const { return ctx != nullptr; }
    bool Done() const { return done; }
    bool Needs() const { return done || (!resting && (face[kRoom].dirty || face[kTop].dirty || face[kLow].dirty || (lightOpen && face[kPanel].dirty))); }
    HANDLE Wait() const; // what the next frame waits for; null: nothing, draw now. whoever waits on it calls Frame once it's signalled
    void Frame(const Theme& t);
    const std::wstring& Saved() const { return path; } // the file as it is now, for the caller's thumbnail
    const std::wstring& Why() const { return why; } // what stopped it opening, or closed it; empty when it was left

private:
    using Mark = shot::Mark;
    using State = shot::State;

    static constexpr uint32_t kPalette[] = {0xFF453A, 0xFF9F0A, 0xFFD60A, 0x32D74B, 0x0A84FF, 0xBF5AF2, 0xFFFFFF, 0x1C1C1E};
    static constexpr int kColours = (int)std::size(kPalette), kSizes = 3;
    static constexpr wchar_t kToolKeys[] = {L'V', L'C', L'P', L'H', L'A', L'L', L'R', L'O', L'T', L'B', L'X', L'N', L'S', L'K'}; // I takes a colour off the picture, G puts a backdrop round it
    static constexpr wchar_t kLightKey = L'E', kAsItCame = L'\\'; // the light's panel; held down, the picture without any
    static constexpr wchar_t kLightLast[] = L"ShotLight"; // the light of the last picture saved or copied
    static_assert((int)std::size(kToolKeys) == (int)shot::kTools);
    static constexpr float kSide = 36, kTopRoom = 84, kBottomRoom = 96; // the room's margins round the picture
    static constexpr float kToolBarH = 52, kToolBarTop = 16; // the tools across the top
    static constexpr float kStyleH = 52, kStyleBottom = 22, kSaidGap = 14, kSaidH = 34; // the bar along the bottom, and a word above it
    static constexpr float kPanelEdge = 16, kPanelAir = 8; // the light's panel: off the screen's edge and the bars, and its surface past it for the shade
    static constexpr float kTipGap = 8, kTipH = 30; // what the control under the mouse does, beside its bar

    enum Face { kRoom, kTop, kLow, kPanel, kFaces }; // the picture's own surface, and a small clear one over it for each bar: a hover never redraws the picture. the last is there only while the light's panel is open
    static constexpr int kBars = kFaces - kTop;
    struct Surface {
        ComPtr<IDXGISwapChain2> swap;
        ComPtr<ID2D1Bitmap1> buf;
        ComPtr<IDCompositionVisual> visual;
        HANDLE wait = nullptr;
        bool ready = false; // its turn has come and wasn't used: the signal isn't given twice
        bool dirty = true;
        LONG top = 0, left = 0; // where it sits in the window, pixels
    };
    struct Bar {
        Ui ui;
        Input in;
        double last = 0;
        bool busy = false; // something in it was still moving
        std::wstring tipNow, tipWas, tipText; // what the control under the mouse does: this frame, the last one, and kept while it fades out
        D2D1_RECT_F tipRect{}, tipAt{}; // under the mouse now; where the showing tip points
        double tipSince = 0;
    };
    enum Pend { kPendNone, kPendSave, kPendSaveAs, kPendCopy, kPendDone };

    static constexpr UINT kMsgJob = WM_APP + 1; // the worker is done

    static LRESULT CALLBACK Proc(HWND, UINT, WPARAM, LPARAM);
    LRESULT Handle(UINT msg, WPARAM wp, LPARAM lp);
    void Key(WPARAM key);
    void ControlKey(WPARAM key); // with ctrl held
    void Tick(WPARAM timer);
    LPCWSTR Cursor();
    bool BarKey(WPARAM key); // true when a control has the keyboard and the key was for it
    void Tab(int dir); // through the tools, the marks and the bar below
    void Heed(WPARAM wp, LPARAM lp); // what a screen reader wants done
    void Tell(); // and what it's told is here
    void Letter(wchar_t c); // one more for the words being typed

    // the device
    bool MakeDev(); // all of it from pic, so a lost device costs no marks
    bool MakeFace(Surface& s, IDXGIFactory2* factory, UINT w, UINT h, bool clear);
    void FreeDev();
    void Lost(); // a frame failed: made again after a moment, closed when that fails too
    bool MakePanel(); // the light's surface
    bool There(int which) const { return which != kPanel || lightOpen; } // that surface
    void Refit(); // the screen changed its size, place or scale
    bool Ready(Surface& s);
    bool Present(Surface& s);

    // the view
    D2D1_RECT_F Shown() const; // the part of the picture on show
    shot::View FitView() const;
    void GoTo(shot::View v, bool ease);
    void Halt(); // the view stays where it is now
    void Step(double nowS); // the view moves on
    void Moved(); // sampled quickly, until it has rested

    // the mouse on the picture, as it happens: a frame may come much later
    bool OnStage() const; // it's over the picture's room, not a bar or the panel
    D2D1_RECT_F PanelAt() const; // dips
    bool OverPanel(D2D1_POINT_2F p) const { return lightOpen && Inside(PanelAt(), p); }
    int BarAt() const { return OverPanel(mouse) ? kPanel - kTop : mouse.y < H / 2 ? 0 : kLow - kTop; } // the one under it, off the stage
    bool InBar() const; // the keyboard is in one
    void Press();
    bool Grab(D2D1_POINT_2F p); // a handle or a mark is under the mouse, and the press is for it
    void Hold(D2D1_POINT_2F p, int handle); // the picked mark is in hand, or the handle of it
    int HandleAt(D2D1_POINT_2F p) const; // the picked mark's, or -1
    bool HandleShows(int handle, int count, const Mark& m) const; // one in the middle goes when it would sit on the others
    void Move(POINT to);
    void Drag(D2D1_POINT_2F at);
    void Trail(POINT to); // every pixel the pen went over since the last message
    void Up(); // the left button let go, or taken away
    void Drop();
    void Cancel(); // what's being dragged is forgotten
    void Wheel(float notches);
    void Colour(int which); // the ink, put on what's picked or being typed
    void Size(int which); // the same for the size
    void Kind(int kind); // another tool of the same tile, for what's picked too
    float WidthOf(int kind, int which) const; // a size for that kind, by how big the picture is
    int SizeOf(const Mark& m) const; // the size nearest to its own
    bool Picked() const { return selected >= 0 && selected < (int)now.marks.size(); }
    void Swap(Mark m); // the picked mark becomes this one

    void Commit();
    void Undo();
    void Redo();
    void Remove(); // the picked mark
    void Double(); // another just like it, a little to the side
    void Nudge(float dx, float dy); // by picture pixels
    void Settle(); // a run of nudges becomes one undo step
    void Choose(int which); // a tool
    void NextBackdrop();
    void OpenLight(bool on);
    void Relight(int did); // what a hand did in the panel
    void AsItCame(bool on); // without its light, while a key is held
    bool PanelKey(WPARAM key); // true when the key was for a slider there
    void EndText(bool keep);
    void BlinkCaret(); // lit, and blinking from now
    void Leave(); // closes, asking once when marks aren't saved
    void Say(const std::wstring& s, bool stay = false); // stay: until something else is said
    void Touch() { face[kRoom].dirty = face[kTop].dirty = face[kLow].dirty = true; }
    Color Ink() const { return colour < kColours ? Color::Rgb(kPalette[colour]) : picked; }
    void PickColour(D2D1_POINT_2F p); // the picture's colour there becomes the ink

    // drawing
    bool DrawRoom(const Theme& t);
    void DrawOver(const Theme& t); // the caret, what's picked, the crop
    void DrawPick(const Theme& t); // its frame and handles
    bool DrawBar(int which, const Theme& t, double nowS); // kTop or kLow
    void DrawTools(Bar& b, const Theme& t);
    bool DrawTool(Bar& b, const Theme& t, uint32_t id, const D2D1_RECT_F& r, int which, bool on); // a round tile with its icon; true when pressed
    void DrawBackdrop(Bar& b, const Theme& t, const D2D1_RECT_F& r);
    void DrawLightTile(Bar& b, const Theme& t, const D2D1_RECT_F& r);
    void DrawPanel(Bar& b, const Theme& t);
    void DrawStyle(Bar& b, const Theme& t);
    float DrawKinds(Bar& b, const Theme& t, float x, float mid); // these three give back where they end
    float DrawSwatches(Bar& b, const Theme& t, float x, float mid);
    float DrawSizes(Bar& b, const Theme& t, float x, float mid);
    float DrawActs(Bar& b, const Theme& t, const D2D1_RECT_F& at); // from the right end; gives back where they start
    void DrawSaid(const Theme& t);
    void Tip(Bar& b, const D2D1_RECT_F& r, const std::wstring& text) const; // hovered: this explains it, after a moment
    void DrawTip(Bar& b, const Theme& t, bool below);
    int Shows() const { return Picked() ? now.marks[(size_t)selected]->kind : tool; } // what the bottom bar is about

    // saving and copying, on a worker
    struct Job;
    struct Kept { // the last file written, while nothing else has touched it
        std::wstring path; // empty: none, or not a png
        uint64_t rev = 0, size = 0;
        FILETIME at{};
    };
    void Run(int what); // a Pend; waits its turn when one is under way
    void Save(bool as);
    void CopyOut();
    bool Ask(std::wstring& to, int& fmt); // where to; false: thought better of it
    void Start(std::shared_ptr<Job> j);
    void JobDone();
    static void Work(Job& j);

    HWND hwnd = nullptr;
    float scale = 1, W = 0, H = 0;
    UINT pxW = 0, pxH = 0; // the window, in screen pixels
    bool done = false;
    bool resting = false; // a lost device gets a moment before it's made again
    int misses = 0; // frames failed in a row
    std::wstring why;
    Bar bar[kBars]; // kTop's, kLow's, then the panel's
    D2D1_POINT_2F mouse{-1e6f, -1e6f}, mousePx{-1e6f, -1e6f}; // dips, and the window's pixels
    Surface face[kFaces];
    Access access; // what a screen reader sees
    bool keys = true; // tab and enter work the bars: the panel's own setting
    mutable int asked = -1; // the surface whose turn the caller is waiting for
    ComPtr<ID3D11Device> d3d;
    ComPtr<ID2D1DeviceContext> ctx;
    ComPtr<IDCompositionDevice> dcomp;
    ComPtr<IDCompositionTarget> target;
    ComPtr<IDCompositionVisual> root;
    std::unique_ptr<Canvas> canvas;
    std::unique_ptr<shot::Easel> easel;
    Color seenBg{}, seenAccent{}; // the theme the surfaces were drawn in

    std::shared_ptr<sys::grab::Picture> pic; // read by the worker too: never changed once it's open
    std::wstring path;
    int format = 0, quality = 92;
    State now;
    shot::Steps steps;
    bool leaveAsked = false; // leaving with marks not saved: once more leaves without them
    bool leaving = false; // as soon as the file is written
    int pending = 0; // a Pend to run after the frame, never inside its drawing
    std::shared_ptr<Job> job; // the one under way
    std::thread worker;
    std::shared_ptr<const std::vector<uint8_t>> png; // on the clipboard, while it's ours: its bitmap is made from this when an app asks
    uint64_t pngRev = 0; // the state it shows
    Kept file;

    LightPanel light{kLightLast};
    bool lightOpen = false;
    bool lightHand = false; // a hand is on it: no undo step yet
    bool lightOff = false; // the picture as it came, while a key is held
    int lightLosing = 0; // what the room was drawn with

    int tool = shot::kArrow;
    int colour = 0, size = 1; // into the palette and the widths; colour past the palette: the picked one
    Color picked{}; // a colour taken off the picture with I
    bool hasPicked = false;
    bool down = false; // the left button
    bool drawing = false; // a mark is being drawn
    Mark draft; // the one drawn, typed or moved
    int selected = -1;
    bool moving = false, lifted = false; // the picked mark is held, and has left its place
    int pull = -1; // by this handle
    bool doubling = false; // a copy of it is
    bool nudging = false; // moved by the arrows, and not an undo step yet
    int beneath = -1; // the mark a press began on: a click picks it, a drag draws over it
    D2D1_POINT_2F grabAt{}; // where it's held; by a handle: how far off its middle
    DWORD penTime = 0; // the last point taken from the mouse's trail
    bool typing = false, caretOn = false;

    shot::View view, goal, from; // as drawn, where it's going, and where it came from
    bool easing = false, fitted = true, opened = false;
    bool fine = true; // it has rested: the slow, sharp filter
    double easeAt = 0;
    float wheelZoom = 0; // what the wheel asked for, before it settles on a whole ratio
    int shownPct = 0;
    bool panning = false, spaceDown = false;
    bool midDown = false; // the middle button pans, whatever the tool, and presses nothing
    std::wstring said;
};
