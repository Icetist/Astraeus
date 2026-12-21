#include "grade.h"

#include <immintrin.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <thread>
#include <utility>

namespace grade {

using fx::float2;
using fx::float3;
using fx::float4;

namespace {

constexpr float kPi = 3.14159265f;
constexpr float kWarmStops = 0.45f; // red up and blue down by this much at full warmth
constexpr float kTintStops = 0.3f; // green down by this much at full magenta, red and blue up by half
constexpr float kBlacks = 0.15f, kWhites = 0.2f; // how far the two ends move, of the whole range
constexpr float kContrast = 0.85f; // of the steepest that still never turns a tone round
constexpr float kVibrance = 0.9f;
constexpr float kBandTurn = kPi / 6; // a band's hue goes as far as its neighbour's
constexpr float kBandLight = 1; // stops
constexpr float kBandFade = 8; // how soon off grey a band's light takes hold: greys have no hue to go by
constexpr float kZoneTint = 0.2f, kZoneLight = 0.2f;
constexpr float kHighlightStops = 0.417f, kShadowStops = 0.625f; // on coded values: one and one and a half stops of light
constexpr float kClarity = 0.8f;
constexpr float kVignette = 0.8f;
constexpr float kGrain = 0.07f;
constexpr float kSharpen = 1.6f;
constexpr float kReachMost = 4; // sharpening zoomed in: its neighbours no farther off than this
constexpr float kGrainHeight = 1080; // a grain is a pixel of a picture this high, so it looks the same size on any
constexpr float kTaper = 1, kTaperDown = 1.06f; // highlights leave plain white alone; brought down a little more than alone, or a page goes grey round its words, where the surroundings are a shade under white. not for hdr, which has more behind it
constexpr float kLostHigh = 254 / 255.0f, kLostGain = 255; // a channel is lost within one step of 255 or of 0
constexpr float kHdrLinear = 8; // times white: the brightest a table covers
constexpr float kKnee = 0.75f; // the same shoulder a capture is toned by, so an untouched hdr picture looks the same here
constexpr float kMostAdd = 4; // a table's numbers stay well inside a half float
constexpr int kTableLeast = 2, kTableMost = 65;
constexpr uint32_t kRowsEach = 32; // rows a core takes on at a time, at least
constexpr int kLevelsMost = 6;
constexpr uint32_t kLevelSide = 4; // a copy this narrow isn't made smaller

// ---- as text ----

struct Field {
    const char* key;
    float Grade::*at;
    float lo, hi;
};
constexpr Field kFields[] = {
    {"exposure", &Grade::exposure, -5, 5},
    {"contrast", &Grade::contrast, -1, 1},
    {"highlights", &Grade::highlights, -1, 1},
    {"shadows", &Grade::shadows, -1, 1},
    {"whites", &Grade::whites, -1, 1},
    {"blacks", &Grade::blacks, -1, 1},
    {"warmth", &Grade::warmth, -1, 1},
    {"tint", &Grade::tint, -1, 1},
    {"vibrance", &Grade::vibrance, -1, 1},
    {"saturation", &Grade::saturation, -1, 1},
    {"clarity", &Grade::clarity, -1, 1},
    {"sharpen", &Grade::sharpen, 0, 1},
    {"grain", &Grade::grain, 0, 1},
    {"vignette", &Grade::vignette, -1, 1},
    {"strength", &Grade::strength, 0, 1},
};
constexpr int kCurves = 4; // all three channels together, then each
constexpr const char* kCurveKeys[kCurves] = {"curve", "curveR", "curveG", "curveB"};
constexpr const char* kZoneKeys[kZones] = {"zoneLow", "zoneMid", "zoneHigh"};
constexpr std::string_view kBandKey = "band"; // and its number
constexpr std::string_view kMagic = "grade";
constexpr int kVersion = 1;
constexpr float kPointGap = 0.001f; // two curve points closer than this are one

Curve& CurveOf(Grade& g, int i) { return i ? g.curveRgb[i - 1] : g.curve; }
const Curve& CurveOf(const Grade& g, int i) { return i ? g.curveRgb[i - 1] : g.curve; }

float In(float v, float lo, float hi) { return v >= lo ? (std::min)(v, hi) : lo; } // not a number: the low end

void Tidy(Curve& c) {
    c.n = (std::clamp)(c.n, 0, kCurveMax);
    for (int i = 0; i < c.n; ++i) c.p[i] = {In(c.p[i].x, 0, 1), In(c.p[i].y, 0, 1)};
    std::sort(c.p, c.p + c.n, [](const Point& a, const Point& b) { return a.x < b.x; });
    int n = 0;
    for (int i = 0; i < c.n; ++i)
        if (!n || c.p[i].x - c.p[n - 1].x >= kPointGap) c.p[n++] = c.p[i];
    c.n = n;
}

Grade Tidied(Grade g) { // every number in its range, whoever wrote it
    for (const Field& f : kFields) g.*f.at = In(g.*f.at, f.lo, f.hi);
    for (int i = 0; i < kCurves; ++i) Tidy(CurveOf(g, i));
    for (Band& b : g.bands) b = {In(b.hue, -1, 1), In(b.sat, -1, 1), In(b.light, -1, 1)};
    for (Zone& z : g.zones) z = {In(z.hue, 0, 1), In(z.amount, 0, 1), In(z.light, -1, 1)};
    return g;
}

void Put(std::string& s, float v) {
    char b[32];
    const auto r = std::to_chars(b, b + sizeof b, v, std::chars_format::general, 5); // never a comma for the point, whatever the pc's language
    s.append(b, r.ptr);
}

void PutAll(std::string& s, std::string_view key, std::initializer_list<float> list) {
    s += ' ';
    s += key;
    char sep = '=';
    for (float v : list) {
        s += sep;
        Put(s, v);
        sep = ',';
    }
}

int Numbers(std::string_view s, float* out, int most) { // how many there were; -1: something else among them
    int n = 0;
    while (!s.empty()) {
        float v = 0;
        const auto r = std::from_chars(s.data(), s.data() + s.size(), v);
        if (r.ec != std::errc() || !std::isfinite(v) || n == most) return -1;
        out[n++] = v;
        s.remove_prefix((size_t)(r.ptr - s.data()));
        if (s.empty()) break;
        if (s[0] != ',') return -1;
        s.remove_prefix(1);
    }
    return n;
}

void Take(Grade& g, std::string_view key, std::string_view value) { // what can't be read or isn't known is left as it was
    float v[kCurveMax * 2];
    const int n = Numbers(value, v, (int)std::size(v));
    if (n < 1) return;
    for (const Field& f : kFields)
        if (key == f.key) {
            g.*f.at = v[0];
            return;
        }
    for (int i = 0; i < kCurves; ++i)
        if (key == kCurveKeys[i] && n % 2 == 0) {
            Curve& c = CurveOf(g, i);
            c.n = n / 2;
            for (int k = 0; k < c.n; ++k) c.p[k] = {v[k * 2], v[k * 2 + 1]};
            return;
        }
    if (n != 3) return;
    for (int i = 0; i < kZones; ++i)
        if (key == kZoneKeys[i]) g.zones[i] = {v[0], v[1], v[2]};
    if (key.size() != kBandKey.size() + 1 || key.substr(0, kBandKey.size()) != kBandKey) return;
    const int band = key.back() - '0';
    if (band >= 0 && band < kBands) g.bands[band] = {v[0], v[1], v[2]};
}

// ---- the colours ----

struct Spline { // a smooth line through a curve's points that never overshoots them
    int n = 0;
    float x[kCurveMax] = {}, y[kCurveMax] = {}, m[kCurveMax] = {};

    explicit Spline(const Curve& c) : n(c.n) {
        if (n < 2) return;
        float d[kCurveMax] = {};
        for (int i = 0; i < n; ++i) x[i] = c.p[i].x, y[i] = c.p[i].y;
        for (int i = 0; i + 1 < n; ++i) d[i] = (y[i + 1] - y[i]) / (x[i + 1] - x[i]);
        m[0] = d[0], m[n - 1] = d[n - 2];
        for (int i = 1; i + 1 < n; ++i) m[i] = d[i - 1] * d[i] <= 0 ? 0 : 2 * d[i - 1] * d[i] / (d[i - 1] + d[i]);
    }
    float At(float v) const {
        if (n < 2) return v;
        if (v <= x[0]) return y[0];
        if (v >= x[n - 1]) return y[n - 1];
        int i = 0;
        while (i + 2 < n && v > x[i + 1]) ++i;
        const float w = x[i + 1] - x[i], t = (v - x[i]) / w, u = 1 - t;
        return y[i] * (1 + 2 * t) * u * u + m[i] * w * t * u * u + y[i + 1] * t * t * (3 - 2 * t) - m[i + 1] * w * t * t * u;
    }
};

float3 Hue(float h) { // a pure colour, hue 0..1
    const float k = (h - std::floor(h)) * 6;
    return {fx::saturate(std::fabs(k - 3) - 1), fx::saturate(2 - std::fabs(k - 2)), fx::saturate(2 - std::fabs(k - 4))};
}

float FastEncode(float v) { // fx::Encode read from a list: a bake needs a hundred thousand of them
    constexpr int kSteps = 2048;
    constexpr float kMost = 8, kPer = kSteps / kMost; // by the square root, up to 64 times white
    static const std::vector<float> list = [] {
        std::vector<float> made((size_t)kSteps + 2);
        for (size_t i = 0; i < made.size(); ++i) {
            const float root = (float)i / kPer;
            made[i] = fx::Encode(root * root);
        }
        return made;
    }();
    if (v <= 0.0031308f) return fx::Encode(v);
    const float s = (std::min)(std::sqrt(v) * kPer, (float)kSteps);
    const size_t i = (size_t)s;
    return list[i] + (list[i + 1] - list[i]) * (s - (float)i);
}

float3 FastEncode(float3 v) { return {FastEncode(v.x), FastEncode(v.y), FastEncode(v.z)}; }
float3 Decode(float3 v) { return {fx::Decode(v.x), fx::Decode(v.y), fx::Decode(v.z)}; }

float3 Shoulder(float3 v) { // brighter than the screen's white eases towards it, keeping the hue; linear
    const float peak = (std::max)(v.x, (std::max)(v.y, v.z));
    if (peak <= kKnee) return v;
    return v * ((kKnee + (1 - kKnee) * (1 - std::exp(-(peak - kKnee) / (1 - kKnee)))) / peak);
}

class Look { // a grade made ready: what it does to one colour
public:
    explicit Look(const Grade& from) : g(from), all(from.curve), one{Spline(from.curveRgb[0]), Spline(from.curveRgb[1]), Spline(from.curveRgb[2])} {
        gain = float3(std::exp2(g.exposure + g.warmth * kWarmStops + g.tint * kTintStops / 2), std::exp2(g.exposure - g.tint * kTintStops),
                      std::exp2(g.exposure - g.warmth * kWarmStops + g.tint * kTintStops / 2));
        if (g.warmth != 0 || g.tint != 0) gain = gain * (std::exp2(g.exposure) / fx::Luma(gain)); // warmer, not brighter
        lit = g.exposure != 0 || g.warmth != 0 || g.tint != 0;
        banded = std::any_of(std::begin(g.bands), std::end(g.bands), [](const Band& b) { return b.hue != 0 || b.sat != 0 || b.light != 0; });
        mixes = banded || g.saturation != 0 || g.vibrance != 0;
        for (int i = 0; i < kZones; ++i) {
            const Zone& z = g.zones[i];
            const float3 c = Hue(z.hue);
            zone[i] = (c + -fx::Luma(c)) * (z.amount * kZoneTint) + z.light * kZoneLight;
            zoned = zoned || z.amount != 0 || z.light != 0;
        }
    }

    float Tone(int c, float v) const { // one channel, coded: blacks, whites, contrast, curves
        const float was = fx::saturate(v), up = 1 - was;
        v += g.blacks * kBlacks * up * up * up + g.whites * kWhites * was * was * was;
        const float k = fx::saturate(v);
        v += g.contrast * kContrast * k * (1 - k) * (2 * k - 1);
        return one[c].At(all.At(v));
    }

    float3 Mix(float3 e, float3 lin) const { // saturation and colour by hue, in linear light, at the same brightness
        const float y = fx::Luma(lin);
        if (y <= 0) return e;
        const float hi = (std::max)(e.x, (std::max)(e.y, e.z)), lo = (std::min)(e.x, (std::min)(e.y, e.z));
        const float sat = hi > 0 ? fx::saturate((hi - lo) / hi) : 0.0f;
        if (sat <= 0) return e; // a grey has no colour to change
        float3 c = lin + -y;
        float k = (1 + g.saturation) * (1 + g.vibrance * kVibrance * (1 - sat)), to = y; // vibrance: the dull colours first
        if (banded) {
            const Band b = BandAt(e, hi, hi - lo);
            if (b.hue != 0) c = Turned(c, b.hue * kBandTurn);
            const float light = std::exp2(b.light * kBandLight * sat * fx::saturate((hi - lo) * kBandFade));
            to *= light, k *= light * (1 + b.sat);
        }
        const float least = (std::min)(c.x, (std::min)(c.y, c.z));
        if (least < 0) k = (std::min)(k, to / -least); // as far as the screen's colours go: past it the hue would shift
        return FastEncode(c * k + to);
    }

    float3 Zoned(float3 e) const { // the three-way grade, on coded values: in linear light the shadows' colour would swamp them
        const float l = fx::saturate(fx::Luma(e));
        const float low = 1 - fx::smoothstep(0, 0.5f, l), high = fx::smoothstep(0.5f, 1, l);
        return e + zone[0] * low + zone[1] * (1 - low - high) + zone[2] * high;
    }

    const Grade g;
    float3 gain;
    bool lit = false, mixes = false, zoned = false;

private:
    Band BandAt(float3 e, float hi, float span) const { // what the bands say about this hue, eased from one to the next
        static constexpr float kAt[kBands + 1] = {0, 30, 60, 120, 180, 240, 270, 300, 360};
        float h = hi == e.x ? (e.y - e.z) / span : hi == e.y ? 2 + (e.z - e.x) / span : 4 + (e.x - e.y) / span;
        h *= 60;
        if (h < 0) h += 360;
        int i = 0;
        while (i < kBands - 1 && h >= kAt[i + 1]) ++i;
        const float t = fx::smoothstep(kAt[i], kAt[i + 1], h);
        const Band &a = g.bands[i], &b = g.bands[(i + 1) % kBands];
        return {a.hue + (b.hue - a.hue) * t, a.sat + (b.sat - a.sat) * t, a.light + (b.light - a.light) * t};
    }
    static float3 Turned(float3 c, float angle) { // round the grey line, then back to no brightness of its own
        constexpr float kThird = 0.57735027f; // 1 / sqrt 3
        const float co = std::cos(angle), si = std::sin(angle) * kThird, along = (c.x + c.y + c.z) / 3 * (1 - co);
        const float3 r(c.x * co + (c.z - c.y) * si + along, c.y * co + (c.x - c.z) * si + along, c.z * co + (c.y - c.x) * si + along);
        return r + -fx::Luma(r);
    }

    bool banded = false;
    float3 zone[kZones];
    Spline all, one[3];
};

// ---- reading pixels ----

template <class F> void Rows(uint32_t from, uint32_t to, F f) { // split over the cores: f(first, past the last)
    const uint32_t rows = to - from;
    const uint32_t n = (std::max)(1u, (std::min)((uint32_t)std::thread::hardware_concurrency(), rows / kRowsEach + 1)), step = (rows + n - 1) / n;
    std::vector<std::thread> pool;
    for (uint32_t k = 1; k < n; ++k) pool.emplace_back(f, from + (std::min)(rows, k * step), from + (std::min)(rows, (k + 1) * step));
    f(from, from + (std::min)(rows, step));
    for (auto& t : pool) t.join();
}

float4 Halves(const uint16_t* s) {
    float v[4];
    _mm_storeu_ps(v, _mm_cvtph_ps(_mm_loadl_epi64((const __m128i*)s)));
    return {v[0], v[1], v[2], v[3]};
}

void ToHalves(float4 c, uint16_t* d) { _mm_storel_epi64((__m128i*)d, _mm_cvtps_ph(_mm_setr_ps(c.x, c.y, c.z, c.w), _MM_FROUND_TO_NEAREST_INT)); }

float2 HalfPair(const uint16_t* s) {
    int both = 0;
    std::memcpy(&both, s, sizeof both);
    float v[4];
    _mm_storeu_ps(v, _mm_cvtph_ps(_mm_cvtsi32_si128(both)));
    return {v[0], v[1]};
}

uint8_t Byte(float v) { return (uint8_t)(v * 255 + 0.5f); } // v 0..1
uint32_t Near(float v, uint32_t n) { return (uint32_t)(std::clamp)((int)std::floor(v), 0, (int)n - 1); } // a whole pixel, the edge's past it

template <class T, class F> T Smooth(float x, float y, uint32_t w, uint32_t h, F at) { // as a card samples between pixels, x and y in pixels
    x -= 0.5f, y -= 0.5f;
    const float tx = x - std::floor(x), ty = y - std::floor(y);
    const uint32_t x0 = Near(x, w), y0 = Near(y, h);
    if (tx == 0 && ty == 0) return at(x0, y0);
    const uint32_t x1 = Near(x + 1, w), y1 = Near(y + 1, h);
    return at(x0, y0) * ((1 - tx) * (1 - ty)) + at(x1, y0) * (tx * (1 - ty)) + at(x0, y1) * ((1 - tx) * ty) + at(x1, y1) * (tx * ty);
}

struct Eye { // the source as the shader's ReadSource sees it
    const Pixels& s;
    const fx::Params& p;
    bool square; // whole pixels

    float4 Stored(uint32_t x, uint32_t y) const {
        const uint8_t* row = s.px + y * s.pitch;
        if (s.kind == Kind::Bgra8) {
            const uint8_t* c = row + (size_t)x * 4;
            return float4((float)c[2], (float)c[1], (float)c[0], (float)c[3]) * (1 / 255.0f);
        }
        if (s.kind == Kind::Nv12) return {(float)row[x] / 255, 0, 0, 1};
        return Halves((const uint16_t*)row + (size_t)x * 4);
    }
    float4 One(float2 px) const {
        const float x = px.x * p.texel.x * (float)s.w, y = px.y * p.texel.y * (float)s.h;
        if (square) return Stored(Near(x, s.w), Near(y, s.h));
        return Smooth<float4>(Snap(x), Snap(y), s.w, s.h, [this](uint32_t i, uint32_t j) { return Stored(i, j); });
    }
    static float Snap(float v) { return std::round(v * 256) / 256; } // a card places its samples to the 256th of a pixel: at 1:1 that lands on the pixel itself
    float4 Read(float2 px) const {
        const float4 c = p.tapped ? (One(px - p.tapU - p.tapV) + One(px + p.tapU - p.tapV) + One(px - p.tapU + p.tapV) + One(px + p.tapU + p.tapV)) * 0.25f : One(px);
        if (p.kind != fx::kYuv) return fx::FromStored(p, c);
        const uint32_t w = (s.w + 1) / 2, h = (s.h + 1) / 2;
        const float2 uv = Smooth<float2>(Snap((px.x + 0.5f) * p.texel.x * (float)w), Snap(px.y * p.texel.y * (float)h), w, h, [this](uint32_t i, uint32_t j) {
            const uint8_t* at = s.uv + j * s.uvPitch + (size_t)i * 2;
            return float2((float)at[0] / 255, (float)at[1] / 255);
        });
        const float3 e = fx::FromYuv(c.x, uv.x, uv.y);
        return {e.x, e.y, e.z, 1};
    }
};

struct Kept { // a smaller copy and its bytes
    std::vector<uint8_t> bytes;
    Pixels pic;
};

Kept Smaller(const Pixels& s) {
    Kept k;
    static_cast<Pic&>(k.pic) = SmallOf(s);
    const uint32_t w = k.pic.w, h = k.pic.h;
    const bool wide = k.pic.kind != Kind::Bgra8;
    const size_t each = wide ? 8 : 4, pitch = w * each;
    k.bytes.resize(pitch * h);
    k.pic.pitch = pitch, k.pic.px = k.bytes.data();
    fx::Params p;
    FillSmall(p, s, w, h, fx::kJobSmall);
    const Eye eye{s, p, false};
    uint8_t* const out = k.bytes.data();
    Rows(0, h, [&](uint32_t y0, uint32_t y1) {
        for (uint32_t y = y0; y < y1; ++y) {
            uint8_t* d = out + y * pitch;
            for (uint32_t x = 0; x < w; ++x, d += each) {
                const float4 c = eye.Read(fx::SourceAt(p, {(float)x + 0.5f, (float)y + 0.5f}));
                const float4 m(c.x * c.w, c.y * c.w, c.z * c.w, c.w);
                if (wide) ToHalves(m, (uint16_t*)d);
                else d[0] = Byte(fx::saturate(m.z)), d[1] = Byte(fx::saturate(m.y)), d[2] = Byte(fx::saturate(m.x)), d[3] = Byte(m.w);
            }
        }
    });
    return k;
}

void Means(const std::vector<float2>& in, std::vector<float2>& out, uint32_t w, uint32_t h, bool down) { // the mean of kBaseReach each way, the edge's pixel repeated past it
    const uint32_t lines = down ? w : h;
    const int n = (int)(down ? h : w);
    const size_t next = down ? w : 1;
    constexpr int r = fx::kBaseReach;
    Rows(0, lines, [&](uint32_t first, uint32_t end) {
        for (uint32_t l = first; l < end; ++l) {
            const size_t start = down ? l : (size_t)l * w;
            const auto at = [&](int k) -> const float2& { return in[start + next * (size_t)(std::clamp)(k, 0, n - 1)]; };
            double x = 0, y = 0; // doubles: a running sum in floats wanders off along a wide row
            for (int i = -r; i <= r; ++i) x += at(i).x, y += at(i).y;
            for (int i = 0; i < n; ++i) {
                out[start + next * (size_t)i] = {(float)(x / (2 * r + 1)), (float)(y / (2 * r + 1))};
                x += (double)at(i + r + 1).x - at(i - r).x, y += (double)at(i + r + 1).y - at(i - r).y;
            }
        }
    });
}

float3 Changed(const Table& t, const fx::Params& p, float3 e) { // the table's answer for this colour
    e = fx::Held(p, e);
    const float3 s = fx::TableAt(p, e);
    const auto cell = [&](float v) { return (std::min)((int)v, t.n - 2); };
    const int x = cell(s.x), y = cell(s.y), z = cell(s.z);
    const float3 f(s.x - (float)x, s.y - (float)y, s.z - (float)z);
    float3 one, two;
    fx::Corners(f, one, two);
    const float4 w = fx::Weights(f);
    const size_t n = (size_t)t.n;
    const auto at = [&](int i, int j, int k) { return Halves(&t.half[(((size_t)k * n + (size_t)j) * n + (size_t)i) * 4]); };
    const float4 d = at(x, y, z) * w.x + at(x + (int)one.x, y + (int)one.y, z + (int)one.z) * w.y + at(x + (int)two.x, y + (int)two.y, z + (int)two.z) * w.z +
                     at(x + 1, y + 1, z + 1) * w.w;
    return e + float3(d.x, d.y, d.z);
}

float4 Shade(const Eye& eye, const Table* t, const Base* b, float2 at) { // fx_grade.hlsl's main, its alpha still apart
    const fx::Params& p = eye.p;
    const float2 px = fx::SourceAt(p, at);
    const float cover = fx::Cover(p, px);
    if (p.bars && cover <= 0) return {0, 0, 0, 1};
    const float4 c = eye.Read(px);
    float3 e(c.x, c.y, c.z);
    if (p.graded && t) {
        if (p.local && b) {
            const float2 q = (px + p.origin) * p.wholeInv;
            const auto fit = [b](uint32_t x, uint32_t y) { return HalfPair(&b->fit[((size_t)y * b->w + x) * 2]); };
            e = fx::Local(p, e, Smooth<float2>(q.x * (float)b->w, q.y * (float)b->h, b->w, b->h, fit));
        }
        e = fx::After(p, Changed(*t, p, e), at + p.frameFrom);
    }
    e = float3(fx::saturate(e.x), fx::saturate(e.y), fx::saturate(e.z));
    const float a = c.w * cover;
    if (!p.bars) return {e.x, e.y, e.z, a};
    return {e.x * a, e.y * a, e.z * a, 1};
}

void Write(const fx::Params& p, float3 e, float a, float2 at, uint8_t* d) {
    e = fx::Settled(p, e, at + p.frameFrom);
    d[0] = Byte(e.z * a), d[1] = Byte(e.y * a), d[2] = Byte(e.x * a), d[3] = Byte(a);
}

void Sharpened(const Eye& eye, const Table* t, const Base* b, const Target& out, uint32_t x0, uint32_t x1, uint32_t y0, uint32_t y1) { // these rows, through a buffer with the neighbours they need round it
    const fx::Params& p = eye.p;
    const int pad = (int)std::ceil(p.reach) + 1;
    const int w = (int)(x1 - x0) + 2 * pad;
    std::vector<float4> buf;
    for (uint32_t first = y0; first < y1; first += kRowsEach) {
        const uint32_t end = (std::min)(y1, first + kRowsEach);
        const int h = (int)(end - first) + 2 * pad;
        buf.resize((size_t)w * (size_t)h);
        const int left = (int)x0 - pad, top = (int)first - pad; // the buffer's corner on the target
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) buf[(size_t)y * w + x] = Shade(eye, t, b, {(float)(left + x) + 0.5f, (float)(top + y) + 0.5f});
        const auto light = [&](float x, float y) {
            const float4 c = Smooth<float4>(x, y, (uint32_t)w, (uint32_t)h, [&](uint32_t i, uint32_t j) { return buf[(size_t)j * w + i]; });
            return fx::Luma({c.x, c.y, c.z});
        };
        for (int y = pad; y < h - pad; ++y) {
            uint8_t* d = out.px + (size_t)(top + y) * out.pitch + (size_t)x0 * 4;
            for (int x = pad; x < w - pad; ++x, d += 4) {
                const float u = (float)x + 0.5f, v = (float)y + 0.5f;
                const float4 c = buf[(size_t)y * w + x];
                const float3 e(c.x, c.y, c.z);
                const float add = fx::Crisp(p, fx::Luma(e), {light(u - p.reach, v), light(u + p.reach, v), light(u, v - p.reach), light(u, v + p.reach)});
                Write(p, e + add, c.w, {(float)(left + x) + 0.5f, (float)(top + y) + 0.5f}, d);
            }
        }
    }
}

uint64_t NextId() {
    static std::atomic<uint64_t> made{0};
    return ++made;
}

constexpr uint32_t kSideMost = 1u << 24; // past this a float can't tell two pixels apart
bool Sound(const Pixels& s) { return s.px && s.w && s.h && s.w <= kSideMost && s.h <= kSideMost && s.pitch && (s.kind != Kind::Nv12 || s.uv); }
float Length(float a, float b) { return std::sqrt(a * a + b * b); }
uint32_t Coding(Kind k) { return k == Kind::Half ? fx::kLinear : k == Kind::Nv12 ? fx::kYuv : fx::kStored; }

void Taps(fx::Params& p, float copyPixel) { // spread so that four samples cover a target pixel; none to spread at 1:1, which stays exact
    const float u = Length(p.dx.x, p.dx.y), v = Length(p.dy.x, p.dy.y);
    const float spreadU = (u - copyPixel) / 3, spreadV = (v - copyPixel) / 3;
    if (spreadU > 0) p.tapU = p.dx * (spreadU / u), p.tapped = 1;
    if (spreadV > 0) p.tapV = p.dy * (spreadV / v), p.tapped = 1;
}

}

bool Curve::operator==(const Curve& o) const { return n == o.n && std::equal(p, p + (std::clamp)(n, 0, kCurveMax), o.p); }

std::string Save(const Grade& raw) {
    const Grade g = Tidied(raw), was{};
    std::string s(kMagic);
    s += ' ';
    s += std::to_string(kVersion);
    for (const Field& f : kFields)
        if (g.*f.at != was.*f.at) PutAll(s, f.key, {g.*f.at});
    for (int i = 0; i < kCurves; ++i) {
        const Curve& c = CurveOf(g, i);
        if (c.n < 2) continue;
        s += ' ';
        s += kCurveKeys[i];
        for (int k = 0; k < c.n; ++k) {
            s += k ? ',' : '=';
            Put(s, c.p[k].x);
            s += ',';
            Put(s, c.p[k].y);
        }
    }
    for (int i = 0; i < kBands; ++i)
        if (const Band& b = g.bands[i]; b != Band{}) PutAll(s, std::string(kBandKey) + (char)('0' + i), {b.hue, b.sat, b.light});
    for (int i = 0; i < kZones; ++i)
        if (const Zone& z = g.zones[i]; z != Zone{}) PutAll(s, kZoneKeys[i], {z.hue, z.amount, z.light});
    return s;
}

bool Load(std::string_view text, Grade& g) {
    constexpr std::string_view kSpace = " \t\r\n";
    const auto word = [&]() -> std::string_view {
        text.remove_prefix((std::min)(text.find_first_not_of(kSpace), text.size()));
        const std::string_view w = text.substr(0, text.find_first_of(kSpace));
        text.remove_prefix(w.size());
        return w;
    };
    if (word() != kMagic) return false;
    const std::string_view v = word();
    int version = 0;
    if (std::from_chars(v.data(), v.data() + v.size(), version).ec != std::errc() || version < 1) return false; // a later one is read too: what it added is skipped
    Grade to;
    for (std::string_view w = word(); !w.empty(); w = word())
        if (const size_t eq = w.find('='); eq != std::string_view::npos) Take(to, w.substr(0, eq), w.substr(eq + 1));
    g = Tidied(to);
    return true;
}

bool NeedsBase(const Grade& g) { return g.strength > 0 && (g.highlights != 0 || g.shadows != 0 || g.clarity != 0); }

bool Plain(const Grade& raw) {
    const Grade g = Tidied(raw);
    Grade same;
    same.strength = g.strength;
    return g.strength <= 0 || g == same;
}

float TopOf(Kind k) { return k == Kind::Half ? fx::Encode(kHdrLinear) : 1.0f; }

Table Bake(const Grade& raw, int size, float top) {
    const Look look(Tidied(raw));
    const bool hdr = top > 1;
    Table t;
    t.n = (std::clamp)(size, kTableLeast, kTableMost), t.top = hdr ? top : 1, t.id = NextId();
    const size_t n = (size_t)t.n;
    t.half.resize(n * n * n * 4);
    const float gains[3] = {look.gain.x, look.gain.y, look.gain.z};
    std::vector<float> at(n), lin[3], tone[3], toneLin[3]; // along one side: all but the mixing happens a channel at a time
    for (size_t i = 0; i < n; ++i) at[i] = t.top * fx::Unshape((float)i / (float)(n - 1));
    for (int c = 0; c < 3; ++c) {
        lin[c].resize(n), tone[c].resize(n), toneLin[c].resize(n);
        for (size_t i = 0; i < n; ++i) {
            lin[c][i] = fx::Decode(at[i]) * gains[c];
            tone[c][i] = look.Tone(c, look.lit ? fx::Encode(lin[c][i]) : at[i]);
            toneLin[c][i] = fx::Decode(tone[c][i]);
        }
    }
    const float strength = look.g.strength;
    const auto bounded = [](float v) { return (std::clamp)(v, -kMostAdd, kMostAdd); };
    uint16_t* d = t.half.data();
    for (size_t b = 0; b < n; ++b)
        for (size_t g = 0; g < n; ++g)
            for (size_t r = 0; r < n; ++r, d += 4) {
                const float3 was(at[r], at[g], at[b]);
                float3 plain = was, e(tone[0][r], tone[1][g], tone[2][b]), l(toneLin[0][r], toneLin[1][g], toneLin[2][b]);
                if (hdr) { // the shoulder looks at all three at once, so each tone has to follow it
                    if (strength < 1) plain = FastEncode(Shoulder(Decode(was)));
                    e = FastEncode(Shoulder(float3(lin[0][r], lin[1][g], lin[2][b])));
                    e = float3(look.Tone(0, e.x), look.Tone(1, e.y), look.Tone(2, e.z));
                    if (look.mixes) l = Decode(e);
                }
                if (look.mixes) e = look.Mix(e, l);
                if (look.zoned) e = look.Zoned(e);
                if (strength < 1) e = plain + (e - plain) * strength;
                e = e - was;
                ToHalves({bounded(e.x), bounded(e.y), bounded(e.z), 0}, d);
            }
    return t;
}

Table Loss(const Table& t, bool shadows) { // straight lines through the same corners, so between them it's as exact as t
    Table out = t;
    out.id = NextId();
    const size_t n = (size_t)t.n;
    std::vector<float> at(n);
    for (size_t i = 0; i < n; ++i) at[i] = t.top * fx::Unshape((float)i / (float)(n - 1));
    const auto lost = [shadows](float v) { return (shadows ? v : v - kLostHigh) * kLostGain; };
    uint16_t* d = out.half.data();
    for (size_t b = 0; b < n; ++b)
        for (size_t g = 0; g < n; ++g)
            for (size_t r = 0; r < n; ++r, d += 4) {
                const float4 add = Halves(d);
                ToHalves({lost(at[r] + add.x) - at[r], lost(at[g] + add.y) - at[g], lost(at[b] + add.z) - at[b], 0}, d);
            }
    return out;
}

void BaseSize(uint32_t w, uint32_t h, uint32_t& bw, uint32_t& bh) {
    const double k = (std::min)(1.0, std::sqrt((double)kBasePixels / ((double)w * h)));
    bw = (std::max)(1u, (uint32_t)(w * k)), bh = (std::max)(1u, (uint32_t)(h * k));
}

View Fit(const Box& from, const Box& to) {
    constexpr float kThin = 1e-3f; // never divide by nothing
    View v;
    const float sx = (from.r - from.l) / (std::max)(to.r - to.l, kThin), sy = (from.b - from.t) / (std::max)(to.b - to.t, kThin);
    v.m[0] = sx, v.m[2] = from.l - to.l * sx;
    v.m[4] = sy, v.m[5] = from.t - to.t * sy;
    v.to = to;
    return v;
}

Pic SmallOf(const Pic& s) {
    Pic c;
    c.w = (s.w + 3) / 4, c.h = (s.h + 3) / 4;
    c.kind = s.kind == Kind::Half || s.kind == Kind::HalfCoded ? Kind::HalfCoded : Kind::Bgra8;
    return c;
}

int Levels(const Pic& s, const View& v) {
    float step = (std::max)(Length(v.m[0], v.m[3]), Length(v.m[1], v.m[4]));
    uint32_t side = (std::min)(s.w, s.h);
    int n = 0;
    for (; step > kShrinkMost && side > kLevelSide && n < kLevelsMost; ++n) step /= 4, side = (side + 3) / 4;
    return n;
}

void Fill(fx::Params& p, const Grade* raw, const Table* t, const Pic& s, const Pic& copy, const View& v) {
    p = {};
    const float ww = (float)(s.wholeW ? s.wholeW : s.w), wh = (float)(s.wholeH ? s.wholeH : s.h);
    p.texel = float2(1 / (float)s.w, 1 / (float)s.h);
    p.origin = float2((float)s.left, (float)s.top);
    p.whole = float2(ww, wh), p.wholeInv = float2(1 / ww, 1 / wh);
    p.from = float2(v.m[2], v.m[5]) - p.origin;
    p.dx = float2(v.m[0], v.m[3]), p.dy = float2(v.m[1], v.m[4]);
    constexpr float kTiny = 1e-6f;
    p.edge = float2(1 / (std::max)(std::fabs(v.m[0]) + std::fabs(v.m[1]), kTiny), 1 / (std::max)(std::fabs(v.m[3]) + std::fabs(v.m[4]), kTiny));
    Taps(p, (float)s.w / (float)copy.w);
    const Box& f = v.frame.r > v.frame.l && v.frame.b > v.frame.t ? v.frame : v.to;
    const float fw = (std::max)(f.r - f.l, 1.0f), fh = (std::max)(f.b - f.t, 1.0f);
    p.frameFrom = float2(-std::round(f.l), -std::round(f.t)); // whole pixels, so grain and dither fall the same on every card
    p.frameInv = float2(1 / fw, 1 / fh);
    p.cell = (std::max)(1.0f, std::round(fh / kGrainHeight));
    p.kind = Coding(copy.kind);
    p.opaque = copy.opaque;
    p.whiteInv = 1 / (std::max)(s.white, 1e-3f);
    p.bars = v.bars;
    p.seed = v.seed;
    p.top = 1, p.last = 1;
    if (!raw || !t) return;
    const Grade g = Tidied(*raw);
    p.graded = 1, p.local = NeedsBase(g);
    p.top = t->top, p.last = (float)(t->n - 1);
    p.highlights = g.highlights * g.strength * kHighlightStops;
    p.shadows = g.shadows * g.strength * kShadowStops;
    p.clarity = g.clarity * g.strength * kClarity;
    p.taper = t->top > 1 ? 0 : g.highlights < 0 ? kTaperDown : kTaper;
    p.vignette = g.vignette * g.strength * kVignette;
    p.grain = g.grain * g.strength * kGrain;
    const float zoom = v.zoom > 0 ? v.zoom : 1;
    p.reach = (std::clamp)(zoom, 1.0f, kReachMost);
    p.sharp = g.sharpen * g.strength * kSharpen * (std::min)(zoom, 1.0f); // half the size, half of it left to see
}

void FillSmall(fx::Params& p, const Pic& s, uint32_t w, uint32_t h, uint32_t job) {
    Pic tile = s; // a tile is made smaller as if it were all there is
    tile.left = tile.top = tile.wholeW = tile.wholeH = 0;
    Fill(p, nullptr, nullptr, tile, tile, Fit({0, 0, (float)s.w, (float)s.h}, {0, 0, (float)w, (float)h}));
    p.job = job;
}

Base MakeBase(const Pixels& s) {
    Base b;
    if (!Sound(s) || s.left || s.top || (s.wholeW && s.wholeW != s.w) || (s.wholeH && s.wholeH != s.h)) return b;
    uint32_t w = 0, h = 0;
    BaseSize(s.w, s.h, w, h);
    Kept k;
    Pixels from = s;
    while ((float)from.w > (float)w * kShrinkMost || (float)from.h > (float)h * kShrinkMost) {
        Kept next = Smaller(from);
        k = std::move(next), from = k.pic;
    }
    std::vector<float2> one((size_t)w * h), two(one.size());
    fx::Params p;
    FillSmall(p, from, w, h, fx::kJobLight);
    const Eye eye{from, p, false};
    Rows(0, h, [&](uint32_t y0, uint32_t y1) {
        for (uint32_t y = y0; y < y1; ++y)
            for (uint32_t x = 0; x < w; ++x) {
                const float4 c = eye.Read(fx::SourceAt(p, {(float)x + 0.5f, (float)y + 0.5f}));
                const float l = fx::Luma({c.x, c.y, c.z});
                one[(size_t)y * w + x] = {l, l * l};
            }
    });
    Means(one, two, w, h, false);
    Means(two, one, w, h, true);
    for (float2& m : one) m = fx::BaseFit(m);
    Means(one, two, w, h, false);
    Means(two, one, w, h, true);
    b.w = w, b.h = h;
    b.fit.resize(one.size() * 2);
    for (size_t i = 0; i < one.size(); ++i) {
        uint16_t v[8];
        ToHalves({one[i].x, one[i].y, 0, 0}, v);
        b.fit[i * 2] = v[0], b.fit[i * 2 + 1] = v[1];
    }
    return b;
}

bool Paint(const Pixels& s, const Grade* g, const Table* t, const Base* b, const View& v, const Target& out) {
    if (!Sound(s) || !out.px || !out.w || !out.h || !g != !t) return false;
    if (t ? t->n < kTableLeast || t->top != TopOf(s.kind) : s.kind == Kind::Half) return false; // another kind of source's table, or a bright picture with nothing to bring it into range
    Base made;
    if (g && NeedsBase(*g) && (!b || b->fit.empty())) {
        made = MakeBase(s);
        if (made.fit.empty()) return false;
        b = &made;
    }
    Kept k;
    Pixels from = s;
    for (int i = Levels(s, v); i > 0; --i) {
        Kept next = Smaller(from);
        k = std::move(next), from = k.pic;
    }
    View to = v;
    if (v.to.r <= v.to.l || v.to.b <= v.to.t) to.to = {0, 0, (float)out.w, (float)out.h};
    fx::Params p;
    Fill(p, g, t, s, from, to);
    p.dither = 1 / 255.0f;
    const auto held = [](float e, uint32_t most) { return (uint32_t)(std::clamp)(std::round(e), 0.0f, (float)most); };
    const uint32_t x0 = held(to.to.l, out.w), x1 = held(to.to.r, out.w), y0 = held(to.to.t, out.h), y1 = held(to.to.b, out.h);
    if (x0 >= x1 || y0 >= y1) return true;
    const Eye eye{from, p, s.crisp && !p.tapped};
    Rows(y0, y1, [&](uint32_t first, uint32_t end) {
        if (first >= end) return;
        if (p.sharp > 0) return Sharpened(eye, t, b, out, x0, x1, first, end);
        for (uint32_t y = first; y < end; ++y) {
            uint8_t* d = out.px + y * out.pitch + (size_t)x0 * 4;
            for (uint32_t x = x0; x < x1; ++x, d += 4) {
                const float2 at((float)x + 0.5f, (float)y + 0.5f);
                const float4 e = Shade(eye, t, b, at);
                Write(p, {e.x, e.y, e.z}, e.w, at, d);
            }
        }
    });
    return true;
}

}
