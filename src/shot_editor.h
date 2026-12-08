#pragma once
// The screenshot editor: the picture big over a quiet room, marked up with arrows, shapes, text, numbered steps, a pen and a
// highlighter, parts blurred, pixelated or spotlit, and cropped. Marks stay editable until it's saved; everything is drawn
// again at the picture's own resolution for the file, never at the screen's.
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
#include "ui.h"

using Microsoft::WRL::ComPtr;

class ShotEditor {
public:
    ShotEditor(HMONITOR mon, sys::grab::Picture pic, const std::wstring& path, int format, int quality); // path: where it was saved, empty when it wasn't
    ~ShotEditor();
    ShotEditor(const ShotEditor&) = delete;
    ShotEditor& operator=(const ShotEditor&) = delete;

    bool Ok() const { return ctx != nullptr; }
    bool Done() const { return done; }
    bool Needs() const { return dirty; }
    HANDLE Wait() const { return frameWait; }
    void Frame(const Theme& t);
    const std::wstring& Saved() const { return path; } // the file as it is now, for the caller's thumbnail

    enum Tool { kSelect, kCrop, kPen, kMarker, kArrow, kLine, kRect, kEllipse, kText, kBlur, kPixel, kNumber, kSpot, kTools };

private:
    struct Mark {
        int kind = kPen;
        std::vector<D2D1_POINT_2F> pts; // picture pixels; shapes keep two, the pen and marker every point
        Color col{};
        float width = 4;
        std::wstring text;
        int number = 0;
    };
    struct State {
        std::vector<Mark> marks;
        D2D1_RECT_F crop{}; // picture pixels; empty: all of it
        int backdrop = 0; // 0 none; else a gradient round it, rounded corners and a shadow, in the file too
    };

    static LRESULT CALLBACK Proc(HWND, UINT, WPARAM, LPARAM);
    LRESULT Handle(UINT msg, WPARAM wp, LPARAM lp);
    bool MakeDev(UINT pxW, UINT pxH);
    void DrawMarks(const std::vector<Mark>& marks);
    void DrawMark(const Mark& m);
    void DrawEffects(const std::vector<Mark>& marks); // blur, pixelate and spotlight, from the picture itself
    void DrawTools(const Theme& t);
    void DrawSide(const Theme& t);
    void Stage(const Theme& t);
    D2D1_POINT_2F ToPic(D2D1_POINT_2F screen) const;
    D2D1_POINT_2F ToScreen(D2D1_POINT_2F p) const;
    int HitMark(D2D1_POINT_2F p) const;
    void Commit();
    void Undo();
    void Redo();
    void EndText(bool keep);
    bool Render(sys::grab::Picture& out); // the finished picture, at full resolution
    void Save(bool as);
    void CopyOut();
    void Say(const std::wstring& s);
    D2D1_RECT_F Crop() const; // the crop, or the whole picture
    D2D1::Matrix3x2F View() const; // picture pixels to the window's dips

    HWND hwnd = nullptr;
    float scale = 1, W = 0, H = 0;
    bool done = false, dirty = true;
    Input input;
    Ui ui;
    ComPtr<ID3D11Device> d3d;
    ComPtr<ID2D1DeviceContext> ctx;
    ComPtr<IDXGISwapChain2> swap;
    ComPtr<ID2D1Bitmap1> backBuf;
    ComPtr<IDCompositionDevice> dcomp;
    ComPtr<IDCompositionTarget> target;
    ComPtr<IDCompositionVisual> visual;
    HANDLE frameWait = nullptr;
    std::unique_ptr<Canvas> canvas;
    ComPtr<ID2D1Bitmap> image; // the picture on this device, at 96 dpi: a dip is a pixel
    ComPtr<ID2D1Effect> blur, shrink, grow;

    sys::grab::Picture pic;
    std::wstring path;
    int format = 0, quality = 92;
    State now;
    std::vector<State> steps;
    size_t stepAt = 0, savedAt = 0; // savedAt: the step last written out
    bool leaveAsked = false; // esc with marks not saved: once more leaves without them
    int pending = 0; // a button's save, save as or copy: run after the frame, never inside its drawing
    int tool = kArrow;
    int colour = 0, size = 1; // into the palette and the widths; colour past the palette: the picked one
    Color picked{}; // a colour taken off the picture with I
    bool hasPicked = false;
    Color Ink() const;
    void PickColour(D2D1_POINT_2F p); // the picture's colour there becomes the ink
    bool drawing = false; // a mark is being drawn
    Mark draft;
    int selected = -1;
    bool moving = false;
    D2D1_POINT_2F grabAt{};
    std::vector<D2D1_POINT_2F> grabPts;
    bool typing = false;
    int nextNumber = 1;
    float zoom = 1; // picture pixels to dips; fit until the wheel says otherwise
    bool fitted = true;
    D2D1_POINT_2F pan{}; // the picture's middle, from the stage's middle
    bool panning = false, spaceDown = false;
    D2D1_POINT_2F panFrom{}, panGrab{};
    D2D1_RECT_F stage{};
    std::wstring said;
    ULONGLONG saidAt = 0;
    double lastFrame = 0;
};
