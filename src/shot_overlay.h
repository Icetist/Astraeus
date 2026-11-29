#pragma once
// The screen held still over every monitor while a screenshot or a recording's area is picked: a region dragged out and
// fine-tuned, a window, or a whole screen. A window per monitor, one device for all of them; gone once something is picked.
#include <windows.h>
#include <d2d1_1.h>
#include <d3d11.h>
#include <dcomp.h>
#include <dxgi1_3.h>
#include <wrl/client.h>

#include <memory>
#include <string>
#include <vector>

#include "gfx.h"
#include "sys_grab.h"
#include "theme.h"

using Microsoft::WRL::ComPtr;

class ShotOverlay {
public:
    enum Mode { kRegion, kWindow, kScreen, kModes };
    enum Use { kShot, kRecord }; // a picture, or where a recording goes
    struct Pick {
        bool ok = false;
        int mode = kRegion;
        RECT rc{}; // on screen, in pixels
        HWND window = nullptr;
        HMONITOR mon = nullptr;
        sys::grab::Picture pic; // a shot's picture; empty for a recording
        bool edit = false; // the editor was asked for
    };

    ShotOverlay(std::vector<sys::grab::Screen> screens, int use, int mode, bool cursorInShot);
    ~ShotOverlay();
    ShotOverlay(const ShotOverlay&) = delete;
    ShotOverlay& operator=(const ShotOverlay&) = delete;

    bool Ok() const { return !panes.empty(); }
    bool Done() const { return done; }
    Pick& Result() { return result; }
    bool Needs() const { return dirty; }
    HANDLE Wait() const { return panes.empty() ? nullptr : panes[0].wait; }
    void Frame(const Theme& t);

private:
    struct Pane {
        HWND hwnd = nullptr;
        HMONITOR mon = nullptr;
        RECT rc{}; // screen pixels
        float scale = 1;
        sys::grab::Picture pic;
        ComPtr<IDXGISwapChain2> swap;
        ComPtr<ID2D1Bitmap1> back;
        ComPtr<IDCompositionTarget> target;
        ComPtr<IDCompositionVisual> visual;
        ComPtr<ID2D1Bitmap> shot; // the frozen screen on this device
        HANDLE wait = nullptr;
    };
    struct Spot { // a window that can be picked, front to back
        HWND hwnd;
        RECT rc;
        std::wstring title;
    };
    static LRESULT CALLBACK Proc(HWND, UINT, WPARAM, LPARAM);
    LRESULT Handle(HWND h, UINT msg, WPARAM wp, LPARAM lp);
    bool MakeDev();
    bool MakePane(Pane& p);
    void FindWindows();
    void DrawPane(const Theme& t, Pane& p);
    void DrawBar(const Theme& t, const Pane& p);
    void DrawLoupe(const Theme& t, const Pane& p);
    void DrawActions(const Theme& t, const Pane& p);
    RECT Hole() const; // what's lit: the region, the window under the mouse, or the screen
    int PaneAt(POINT pt) const;
    void Finish(bool take, bool edit);
    void Nudge(int dx, int dy);
    bool Button(const D2D1_RECT_F& r, int id); // a hit area for this frame; true when it was clicked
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
    int drag = 0; // 0 none, 1 drawing a region, 2 moving it, 3.. one of its handles
    RECT region{}; // screen pixels, normalized
    RECT grabbed{}; // the region as it was when a move or a handle began
    bool have = false; // a region is drawn and waits to be taken
    int hoverBtn = -1, clickBtn = -1; // this frame's buttons
    std::vector<std::pair<D2D1_RECT_F, int>> btnsWas, btnsNow; // last frame's hit areas: a press is tested against what was drawn
    size_t drawing = 0; // the pane being drawn
};
