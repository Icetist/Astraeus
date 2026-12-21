#pragma once
// The picture on the table: where it sits, the tiles of it that are in view, and the two finished layers a mark in hand is
// drawn over and under. Its light and colour are changed between the tiles and the marks, so a mark is never tinted. It draws on whatever target the context has, so it can be timed off screen. Print, at the end, is the same
// picture for a file: whole, at its own size, a strip at a time, on a device of its own.
#include <d2d1_1.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

#include "gpu_pic.h"
#include "grade.h"
#include "shot_marks.h"
#include "shot_steps.h"
#include "sys_grab.h"

namespace shot {

using Source = std::shared_ptr<const sys::grab::Picture>; // never written to while it's shared: the worker reads it too

struct View {
    float zoom = 1; // screen pixels to a picture pixel: 1 is really 100%
    D2D1_POINT_2F at{}; // the window pixel the picture's corner is on
    D2D1::Matrix3x2F Matrix() const { return D2D1::Matrix3x2F(zoom, 0, 0, zoom, at.x, at.y); }
    D2D1_POINT_2F ToPic(D2D1_POINT_2F p) const { return {(p.x - at.x) / zoom, (p.y - at.y) / zoom}; }
    void Snap() { at = {std::round(at.x), std::round(at.y)}; } // onto whole pixels, or 100% isn't sharp
    bool operator==(const View& o) const { return zoom == o.zoom && at.x == o.at.x && at.y == o.at.y; }
};

D2D1_RECT_F Kept(const State& s, const sys::grab::Picture& p); // the crop, or the whole picture
grade::Pixels Whole(const sys::grab::Picture& p); // as the light's engine takes it
float WholeZoom(float zoom); // the whole ratio it's a hair away from, or zoom itself

class Levels { // the picture and its halves, each made the first time it's wanted
public:
    struct Level {
        UINT w = 0, h = 0;
        const uint8_t* px = nullptr;
    };
    explicit Levels(Source p);
    const sys::grab::Picture& Pic() const { return *pic; }
    const Source& Share() const { return pic; }
    Level At(int n);
    int Least(double pixels) const; // the smallest that still has that many
    int For(float zoom, float under) const; // the one to draw at that zoom. under 1 the next smaller one may serve though it has only that share of the pixels

private:
    Source pic;
    int count = 1;
    std::vector<std::vector<uint8_t>> halves; // [0] is half the size, [1] a quarter
};

class Tiles { // what's in view, on the card; the longest unused goes first
public:
    Tiles();
    bool Draw(ID2D1DeviceContext* ctx, Levels& from, const View& v, const RECT& part, D2D1_INTERPOLATION_MODE mode); // the window pixels in part, with no transform set. false: the card had no room for some of it
    void Trim(); // down to what this pc can spare: after drawing, so a view that needs more still shows

private:
    struct Tile {
        ComPtr<ID2D1Bitmap> bmp;
        size_t bytes = 0;
        uint32_t used = 0;
    };
    ID2D1Bitmap* Get(ID2D1DeviceContext* ctx, Levels& from, int level, int x, int y, const RECT& px);
    std::unordered_map<uint64_t, Tile> tiles;
    const int size;
    size_t total = 0;
    uint32_t turn = 0;
};

class Toned { // the picture as a blur or a pixelate has to see it: with its light. only the parts under one are made
public:
    const sys::grab::Picture& Of(const Source& pic, const Marks& all, const grade::Grade* how, const grade::Table& by, const grade::Base* base, const D2D1_RECT_F& kept, bool quick, bool& fresh); // how null: as it came. fresh: what a painter keeps of the last one is out of date

private:
    sys::grab::Picture copy; // the whole picture's size, so only while there's a blur on one with its light changed
    std::vector<D2D1_RECT_F> done; // the parts that are
    uint64_t table = 0; // by this one; 0: the picture itself was given
};

struct Scene {
    const State* now = nullptr;
    View view;
    D2D1_RECT_F shown{}; // picture pixels on show: the crop, or all of it while cropping
    int backdrop = 0; // which one is drawn round it, 0 none
    RECT room{}; // window pixels it may cover: never over a bar's place
    const Mark* hand = nullptr; // the mark being drawn, typed, moved or pulled: on top, unless it's one of the finished ones
    int held = -1; // then its place among them, where it stays in hand too
    bool moving = false; // the view is on the move: quick sampling, and no layers made just to be thrown away
    const grade::Grade* light = nullptr; // what's done to the picture's light and colour; null: as it came
    bool quick = false; // a hand is on it: coarser, and smaller when the card can't keep up
    int losing = 0; // instead of the picture what its light loses: 1 at the bright end, 2 at the dark
    float scale = 1; // window pixels to a dip
    Color bg, tint; // the room behind it
};

class Easel {
public:
    Easel(ID2D1DeviceContext* ctx, ID2D1Factory* factory, const Type& type, Source pic, UINT w, UINT h); // w, h: the window, in pixels
    void Draw(const Scene& s); // everything but what the window lays over it. between BeginDraw and EndDraw, on the target that's set, a dip a pixel
    Painter& Marker() { return painter; }
    Levels::Level Few(double pixels) { return levels.At(levels.Least(pixels)); } // a small copy of the picture, of at least that many. its pixels stay where they are
    std::shared_ptr<const grade::Base> Surroundings(); // for a file of the same picture: it comes out as it was shown
    Color ColourAt(UINT x, UINT y); // the picture's colour there, as it was last drawn

private:
    using Key = std::array<float, 24>;
    bool Under(const Scene& s, const Marks& all, size_t to, bool layer); // the room, the picture, and the marks before that one. false, here and for Put: some of it couldn't be made, so it isn't kept
    void Room(const Scene& s);
    const grade::Base* Around() { return grade::NeedsBase(light) ? Surroundings().get() : nullptr; }
    void Lit(const Scene& s); // the table brought up to date
    bool Shine(const Scene& s, const RECT& part, bool layer, bool& whole); // the picture there with its light, into shone. layer: under is the target, and what's in it may go
    bool ShineCard(const Scene& s, const RECT& part, bool& whole);
    bool ShineSlow(const Scene& s, const RECT& part);
    bool Card(); // the graphics card can do it
    bool Board(ComPtr<ID2D1Bitmap1>& b, ComPtr<ID3D11ShaderResourceView>* read, ComPtr<ID3D11RenderTargetView>* draw); // as big as the window, for both d2d and the light's passes
    bool Put(const Scene& s, const Marks& all, size_t from, size_t to); // marks over whatever is drawn already
    bool In(const Scene& s, const D2D1_RECT_F& bounds, bool square = false); // picture pixels from here to Out, clipped to what's shown; true: to its rounded corners. square: never those, they need a layer of their own and some marks must see what's under them
    void Out(bool rounded);
    bool Layer(ComPtr<ID2D1Bitmap1>& b, Key& key);
    void FillUnder(const Scene& s, const Marks& all, size_t to); // the layer brought up to date: a new mark is put on top of it, anything else makes it again
    void FillOver(const Scene& s, const Marks& all, size_t from);
    D2D1_RECT_F Seen(const Scene& s) const; // the picture pixels in view

    ComPtr<ID2D1DeviceContext> ctx;
    ComPtr<ID2D1Factory> factory;
    Levels levels;
    Tiles tiles;
    Type type;
    Painter painter;
    D2D1_SIZE_U size{};
    ComPtr<ID2D1Bitmap1> under, over; // the picture with the marks under the one in hand, and those over it on nothing: the second only while one is in hand, and never with little memory
    Key underKey{}, overKey{};
    Marks underHas, overHas; // the very marks drawn in each
    bool underDim = false; // its spotlights have dimmed the rest

    const sys::grab::Picture* below = nullptr; // what the marks see under them
    Toned toned;
    grade::Grade light;
    grade::Table table; // of none: the picture is shown as it came
    int tableLoss = 0;
    std::shared_ptr<const grade::Base> base; // made once: the picture never changes
    ComPtr<ID3D11Device> d3d;
    GpuPic card;
    Adapt adapt;
    bool cardAsked = false, baseOn = false;
    ComPtr<ID3D11ShaderResourceView> underRead;
    ComPtr<ID2D1Bitmap1> shone; // the picture with its light; nothing without one
    ComPtr<ID3D11RenderTargetView> shoneDraw;
    ComPtr<ID2D1Bitmap> slow; // the same, when the processor made it
    D2D1_RECT_F shoneFrom{}, shoneTo{}; // where in it, and where that goes in the window
    float shoneScale = 1;
};

struct Snapshot { // all a file needs, taken in an instant: the marks are shared, never copied
    Source pic;
    State now;
    Type type;
    std::shared_ptr<const grade::Base> base; // the window's, so the light comes out the same; null: made when it's needed
};

class Print { // the finished picture in rows: on one thread, any one, with com started on it
public:
    ~Print();
    bool Open(const Snapshot& s, bool software); // software: without the graphics card, when that's what failed
    sys::grab::Source Rows(); // while this lives
    bool Failed() const { return failed; } // it was the drawing that went wrong, not the disk

private:
    bool Draw(UINT y, UINT rows, uint8_t* out);
    bool Piece(UINT x, UINT y, UINT w, UINT h);
    bool Lights(const D2D1_PIXEL_FORMAT& pf, const D2D1_SIZE_U& piece, bool software); // what the light needs
    bool Shine(const D2D1_RECT_F& seen); // that stretch of the picture with its light, into part
    Snapshot of;
    ComPtr<ID3D11Device> d3d;
    ComPtr<ID2D1Factory1> factory;
    ComPtr<ID2D1DeviceContext> ctx;
    std::unique_ptr<Painter> painter;
    ComPtr<ID2D1Bitmap1> target, read;
    ComPtr<ID2D1Bitmap> part; // the stretch of the picture under this piece
    D2D1_RECT_F kept{};
    float pad = 0; // the backdrop's room
    UINT fileW = 0, fileH = 0, step = 0, across = 0; // across: how wide a piece may be
    bool failed = false;
    bool lit = false; // the picture's light is changed
    grade::Table table;
    Toned toned;
    const sys::grab::Picture* below = nullptr;
    GpuPic card; // not ready: the processor does it
    ComPtr<ID3D11Texture2D> raw; // the stretch as it came
    ComPtr<ID3D11ShaderResourceView> rawRead;
    ComPtr<ID3D11RenderTargetView> partDraw;
    std::vector<uint8_t> slow;
};

}
