// The picture stays in ordinary memory, whole and halved, and only the tiles in view go to the card: any size opens. Each
// window pixel comes from one tile alone, and every tile carries a rim of its neighbours, so no seam shows however it's
// sampled. The layers are remade only when what's in them changed; a mouse move copies them and draws one mark.
#include "shot_canvas.h"

#include <d2d1_1helper.h>

#include <algorithm>
#include <cstring>
#include <exception>
#include <utility>

#include "mem.h"

namespace shot {

namespace {

constexpr int kTile = 1024, kTileSmall = 512; // a side; small ones waste less past the view's edge
constexpr int kRim = 8; // pixels of its neighbours round a tile: the fine filter reaches this far
constexpr size_t kMb = 1u << 20, kRoomyMax = 96 * kMb, kTightMax = 48 * kMb, kSmallMax = 24 * kMb; // of tiles on the card
constexpr float kShort = 0.7f; // with little memory a level with this share of the wanted pixels will do: a quarter of the memory, a little softer
constexpr UINT kLeast = 256; // no use halving past this
constexpr uint64_t kIdBits = 0xFFFFFF; // as much of a number as a float holds whole
constexpr float kBlocky = 4; // pixels stay square from here on, at any ratio
constexpr float kWholeSlack = 0.03f; // this close to a whole ratio is that ratio
constexpr uint64_t kStamp = 1; // the one picture there is, to the light's passes
constexpr float kRough = 0.25f; // the processor's share of the window's pixels each way while a hand is on the light
constexpr size_t kTonedMost = 64 * kMb; // a bigger picture's blurs keep the light it came with, on screen and in the file alike
constexpr float kTonedCells = 7, kTonedLeast = 20, kTonedPast = 64; // what's made round a blur: as many of its widest blocks as it reads past its edge, and some more so a drag doesn't make it every time
constexpr float kTonedQuick = 400000; // pixels: more than this waits until the hand is off the light
constexpr float kLift = 6.3f, kEdge = 2; // the soft shade round the picture, dips

std::vector<uint8_t> Halve(const Levels::Level& s) { // each pixel the mean of four; an odd edge is doubled
    const UINT w = (s.w + 1) / 2, h = (s.h + 1) / 2;
    std::vector<uint8_t> out((size_t)w * h * 4);
    for (UINT y = 0; y < h; ++y) {
        const uint8_t* a = s.px + (size_t)(y * 2) * s.w * 4;
        const uint8_t* b = y * 2 + 1 < s.h ? a + (size_t)s.w * 4 : a;
        uint8_t* d = out.data() + (size_t)y * w * 4;
        for (UINT x = 0; x < s.w / 2; ++x, a += 8, b += 8, d += 4)
            for (int i = 0; i < 4; ++i) d[i] = (uint8_t)((a[i] + a[i + 4] + b[i] + b[i + 4] + 2) >> 2);
        if (s.w & 1)
            for (int i = 0; i < 4; ++i) d[i] = (uint8_t)((a[i] + b[i] + 1) >> 1);
    }
    return out;
}

bool IsWhole(float zoom) { return zoom >= 1 && std::fabs(zoom - std::round(zoom)) < 0.001f; }

D2D1_INTERPOLATION_MODE Filter(float zoom, bool quick) {
    if (IsWhole(zoom) || zoom >= kBlocky) return D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR;
    if (quick) return D2D1_INTERPOLATION_MODE_LINEAR;
    return zoom > 1 ? D2D1_INTERPOLATION_MODE_CUBIC : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC;
}

D2D1_RECT_F Dips(const RECT& r) { return {(float)r.left, (float)r.top, (float)r.right, (float)r.bottom}; }

grade::Box ToBox(const D2D1_RECT_F& r) { return {r.left, r.top, r.right, r.bottom}; }

bool Holds(const D2D1_RECT_F& out, const D2D1_RECT_F& in) { return in.left >= out.left && in.top >= out.top && in.right <= out.right && in.bottom <= out.bottom; }

ComPtr<ID3D11Device> DeviceOf(ID2D1DeviceContext* ctx) {
    ComPtr<ID2D1Device> d;
    ComPtr<ID2D1Device2> two;
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<ID3D11Device> out;
    ctx->GetDevice(&d);
    if (d && SUCCEEDED(d.As(&two)) && SUCCEEDED(two->GetDxgiDevice(&dxgi))) dxgi.As(&out);
    return out;
}

}

D2D1_RECT_F Kept(const State& s, const sys::grab::Picture& p) {
    if (s.crop.right - s.crop.left >= 1 && s.crop.bottom - s.crop.top >= 1) return s.crop;
    return {0, 0, (float)p.w, (float)p.h};
}

grade::Pixels Whole(const sys::grab::Picture& p) {
    grade::Pixels s;
    s.w = p.w, s.h = p.h, s.px = p.px.data(), s.pitch = (size_t)p.w * 4;
    return s;
}

float WholeZoom(float zoom) {
    const float n = (std::max)(1.0f, std::round(zoom));
    return std::fabs(zoom / n - 1) < kWholeSlack ? n : zoom;
}

Levels::Levels(Source p) : pic(std::move(p)) {
    for (UINT side = (std::max)(pic->w, pic->h); side > kLeast; side = (side + 1) / 2) ++count;
}

Levels::Level Levels::At(int n) {
    Level l = {pic->w, pic->h, pic->px.data()};
    for (int i = 0; i < n && i + 1 < count; ++i) {
        if ((int)halves.size() <= i) halves.push_back(Halve(l));
        l = {(l.w + 1) / 2, (l.h + 1) / 2, halves[(size_t)i].data()};
    }
    return l;
}

int Levels::Least(double pixels) const {
    int n = 0;
    for (double has = (double)pic->w * pic->h / 4; n + 1 < count && has >= pixels; has /= 4) ++n;
    return n;
}

int Levels::For(float zoom, float under) const {
    int n = 0;
    for (float has = 0.5f; n + 1 < count && has >= zoom * under; has /= 2) ++n;
    return n;
}

Tiles::Tiles() : size(mem::Now() >= mem::Small ? kTileSmall : kTile) {}

ID2D1Bitmap* Tiles::Get(ID2D1DeviceContext* ctx, Levels& from, int level, int x, int y, const RECT& px) {
    const uint64_t key = (uint64_t)level << 56 | (uint64_t)y << 28 | (uint64_t)x;
    auto it = tiles.find(key);
    if (it == tiles.end()) {
        const Levels::Level l = from.At(level);
        const D2D1_SIZE_U s = {(UINT32)(px.right - px.left), (UINT32)(px.bottom - px.top)};
        const uint8_t* at = l.px + ((size_t)px.top * l.w + (size_t)px.left) * 4;
        const D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
        Tile t;
        if (FAILED(ctx->CreateBitmap(s, at, l.w * 4, bp, &t.bmp))) return nullptr; // a hole until the next try; a card that's gone says so when the frame ends
        t.bytes = (size_t)s.width * s.height * 4;
        total += t.bytes;
        it = tiles.emplace(key, std::move(t)).first;
    }
    it->second.used = turn;
    return it->second.bmp.Get();
}

bool Tiles::Draw(ID2D1DeviceContext* ctx, Levels& from, const View& v, const RECT& part, D2D1_INTERPOLATION_MODE mode) {
    if (IsRectEmpty(&part)) return true;
    bool whole = true;
    ++turn;
    const int level = from.For(v.zoom, mem::Now() >= mem::Tight ? kShort : 1), step = size - 2 * kRim;
    const Levels::Level l = from.At(level);
    const double s = (double)v.zoom * (double)(1u << level), ax = v.at.x, ay = v.at.y; // doubles: far down a tall picture a float is out by a pixel
    const int cols = ((int)l.w + step - 1) / step, rows = ((int)l.h + step - 1) / step;
    auto nth = [&](double at, double corner, int n) { return (std::clamp)((int)std::floor((at - corner) / s / step), 0, n - 1); };
    for (int y = nth(part.top, ay, rows); y <= nth(part.bottom, ay, rows); ++y)
        for (int x = nth(part.left, ax, cols); x <= nth(part.right, ax, cols); ++x) {
            RECT own = {x == 0 ? part.left : std::lround(ax + x * step * s), y == 0 ? part.top : std::lround(ay + y * step * s), // a pixel belongs to one tile
                        x + 1 == cols ? part.right : std::lround(ax + (x + 1) * step * s), y + 1 == rows ? part.bottom : std::lround(ay + (y + 1) * step * s)};
            if (!IntersectRect(&own, &own, &part)) continue;
            const RECT px = {(std::max)(x * step - kRim, 0), (std::max)(y * step - kRim, 0), (std::min)((x + 1) * step + kRim, (int)l.w), (std::min)((y + 1) * step + kRim, (int)l.h)};
            ID2D1Bitmap* b = Get(ctx, from, level, x, y, px);
            if (!b) {
                whole = false;
                continue;
            }
            const D2D1_RECT_F to = {(float)(ax + px.left * s), (float)(ay + px.top * s), (float)(ax + px.right * s), (float)(ay + px.bottom * s)};
            ctx->PushAxisAlignedClip(Dips(own), D2D1_ANTIALIAS_MODE_ALIASED);
            ctx->DrawBitmap(b, to, 1, mode);
            ctx->PopAxisAlignedClip();
        }
    return whole;
}

void Tiles::Trim() {
    const mem::Level m = mem::Now();
    const size_t most = m >= mem::Small ? kSmallMax : m >= mem::Tight ? kTightMax : kRoomyMax;
    while (total > most && !tiles.empty()) {
        auto old = std::min_element(tiles.begin(), tiles.end(), [](const auto& a, const auto& b) { return a.second.used < b.second.used; });
        total -= old->second.bytes;
        tiles.erase(old);
    }
}

const sys::grab::Picture& Toned::Of(const Source& pic, const Marks& all, const grade::Grade* how, const grade::Table& by, const grade::Base* base, const D2D1_RECT_F& kept, bool quick, bool& fresh) {
    std::vector<D2D1_RECT_F> want;
    const D2D1_RECT_F whole = {0, 0, (float)pic->w, (float)pic->h};
    float area = 0;
    for (const auto& m : all) {
        if (!how || pic->px.size() > kTonedMost || (m->kind != kBlur && m->kind != kPixel) || m->pts.size() < 2) continue;
        const float past = kTonedCells * (std::max)(m->width, kTonedLeast);
        const D2D1_RECT_F r = Meet(Inset(Box(m->pts.front(), m->pts.back()), -past, -past), whole);
        if (Empty(r)) continue;
        want.push_back(r);
        area += (r.right - r.left) * (r.bottom - r.top);
    }
    if (want.empty()) {
        fresh = table != 0;
        *this = Toned{}; // its memory goes back
        return *pic;
    }
    fresh = table != by.id;
    if (fresh && table && quick && area > kTonedQuick) {
        fresh = false;
        return copy; // the last light's, until the hand is off
    }
    try {
        if (copy.Empty()) copy.px = pic->px, copy.w = pic->w, copy.h = pic->h;
    } catch (const std::exception&) { // no memory for it: the light it came with
        fresh = table != 0;
        *this = Toned{};
        return *pic;
    }
    if (fresh) done.clear();
    table = by.id;
    for (const D2D1_RECT_F& r : want) {
        if (std::any_of(done.begin(), done.end(), [&](const D2D1_RECT_F& d) { return Holds(d, r); })) continue;
        const D2D1_RECT_F wide = Inset(r, -kTonedPast, -kTonedPast), part = Meet({std::floor(wide.left), std::floor(wide.top), std::ceil(wide.right), std::ceil(wide.bottom)}, whole);
        grade::View v;
        v.to = ToBox(part), v.frame = ToBox(kept);
        if (grade::Paint(Whole(*pic), how, &by, base, v, {copy.px.data(), (size_t)copy.w * 4, copy.w, copy.h})) done.push_back(part);
    }
    return copy;
}

Easel::Easel(ID2D1DeviceContext* c, ID2D1Factory* f, const Type& words, Source pic, UINT w, UINT h) : ctx(c), factory(f), levels(std::move(pic)), type(words), painter(c, f, words), size{w, h} {
    below = &levels.Pic();
}

D2D1_RECT_F Easel::Seen(const Scene& s) const {
    const D2D1_POINT_2F a = s.view.ToPic({(float)s.room.left, (float)s.room.top}), b = s.view.ToPic({(float)s.room.right, (float)s.room.bottom});
    return Meet(s.shown, {a.x, a.y, b.x, b.y});
}

bool Easel::In(const Scene& s, const D2D1_RECT_F& bounds, bool square) {
    ctx->PushAxisAlignedClip(Dips(s.room), D2D1_ANTIALIAS_MODE_ALIASED);
    ctx->SetTransform(s.view.Matrix());
    if (s.backdrop && !square) { // its corners rounded, as saved
        const float r = BackPad(s.shown.right - s.shown.left, s.shown.bottom - s.shown.top) * kBackdropRound;
        ComPtr<ID2D1RoundedRectangleGeometry> g;
        if (SUCCEEDED(factory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(s.shown, r, r), &g))) {
            ctx->PushLayer(D2D1::LayerParameters(bounds, g.Get()), nullptr);
            return true;
        }
    }
    ctx->PushAxisAlignedClip(s.shown, D2D1_ANTIALIAS_MODE_ALIASED);
    return false;
}

void Easel::Out(bool rounded) {
    if (rounded) ctx->PopLayer();
    else ctx->PopAxisAlignedClip();
    ctx->SetTransform(D2D1::Matrix3x2F::Identity());
    ctx->PopAxisAlignedClip();
}

void Easel::Room(const Scene& s) {
    const float w = (float)size.width, h = (float)size.height;
    painter.Fill({0, 0, w, h}, 0, s.bg);
    painter.Fill({0, 0, w, h * 0.55f}, 0, s.tint);
    const D2D1::Matrix3x2F m = s.view.Matrix();
    const D2D1_POINT_2F a = m.TransformPoint({s.shown.left, s.shown.top}), b = m.TransformPoint({s.shown.right, s.shown.bottom});
    const D2D1_RECT_F at = {a.x, a.y, b.x, b.y};
    ctx->PushAxisAlignedClip(Dips(s.room), D2D1_ANTIALIAS_MODE_ALIASED);
    if (s.backdrop) {
        painter.Backdrop(at, BackPad(s.shown.right - s.shown.left, s.shown.bottom - s.shown.top) * s.view.zoom, s.backdrop); // as the file will have it
    } else {
        painter.Fill(Inset(at, -kLift * s.scale, -kLift * s.scale), 6 * s.scale, Color{0, 0, 0, 0.18f}); // a soft lift under the picture
        painter.Fill(Inset(at, -kEdge * s.scale, -kEdge * s.scale), 3 * s.scale, Color{0, 0, 0, 0.25f});
    }
    ctx->PopAxisAlignedClip();
}

std::shared_ptr<const grade::Base> Easel::Surroundings() {
    if (!base) {
        const Levels::Level l = Few(grade::kBasePixels); // it's a smooth thing of that size: made from a copy near it, at once
        grade::Pixels s;
        s.w = l.w, s.h = l.h, s.px = l.px, s.pitch = (size_t)l.w * 4;
        base = std::make_shared<const grade::Base>(grade::MakeBase(s));
    }
    return base;
}

Color Easel::ColourAt(UINT x, UINT y) {
    const sys::grab::Picture& p = levels.Pic();
    uint8_t c[4] = {};
    memcpy(c, p.px.data() + ((size_t)y * p.w + x) * 4, 4);
    if (table.n) {
        grade::View v;
        v.m[2] = (float)x, v.m[5] = (float)y;
        grade::Paint(Whole(p), &light, &table, Around(), v, {c, 4, 1, 1});
    }
    return {c[2] / 255.0f, c[1] / 255.0f, c[0] / 255.0f, 1};
}

void Easel::Lit(const Scene& s) {
    if (!s.light || (grade::Plain(*s.light) && !s.losing)) {
        if (!table.n) return;
        table = {}, shone.Reset(), shoneDraw.Reset(), slow.Reset(), card.Drop(); // all its memory goes back
        cardAsked = baseOn = false;
        return;
    }
    const int n = s.quick ? grade::kTableDrag : grade::kTableFine;
    if (table.n == n && tableLoss == s.losing && light == *s.light) return;
    light = *s.light, tableLoss = s.losing;
    table = grade::Bake(light, n);
    if (s.losing) table = grade::Loss(table, s.losing == 2);
}

bool Easel::Board(ComPtr<ID2D1Bitmap1>& b, ComPtr<ID3D11ShaderResourceView>* read, ComPtr<ID3D11RenderTargetView>* draw) {
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<IDXGISurface> surface;
    const D3D11_TEXTURE2D_DESC d{size.width, size.height, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
    const D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
    ComPtr<ID2D1Bitmap1> made;
    if (!d3d || FAILED(d3d->CreateTexture2D(&d, nullptr, &tex)) || FAILED(tex.As(&surface)) || FAILED(ctx->CreateBitmapFromDxgiSurface(surface.Get(), &bp, &made)) ||
        (read && FAILED(d3d->CreateShaderResourceView(tex.Get(), nullptr, read->ReleaseAndGetAddressOf()))) || (draw && FAILED(d3d->CreateRenderTargetView(tex.Get(), nullptr, draw->ReleaseAndGetAddressOf()))))
        return false;
    b = made;
    return true;
}

bool Easel::Card() {
    if (!std::exchange(cardAsked, true)) {
        if (!d3d) d3d = DeviceOf(ctx.Get());
        if (d3d && card.Make(d3d.Get()) && !underRead) under.Reset(); // the light reads that layer: it's made again as one that can be read
    }
    return card.Ready();
}

bool Easel::Shine(const Scene& s, const RECT& part, bool layer, bool& whole) {
    if (IsRectEmpty(&part)) return false;
    return (layer && Card() && underRead && ShineCard(s, part, whole)) || ShineSlow(s, part);
}

bool Easel::ShineCard(const Scene& s, const RECT& part, bool& whole) {
    if (!shone && !Board(shone, nullptr, &shoneDraw)) return false;
    float ms = 0, with = 1;
    while (card.Took(ms, with)) adapt.Took(ms, with);
    if (!s.quick) adapt.Rest();
    const float k = adapt.Scale();
    card.Time(s.quick), card.tag = k;
    View v = {s.view.zoom * k, {s.view.at.x * k, s.view.at.y * k}};
    const D2D1_POINT_2F off = {std::floor((std::max)(v.at.x, 0.0f)), std::floor((std::max)(v.at.y, 0.0f))}; // the picture's corner is brought into the layer's: a source's place in the whole is never below nothing
    v.at = {v.at.x - off.x, v.at.y - off.y};
    const RECT all = {0, 0, (LONG)size.width, (LONG)size.height};
    RECT at = {(LONG)std::floor((float)part.left * k - off.x), (LONG)std::floor((float)part.top * k - off.y), (LONG)std::ceil((float)part.right * k - off.x), (LONG)std::ceil((float)part.bottom * k - off.y)};
    if (!IntersectRect(&at, &at, &all)) return false;
    ctx->Clear(D2D1::ColorF(0, 0, 0, 0)); // the layer serves as the light's source first: no second one as big
    whole = tiles.Draw(ctx.Get(), levels, v, at, Filter(v.zoom, s.moving || s.quick));
    if (FAILED(ctx->Flush())) return false;
    const sys::grab::Picture& p = levels.Pic();
    GpuPic::Source from;
    from.w = size.width, from.h = size.height, from.crisp = true;
    from.left = (uint32_t)(std::max)(std::lround(-v.at.x), 0L), from.top = (uint32_t)(std::max)(std::lround(-v.at.y), 0L);
    from.wholeW = (uint32_t)std::ceil((float)p.w * v.zoom) + 1, from.wholeH = (uint32_t)std::ceil((float)p.h * v.zoom) + 1; // one over: the tiles have made the picture's edge already
    from.pic = underRead.Get(), from.stamp = kStamp;
    grade::View to;
    to.m[2] = (float)from.left, to.m[5] = (float)from.top;
    to.to = ToBox(Dips(at)), to.zoom = v.zoom;
    const D2D1::Matrix3x2F m = v.Matrix();
    const D2D1_POINT_2F a = m.TransformPoint({s.shown.left, s.shown.top}), b = m.TransformPoint({s.shown.right, s.shown.bottom});
    to.frame = {a.x, a.y, b.x, b.y};
    if (grade::NeedsBase(light) && !baseOn) baseOn = card.UseBase(*Surroundings(), kStamp);
    if (!card.Draw(from, &light, &table, to, shoneDraw.Get())) return false;
    slow.Reset();
    shoneFrom = Dips(at), shoneScale = k;
    shoneTo = {(shoneFrom.left + off.x) / k, (shoneFrom.top + off.y) / k, (shoneFrom.right + off.x) / k, (shoneFrom.bottom + off.y) / k};
    return true;
}

bool Easel::ShineSlow(const Scene& s, const RECT& part) {
    const float k = s.quick || s.moving ? kRough : 1;
    const View v = {s.view.zoom * k, {s.view.at.x * k, s.view.at.y * k}};
    const float x = std::floor((float)part.left * k), y = std::floor((float)part.top * k);
    const UINT w = (UINT)(std::ceil((float)part.right * k) - x), h = (UINT)(std::ceil((float)part.bottom * k) - y);
    const Levels::Level l = levels.At(levels.For(v.zoom, 1));
    const sys::grab::Picture& p = levels.Pic();
    grade::Pixels from;
    from.w = l.w, from.h = l.h, from.px = l.px, from.pitch = (size_t)l.w * 4, from.crisp = v.zoom >= kBlocky;
    const float left = v.at.x - x, top = v.at.y - y;
    grade::View to = grade::Fit({0, 0, (float)l.w, (float)l.h}, {left, top, left + (float)p.w * v.zoom, top + (float)p.h * v.zoom});
    to.to = {0, 0, (float)w, (float)h}, to.zoom = v.zoom;
    to.frame = {left + s.shown.left * v.zoom, top + s.shown.top * v.zoom, left + s.shown.right * v.zoom, top + s.shown.bottom * v.zoom};
    std::vector<uint8_t> px((size_t)w * h * 4);
    const D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
    slow.Reset();
    if (!grade::Paint(from, &light, &table, Around(), to, {px.data(), (size_t)w * 4, w, h}) || FAILED(ctx->CreateBitmap({w, h}, px.data(), w * 4, bp, &slow))) return false;
    shoneFrom = {0, 0, (float)w, (float)h}, shoneScale = k;
    shoneTo = {x / k, y / k, (x + (float)w) / k, (y + (float)h) / k};
    return true;
}

bool Easel::Under(const Scene& s, const Marks& all, size_t to, bool layer) {
    const D2D1_RECT_F seen = Seen(s);
    if (Empty(seen)) {
        Room(s);
        return true;
    }
    const D2D1::Matrix3x2F m = s.view.Matrix();
    const D2D1_POINT_2F a = m.TransformPoint({seen.left, seen.top}), b = m.TransformPoint({seen.right, seen.bottom});
    const RECT part = {(LONG)std::floor(a.x), (LONG)std::floor(a.y), (LONG)std::ceil(b.x), (LONG)std::ceil(b.y)};
    bool whole = true;
    const bool lit = table.n && Shine(s, part, layer, whole); // before the room: it's made in the same place
    Room(s);
    const bool rounded = In(s, seen);
    ctx->SetTransform(D2D1::Matrix3x2F::Identity());
    if (lit) ctx->DrawBitmap(slow ? slow.Get() : shone.Get(), shoneTo, 1, shoneScale == 1 ? D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR : D2D1_INTERPOLATION_MODE_LINEAR, &shoneFrom);
    else whole = tiles.Draw(ctx.Get(), levels, s.view, part, Filter(s.view.zoom, s.moving)) && !table.n; // without its light only until the next time it's made
    ctx->SetTransform(m);
    const bool hid = painter.Paint(*below, all, 0, to, seen);
    Out(rounded);
    return whole && hid;
}

bool Easel::Put(const Scene& s, const Marks& all, size_t from, size_t to) {
    const D2D1_RECT_F seen = Seen(s);
    if (from >= to || Empty(seen)) return true;
    const bool sees = std::any_of(all.begin() + (ptrdiff_t)from, all.begin() + (ptrdiff_t)to, [](const auto& m) { return m->kind == kMarker; });
    const bool rounded = In(s, seen, sees);
    const bool hid = painter.Paint(*below, all, from, to, seen);
    Out(rounded);
    return hid;
}

bool Easel::Layer(ComPtr<ID2D1Bitmap1>& b, Key& key) {
    if (b) return true;
    const D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
    key.fill(0); // a new one holds nothing yet
    if (&b == &under) {
        underRead.Reset();
        if (card.Ready() && Board(b, &underRead, nullptr)) return true;
    }
    return SUCCEEDED(ctx->CreateBitmap(size, nullptr, 0, bp, &b));
}

namespace {

std::array<float, 24> KeyOf(const Scene& s) { // the first is never 0: an empty key matches nothing
    return {1, s.view.zoom, s.view.at.x, s.view.at.y, s.shown.left, s.shown.top, s.shown.right, s.shown.bottom, (float)s.backdrop, (float)s.room.left, (float)s.room.top, (float)s.room.right,
            (float)s.room.bottom, s.bg.r, s.bg.g, s.bg.b, s.tint.r, s.tint.g, s.tint.b, s.tint.a};
}

}

void Easel::FillUnder(const Scene& s, const Marks& all, size_t to) {
    Key key = KeyOf(s);
    key[20] = (float)(table.id & kIdBits); // the light it's in
    size_t spot = all.size(); // where the spotlights dim the rest: at the last of them
    for (size_t i = 0; i < all.size(); ++i)
        if (all[i]->kind == kSpot) spot = i;
    const bool dim = spot < to;
    const size_t had = underHas.size();
    if (key == underKey && had <= to && std::equal(underHas.begin(), underHas.end(), all.begin())) {
        bool more = underDim ? dim : !dim || spot >= had; // dimmed as it should be, or about to be
        for (size_t i = had; i < to; ++i) {
            if (underDim && all[i]->kind == kSpot) more = false; // another light: what's dark there now has to come back
            if (s.backdrop && all[i]->kind == kMarker) more = false; // it would run over the rounded corners
        }
        if (more) {
            if (!Put(s, all, had, to)) underKey.fill(0);
            underHas.assign(all.begin(), all.begin() + (ptrdiff_t)to), underDim = dim;
            return;
        }
    }
    underKey = Under(s, all, to, true) ? key : Key{}; // one with a hole in it is made again next time
    underDim = dim;
    underHas.assign(all.begin(), all.begin() + (ptrdiff_t)to);
}

void Easel::FillOver(const Scene& s, const Marks& all, size_t from) {
    Key key = KeyOf(s);
    std::fill(key.begin() + 13, key.begin() + 20, 0.0f); // the room's colours aren't in this one
    key[20] = (float)NumberAt(all, (int)from); // but its steps count on from those under it
    if (key == overKey && std::equal(overHas.begin(), overHas.end(), all.begin() + (ptrdiff_t)from, all.end())) return;
    ctx->Clear(D2D1::ColorF(0, 0, 0, 0));
    Put(s, all, from, all.size());
    overKey = key;
    overHas.assign(all.begin() + (ptrdiff_t)from, all.end());
}

void Easel::Draw(const Scene& s) {
    ComPtr<ID2D1Image> to;
    ctx->GetTarget(&to);
    ctx->SetTransform(D2D1::Matrix3x2F::Identity());
    Marks all = s.now->marks;
    const std::shared_ptr<const Mark> hand(std::shared_ptr<const Mark>(), s.hand); // owned by nobody: how the painter tells it from a finished one, which never changes
    const bool held = s.hand && s.held >= 0 && s.held < (int)all.size();
    const size_t at = held ? (size_t)s.held : all.size(), next = s.hand ? at + 1 : at;
    if (held) all[at] = hand;
    else if (s.hand) all.push_back(hand);
    auto lay = [&](ID2D1Bitmap1* b, D2D1_PRIMITIVE_BLEND how) {
        ctx->SetPrimitiveBlend(how);
        ctx->DrawBitmap(b, D2D1::RectF(0, 0, (float)size.width, (float)size.height), 1, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
        ctx->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER);
    };
    Lit(s);
    bool fresh = false;
    below = &toned.Of(levels.Share(), all, table.n ? &light : nullptr, table, table.n ? Around() : nullptr, s.shown, s.quick, fresh);
    if (fresh) painter = Painter(ctx.Get(), factory.Get(), type); // its blurs were made from the other
    if (table.n) Card();
    const bool layers = (!s.moving || (table.n && card.Ready())) && Layer(under, underKey); // no room for it: drawn straight through, slower
    if (layers) {
        ctx->SetTarget(under.Get());
        FillUnder(s, all, at);
        ctx->SetTarget(to.Get());
        lay(under.Get(), D2D1_PRIMITIVE_BLEND_COPY);
    } else {
        Under(s, all, at, false);
    }
    Put(s, all, at, next); // the one in hand
    const bool more = next < all.size(), apart = more && layers && mem::Now() < mem::Small && std::all_of(all.begin() + (ptrdiff_t)next, all.end(), [](const auto& m) { return Alone(m->kind); });
    if (!more) over.Reset(); // nothing over the hand any more: its memory goes back
    if (apart && Layer(over, overKey)) {
        ctx->SetTarget(over.Get());
        FillOver(s, all, next);
        ctx->SetTarget(to.Get());
        lay(over.Get(), D2D1_PRIMITIVE_BLEND_SOURCE_OVER);
    } else {
        Put(s, all, next, all.size());
    }
    tiles.Trim();
}

}
