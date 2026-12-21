// The studio's edit as arithmetic: where a moment of the clip lands in the finished one and back, what's kept, and the
// frame a tall or square picture takes out of the recording.
#include "clipedit.h"

#include <algorithm>
#include <cmath>

namespace clipedit {
namespace {

constexpr double kSame = 1e-6;

bool Near(double a, double b) { return std::fabs(a - b) < kSame; }

template <class F> void EachKept(const Edit& e, F f) { // every kept stretch inside the trim, in order: f(from, to, speed) returns false to stop
    for (const Piece& p : e.pieces) {
        if (p.cut) continue;
        double a = (std::max)(p.from, e.from), b = (std::min)(p.to, e.to);
        if (b - a <= kSame) continue;
        if (!f(a, b, p.speed)) return;
    }
}

}

bool Edit::operator==(const Edit& o) const {
    if (!Near(from, o.from) || !Near(to, o.to) || shape != o.shape || frameX != o.frameX || frameY != o.frameY || clean != o.clean || even != o.even || game != o.game ||
        voice != o.voice || music != o.music || song != o.song || !Near(songAt, o.songAt) || pieces.size() != o.pieces.size() || voices.size() != o.voices.size() ||
        fit != o.fit || moving != o.moving || spots.size() != o.spots.size() || cleanAmt != o.cleanAmt || zoom != o.zoom || angle != o.angle || exact != o.exact)
        return false;
    for (size_t i = 0; i < spots.size(); ++i)
        if (!Near(spots[i].at, o.spots[i].at) || spots[i].x != o.spots[i].x || spots[i].y != o.spots[i].y || spots[i].zoom != o.spots[i].zoom ||
            spots[i].angle != o.spots[i].angle)
            return false;
    for (size_t i = 0; i < pieces.size(); ++i) {
        const Piece &a = pieces[i], &b = o.pieces[i];
        if (!Near(a.from, b.from) || !Near(a.to, b.to) || a.speed != b.speed || a.cut != b.cut) return false;
    }
    for (size_t i = 0; i < voices.size(); ++i)
        if (!Near(voices[i].at, o.voices[i].at) || voices[i].pcm != o.voices[i].pcm) return false;
    return true;
}

void Init(Edit& e, double len) {
    e = Edit{};
    e.to = len;
    e.pieces.push_back({0, len, 1, false});
}

int PieceAt(const Edit& e, double src) {
    for (size_t i = 0; i < e.pieces.size(); ++i)
        if (src < e.pieces[i].to || i + 1 == e.pieces.size()) return (int)i;
    return -1;
}

bool Split(Edit& e, double src) {
    int i = PieceAt(e, src);
    if (i < 0) return false;
    Piece p = e.pieces[(size_t)i];
    if (src - p.from < kMinPiece || p.to - src < kMinPiece) return false;
    Piece right = p;
    p.to = right.from = src;
    e.pieces[(size_t)i] = p;
    e.pieces.insert(e.pieces.begin() + i + 1, right);
    return true;
}

double OutLength(const Edit& e) {
    double out = 0;
    EachKept(e, [&](double a, double b, float s) { return out += (b - a) / s, true; });
    return out;
}

double ToOut(const Edit& e, double src) {
    double out = 0;
    EachKept(e, [&](double a, double b, float s) {
        if (src <= a) return false;
        out += ((std::min)(src, b) - a) / s;
        return src > b;
    });
    return out;
}

double ToSrc(const Edit& e, double out, float* speed) {
    double acc = 0, src = e.to;
    float sp = 1;
    bool found = false;
    EachKept(e, [&](double a, double b, float s) {
        double d = (b - a) / s;
        sp = s;
        if (out <= acc + d) {
            src = a + (std::max)(out - acc, 0.0) * s, found = true;
            return false;
        }
        acc += d;
        return true;
    });
    if (speed) *speed = found ? sp : 1;
    return src;
}

bool Kept(const Edit& e, double src) {
    if (src < e.from - kSame || src >= e.to) return false;
    int i = PieceAt(e, src);
    return i >= 0 && !e.pieces[(size_t)i].cut;
}

double NextKept(const Edit& e, double src) {
    src = (std::max)(src, e.from);
    for (int guard = 0; guard <= (int)e.pieces.size() && src < e.to; ++guard) {
        int i = PieceAt(e, src);
        if (i < 0 || !e.pieces[(size_t)i].cut) return src;
        src = e.pieces[(size_t)i].to;
    }
    return e.to;
}

float Aspect(int shape, float srcAspect) { return shape == kTall ? 9.0f / 16 : shape == kSquare ? 1.0f : srcAspect; }

void OutSize(int shape, int w, int h, int& ow, int& oh) {
    float src = (float)w / (std::max)(h, 1), a = Aspect(shape, src);
    if (a < src) oh = h, ow = (int)std::lround(h * a);
    else ow = w, oh = (int)std::lround(w / a);
    if (shape != kWide && kPostSide) { // the size it's posted at: shown as it is, not stretched by the site
        ow = (int)(std::min)((double)kPostSide, (std::min)(ow, oh) * kPostGrow) & ~1;
        oh = (int)std::lround(ow / a);
    }
    ow &= ~1, oh &= ~1; // the encoder takes even sizes
}

Pose PoseAt(const Edit& e, double src) {
    Pose p{e.frameX, e.frameY, e.zoom, e.angle};
    if (!e.moving || e.spots.empty()) return p;
    const std::vector<Spot>& s = e.spots;
    auto of = [](const Spot& a) { return Pose{a.x, a.y, a.zoom, a.angle}; };
    if (src <= s.front().at) return of(s.front());
    if (src >= s.back().at) return of(s.back());
    for (size_t i = 0; i + 1 < s.size(); ++i) {
        if (src > s[i + 1].at) continue;
        const Spot &a = s[i], &b = s[i + 1];
        double span = b.at - a.at;
        float k = span > kSame ? (float)((src - a.at) / span) : 1.0f;
        constexpr double kDense = 0.5; // spots this close are a path, a tracker's: followed evenly, not eased to a stop at each
        if (span > kDense) k = k * k * (3 - 2 * k); // eased: it sets off and arrives gently, as a camera operator would
        float turn = std::remainder(b.angle - a.angle, 360.0f); // the short way round: 170 to -170 is 20 degrees, not 340
        p.x = a.x + (b.x - a.x) * k, p.y = a.y + (b.y - a.y) * k;
        p.zoom = a.zoom * std::pow(b.zoom / a.zoom, k); // in even steps of size, as a zoom lens moves: never a lurch at the small end
        p.angle = std::remainder(a.angle + turn * k, 360.0f);
        return p;
    }
    return p;
}

void FrameAt(const Edit& e, double src, float& x, float& y) {
    Pose p = PoseAt(e, src);
    x = p.x, y = p.y;
}

int SpotNear(const Edit& e, double src) {
    constexpr double kNear = 0.15; // seconds: a drag this close to a spot moves it, not a new one
    for (size_t i = 0; i < e.spots.size(); ++i)
        if (std::fabs(e.spots[i].at - src) < kNear) return (int)i;
    return -1;
}

void SetSpot(Edit& e, double src, const Pose& p) {
    float zoom = (std::clamp)(p.zoom, kMinZoom, kMaxZoom);
    int i = SpotNear(e, src);
    if (i >= 0) {
        Spot& s = e.spots[(size_t)i];
        s.x = p.x, s.y = p.y, s.zoom = zoom, s.angle = p.angle;
        return;
    }
    auto at = std::lower_bound(e.spots.begin(), e.spots.end(), src, [](const Spot& s, double t) { return s.at < t; });
    e.spots.insert(at, Spot{src, p.x, p.y, zoom, p.angle});
}

void SetPose(Edit& e, double src, const Pose& p) {
    if (e.moving) return SetSpot(e, src, p);
    e.frameX = p.x, e.frameY = p.y, e.zoom = (std::clamp)(p.zoom, kMinZoom, kMaxZoom), e.angle = p.angle;
}

bool Cropping(const Edit& e) { return e.shape != kWide && !e.fit; }
bool Boxed(const Edit& e) { return e.shape != kWide && e.fit; }

void Place(const Edit& e, double src, int w, int h, int ow, int oh, float m[6]) {
    constexpr float kDeg = 3.14159265f / 180;
    float base = e.fit ? (std::min)((float)ow / w, (float)oh / h) : (std::max)((float)ow / w, (float)oh / h); // filled: no edge shows; fitted: all of it shows
    Pose p = PoseAt(e, src); // the point of the picture at the frame's middle, and its size and turn, at this moment
    float s = base * (std::clamp)(p.zoom, kMinZoom, kMaxZoom);
    float px = p.x * w, py = p.y * h;
    if (!e.fit && p.angle == 0 && p.zoom >= 1) { // filled and square on: the picture's edge never comes into the frame
        float hx = ow / 2.0f / s, hy = oh / 2.0f / s;
        px = hx * 2 <= w ? (std::clamp)(px, hx, w - hx) : w / 2.0f;
        py = hy * 2 <= h ? (std::clamp)(py, hy, h - hy) : h / 2.0f;
    }
    float c = std::cos(p.angle * kDeg) / s, sn = std::sin(p.angle * kDeg) / s;
    m[0] = c, m[1] = sn, m[3] = -sn, m[4] = c; // the frame turned back by the angle, and shrunk back by the scale
    m[2] = px - (c * ow / 2 + sn * oh / 2);
    m[5] = py - (-sn * ow / 2 + c * oh / 2);
}

bool Transformed(const Edit& e) {
    if (e.shape != kWide || e.zoom != 1 || e.angle != 0) return true;
    return e.moving && std::any_of(e.spots.begin(), e.spots.end(), [](const Spot& s) { return s.zoom != 1 || s.angle != 0; }); // a wide clip that zooms or turns somewhere is made again too
}

bool SoundWork(const Edit& e) { return e.clean || e.even || e.game != 1 || !e.song.empty() || !e.voices.empty(); }

bool Retimed(const Edit& e) {
    bool more = false;
    EachKept(e, [&](double, double, float s) { return !(more = s != 1); });
    for (const Piece& p : e.pieces)
        if (p.cut && p.to > e.from && p.from < e.to) more = true;
    return more;
}

bool Reworked(const Edit& e) { return Transformed(e) || Retimed(e) || SoundWork(e) || (e.exact && e.from > kSame); } // an exact start is made again from that picture: a copy starts on a keyframe

bool Trimmed(const Edit& e, double len) { return e.from > 0.05 || e.to < len - 0.05; }

}
