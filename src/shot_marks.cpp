// Drawing the marks. Nothing here may touch gfx::D2D or a Canvas: those belong to the ui thread, and a file is written from
// another. A blurred part is never a live effect: its blocks are averaged once on the cpu from the picture and the marks
// under it, so drawing it costs the same however strong it is, and a file drawn in strips comes out as if drawn whole.
#include "shot_marks.h"

#include <d2d1_1helper.h>
#include <d2d1effects.h>

#include <algorithm>
#include <cmath>

namespace shot {

namespace {

constexpr float kPenStep = 1; // screen pixels: a stroke keeps every one the mouse went over
constexpr float kMarkerAlpha = 0.38f, kMarkerWide = 3.2f; // the first only where windows can't blend
constexpr float kMarkerInk = 0.62f, kMarkerGlow = 0.45f; // how much of the colour goes on a light picture, and how much light on a dark one
constexpr int kPeeks = 48; // places along a stroke looked at, to tell a light picture from a dark one
constexpr float kDark = 0.4f;
constexpr float kSpotDim = 0.58f;
constexpr float kHead = 0.95f, kHeadMost = 9, kHeadShare = 0.55f; // an arrow's head: by the square root of its length, at most so many widths, at most this much of the arrow
constexpr float kWing = 0.45f, kNeck = 0.12f, kTail = 0.01f, kSoft = 0.1f, kNotch = 0.85f; // shares of the head: half its width, half the shaft's at each end, the rounding, and where the shaft meets it
constexpr float kRim = 0.16f, kRimMin = 1, kRimAlpha = 0.7f; // the thin edge that keeps a red arrow on a red picture in sight
constexpr int kBends = 12; // steps along a bent shaft
constexpr float kFlat = 0.25f; // picture pixels a curve may be off by when it's touched
constexpr float kBadgeDrop = 0.08f; // how far a badge's shadow falls, by its radius
constexpr float kInkPad = 4; // an outline or a badge's shadow past the mark's own size
constexpr float kBackdropPad = 0.07f, kBackdropMinPad = 32; // padding as a share of the longer side
constexpr int kShadowLayers = 6;
constexpr float kShadowAlpha = 0.06f, kShadowGrow = 0.08f, kShadowDrop = 0.04f; // each layer a little wider and lower: a soft shadow without a blur
constexpr float kBlurCell = 0.65f; // a blur's block as a share of its sigma: with the passes below it spreads as far as that sigma would
constexpr int kBlurPasses = 4, kPixelPasses = 1; // the blocks run into each other a little too: one letter alone changes less
constexpr float kLeastShare = 0.5f, kLeastBlock = 10, kMostLeast = 20, kBlurLeast = 0.6f; // a block is at least half its box's height, between these two; a blur spreads further, so its may be smaller
constexpr float kPast = 16; // picture pixels a flat fill goes past its clip: the clip alone makes the edge, never half a pixel of what was there
constexpr int kGrain = 5; // levels a block is off by at random
constexpr int kDeepest = 3; // blurs on blurs on blurs: past this the lowest are plain black
constexpr int kCellMargin = kBlurPasses + 2; // blocks past the part drawn: what the passes and the stretching reach for, so a strip's edge never shows
constexpr int64_t kWholeCells = 1 << 20; // a mark with more blocks than this is made only where it's seen
constexpr size_t kBlocksMax = 8u << 20; // bytes of these kept
constexpr float kEighth = 3.14159265f / 4; // 45 degrees
constexpr float kAllWidth = 1e6f; // a row's layout never wraps or trims

float Luma(Color c) { return 0.2126f * c.r + 0.7152f * c.g + 0.0722f * c.b; } // good enough to choose dark or light ink

ComPtr<ID2D1PathGeometry> Path(ID2D1Factory* f, ComPtr<ID2D1GeometrySink>& sink) {
    ComPtr<ID2D1PathGeometry> g;
    if (FAILED(f->CreatePathGeometry(&g)) || FAILED(g->Open(&sink))) g.Reset();
    return g;
}

std::vector<float> Averages(const sys::grab::Picture& p, const RECT& cells, int size) { // four channels a block, each the mean of the picture under it
    const int cw = cells.right - cells.left, ch = cells.bottom - cells.top;
    std::vector<float> out((size_t)cw * ch * 4);
    std::vector<uint32_t> sum((size_t)cw * 4);
    for (int cy = 0; cy < ch; ++cy) {
        std::fill(sum.begin(), sum.end(), 0u);
        const int y0 = (cells.top + cy) * size, y1 = (std::min)(y0 + size, (int)p.h);
        for (int y = y0; y < y1; ++y)
            for (int cx = 0; cx < cw; ++cx) {
                const int x0 = (cells.left + cx) * size, x1 = (std::min)(x0 + size, (int)p.w);
                const uint8_t* s = p.px.data() + ((size_t)y * p.w + (size_t)x0) * 4;
                uint32_t b = 0, g = 0, r = 0, a = 0;
                for (int x = x0; x < x1; ++x, s += 4) b += s[0], g += s[1], r += s[2], a += s[3];
                uint32_t* to = &sum[(size_t)cx * 4];
                to[0] += b, to[1] += g, to[2] += r, to[3] += a;
            }
        for (int cx = 0; cx < cw; ++cx) {
            const int x0 = (cells.left + cx) * size, n = ((std::min)(x0 + size, (int)p.w) - x0) * (y1 - y0);
            for (size_t i = 0; i < 4; ++i) out[((size_t)cy * cw + cx) * 4 + i] = (float)sum[(size_t)cx * 4 + i] / (float)(std::max)(n, 1);
        }
    }
    return out;
}

void Soften(std::vector<float>& v, int w, int h) { // a quarter of each neighbour, across then down
    const size_t row = (size_t)w * 4;
    for (int y = 0; y < h; ++y) {
        float* p = v.data() + (size_t)y * row;
        float last[4] = {p[0], p[1], p[2], p[3]};
        for (int x = 0; x < w; ++x, p += 4)
            for (int i = 0; i < 4; ++i) {
                const float here = p[i], next = x + 1 < w ? p[i + 4] : here;
                p[i] = (last[i] + 2 * here + next) / 4;
                last[i] = here;
            }
    }
    std::vector<float> last(v.begin(), v.begin() + (ptrdiff_t)row);
    for (int y = 0; y < h; ++y) {
        float* p = v.data() + (size_t)y * row;
        for (size_t i = 0; i < row; ++i) {
            const float here = p[i], next = y + 1 < h ? p[i + row] : here;
            p[i] = (last[i] + 2 * here + next) / 4;
            last[i] = here;
        }
    }
}

D2D1_RECT_F Pixels(const Mark& m, const sys::grab::Picture& p) { // its box on whole pixels, inside the picture: no edge lets half of what's under it through
    const D2D1_RECT_F b = Box(m.pts.front(), m.pts.back());
    return Meet({std::floor(b.left), std::floor(b.top), std::ceil(b.right), std::ceil(b.bottom)}, {0, 0, (float)p.w, (float)p.h});
}

int BlockSize(const Mark& m) { // never so fine that a line of words could be read through it
    const float least = (std::clamp)(std::fabs(m.pts.back().y - m.pts.front().y) * kLeastShare, kLeastBlock, kMostLeast);
    return (int)std::lround(m.kind == kBlur ? (std::max)(m.width * kBlurCell, least * kBlurLeast) : (std::max)(m.width, least));
}

uint32_t Salt() { // another one each time the app runs: the grain can't be worked out and taken away
    static const uint32_t salt = [] {
        LARGE_INTEGER c;
        QueryPerformanceCounter(&c);
        return (uint32_t)c.LowPart * 2654435761u ^ GetCurrentProcessId();
    }();
    return salt;
}

void Grain(std::vector<float>& v, const RECT& cells) { // by the block's place in the picture: a strip gets the same
    const uint32_t salt = Salt();
    float* p = v.data();
    for (LONG y = cells.top; y < cells.bottom; ++y)
        for (LONG x = cells.left; x < cells.right; ++x, p += 4) {
            uint32_t h = ((uint32_t)x * 73856093u ^ (uint32_t)y * 19349663u ^ salt) * 2654435761u;
            h = (h ^ (h >> 15)) * 2246822519u;
            const float off = (float)((int)((h >> 16) % (2 * kGrain + 1)) - kGrain);
            for (int i = 0; i < 3; ++i) p[i] = (std::clamp)(p[i] + off, 0.0f, p[3]);
        }
}

bool OnDark(const sys::grab::Picture& p, const Mark& m) { // most of what a stroke goes over is dark
    const size_t step = (std::max)(m.pts.size() / kPeeks, (size_t)1);
    int dark = 0, n = 0;
    for (size_t i = 0; i < m.pts.size(); i += step) {
        const float x = std::floor(m.pts[i].x), y = std::floor(m.pts[i].y);
        if (x < 0 || y < 0 || x >= (float)p.w || y >= (float)p.h) continue;
        const uint8_t* s = p.px.data() + ((size_t)y * p.w + (size_t)x) * 4;
        dark += Luma({s[2] / 255.0f, s[1] / 255.0f, s[0] / 255.0f, 1}) < kDark;
        ++n;
    }
    return dark * 2 > n;
}

struct Bend { // where a line or an arrow runs: through its bend, when it has one
    D2D1_POINT_2F a, c, b; // c: what the curve leans towards
    bool bent;
    explicit Bend(const Mark& m) : a(m.pts.front()), c{}, b(m.pts.back()), bent(m.pts.size() > 2) {
        c = {(a.x + b.x) / 2, (a.y + b.y) / 2};
        if (bent) c = {2 * m.pts[1].x - c.x, 2 * m.pts[1].y - c.y};
    }
    D2D1_POINT_2F At(float t) const {
        const float u = 1 - t;
        return {u * u * a.x + 2 * u * t * c.x + t * t * b.x, u * u * a.y + 2 * u * t * c.y + t * t * b.y};
    }
    D2D1_POINT_2F Way(float t) const { // the way it goes there
        return {(1 - t) * (c.x - a.x) + t * (b.x - c.x), (1 - t) * (c.y - a.y) + t * (b.y - c.y)};
    }
    float Length() const {
        if (!bent) return std::hypot(b.x - a.x, b.y - a.y);
        float n = 0;
        D2D1_POINT_2F was = a;
        for (int i = 1; i <= kBends; ++i) {
            const D2D1_POINT_2F p = At((float)i / kBends);
            n += std::hypot(p.x - was.x, p.y - was.y);
            was = p;
        }
        return n;
    }
};

D2D1_POINT_2F Unit(D2D1_POINT_2F v) {
    const float n = (std::max)(std::hypot(v.x, v.y), 1e-4f);
    return {v.x / n, v.y / n};
}

void Through(ID2D1GeometrySink* s, const D2D1_POINT_2F* p, size_t n) { // on from p[0] through the midpoints: a drawn line comes out smooth, not jagged
    for (size_t i = 1; i + 1 < n; ++i) s->AddQuadraticBezier({p[i], {(p[i].x + p[i + 1].x) / 2, (p[i].y + p[i + 1].y) / 2}});
    s->AddLine(p[n - 1]);
}

constexpr float kSideX[kMostHandles] = {-1, 0, 1, 1, 1, 0, -1, -1}, kSideY[kMostHandles] = {-1, -1, -1, 0, 1, 1, 1, 0}; // a box's handles, round from its top left

RECT CellsOver(const D2D1_RECT_F& r, int size, const sys::grab::Picture& p) { // the blocks that part takes, with their margin, inside the picture
    const LONG cols = ((LONG)p.w + size - 1) / size, rows = ((LONG)p.h + size - 1) / size;
    const float s = (float)size;
    return {(std::clamp)((LONG)std::floor(r.left / s) - kCellMargin, 0L, cols), (std::clamp)((LONG)std::floor(r.top / s) - kCellMargin, 0L, rows),
            (std::clamp)((LONG)std::ceil(r.right / s) + kCellMargin, 0L, cols), (std::clamp)((LONG)std::ceil(r.bottom / s) + kCellMargin, 0L, rows)};
}

}

float BackPad(float w, float h) { return (std::max)(kBackdropMinPad, std::round((std::max)(w, h) * kBackdropPad)); }

D2D1_RECT_F Box(D2D1_POINT_2F a, D2D1_POINT_2F b) { return {(std::min)(a.x, b.x), (std::min)(a.y, b.y), (std::max)(a.x, b.x), (std::max)(a.y, b.y)}; }

D2D1_RECT_F Meet(const D2D1_RECT_F& a, const D2D1_RECT_F& b) {
    D2D1_RECT_F r = {(std::max)(a.left, b.left), (std::max)(a.top, b.top), (std::min)(a.right, b.right), (std::min)(a.bottom, b.bottom)};
    return Empty(r) ? D2D1_RECT_F{} : r;
}

D2D1_POINT_2F Evened(D2D1_POINT_2F a, D2D1_POINT_2F q, int kind) {
    const float dx = q.x - a.x, dy = q.y - a.y;
    if (Straight(kind)) {
        const float ang = std::round(std::atan2(dy, dx) / kEighth) * kEighth, len = std::hypot(dx, dy);
        return {a.x + std::cos(ang) * len, a.y + std::sin(ang) * len};
    }
    const float s = (std::max)(std::fabs(dx), std::fabs(dy));
    return {a.x + (dx < 0 ? -s : s), a.y + (dy < 0 ? -s : s)};
}

int Handles(const Mark& m, D2D1_POINT_2F (&at)[kMostHandles]) {
    if (m.pts.size() < 2) return 0;
    if (Straight(m.kind)) {
        at[0] = m.pts.front(), at[1] = m.pts.back(), at[2] = Bend(m).At(0.5f);
        return 3;
    }
    if (!Boxed(m.kind)) return 0;
    const D2D1_RECT_F b = Box(m.pts.front(), m.pts.back());
    for (int i = 0; i < kMostHandles; ++i) at[i] = {(b.left + b.right) / 2 + kSideX[i] * (b.right - b.left) / 2, (b.top + b.bottom) / 2 + kSideY[i] * (b.bottom - b.top) / 2};
    return kMostHandles;
}

Mark Pulled(const Mark& was, int handle, D2D1_POINT_2F to, bool even, float snap) {
    Mark m = was;
    if (m.pts.size() < 2) return m;
    const D2D1_POINT_2F a = was.pts.front(), b = was.pts.back();
    if (Boxed(m.kind)) {
        const D2D1_RECT_F r = Box(a, b);
        const float sx = kSideX[handle], sy = kSideY[handle];
        const D2D1_POINT_2F stays = {sx < 0 ? r.right : r.left, sy < 0 ? r.bottom : r.top}; // the corner that stays
        D2D1_POINT_2F q = {sx == 0 ? r.right : to.x, sy == 0 ? r.bottom : to.y};
        if (even && sx != 0 && sy != 0) q = Evened(stays, q, m.kind);
        m.pts = {stays, q};
        return m;
    }
    if (!Straight(m.kind)) return m;
    if (handle == 2) {
        const D2D1_POINT_2F mid = {(a.x + b.x) / 2, (a.y + b.y) / 2}, dir = Unit({b.x - a.x, b.y - a.y});
        if (even) { // out from the middle
            const float out = (to.y - mid.y) * dir.x - (to.x - mid.x) * dir.y;
            to = {mid.x - dir.y * out, mid.y + dir.x * out};
        }
        if (std::hypot(to.x - mid.x, to.y - mid.y) < snap) m.pts = {a, b};
        else m.pts = {a, to, b};
        return m;
    }
    if (even) to = Evened(handle == 0 ? b : a, to, m.kind);
    const D2D1_POINT_2F a2 = handle == 0 ? to : a, b2 = handle == 0 ? b : to;
    const float dx = b.x - a.x, dy = b.y - a.y, n = dx * dx + dy * dy;
    m.pts = {a2, b2};
    if (was.pts.size() < 3 || n < 1) return m;
    const float ex = was.pts[1].x - a.x, ey = was.pts[1].y - a.y, u = (ex * dx + ey * dy) / n, v = (ey * dx - ex * dy) / n; // the bend keeps its shape: turned and sized with the line
    const float fx = b2.x - a2.x, fy = b2.y - a2.y;
    m.pts = {a2, {a2.x + fx * u - fy * v, a2.y + fy * u + fx * v}, b2};
    return m;
}

float Reach(const Mark& m) {
    switch (m.kind) {
    case kArrow: return m.width * kHeadMost * (kWing + kSoft) + kInkPad;
    case kMarker: return m.width * kMarkerWide / 2 + kInkPad;
    case kNumber: return m.width * (1 + kBadgeDrop) + kInkPad;
    default: return m.width + kInkPad;
    }
}

int NumberAt(const Marks& list, int at) {
    int n = 1;
    for (int i = 0; i < at && i < (int)list.size(); ++i) n += list[(size_t)i]->kind == kNumber;
    return n;
}

bool Extend(Mark& m, D2D1_POINT_2F p, float zoom) {
    if (!m.pts.empty() && std::hypot(p.x - m.pts.back().x, p.y - m.pts.back().y) * zoom < kPenStep * 0.99f) return false; // a hair under: two neighbouring pixels never round to one
    m.pts.push_back(p);
    return true;
}

Type UiType() {
    Type t;
    t.dwrite = gfx::DWrite();
    if (IDWriteTextFormat* f = gfx::TextFmt(Weight::Semi, 20, Align::Left)) { // any size: only its face is wanted
        f->GetFontCollection(&t.fonts);
        std::vector<wchar_t> name((size_t)f->GetFontFamilyNameLength() + 1);
        if (SUCCEEDED(f->GetFontFamilyName(name.data(), (UINT32)name.size()))) t.family = name.data();
    }
    return t;
}

Painter::Painter(ID2D1DeviceContext* c, ID2D1Factory* f, const Type& t) : ctx(c), factory(f), type(t) {
    ctx->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 1), &brush);
    ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE); // words may land on a clear layer, and in a file
    D2D1_STROKE_STYLE_PROPERTIES p = {D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND, 10.0f, D2D1_DASH_STYLE_SOLID, 0.0f};
    factory->CreateStrokeStyle(p, nullptr, 0, &round);
}

ID2D1SolidColorBrush* Painter::Brush(Color c) {
    brush->SetColor(c.D2D());
    return brush.Get();
}

void Painter::Fill(const D2D1_RECT_F& r, float radius, Color c) {
    if (radius <= 0) ctx->FillRectangle(r, Brush(c));
    else ctx->FillRoundedRectangle({r, radius, radius}, Brush(c));
}

void Painter::Dot(D2D1_POINT_2F o, float r, Color c) { ctx->FillEllipse({o, r, r}, Brush(c)); }

IDWriteTextFormat* Painter::Format(float size, DWRITE_TEXT_ALIGNMENT align) {
    for (const Fmt& f : formats)
        if (f.size == size && f.align == align) return f.format.Get();
    ComPtr<IDWriteTextFormat> f;
    if (!type.dwrite || FAILED(type.dwrite->CreateTextFormat(type.family.c_str(), type.fonts.Get(), (DWRITE_FONT_WEIGHT)Weight::Semi, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", &f)))
        return nullptr;
    f->SetTextAlignment(align);
    f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    formats.push_back({size, align, f});
    return f.Get();
}

ComPtr<IDWriteTextLayout> Painter::Layout(const std::wstring& row, float size, float w, float h, DWRITE_TEXT_ALIGNMENT align) {
    ComPtr<IDWriteTextLayout> l;
    IDWriteTextFormat* f = row.empty() ? nullptr : Format(size, align);
    if (f) type.dwrite->CreateTextLayout(row.c_str(), (UINT32)row.size(), f, w, h, &l);
    return l;
}

float Painter::TextWidth(const std::wstring& row, float size) {
    ComPtr<IDWriteTextLayout> l = Layout(row, size, kAllWidth, size * 2, DWRITE_TEXT_ALIGNMENT_LEADING);
    DWRITE_TEXT_METRICS tm{};
    return l && SUCCEEDED(l->GetMetrics(&tm)) ? tm.widthIncludingTrailingWhitespace : 0;
}

ID2D1DeviceContext* Painter::Aside(size_t n) {
    while (asides.size() <= n) {
        ComPtr<ID2D1Device> device;
        ComPtr<ID2D1DeviceContext> c;
        ctx->GetDevice(&device);
        if (!device || FAILED(device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &c))) return nullptr;
        c->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        asides.push_back(c);
    }
    return asides[n].Get();
}

ComPtr<ID2D1Geometry> Painter::Stroke(const Mark& m) {
    if (m.pts.size() < 2) return nullptr;
    ComPtr<ID2D1GeometrySink> s;
    ComPtr<ID2D1PathGeometry> g = Path(factory.Get(), s);
    if (!g) return nullptr;
    s->BeginFigure(m.pts[0], D2D1_FIGURE_BEGIN_HOLLOW);
    if (!Straight(m.kind)) {
        Through(s.Get(), m.pts.data(), m.pts.size());
    } else {
        const Bend k(m);
        if (k.bent) s->AddQuadraticBezier({k.c, k.b});
        else s->AddLine(k.b);
    }
    s->EndFigure(D2D1_FIGURE_END_OPEN);
    return SUCCEEDED(s->Close()) ? g : nullptr;
}

void Painter::Pen(const Mark& m) { // and a line
    if (ComPtr<ID2D1Geometry> g = Stroke(m)) ctx->DrawGeometry(g.Get(), Brush(m.col), m.width, round.Get());
    else Dot(m.pts[0], m.width / 2, m.col);
}

void Painter::Highlight(const sys::grab::Picture& pic, const Mark& m) { // blended with what's under it, as ink is: black words stay black, and on a dark picture it's light instead
    const float w = m.width * kMarkerWide;
    ComPtr<ID2D1Geometry> g = Stroke(m);
    auto put = [&](ID2D1DeviceContext* to, ID2D1Brush* ink) {
        if (g) to->DrawGeometry(g.Get(), ink, w, round.Get());
        else to->FillEllipse({m.pts[0], w / 2, w / 2}, ink);
    };
    ComPtr<ID2D1DeviceContext6> six;
    ComPtr<ID2D1CommandList> list;
    ComPtr<ID2D1SolidColorBrush> ink; // its own: the shared one has changed its colour by the time the list is played
    ID2D1DeviceContext* pen = Aside(0);
    const bool dark = OnDark(pic, m);
    const Color c = dark ? Color{0, 0, 0, 1}.Mix(m.col, kMarkerGlow) : Color{1, 1, 1, 1}.Mix(m.col, kMarkerInk);
    if (pen && SUCCEEDED(ctx.As(&six)) && SUCCEEDED(pen->CreateCommandList(&list)) && SUCCEEDED(pen->CreateSolidColorBrush(c.D2D(), &ink))) {
        pen->SetTarget(list.Get());
        pen->BeginDraw();
        put(pen, ink.Get());
        const bool ok = SUCCEEDED(pen->EndDraw());
        pen->SetTarget(nullptr);
        if (ok && SUCCEEDED(list->Close())) return six->BlendImage(list.Get(), dark ? D2D1_BLEND_MODE_SCREEN : D2D1_BLEND_MODE_MULTIPLY);
    }
    put(ctx.Get(), Brush(m.col.Alpha(kMarkerAlpha)));
}

ComPtr<ID2D1Geometry> Painter::Outline(const Mark& m, float& soft) {
    const Bend k(m);
    const float len = k.Length(), span = std::hypot(k.b.x - k.a.x, k.b.y - k.a.y);
    if (len < 1 || span < 1) return nullptr;
    const float head = (std::min)({std::sqrt(len * m.width) * kHead, m.width * kHeadMost, span * kHeadShare});
    soft = head * kSoft;
    float end = 1 - head * kNotch / len; // where the shaft meets the head
    for (int i = 0; k.bent && i < kBends; ++i) { // further back, until it's that far from the tip
        const D2D1_POINT_2F p = k.At(end);
        const float off = head * kNotch - std::hypot(k.b.x - p.x, k.b.y - p.y);
        if (off < head * 0.02f || end <= 0.1f) break;
        end = (std::max)(end - off / len, 0.1f);
    }
    const D2D1_POINT_2F neck = k.At(end), dir = Unit({k.b.x - neck.x, k.b.y - neck.y}), side = {-dir.y, dir.x};
    const D2D1_POINT_2F tip = {k.b.x - dir.x * soft / 2, k.b.y - dir.y * soft / 2}, back = {k.b.x - dir.x * head, k.b.y - dir.y * head};
    const int n = k.bent ? kBends : 1;
    D2D1_POINT_2F one[kBends + 1], other[kBends + 1]; // the shaft's two sides: the first from the tail, the other back to it
    for (int i = 0; i <= n; ++i) {
        const float f = (float)i / (float)n, half = head * (kTail + (kNeck - kTail) * f);
        const D2D1_POINT_2F p = k.At(end * f), way = Unit(k.Way(end * f));
        one[i] = {p.x - way.y * half, p.y + way.x * half};
        other[n - i] = {p.x + way.y * half, p.y - way.x * half};
    }
    ComPtr<ID2D1GeometrySink> s;
    ComPtr<ID2D1PathGeometry> g = Path(factory.Get(), s);
    if (!g) return nullptr;
    s->SetFillMode(D2D1_FILL_MODE_WINDING); // a tight bend may cross itself: no hole there
    s->BeginFigure(one[0], D2D1_FIGURE_BEGIN_FILLED);
    Through(s.Get(), one, (size_t)n + 1);
    s->AddLine({back.x + side.x * head * kWing, back.y + side.y * head * kWing});
    s->AddLine(tip);
    s->AddLine({back.x - side.x * head * kWing, back.y - side.y * head * kWing});
    s->AddLine(other[0]);
    Through(s.Get(), other, (size_t)n + 1);
    s->EndFigure(D2D1_FIGURE_END_CLOSED);
    return SUCCEEDED(s->Close()) ? g : nullptr;
}

void Painter::Arrow(const Mark& m) {
    float soft = 0;
    ComPtr<ID2D1Geometry> g = Outline(m, soft);
    if (!g) return;
    const Color rim = Luma(m.col) > 0.5f ? Color{0, 0, 0, kRimAlpha} : Color{1, 1, 1, kRimAlpha};
    ctx->DrawGeometry(g.Get(), Brush(rim), soft + 2 * (std::max)(m.width * kRim, kRimMin), round.Get());
    ctx->DrawGeometry(g.Get(), Brush(m.col), soft, round.Get()); // the round of its corners
    ctx->FillGeometry(g.Get(), Brush(m.col));
}

void Painter::Words(const Mark& m) {
    const D2D1_POINT_2F a = m.pts.front();
    const float line = m.width * kTextLine;
    const Color shade = Luma(m.col) > 0.5f ? Color{0, 0, 0, 0.45f} : Color{1, 1, 1, 0.45f}; // a faint outline: legible on any picture
    float y = a.y;
    for (size_t from = 0;; y += line) {
        const size_t end = m.text.find(L'\n', from);
        const std::wstring row = m.text.substr(from, end == std::wstring::npos ? std::wstring::npos : end - from);
        if (ComPtr<IDWriteTextLayout> l = Layout(row, m.width, kAllWidth, line, DWRITE_TEXT_ALIGNMENT_LEADING)) {
            for (int dx = -1; dx <= 1; dx += 2)
                for (int dy = -1; dy <= 1; dy += 2) ctx->DrawTextLayout({a.x + (float)dx, y + (float)dy}, l.Get(), Brush(shade));
            ctx->DrawTextLayout({a.x, y}, l.Get(), Brush(m.col));
        }
        if (end == std::wstring::npos) break;
        from = end + 1;
    }
}

void Painter::Number(const Mark& m, int number) {
    const D2D1_POINT_2F a = m.pts.front();
    const float r = m.width;
    Dot({a.x, a.y + r * kBadgeDrop}, r + 1.5f, Color{0, 0, 0, 0.25f});
    Dot(a, r, m.col);
    ctx->DrawEllipse({a, r, r}, Brush(Color{1, 1, 1, 0.9f}), (std::max)(1.5f, r * 0.12f));
    if (ComPtr<IDWriteTextLayout> l = Layout(std::to_wstring(number), r * 1.05f, 2 * r, 2 * r, DWRITE_TEXT_ALIGNMENT_CENTER))
        ctx->DrawTextLayout({a.x - r, a.y - r}, l.Get(), Brush(Luma(m.col) > 0.6f ? Color{0.1f, 0.1f, 0.1f, 1} : Color{1, 1, 1, 1}));
}

void Painter::Draw(const Mark& m, int number) {
    const D2D1_RECT_F r = Box(m.pts.front(), m.pts.back());
    switch (m.kind) {
    case kPen:
    case kLine: return Pen(m);
    case kArrow: return Arrow(m);
    case kRect: ctx->DrawRoundedRectangle({Inset(r, m.width / 2, m.width / 2), m.width * 0.6f, m.width * 0.6f}, Brush(m.col), m.width); return; // the line inside the box
    case kEllipse: ctx->DrawEllipse({{(r.left + r.right) / 2, (r.top + r.bottom) / 2}, (r.right - r.left) / 2, (r.bottom - r.top) / 2}, Brush(m.col), m.width); return;
    case kText: return Words(m);
    case kNumber: return Number(m, number);
    default: return;
    }
}

D2D1_RECT_F Painter::Hidden(const Mark& m, const sys::grab::Picture& pic, int deep) {
    const D2D1_RECT_F r = Pixels(m, pic);
    if (!deep || Empty(r)) return r;
    D2D1_MATRIX_3X2_F at;
    ctx->GetTransform(&at); // a pixel here is a whole block: one it lies on only in part would keep the mean of what's under it
    const float half = 0.5f / at._11;
    return Meet(Inset(r, -half, -half), {0, 0, (float)pic.w, (float)pic.h});
}

bool Painter::Paint(const sys::grab::Picture& pic, const Marks& list, size_t from, size_t to, const D2D1_RECT_F& seen, int deep) {
    if (!brush) return false;
    size_t spot = list.size(); // the last spotlight's place, where all of them dim the rest at once: two both stay bright
    for (size_t i = 0; i < list.size(); ++i)
        if (list[i]->kind == kSpot && list[i]->pts.size() > 1) spot = i;
    int number = NumberAt(list, (int)from) - 1;
    bool ok = true;
    for (size_t i = from; i < to && i < list.size(); ++i) {
        const Mark& m = *list[i];
        number += m.kind == kNumber; // counted even when it isn't drawn
        if (i == spot) Spots((float)pic.w, (float)pic.h, list);
        if (m.kind == kSpot || m.pts.empty()) continue;
        const float pad = Reach(m);
        if (Empty(Meet(Inset(Bounds(m), -pad, -pad), seen))) continue;
        if (m.kind == kMarker) {
            Highlight(pic, m);
        } else if (m.kind == kCover) {
            const D2D1_RECT_F r = m.pts.size() > 1 ? Hidden(m, pic, deep) : D2D1_RECT_F{};
            ctx->PushAxisAlignedClip(r, D2D1_ANTIALIAS_MODE_ALIASED); // no soft edge, and nothing of it see-through
            Fill(Inset(r, -kPast, -kPast), 0, {m.col.r, m.col.g, m.col.b, 1});
            ctx->PopAxisAlignedClip();
        } else if (Veil(m.kind)) {
            ok = Hide(pic, list, i, seen, deep) && ok;
        } else {
            Draw(m, number);
        }
    }
    return ok;
}

bool Painter::Soak(const sys::grab::Picture& pic, const Marks& below, const RECT& cells, int size, std::vector<float>& v, int deep) { // drawn that small, each pixel comes out as the mean of what a block covers
    const UINT w = (UINT)(cells.right - cells.left), h = (UINT)(cells.bottom - cells.top);
    ComPtr<ID2D1DeviceContext> low = Aside((size_t)deep + 1); // the first is the highlighter's
    if (!low) return false;
    std::vector<uint8_t> px(v.size());
    for (size_t i = 0; i < v.size(); ++i) px[i] = (uint8_t)(v[i] + 0.5f);
    const D2D1_PIXEL_FORMAT pf = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
    ComPtr<ID2D1Bitmap1> target, read;
    if (FAILED(low->CreateBitmap({w, h}, px.data(), w * 4, D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, pf, 96, 96), &target)) ||
        FAILED(low->CreateBitmap({w, h}, nullptr, 0, D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, pf, 96, 96), &read)))
        return false;
    const float s = (float)size;
    const D2D1_RECT_F all = {(float)cells.left * s, (float)cells.top * s, (float)cells.right * s, (float)cells.bottom * s};
    low->SetTarget(target.Get());
    low->BeginDraw();
    low->SetTransform(D2D1::Matrix3x2F::Translation(-all.left, -all.top) * D2D1::Matrix3x2F::Scale(1 / s, 1 / s));
    ctx.Swap(low); // everything here draws on ctx
    bool ok = Paint(pic, below, 0, below.size(), all, deep + 1);
    ctx.Swap(low);
    ok = SUCCEEDED(low->EndDraw()) && ok;
    low->SetTarget(nullptr);
    const D2D1_POINT_2U to = {0, 0};
    const D2D1_RECT_U whole = {0, 0, w, h};
    D2D1_MAPPED_RECT m{};
    if (!ok || FAILED(read->CopyFromBitmap(&to, target.Get(), &whole)) || FAILED(read->Map(D2D1_MAP_OPTIONS_READ, &m))) return false;
    for (UINT y = 0; y < h; ++y) {
        const uint8_t* from = m.bits + (size_t)y * m.pitch;
        float* out = v.data() + (size_t)y * w * 4;
        for (size_t i = 0; i < (size_t)w * 4; ++i) out[i] = (float)from[i];
    }
    read->Unmap();
    return true;
}

ComPtr<ID2D1Bitmap> Painter::BlocksOf(const sys::grab::Picture& pic, int kind, const RECT& cells, int size, const Marks& below, bool hand, int deep) {
    ++turn;
    const bool fresh = std::any_of(below.begin(), below.end(), [](const auto& m) { return m.use_count() == 0; }); // one in hand lies under it: another picture every time, though never another address
    for (Blocks& b : blocks)
        if (!fresh && b.kind == kind && b.size == size && EqualRect(&b.cells, &cells) && b.below == below) {
            b.used = turn;
            b.hand = b.hand && hand; // let go of: it stays with the rest
            return b.bmp;
        }
    const int w = cells.right - cells.left, h = cells.bottom - cells.top;
    std::vector<float> v = Averages(pic, cells, size);
    if (!below.empty() && !Soak(pic, below, cells, size, v, deep)) return nullptr;
    for (int i = 0; i < (kind == kBlur ? kBlurPasses : kPixelPasses); ++i) Soften(v, w, h);
    Grain(v, cells);
    std::vector<uint8_t> px(v.size());
    for (size_t i = 0; i < v.size(); ++i) px[i] = (uint8_t)(v[i] + 0.5f);
    Blocks made;
    const D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
    if (FAILED(ctx->CreateBitmap({(UINT32)w, (UINT32)h}, px.data(), (UINT32)w * 4, bp, &made.bmp))) return nullptr;
    if (fresh) return made.bmp;
    made.kind = kind, made.size = size, made.cells = cells, made.below = below, made.bytes = px.size(), made.hand = hand, made.used = turn;
    if (hand) std::erase_if(blocks, [](const Blocks& b) { return b.hand; });
    ComPtr<ID2D1Bitmap> out = made.bmp;
    blocks.push_back(std::move(made));
    size_t total = 0;
    for (const Blocks& b : blocks) total += b.bytes;
    while (total > kBlocksMax && blocks.size() > 1) { // the longest unused first
        auto old = std::min_element(blocks.begin(), blocks.end(), [](const Blocks& a, const Blocks& b) { return a.used < b.used; });
        total -= old->bytes;
        blocks.erase(old);
    }
    return out;
}

bool Painter::Hide(const sys::grab::Picture& pic, const Marks& list, size_t at, const D2D1_RECT_F& seen, int deep) {
    const Mark& m = *list[at];
    if (m.pts.size() < 2) return true;
    const D2D1_RECT_F r = Hidden(m, pic, deep), part = Meet(r, seen);
    if (Empty(part)) return true;
    ComPtr<ID2D1Bitmap> bmp;
    RECT cells{};
    const int size = BlockSize(m);
    if (deep < kDeepest) {
        cells = CellsOver(r, size, pic); // counted from the picture's corner, so neighbouring marks and strips share the same blocks
        if ((int64_t)(cells.right - cells.left) * (cells.bottom - cells.top) > kWholeCells) cells = CellsOver(part, size, pic);
        const D2D1_RECT_F over = {(float)(cells.left * size), (float)(cells.top * size), (float)(cells.right * size), (float)(cells.bottom * size)};
        const bool dimmed = std::none_of(list.begin() + (ptrdiff_t)at, list.end(), [](const auto& k) { return k->kind == kSpot; }); // the spotlights dim the rest where the last of them is
        Marks below;
        for (size_t i = 0; i < at; ++i) {
            const Mark& k = *list[i];
            const float pad = Reach(k);
            if (k.kind == kSpot ? dimmed : !Empty(Meet(Inset(Bounds(k), -pad, -pad), over))) below.push_back(list[i]);
        }
        bmp = BlocksOf(pic, m.kind, cells, size, below, list[at].use_count() == 0, deep);
    }
    ctx->PushAxisAlignedClip(r, D2D1_ANTIALIAS_MODE_ALIASED);
    if (bmp) {
        const D2D1_RECT_F to = {(float)(cells.left * size), (float)(cells.top * size), (float)(cells.right * size), (float)(cells.bottom * size)};
        ctx->DrawBitmap(bmp.Get(), to, 1, m.kind == kBlur ? D2D1_INTERPOLATION_MODE_LINEAR : D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
    } else {
        Fill(Inset(r, -kPast, -kPast), 0, Color{0, 0, 0, 1}); // what was to be hidden never shows because something failed
    }
    ctx->PopAxisAlignedClip();
    return bmp || deep >= kDeepest;
}

void Painter::Spots(float w, float h, const Marks& list) { // the picture with every box cut out, dimmed once
    ComPtr<ID2D1Geometry> rest;
    for (const auto& m : list) {
        if (m->kind != kSpot || m->pts.size() < 2) continue;
        ComPtr<ID2D1RectangleGeometry> all, box;
        if (!rest) {
            if (FAILED(factory->CreateRectangleGeometry(D2D1::RectF(0, 0, w, h), &all))) return;
            rest = all;
        }
        ComPtr<ID2D1GeometrySink> s;
        ComPtr<ID2D1PathGeometry> g = Path(factory.Get(), s);
        if (!g || FAILED(factory->CreateRectangleGeometry(Box(m->pts.front(), m->pts.back()), &box)) || FAILED(rest->CombineWithGeometry(box.Get(), D2D1_COMBINE_MODE_EXCLUDE, nullptr, s.Get())) ||
            FAILED(s->Close()))
            return;
        rest = g;
    }
    if (rest) ctx->FillGeometry(rest.Get(), Brush(Color{0, 0, 0, kSpotDim}));
}

void Painter::Backdrop(const D2D1_RECT_F& in, float pad, int which) {
    const D2D1_RECT_F out = Inset(in, -pad, -pad);
    const uint32_t* g = kBackdrops[(which - 1) % kBackdropN];
    const D2D1_GRADIENT_STOP stops[2] = {{0, Color::Rgb(g[0]).D2D()}, {1, Color::Rgb(g[1]).D2D()}};
    ComPtr<ID2D1GradientStopCollection> sc;
    ComPtr<ID2D1LinearGradientBrush> lb;
    if (SUCCEEDED(ctx->CreateGradientStopCollection(stops, 2, &sc)) && SUCCEEDED(ctx->CreateLinearGradientBrush({{out.left, out.top}, {out.right, out.bottom}}, sc.Get(), &lb)))
        ctx->FillRectangle(out, lb.Get());
    const float r = pad * kBackdropRound;
    for (int i = kShadowLayers; i >= 1; --i) {
        const float s = pad * kShadowGrow * (float)i, drop = pad * kShadowDrop * (float)i;
        Fill({in.left - s * 0.6f, in.top - s * 0.2f + drop, in.right + s * 0.6f, in.bottom + s + drop}, r + s, Color{0, 0, 0, kShadowAlpha});
    }
}

D2D1_RECT_F Painter::Bounds(const Mark& m) {
    if (m.pts.empty()) return {};
    D2D1_RECT_F b = {m.pts[0].x, m.pts[0].y, m.pts[0].x, m.pts[0].y};
    for (const D2D1_POINT_2F& q : m.pts) b.left = (std::min)(b.left, q.x), b.top = (std::min)(b.top, q.y), b.right = (std::max)(b.right, q.x), b.bottom = (std::max)(b.bottom, q.y);
    if (Straight(m.kind) && m.pts.size() > 2) { // past its points, where the curve turns back
        const Bend k(m);
        auto turnsAt = [](float a, float c, float z) { // where along it that is, or an end
            const float d = a - 2 * c + z;
            return std::fabs(d) < 1e-4f ? 0.0f : (std::clamp)((a - c) / d, 0.0f, 1.0f);
        };
        for (const D2D1_POINT_2F q : {k.At(turnsAt(k.a.x, k.c.x, k.b.x)), k.At(turnsAt(k.a.y, k.c.y, k.b.y))})
            b.left = (std::min)(b.left, q.x), b.top = (std::min)(b.top, q.y), b.right = (std::max)(b.right, q.x), b.bottom = (std::max)(b.bottom, q.y);
    }
    if (m.kind != kText) return b;
    for (size_t from = 0;;) { // as wide as its widest row
        const size_t end = m.text.find(L'\n', from);
        b.right = (std::max)(b.right, b.left + TextWidth(m.text.substr(from, end == std::wstring::npos ? std::wstring::npos : end - from), m.width));
        b.bottom += m.width * kTextLine;
        if (end == std::wstring::npos) return b;
        from = end + 1;
    }
}

bool Painter::Touches(const Mark& m, D2D1_POINT_2F p, float slack) {
    if (m.pts.empty()) return false;
    const D2D1_RECT_F b = Bounds(m);
    if (m.kind == kText || Veil(m.kind)) return Inside(Inset(b, -slack, -slack), p);
    const float pad = Reach(m) + slack;
    if (!Inside(Inset(b, -pad, -pad), p)) return false; // no shape is made for one that's nowhere near
    auto along = [&](ID2D1Geometry* g, float width) {
        BOOL in = FALSE;
        return g && SUCCEEDED(g->StrokeContainsPoint(p, width + 2 * slack, round.Get(), nullptr, kFlat, &in)) && in;
    };
    const float wide = m.kind == kMarker ? m.width * kMarkerWide : m.width;
    switch (m.kind) {
    case kNumber: return std::hypot(p.x - m.pts[0].x, p.y - m.pts[0].y) <= m.width + slack;
    case kArrow: {
        float soft = 0;
        const ComPtr<ID2D1Geometry> g = Outline(m, soft);
        BOOL in = FALSE;
        return g && ((SUCCEEDED(g->FillContainsPoint(p, nullptr, kFlat, &in)) && in) || along(g.Get(), soft));
    }
    case kRect: {
        ComPtr<ID2D1RoundedRectangleGeometry> g;
        factory->CreateRoundedRectangleGeometry({Inset(b, m.width / 2, m.width / 2), m.width * 0.6f, m.width * 0.6f}, &g);
        return along(g.Get(), wide);
    }
    case kEllipse: {
        ComPtr<ID2D1EllipseGeometry> g;
        factory->CreateEllipseGeometry({{(b.left + b.right) / 2, (b.top + b.bottom) / 2}, (b.right - b.left) / 2, (b.bottom - b.top) / 2}, &g);
        return along(g.Get(), wide);
    }
    case kSpot: {
        ComPtr<ID2D1RectangleGeometry> g;
        factory->CreateRectangleGeometry(b, &g);
        return along(g.Get(), 0); // by its edge: what's inside is the picture
    }
    default: {
        const ComPtr<ID2D1Geometry> g = Stroke(m);
        if (g && along(g.Get(), wide)) return true;
        return std::hypot(p.x - m.pts[0].x, p.y - m.pts[0].y) <= wide / 2 + slack; // a dot, or a stroke that never left its place
    }
    }
}

int Painter::Hit(const Marks& list, D2D1_POINT_2F p, float slack, bool through) {
    for (int i = (int)list.size() - 1; i >= 0; --i)
        if (!(through && Veil(list[(size_t)i]->kind)) && Touches(*list[(size_t)i], p, slack)) return i;
    return -1;
}

}
