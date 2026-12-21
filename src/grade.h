#pragma once
// Light and colour for a picture or a clip, as plain numbers, and everything they do on the processor: no window, no
// graphics card. The numbers are baked into one table, so twenty sliders cost a pixel what one does; gpu_pic.h draws with
// the same table on the card. Paint does the whole job here instead, for a pc whose card can't and to check the card by.
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "fx_math.h"

namespace grade {

constexpr int kBands = 8; // red, orange, yellow, green, aqua, blue, purple, magenta
constexpr int kZones = 3; // shadows, middle tones, highlights
constexpr int kCurveMax = 16; // points on one curve
constexpr int kTableDrag = 17, kTableFine = 33; // colours along each side of the table: while a slider moves, and at rest

struct Point {
    float x = 0, y = 0;
    bool operator==(const Point&) const = default;
};
struct Curve { // 0..1 both ways, left to right; under two points it does nothing
    int n = 0;
    Point p[kCurveMax];
    bool operator==(const Curve& o) const; // only the points in use
};
struct Band { // -1..1 each
    float hue = 0, sat = 0, light = 0;
    bool operator==(const Band&) const = default;
};
struct Zone { // hue and amount 0..1, light -1..1
    float hue = 0, amount = 0, light = 0;
    bool operator==(const Zone&) const = default;
};

struct Grade { // a fresh one changes nothing. -1..1 unless it says otherwise
    float exposure = 0; // stops, -5..5
    float contrast = 0, highlights = 0, shadows = 0, whites = 0, blacks = 0;
    float warmth = 0, tint = 0; // tint: green to magenta
    float vibrance = 0, saturation = 0, clarity = 0;
    float sharpen = 0, grain = 0; // 0..1
    float vignette = 0; // under 0 darkens the corners
    float strength = 1; // 0..1, of all of it
    Curve curve, curveRgb[3];
    Band bands[kBands];
    Zone zones[kZones];
    bool operator==(const Grade&) const = default;
};

std::string Save(const Grade& g); // one line of ascii; only what isn't at its default
bool Load(std::string_view text, Grade& g); // any version's: unknown names are skipped, numbers held to their range. false: not a grade, g untouched
bool Plain(const Grade& g); // changes nothing
bool NeedsBase(const Grade& g); // highlights, shadows or clarity

enum class Kind { Bgra8, Half, Nv12, HalfCoded }; // bgra with alpha multiplied in; scrgb half floats; video, bt.709 studio range; srgb-coded halves, our own small copies
struct Pic { // what a source is, wherever its pixels lie
    uint32_t w = 0, h = 0;
    Kind kind = Kind::Bgra8;
    float white = 1; // Half: the screen's white in scrgb, 1 being 80 nits
    bool opaque = false; // its alpha bytes mean nothing
    bool crisp = false; // zoomed in, pixels stay square
    uint32_t left = 0, top = 0, wholeW = 0, wholeH = 0; // a tile of a bigger picture: where, and the whole's size. 0: it is the whole. draw tiles at 1:1, each with 2 pixels over on its inner sides
};

struct Table { // what to add to each colour: zeros change nothing, exactly
    int n = 0; // along each side
    float top = 1; // the brightest value it covers
    uint64_t id = 0; // another for every one baked
    std::vector<uint16_t> half; // n*n*n of four half floats, red fastest
};
float TopOf(Kind k); // 1, or far enough past white for an hdr capture's highlights to come back
Table Bake(const Grade& g, int n, float top = 1); // top: TopOf the source. past 1 it also eases what's over white into range, so a Half source always needs a table. any thread

Table Loss(const Table& t, bool shadows); // instead of the picture, what t loses of it: each channel lit where it's past white, or dark where nothing is left in it

struct Base { // the picture's light with its edges kept and its detail gone, as two numbers a pixel of a small copy: the same whatever size is drawn
    uint32_t w = 0, h = 0;
    std::vector<uint16_t> fit; // two half floats a pixel
};
constexpr float kBasePixels = 250000; // the small copy is never bigger
void BaseSize(uint32_t w, uint32_t h, uint32_t& bw, uint32_t& bh);

struct Box {
    float l = 0, t = 0, r = 0, b = 0;
};
struct View { // where the picture goes
    float m[6] = {1, 0, 0, 0, 1, 0}; // a target pixel's place in the whole picture: x = m0 u + m1 v + m2, y = m3 u + m4 v + m5, as clipedit::Place gives it
    Box to; // the part of the target to draw; empty: all of it
    Box frame; // the whole finished picture in target pixels, for the vignette and grain; a strip of a file gives the file's, shifted. empty: `to`
    float zoom = 1; // target pixels to one of the finished file's, so a small preview doesn't look sharper than the file
    bool bars = false; // black round the picture, for a clip; else clear
    uint32_t seed = 0; // the grain's: a clip gives each frame its own
};
View Fit(const Box& from, const Box& to); // this part of the whole picture onto that part of the target, square on

// what the two ways of drawing share
void Fill(fx::Params& p, const Grade* g, const Table* t, const Pic& s, const Pic& copy, const View& v); // copy: s itself, or the smaller copy that is read instead
void FillSmall(fx::Params& p, const Pic& s, uint32_t w, uint32_t h, uint32_t job); // a whole source onto w by h, at most four times smaller
Pic SmallOf(const Pic& s); // the next smaller copy: a quarter each way
int Levels(const Pic& s, const View& v); // how many of those before the four samples cover a pixel
constexpr float kShrinkMost = 4.001f; // four, and a rounding error

struct Pixels : Pic {
    const uint8_t* px = nullptr; // Nv12: the brightness
    size_t pitch = 0;
    const uint8_t* uv = nullptr;
    size_t uvPitch = 0;
};
struct Target { // bgra, alpha multiplied in
    uint8_t* px = nullptr;
    size_t pitch = 0;
    uint32_t w = 0, h = 0;
};
Base MakeBase(const Pixels& s); // of the whole picture only: empty for a tile
bool Paint(const Pixels& s, const Grade* g, const Table* t, const Base* b, const View& v, const Target& out); // any thread, over all cores. g and t null: placed only. b null: made when needed. false: nothing drawn

}
