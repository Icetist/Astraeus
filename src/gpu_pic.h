#pragma once
// Puts a picture or a clip's frame on a target with the graphics card: placed, shrunk well, its light and colour changed by
// grade.h's table, sharpened and dithered. The same maths as grade::Paint, which is what to call when Make says no.
//
// Threads: gfx::D2D() is a single-threaded factory, for the ui thread only. A worker that draws makes its own device and
// its own multi-threaded d2d factory, as sys_rec.cpp does, and a GpuPic of its own on that. On a device shared with the ui
// a worker only copies or uses the video processor: the passes here stay on the thread that draws with the device. Between
// d2d's BeginDraw and EndDraw on the same device, flush d2d first.
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <cstdint>
#include <vector>

#include "grade.h"

class GpuPic {
public:
    // its views must belong to this device, and its texture be no target at the time. w and h are the texture's own size, and each view a
    // plain 2d one: a decoder's picture, a slice of an array with rows to spare below, is copied out to one of its own size first
    struct Source : grade::Pic {
        ID3D11ShaderResourceView* pic = nullptr; // Nv12: the brightness, as r8
        ID3D11ShaderResourceView* chroma = nullptr; // Nv12: the colour, as r8g8
        uint64_t stamp = 0; // another number whenever the pixels change: the small copies are kept by it. tiles of one picture share it. 0: never kept
    };

    static bool Built(); // this exe has its shaders
    bool Make(ID3D11Device* device); // false: use grade::Paint instead
    void Drop(); // all of it, before the device goes
    bool Ready() const { return ready; } // false again once a Draw finds the card gone: Make on a new device, with new views

    // g and t null: placed only. the target's own pixels there are replaced, not blended. its format: plain 8 bits or half floats, never an _SRGB view
    bool Draw(const Source& s, const grade::Grade* g, const grade::Table* t, const grade::View& v, ID3D11RenderTargetView* out);
    bool MakeBase(const Source& whole); // Draw does it itself for a whole picture; before tiles of it, call this or UseBase
    bool UseBase(const grade::Base& b, uint64_t stamp);

    void Time(bool on) { timing = on; } // measure each Draw's work on the card
    bool Took(float& ms, float& with); // a measured one is in, oldest first, with its tag; never waits
    float tag = 1; // handed back with the time of what's drawn under it: the preview's scale

private:
    template <class T> using Com = Microsoft::WRL::ComPtr<T>;
    struct Tex {
        Com<ID3D11Texture2D> tex;
        Com<ID3D11ShaderResourceView> view;
        Com<ID3D11RenderTargetView> target;
        UINT w = 0, h = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    };
    struct Cube { // a table on the card
        Com<ID3D11Texture3D> tex;
        Com<ID3D11ShaderResourceView> view;
        int n = 0;
        uint64_t id = 0;
    };
    struct Key { // which tile of which picture a small copy is of
        uint64_t stamp = 0;
        uint32_t left = 0, top = 0, w = 0, h = 0;
        bool operator==(const Key&) const = default;
    };
    static constexpr UINT kSources = 4;
    struct Job { // one pass
        ID3D11PixelShader* shader;
        ID3D11RenderTargetView* to;
        UINT w, h; // the target's size
        D3D11_RECT part;
        ID3D11ShaderResourceView* from[kSources];
        bool crisp;
    };
    struct Clock { // one Draw being measured
        Com<ID3D11Query> sure, from, to;
        float tag = 1;
        bool out = false;
    };
    static constexpr int kClocks = 4; // the card runs a frame or two behind; past this many unread, a Draw goes unmeasured

    bool Fit(Tex& t, UINT w, UINT h, DXGI_FORMAT format);
    void Run(const Job& j, const fx::Params& p);
    bool Shrink(const Source& s, int levels, Source& out); // out: the copy to read in its place
    bool Passes(const Source& s, const grade::Grade* g, const grade::Table* t, const grade::View& v, ID3D11RenderTargetView* out);
    bool Sharpened(const Source& from, const fx::Params& p, const Cube& cube, ID3D11RenderTargetView* out, UINT w, UINT h, const D3D11_RECT& part);
    Cube* Upload(const grade::Table& t);
    Clock* Begin();

    Com<ID3D11Device> dev;
    Com<ID3D11DeviceContext> ctx;
    Com<ID3D11VertexShader> full;
    Com<ID3D11PixelShader> grading, sharpening, basing;
    Com<ID3D11Buffer> params;
    Com<ID3D11SamplerState> linear, point;
    Com<ID3D11RasterizerState> raster;
    std::vector<Tex> copies; // each a quarter of the one before
    size_t copied = 0; // how many of them are of copiesOf
    Key copiesOf;
    Tex base, spare; // the filter's two numbers, and the other end of its passes
    uint64_t baseOf = 0;
    uint32_t baseW = 0, baseH = 0; // the picture it was made from; 0: handed in
    bool based = false;
    Cube cubes[2]; // a drag's and the fine one, so letting go doesn't make one anew
    Tex band; // what sharpening reads
    Clock clocks[kClocks];
    int clockNext = 0, clockRead = 0;
    bool timing = false, ready = false;
};

struct Adapt { // a preview that's too much for the card gets smaller while a hand is on it, and whole again at rest
    static constexpr float kSlowMs = 12; // a 60 Hz frame, less what the rest of the window takes
    static constexpr int kSlowTimes = 2;
    static constexpr float kScales[] = {1, 0.75f, 0.5f};

    float Scale() const { return kScales[at]; }
    bool Took(float ms, float scale) { // a Draw's time and the scale it was drawn at; true: smaller from now on
        if (scale != Scale() || ms <= kSlowMs) return false; // one from before the last step says nothing about this one
        if (++slow < kSlowTimes || at + 1 >= (int)(sizeof kScales / sizeof *kScales)) return false;
        ++at, slow = 0;
        return true;
    }
    bool Rest() { // the hand is off; true: draw once more, whole
        const bool was = at > 0;
        at = slow = 0;
        return was;
    }

private:
    int at = 0, slow = 0;
};
