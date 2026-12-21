// The colour maths that runs for every pixel, written once: the shaders (fx_*.hlsl) and the processor's path (grade.cpp)
// both compile this very file, so a picture comes out the same whichever draws it. Only what hlsl and c++ share is used in
// the shared part. Colours are srgb-coded with 1 for the screen's white; above 1 only for a picture from an hdr screen.
#ifndef FX_MATH_H // fxc knows no pragma once
#define FX_MATH_H

#ifdef __cplusplus
#include <cmath>
#include <cstdint>

#define FX_PARAMS const Params&
#define FX_OUT(T) T&

namespace fx { // as much of hlsl as the shared part needs

using uint = uint32_t;
struct float2 {
    float x = 0, y = 0;
    constexpr float2() = default;
    constexpr float2(float a, float b) : x(a), y(b) {}
};
struct float3 {
    float x = 0, y = 0, z = 0;
    constexpr float3() = default;
    constexpr float3(float a, float b, float c) : x(a), y(b), z(c) {}
};
struct float4 {
    float x = 0, y = 0, z = 0, w = 0;
    constexpr float4() = default;
    constexpr float4(float a, float b, float c, float d) : x(a), y(b), z(c), w(d) {}
};
inline float2 operator+(float2 a, float2 b) { return float2(a.x + b.x, a.y + b.y); }
inline float2 operator-(float2 a, float2 b) { return float2(a.x - b.x, a.y - b.y); }
inline float2 operator*(float2 a, float2 b) { return float2(a.x * b.x, a.y * b.y); }
inline float2 operator*(float2 a, float k) { return float2(a.x * k, a.y * k); }
inline float3 operator+(float3 a, float3 b) { return float3(a.x + b.x, a.y + b.y, a.z + b.z); }
inline float3 operator-(float3 a, float3 b) { return float3(a.x - b.x, a.y - b.y, a.z - b.z); }
inline float3 operator*(float3 a, float k) { return float3(a.x * k, a.y * k, a.z * k); }
inline float3 operator+(float3 a, float k) { return float3(a.x + k, a.y + k, a.z + k); }
inline float4 operator+(float4 a, float4 b) { return float4(a.x + b.x, a.y + b.y, a.z + b.z, a.w + b.w); }
inline float4 operator*(float4 a, float k) { return float4(a.x * k, a.y * k, a.z * k, a.w * k); }
inline float Least(float a, float b) { return a < b ? a : b; }
inline float Most(float a, float b) { return a > b ? a : b; } // nan as a: gives b, as a shader's max does
inline float abs(float v) { return std::fabs(v); }
inline float floor(float v) { return std::floor(v); }
inline float exp2(float v) { return std::exp2(v); }
inline float pow(float v, float e) { return std::pow(v, e); }
inline float saturate(float v) { return Least(Most(v, 0.0f), 1.0f); }
inline float smoothstep(float a, float b, float v) {
    float t = saturate((v - a) / (b - a));
    return t * t * (3 - 2 * t);
}
#else
#define FX_PARAMS Params
#define FX_OUT(T) out T
#define Least min
#define Most max
#endif

// ---- shared from here ----

static const uint kStored = 0; // what a source's pixels hold: srgb-coded rgb
static const uint kLinear = 1; // scrgb, as an hdr screen's picture comes
static const uint kYuv = 2; // bt.709 studio range, as video comes

static const uint kJobSmall = 0; // fx_base.hlsl's four jobs: a copy at most four times smaller
static const uint kJobLight = 1; // each pixel's brightness and its square
static const uint kJobMean = 2; // the mean along one direction
static const uint kJobFit = 3; // that, then the filter's two numbers from it

static const int kBaseReach = 8; // pixels of the small copy each way; even, the shader reads them in pairs
static const float kBaseEdge = 0.01f; // a change in brightness whose square is well over this is an edge, and kept
static const float kBend = 1.5f; // how much of the table goes to the dark tones; smaller is more
static const float kHalo = 0.1f; // how far sharpening may pass the brightest and darkest neighbour, of their distance
static const float kBrightest = 125.0f; // scrgb's 10000 nits: an infinity in a capture stops here

struct Params { // one pass's numbers, laid out in fours as a constant buffer wants them
    float2 from; // the source pixel under the target's corner
    float2 texel; // 1 / the source's size
    float2 dx, dy; // how far a target pixel to the right and down moves in the source
    float2 tapU, tapV; // the four samples' distance from the middle, for shrinking
    float2 origin; // where this tile of the picture starts in the whole
    float2 wholeInv;
    float2 frameFrom, frameInv; // target pixels to places in the finished picture, and to 0..1 across it
    float2 whole; // the whole picture's size
    float2 edge; // target pixels per source pixel: the picture's own edge is drawn soft by it
    float top, last; // the brightest value the table covers, and its last index
    float highlights, shadows; // log2 of the most each changes
    float clarity, taper; // taper: how much less highlights act on plain white
    float vignette, grain;
    float cell, dither; // a grain's size in target pixels; one step of the target's 8 bits, or 0
    float sharp, reach; // reach: how far its neighbours are, target pixels
    float whiteInv;
    uint seed; // another grain for every frame of a clip
    uint kind, opaque, graded, local; // opaque: the alpha bytes mean nothing
    uint bars, straight, job, tapped; // bars: black outside the picture instead of clear; straight: alpha kept apart for a pass to come
    float2 hop; // from one sample to the next, in 0..1, for the means
};

inline float Luma(float3 c) { return c.x * 0.2126f + c.y * 0.7152f + c.z * 0.0722f; }
inline float Encode(float v) { return v <= 0.0031308f ? v * 12.92f : 1.055f * pow(abs(v), 1 / 2.4f) - 0.055f; } // linear to srgb's curve, which goes on past 1
inline float Decode(float v) { return v <= 0.04045f ? v / 12.92f : pow(abs(v + 0.055f) / 1.055f, 2.4f); }
inline float Shape(float v) { return v * (1 + kBend) / (v + kBend); } // 0..1 to a place in the table
inline float Unshape(float s) { return kBend * s / (1 + kBend - s); }

inline float3 FromYuv(float y, float u, float v) {
    float l = (y * 255 - 16) / 219, b = (u * 255 - 128) / 224, r = (v * 255 - 128) / 224;
    return float3(saturate(l + 1.5748f * r), saturate(l - 0.187324f * b - 0.468124f * r), saturate(l + 1.8556f * b));
}

inline float4 FromStored(FX_PARAMS p, float4 c) { // a pixel as it lies in memory, colour multiplied by alpha: coded colour with alpha apart
    float a = p.opaque ? 1.0f : saturate(c.w);
    if (a <= 0) return float4(0, 0, 0, 0);
    float3 v = float3(c.x, c.y, c.z) * (1 / a);
    if (p.kind == kLinear) // wide-gamut negatives sit outside srgb: dropped
        v = float3(Encode(Least(Most(v.x, 0.0f), kBrightest) * p.whiteInv), Encode(Least(Most(v.y, 0.0f), kBrightest) * p.whiteInv),
                   Encode(Least(Most(v.z, 0.0f), kBrightest) * p.whiteInv));
    return float4(v.x, v.y, v.z, a);
}

inline float2 SourceAt(FX_PARAMS p, float2 at) { return p.from + p.dx * at.x + p.dy * at.y; }

inline float Cover(FX_PARAMS p, float2 px) { // how much of this target pixel the picture covers
    float2 q = px + p.origin;
    return saturate(Least(q.x, p.whole.x - q.x) * p.edge.x + 0.5f) * saturate(Least(q.y, p.whole.y - q.y) * p.edge.y + 0.5f);
}

inline float2 BaseFit(float2 m) { // mean brightness and mean square: base = x * brightness + y follows edges and smooths the rest
    float spread = Most(m.y - m.x * m.x, 0.0f);
    float a = spread / (spread + kBaseEdge);
    return float2(a, m.x * (1 - a));
}

inline float3 Local(FX_PARAMS p, float3 e, float2 fit) { // highlights, shadows and clarity: by how bright the surroundings are, not the pixel
    float l = Luma(e);
    float b = Least(Most(fit.x * l + fit.y, 0.0f), p.top);
    float high = smoothstep(0.35f, 0.85f, b) * (1 - p.taper * smoothstep(0.85f, 1.0f, b)); // plain white has nothing to bring back, so it doesn't go grey
    float low = 1 - smoothstep(0.0f, 0.55f, b);
    float k = exp2(high * p.highlights + low * p.shadows); // one factor for all three keeps the hue
    float d = (l - b) * p.clarity * 4 * saturate(b) * (1 - saturate(b)); // strongest in the middle tones, so black and white don't clip
    return float3(Most(e.x * k + d, 0.0f), Most(e.y * k + d, 0.0f), Most(e.z * k + d, 0.0f));
}

inline float3 Held(FX_PARAMS p, float3 e) { return float3(Least(Most(e.x, 0.0f), p.top), Least(Most(e.y, 0.0f), p.top), Least(Most(e.z, 0.0f), p.top)); }
inline float3 TableAt(FX_PARAMS p, float3 e) { return float3(Shape(e.x / p.top), Shape(e.y / p.top), Shape(e.z / p.top)) * p.last; }

inline void Corners(float3 f, FX_OUT(float3) one, FX_OUT(float3) two) { // the two corners of the cell's tetrahedron between its darkest and brightest one
    if (f.x >= f.y) {
        if (f.y >= f.z) one = float3(1, 0, 0), two = float3(1, 1, 0);
        else if (f.x >= f.z) one = float3(1, 0, 0), two = float3(1, 0, 1);
        else one = float3(0, 0, 1), two = float3(1, 0, 1);
    } else {
        if (f.z >= f.y) one = float3(0, 0, 1), two = float3(0, 1, 1);
        else if (f.z >= f.x) one = float3(0, 1, 0), two = float3(0, 1, 1);
        else one = float3(0, 1, 0), two = float3(1, 1, 0);
    }
}

inline float4 Weights(float3 f) { // how much of each: the darkest corner, one, two, the brightest
    float hi = Most(f.x, Most(f.y, f.z)), lo = Least(f.x, Least(f.y, f.z));
    float mid = f.x + f.y + f.z - hi - lo;
    return float4(1 - hi, hi - mid, mid - lo, lo);
}

inline float Noise(uint x, uint y, uint seed) { // -1..1, most often near 0; whole numbers only, so every card gives the same
    uint h = x * 1664525u + y * 2654435761u + seed * 3266489917u;
    h = (h ^ (h >> 15)) * 2246822519u;
    h = (h ^ (h >> 13)) * 3266489917u;
    h = h ^ (h >> 16);
    return ((float)(h & 0xffffu) + (float)(h >> 16)) / 65535.0f - 1;
}

inline float Dither(uint x, uint y) { // an 8 by 8 order, -0.5..0.5 and never either: a whole value stays itself
    uint q = x ^ y;
    uint v = ((q & 1u) << 5) | ((y & 1u) << 4) | ((q & 2u) << 2) | ((y & 2u) << 1) | ((q & 4u) >> 1) | ((y & 4u) >> 2);
    return ((float)v + 0.5f) / 64 - 0.5f;
}

inline uint Whole(float v) { return (uint)(int)floor(v); }

inline float3 After(FX_PARAMS p, float3 e, float2 f) { // vignette and grain; f: target pixels from the finished picture's corner
    if (p.vignette != 0) {
        float x = f.x * p.frameInv.x * 2 - 1, y = f.y * p.frameInv.y * 2 - 1;
        e = e * exp2(p.vignette * smoothstep(0.15f, 1.0f, (x * x + y * y) / 2));
    }
    if (p.grain > 0) {
        float l = saturate(Luma(e));
        e = e + Noise(Whole(f.x / p.cell), Whole(f.y / p.cell), p.seed) * p.grain * (0.3f + 2.8f * l * (1 - l)); // film's own: least in black and white
    }
    return e;
}

inline float3 Settled(FX_PARAMS p, float3 e, float2 f) { // dithered, ready for the target's 8 bits
    float d = p.dither > 0 ? Dither(Whole(f.x), Whole(f.y)) * p.dither : 0.0f;
    return float3(saturate(e.x + d), saturate(e.y + d), saturate(e.z + d));
}

inline float Crisp(FX_PARAMS p, float mid, float4 around) { // what sharpening adds to a pixel of this brightness between these four
    float hi = Most(Most(around.x, around.y), Most(Most(around.z, around.w), mid));
    float lo = Least(Least(around.x, around.y), Least(Least(around.z, around.w), mid));
    float over = (hi - lo) * kHalo;
    float to = mid + (mid - (around.x + around.y + around.z + around.w) / 4) * p.sharp;
    return Least(Most(to, lo - over), hi + over) - mid;
}

// ---- and to here ----

#ifdef __cplusplus
static_assert(sizeof(Params) % 16 == 0, "a constant buffer comes in sixteens");

}

#undef FX_PARAMS
#undef FX_OUT
#else
cbuffer Numbers : register(b0) { Params p; }

Texture2D<float4> picTex : register(t0); // the picture, or a video's brightness
Texture2D<float2> chromaTex : register(t1); // its colour, half the size
SamplerState picSamp : register(s0); // whole pixels while zoomed in on a screenshot, else smooth
SamplerState lineSamp : register(s1);

float4 ReadSource(float2 px) { // the source there, coded, alpha apart
    float4 c;
    [branch] if (p.tapped) { // four smooth samples cover the sixteen pixels under one when shrinking by four
        c = (picTex.SampleLevel(picSamp, (px - p.tapU - p.tapV) * p.texel, 0) + picTex.SampleLevel(picSamp, (px + p.tapU - p.tapV) * p.texel, 0) +
             picTex.SampleLevel(picSamp, (px - p.tapU + p.tapV) * p.texel, 0) + picTex.SampleLevel(picSamp, (px + p.tapU + p.tapV) * p.texel, 0)) * 0.25f;
    } else c = picTex.SampleLevel(picSamp, px * p.texel, 0);
    [branch] if (p.kind == kYuv) {
        float2 uv = chromaTex.SampleLevel(lineSamp, (px + float2(0.5f, 0)) * p.texel, 0); // video's colour sits on the left one of each two pixels
        return float4(FromYuv(c.x, uv.x, uv.y), 1);
    }
    return FromStored(p, c);
}
#endif

#endif
