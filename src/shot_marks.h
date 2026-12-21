#pragma once
// The marks put on a picture: what they are, how they're drawn, and which one is under the mouse. Drawing takes a context and
// its factory from whoever asks, so the window, the worker that writes the file and a test off screen all draw them the same.
#include <d2d1_1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "gfx.h"
#include "sys_grab.h"

namespace shot {

enum Tool { kSelect, kCrop, kPen, kMarker, kArrow, kLine, kRect, kEllipse, kText, kBlur, kPixel, kNumber, kSpot, kCover, kTools }; // the last one used is remembered as its number: new ones go at the end

struct Mark {
    int kind = 0; // a Tool
    std::vector<D2D1_POINT_2F> pts; // picture pixels; shapes keep two, a bent arrow or line the point it's bent through between them, the pen and marker every point
    Color col{};
    float width = 4;
    std::wstring text;
};
using Marks = std::vector<std::shared_ptr<const Mark>>; // a finished mark never changes: every undo step shares it, and a cache knows it by its address

inline constexpr uint32_t kBackdrops[][2] = {{0x7F5AF0, 0x2CB1BC}, {0xFF8A00, 0xE52E71}, {0x00C6FF, 0x0072FF}, {0x232526, 0x5A5F66}, {0xF5F7FA, 0xC3CFE2}}; // corner to corner
inline constexpr int kBackdropN = (int)(sizeof kBackdrops / sizeof kBackdrops[0]);
inline constexpr float kBackdropRound = 0.22f; // the corners' round as a share of the padding
inline constexpr float kTextLine = 1.3f; // a row's height, in letter sizes

float BackPad(float w, float h); // the backdrop's room round a picture that big
D2D1_RECT_F Box(D2D1_POINT_2F a, D2D1_POINT_2F b);
D2D1_RECT_F Meet(const D2D1_RECT_F& a, const D2D1_RECT_F& b); // what both cover; empty when they don't touch
inline bool Empty(const D2D1_RECT_F& r) { return r.right <= r.left || r.bottom <= r.top; }
inline bool Straight(int kind) { return kind == kArrow || kind == kLine; } // two ends, and a bend between them
inline bool Boxed(int kind) { return kind == kRect || kind == kEllipse || kind == kBlur || kind == kPixel || kind == kSpot || kind == kCover; } // between two corners
inline bool Veil(int kind) { return kind == kCover || kind == kBlur || kind == kPixel; } // lies over what's under it, all across its box
inline bool Inked(int kind) { return kind != kCrop && kind != kBlur && kind != kPixel && kind != kSpot; } // has a colour
inline bool Alone(int kind) { return kind != kMarker && kind != kBlur && kind != kPixel && kind != kSpot; } // comes out the same whatever is under it, so it may wait on a clear layer
float Reach(const Mark& m); // how far past its points it may draw
int NumberAt(const Marks& list, int at); // which step the mark there is, or the next one with at past the end. counted, never kept: undo and delete can't leave a gap
inline constexpr int kMostHandles = 8;
int Handles(const Mark& m, D2D1_POINT_2F (&at)[kMostHandles]); // where it can be pulled, and how many: both ends and the bend, or a box's corners and sides in turn from its top left
Mark Pulled(const Mark& was, int handle, D2D1_POINT_2F to, bool even, float snap); // with that handle brought there. even: straight, square or bent evenly; snap: a bend this close to none is none
D2D1_POINT_2F Evened(D2D1_POINT_2F from, D2D1_POINT_2F to, int kind); // a line on the nearest 45 degrees, a box square
bool Extend(Mark& m, D2D1_POINT_2F p, float zoom); // one more point for a pen or marker stroke; false when it's on the same screen pixel as the last

struct Type { // what the words on a picture are set in. asked for on the ui thread, good on any
    ComPtr<IDWriteFactory> dwrite;
    ComPtr<IDWriteFontCollection> fonts;
    std::wstring family;
};
Type UiType();

class Painter { // draws marks on one context, in picture pixels: the caller's transform puts them on the screen or in the file
public:
    Painter(ID2D1DeviceContext* ctx, ID2D1Factory* factory, const Type& type);

    bool Paint(const sys::grab::Picture& pic, const Marks& list, size_t from, size_t to, const D2D1_RECT_F& seen) { return Paint(pic, list, from, to, seen, 0); } // those marks of the list that reach into seen, in order, over a picture that's drawn already: each is put on what came before it, so a cover hides words too. false: a blur or pixelate couldn't be made, and is blacked out instead
    void Backdrop(const D2D1_RECT_F& in, float pad, int which); // the gradient round the picture and a shadow under it
    void Fill(const D2D1_RECT_F& r, float radius, Color c);

    D2D1_RECT_F Bounds(const Mark& m); // its points, or its words
    bool Touches(const Mark& m, D2D1_POINT_2F p, float slack); // the point is on what it draws, or within slack of it
    int Hit(const Marks& list, D2D1_POINT_2F p, float slack, bool through = false); // the topmost there, or -1. through: not the covers, blurs and pixelates
    float TextWidth(const std::wstring& row, float size);

private:
    struct Blocks { // a covered part as a tiny picture, one pixel a block: made once, then only stretched
        int kind = 0, size = 0;
        RECT cells{};
        Marks below; // what it was drawn over
        ComPtr<ID2D1Bitmap> bmp;
        size_t bytes = 0;
        bool hand = false; // of a mark still being dragged: the next one replaces it
        uint32_t used = 0;
    };
    ID2D1SolidColorBrush* Brush(Color c);
    bool Paint(const sys::grab::Picture& pic, const Marks& list, size_t from, size_t to, const D2D1_RECT_F& seen, int deep);
    void Draw(const Mark& m, int number); // one that needs nothing of what's under it. number: which step it is
    void Pen(const Mark& m);
    void Arrow(const Mark& m);
    void Highlight(const sys::grab::Picture& pic, const Mark& m);
    D2D1_RECT_F Hidden(const Mark& m, const sys::grab::Picture& pic, int deep); // where a cover, blur or pixelate lies; under another one, out to every block it touches
    bool Hide(const sys::grab::Picture& pic, const Marks& list, size_t at, const D2D1_RECT_F& seen, int deep); // a blur or pixelate
    void Spots(float w, float h, const Marks& list); // one dimming of a w by h picture round all the spotlights
    ComPtr<ID2D1Geometry> Stroke(const Mark& m); // the line a pen, marker, line or arrow runs along; null for a dot
    ComPtr<ID2D1Geometry> Outline(const Mark& m, float& soft); // an arrow's whole shape; soft: the width of the stroke that rounds its corners
    ID2D1DeviceContext* Aside(size_t n); // another context on the same device, to draw on something else in the middle of a frame
    void Words(const Mark& m);
    void Number(const Mark& m, int number);
    void Dot(D2D1_POINT_2F o, float r, Color c);
    IDWriteTextFormat* Format(float size, DWRITE_TEXT_ALIGNMENT align);
    ComPtr<IDWriteTextLayout> Layout(const std::wstring& row, float size, float w, float h, DWRITE_TEXT_ALIGNMENT align);
    ComPtr<ID2D1Bitmap> BlocksOf(const sys::grab::Picture& pic, int kind, const RECT& cells, int size, const Marks& below, bool hand, int deep);
    bool Soak(const sys::grab::Picture& pic, const Marks& below, const RECT& cells, int size, std::vector<float>& v, int deep); // the marks under it, averaged in with the picture

    ComPtr<ID2D1DeviceContext> ctx;
    std::vector<ComPtr<ID2D1DeviceContext>> asides;
    ComPtr<ID2D1Factory> factory;
    Type type;
    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<ID2D1StrokeStyle> round;
    struct Fmt {
        float size;
        DWRITE_TEXT_ALIGNMENT align;
        ComPtr<IDWriteTextFormat> format;
    };
    std::vector<Fmt> formats;
    std::vector<Blocks> blocks;
    uint32_t turn = 0;
};

}
