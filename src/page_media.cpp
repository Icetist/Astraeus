#include <algorithm>
#include <cmath>
#include <vector>

#include "anim.h"
#include "glyphs.h"
#include "lyricview.h"
#include "pages.h"
#include "rim.h"

namespace {

constexpr float kPi = 3.14159265f;
float preview = -1; // seek preview while dragging, -1 = none

void Wave(PageCtx& p, const D2D1_RECT_F& r, float fraction, bool playing, bool canSeek, bool known) {
    Ui& ui = p.ui;
    Canvas& c = ui.C();
    const Theme& t = p.media;
    uint32_t id = Ui::Id("md.seek");
    float v = !known ? 1.0f : preview >= 0 ? preview : fraction; // unknown length: whole line waves, no playhead
    bool moved = canSeek && known && ui.Slider(id, r, v, false);
    if (moved) preview = v; // preview seek while dragging; no length, no place to seek to
    if ((ui.IsActive(id) && ui.In().released) || (moved && !ui.IsActive(id))) { // commit seek on release only; the keyboard's step at once
        p.m.media.Seek(v);
        preview = -1;
    }
    if (!ui.IsActive(id)) preview = -1;

    float amp = ui.Smooth(id + 1, playing && !ui.IsActive(id) ? 3.2f : 0, 5); // wave flattens when paused or dragging
    float cy = (r.top + r.bottom) / 2;
    float x = w::ThumbAt(r.left, r.right, 2, anim::Clamp01(v)); // the 4 wide playhead's edge meets the ends
    const float gap = 7; // gap around the head
    float a0 = r.left + 2, a1 = known ? x - gap : r.right - 2; // played part, left of head
    WaveLine(c, a0, a1, cy, amp, ui.Now(), t.accent, 4, 28);
    if (amp >= 0.05f && a1 > a0) ui.KeepAlive(); // keep repainting while wave moves
    if (!known) return;
    if (x + gap < r.right - 2) c.Line({x + gap, cy}, {r.right - 2, cy}, t.accent.Alpha(0.3f), 4); // unplayed part stays flat, a faint wash of the album colour
    float grow = ui.Smooth(id + 2, ui.IsActive(id) || Inside(r, ui.In().mouse) ? 1.0f : 0, 16); // head grows on hover/drag
    c.Fill({x - 2, cy - 11 - 3 * grow, x + 2, cy + 11 + 3 * grow}, 2, t.accentHi); // vertical bar playhead
}

constexpr int kBlobs = 5; // a few big soft blobs across the media card
constexpr float kHushEdge = 0.06f; // a waveform's quiet stretch fades in over this share of its width
Swell vizSwell;
Waveform vizWave;
EdgeGlow mediaRim; // the edge glow round the card: its own flow, and a falloff baked on the panel's device
constexpr float kCardR = 24; // the card's corners, which the light keeps inside
constexpr float kRimSize = 0.12f; // the light reaches this share of the card's short side inward at rest
constexpr float kLightCard = 0.5f; // a card this bright is a light one: the light paints rather than adds

void DrawViz(PageCtx& p, const D2D1_RECT_F& r) { // soft light swelling up from the bottom of the card: bass on the left, treble on the right
    if (!p.m.vizOn || !p.m.hasTrack) return;
    Ui& ui = p.ui;
    if (p.m.mediaWave == rim::kMediaRim) { // or light round the card's edge, as fullscreen can wear round the screen
        bool playing = p.m.track.playing, shaped = StepWave(vizWave, p.m, ui.Dt(), playing);
        float pl = 0, pr = 0;
        if (playing) p.m.Levels(pl, pr);
        bool lit = mediaRim.Step(vizWave, shaped, (std::sqrt(pl) + std::sqrt(pr)) / 2, playing, p.m.VizGain(), ui.Dt(), p.m.reduceMotion != 0);
        if (lit || playing) ui.KeepAlive(); // frames go on while it plays, or nothing asks for the music again
        ComPtr<ID2D1DeviceContext> dc;
        if (!lit || FAILED(ui.C().Target()->QueryInterface(IID_PPV_ARGS(&dc)))) return;
        bool light = theme::Luma(p.media.card) >= kLightCard;
        Color cols[rim::kHues];
        rim::Colors(p.mediaSeed ? *p.mediaSeed : theme::FromCol(p.media.accent), light, cols);
        mediaRim.Draw(dc.Get(), vizWave, r, kCardR, (std::min)(Width(r), Height(r)) * kRimSize, cols, light, p.m.RimGlow(), ui.Dt());
        return;
    }
    if (p.m.mediaWave == rim::kMediaBars) { // or bars the whole width of the card, behind the art and the words
        bool alive = StepWave(vizWave, p.m, ui.Dt(), p.m.track.playing);
        if (alive || (p.m.hasTrack && p.m.track.playing)) ui.KeepAlive(); // a quiet moment drops every bar: frames go on while it plays, or nothing asks for the music again and its capture is let go
        if (!alive) return;
        D2D1_ROUNDED_RECT card = D2D1::RoundedRect(r, 24, 24);
        DrawWave(ui.C(), vizWave, Inset(r, 18, Height(r) * 0.12f), p.media, 0.55f, &card);
        return;
    }
    if (!StepSwell(vizSwell, p.m, ui.Dt(), p.m.track.playing, kBlobs)) return; // nothing glowing: no work
    ui.KeepAlive(); // animate until fully faded
    D2D1_ROUNDED_RECT card = D2D1::RoundedRect(r, 24, 24); // the light stays inside the card's rounded corners
    DrawSwell(ui.C(), vizSwell, kBlobs, r, p.media, ui.Now(), &card);
}

constexpr float kCardVeil = 0.22f; // over the album art backdrop: only a faint card, the cover shows through

void Backing(PageCtx& p, const D2D1_RECT_F& r, float radius) { // the card under everything: its fill, the blurred cover, the glow, the rim
    Canvas& c = p.ui.C();
    const Theme& t = p.media;
    float k = p.backdrop, solid = 1 - k; // the panel's backdrop takes over as it fades in
    if (solid > 0.001f) c.Fill(r, radius, t.card.Alpha(solid));
    if (k > 0.001f) c.Fill(r, radius, t.veil.Alpha(kCardVeil * k));
    if (p.coverBlur && solid > 0.001f) {
        c.Image(p.coverBlur, r, radius, 0.7f * p.artFade * solid);
        c.FillH(r, radius, t.veil.Alpha(0.30f * solid), t.veil.Alpha(0.72f * solid)); // wash for legibility
    }
    bool soft = k > 0.001f;
    if (soft) c.Target()->PushLayer(D2D1::LayerParameters(r, nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix(), // bounded to the card: the glow never leaves it, and the layer costs only its pixels
                                                         1 - (1 - p.m.vizAlpha / 100.0f) * k), nullptr);
    DrawViz(p, r); // under border + art, over backdrop
    if (soft) c.Target()->PopLayer();
    c.StrokeV(r, radius, t.hairTop, t.hairBot, 1);
}

}

void WaveLine(Canvas& c, float a0, float a1, float cy, float amp, double now, Color col, float width, float wavelen) {
    if (a1 <= a0) return;
    if (amp < 0.05f) { // flat: plain line, skip geometry
        c.Line({a0, cy}, {a1, cy}, col, width);
        return;
    }
    const float taper = 16; // edge taper px
    float phase = (float)std::fmod(now * 2 * kPi * 0.75, 2 * kPi); // 0.75 hz scroll, wrapped
    ComPtr<ID2D1PathGeometry> path;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(gfx::D2D()->CreatePathGeometry(&path)) || FAILED(path->Open(&sink))) return;
    auto yAt = [&](float px) {
        float k = (std::min)(1.0f, (std::min)((px - a0) / taper, (a1 - px) / taper)); // ramp amp to 0 at both ends
        return cy + amp * (std::max)(0.0f, k) * std::sin(2 * kPi * px / wavelen - phase);
    };
    sink->BeginFigure({a0, yAt(a0)}, D2D1_FIGURE_BEGIN_HOLLOW);
    for (float px = a0 + 2; px < a1; px += 2) sink->AddLine({px, yAt(px)}); // 2px polyline steps
    sink->AddLine({a1, yAt(a1)});
    sink->EndFigure(D2D1_FIGURE_END_OPEN);
    sink->Close();
    c.StrokeGeo(path.Get(), col, width); // shared round-cap style + brush, no per-frame com objects
}

bool StepSwell(Swell& s, Model& m, float dt, bool playing, int blobs) {
    float raw[sys::Spectrum::kBands] = {};
    if (playing) m.Bands(raw); // paused: the light sinks away and the analyser stops by itself
    const int first = 2, span = 52; // ~40 Hz to ~10 kHz, where music actually lives
    float sum = 0;
    bool alive = false;
    for (int i = 0; i < blobs; ++i) {
        int b0 = first + i * span / blobs, b1 = (std::max)(b0 + 1, first + (i + 1) * span / blobs);
        float want = 0;
        for (int b = b0; b < b1; ++b) want += raw[b];
        want /= (b1 - b0); // average: blobs swell, they don't spike
        float& g = s.gain[i];
        g = (std::max)(want, g - dt * 0.12f); // its recent loudest, slowly forgotten: every blob uses its whole range at any volume
        want = anim::Clamp01((want / (std::max)(g, 0.18f) * m.VizGain() - 0.30f) / 0.70f); // relative to that, times the sensitivity: quiet sinks, every hit stands up
        float& v = s.level[i];
        v += (want - v) * (std::min)(1.0f, dt * (want > v ? 16.0f : 3.2f)); // swells fast, sinks soon after
        sum += v;
        alive = alive || v > 0.005f;
    }
    s.heat += (sum / blobs - s.heat) * (std::min)(1.0f, dt * 2.0f);
    return alive || s.heat > 0.003f;
}

bool StepWave(Waveform& w, Model& m, float dt, bool playing) {
    float raw[sys::Spectrum::kBands] = {};
    if (playing) m.Bands(raw);
    constexpr float kFirst = 2, kSpan = 52; // ~40 Hz to ~10 kHz, as the glow uses
    constexpr float kPeakFall = 0.12f, kFloorRise = 0.06f; // per second: the loudest forgets, the quietest creeps up, both slowly
    constexpr float kRange = 0.22f; // the narrowest span a bar stretches over: steady noise stays low, it isn't blown up to full height
    constexpr float kCut = 0.12f; // the bottom of that span reads as rest
    bool alive = false;
    for (int i = 0; i < Waveform::kBars; ++i) {
        float at = kFirst + kSpan * std::pow(i / (float)(Waveform::kBars - 1), 1.25f); // a little more room for the low end, where the beat is
        int b = (int)at;
        float f = at - b, want = raw[b] * (1 - f) + raw[(std::min)(b + 1, sys::Spectrum::kBands - 1)] * f;
        float& g = w.gain[i];
        float& lo = w.floor[i];
        if (!w.primed) lo = want;
        g = (std::max)(want, g - dt * kPeakFall);
        lo = (std::min)(want, lo + dt * kFloorRise);
        float span = (std::max)(g - lo, kRange); // the bands are decibels: a bar's level sits on its own baseline, so it's read between its quietest and loudest, not against zero
        want = anim::Clamp01(((want - lo) / span * m.VizGain() - kCut) / (1 - kCut));
        float& v = w.level[i];
        v += (want - v) * (std::min)(1.0f, dt * (want > v ? 22.0f : 6.0f)); // up fast, down soon after
        alive = alive || v > 0.005f;
    }
    w.primed = playing;
    return alive;
}

void DrawWave(Canvas& c, const Waveform& w, const D2D1_RECT_F& r, const Theme& t, float alpha, const D2D1_ROUNDED_RECT* in, Hush hush) {
    float slot = Width(r) / Waveform::kBars, bw = (std::max)(2.0f, slot * 0.52f), cy = (r.top + r.bottom) / 2, half = Height(r) / 2;
    float soft = (std::max)(1.0f, Width(r) * kHushEdge); // the quiet stretch fades in over this, no hard step in the bars
    if (in) c.Glow({(r.left + r.right) / 2, cy}, Width(r) * 0.55f, half * 1.4f, t.accent.Alpha(0.10f * alpha), in); // a breath of light behind the bars
    for (int i = 0; i < Waveform::kBars; ++i) {
        float v = w.level[i];
        float edge = std::sin(kPi * (i + 0.5f) / Waveform::kBars); // the ends taper, like a wave rolling in and out
        float hh = (std::max)(bw / 2, half * v * (0.35f + 0.65f * edge));
        float x = r.left + slot * (i + 0.5f);
        float inside = hush.by > 0 ? anim::Clamp01((std::min)(x - hush.left, hush.right - x) / soft + 0.5f) : 0;
        float a = alpha * (0.35f + 0.65f * v) * (1 - hush.by * inside);
        c.Fill({x - bw / 2, cy - hh, x + bw / 2, cy + hh}, bw / 2, t.accent.Mix(t.accentHi, v).Alpha(a));
    }
}

void DrawSwell(Canvas& c, const Swell& s, int blobs, const D2D1_RECT_F& r, const Theme& t, double now, const D2D1_ROUNDED_RECT* in) {
    float w = Width(r), h = Height(r), slot = w / blobs, tm = (float)now; // two glow colors, alpha varies: the brush cache stays tiny
    if (s.heat > 0.003f) c.Glow({(r.left + r.right) / 2, r.bottom}, w * 0.70f, h * (0.25f + 0.45f * s.heat), t.accent.Alpha(0.12f + 0.33f * s.heat), in); // warm wash along the floor
    for (int i = 0; i < blobs; ++i) {
        float v = s.level[i];
        if (v < 0.01f) continue;
        float drift = std::sin(tm * 0.22f + i * 2.3f) * slot * 0.35f; // each blob wanders slowly along the floor
        float x = r.left + slot * (i + 0.5f) + drift, base = r.bottom + h * 0.06f; // sits just below the edge, so only its top shows
        float rise = h * (0.35f + 1.05f * v);
        c.Glow({x, base}, slot * 1.6f * (0.85f + 0.35f * v), rise, t.accent.Alpha(0.13f + 0.52f * v), in); // big and soft, melting into its neighbours
        c.Glow({x, base}, slot * 0.85f, rise * 0.70f, t.accentHi.Alpha(0.36f * v), in); // a brighter heart
    }
}

void VizGlow(PageCtx& p, const D2D1_RECT_F& r, float scale, const Theme& t) {
    if (!p.m.vizOn || !p.m.hasTrack) return;
    Ui& ui = p.ui;
    bool playing = p.m.track.playing;
    float left = 0, right = 0;
    if (playing) p.m.Levels(left, right);
    float l = ui.Env(Ui::Id("viz.l"), std::sqrt(left));
    float rr = ui.Env(Ui::Id("viz.r"), std::sqrt(right)); // same env ids as DrawViz, shared smoothing
    if (playing || l > 0.01f || rr > 0.01f) ui.KeepAlive();
    if (l < 0.005f && rr < 0.005f) return;

    Canvas& c = ui.C();
    float w = Width(r), h = Height(r);
    D2D1_ROUNDED_RECT card = D2D1::RoundedRect(r, 22, 22); // inside the card's rounded corners, not its square bounds
    c.Glow({r.left + w * 0.22f, r.bottom - h * 0.05f}, w * (0.30f + 0.28f * l) * scale, h * (0.55f + 0.55f * l) * scale, // fixed corners: bottom-left / top-right
           t.accent.Alpha(0.08f + 0.42f * l), &card);
    c.Glow({r.right - w * 0.18f, r.top + h * 0.10f}, w * (0.26f + 0.24f * rr) * scale, h * (0.50f + 0.50f * rr) * scale,
           t.accentHi.Alpha(0.05f + 0.32f * rr), &card);
}

// what else is playing: a small list over the page, from a right click on the cover. the page itself stays as it is
constexpr float kMenuW = 310, kMenuHead = 30, kMenuRow = 50, kMenuNote = 30, kMenuBack = 34, kMenuPad = 6, kMenuInset = 8, kMenuThumb = 36;
bool menuOpen = false;
D2D1_POINT_2F menuAt{};
int menuNth = 0; // each opening fades in afresh
int menuVisit = 0; // the page visit it belongs to

void SourceMenu(PageCtx& p) {
    Ui& ui = p.ui;
    Canvas& c = ui.C();
    const Theme& t = p.media;
    Model& m = p.m;
    const Input& in = ui.In();
    std::vector<const sys::MediaSource*> rows; // the one showing, then what's sounding, then the paused
    for (const auto& s : m.mediaSources) rows.push_back(&s);
    std::stable_sort(rows.begin(), rows.end(), [](const sys::MediaSource* a, const sys::MediaSource* b) { return a->followed != b->followed ? a->followed : a->playing > b->playing; });
    int fit = (std::max)(1, (int)((Height(p.area) - 2 * kMenuInset - kMenuHead - 2 * kMenuPad - kMenuBack) / kMenuRow));
    if ((int)rows.size() > fit) rows.resize((size_t)fit);
    bool pinned = !m.mediaPin.empty(), alone = rows.size() < 2;
    float h = kMenuHead + rows.size() * kMenuRow + (alone ? kMenuNote : 0) + (pinned && !alone ? kMenuBack : 0) + kMenuPad;
    float wide = (std::min)(kMenuW, Width(p.area) - 2 * kMenuInset);
    float x = (std::clamp)(menuAt.x, p.area.left + kMenuInset, (std::max)(p.area.left + kMenuInset, p.area.right - wide - kMenuInset));
    float y = (std::clamp)(menuAt.y, p.area.top + kMenuInset, (std::max)(p.area.top + kMenuInset, p.area.bottom - h - kMenuInset));
    D2D1_RECT_F box = Rect(x, y, wide, h);
    if (in.rclick || (in.pressed && !Inside(box, in.mouse))) { // anywhere else: it goes, and that click does nothing more
        menuOpen = false;
        return;
    }
    float a = ui.SmoothFrom(Ui::Id("md.menu", menuNth), 1, 0, w::kPopFade);
    c.Target()->PushLayer(D2D1::LayerParameters(D2D1_RECT_F{box.left - 2, box.top - 2, box.right + 2, box.bottom + 5}, nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix(), a), nullptr); // room for the drop below
    w::Pop(c, t, box, w::kPopRadius, 1);
    c.TextSp(L"PLAYING NOW", Rect(box.left + 14, box.top + 10, Width(box) - 28, 14), Weight::Medium, 10, t.textLow, 1.4f);
    float ry = box.top + kMenuHead;
    const sys::MediaSource* pick = nullptr;
    for (size_t i = 0; i < rows.size(); ++i, ry += kMenuRow) {
        const sys::MediaSource& s = *rows[i];
        D2D1_RECT_F row = Rect(box.left + kMenuPad, ry, Width(box) - 2 * kMenuPad, kMenuRow - 2);
        Ui::Hit hit = ui.Button(Ui::Id("md.src", (int)i), row);
        std::wstring title = s.title.empty() ? s.app : s.title, state = s.playing ? L"Playing" : L"Paused";
        ui.Name(title + L", " + s.app + L", " + state);
        float hv = w::RowHover(ui, Ui::Id("md.src.hv", (int)i), hit.hover);
        if (s.followed) c.Fill(row, w::kRowRadius, t.accent.Alpha(0.14f + 0.08f * hv));
        else if (hv > 0.01f) c.Fill(row, w::kRowRadius, t.text.Alpha(0.07f * hv));
        D2D1_POINT_2F thumb = {row.left + 7 + kMenuThumb / 2, (row.top + row.bottom) / 2};
        c.Fill(Rect(thumb.x - kMenuThumb / 2, thumb.y - kMenuThumb / 2, kMenuThumb, kMenuThumb), 9, t.track.Alpha(1));
        c.Icon(glyph::Music, thumb, 19, s.playing ? t.accentHi : t.textDim);
        float tx = row.left + 7 + kMenuThumb + 10, tw = row.right - tx - (s.followed ? 30 : 8);
        c.Text(title, Rect(tx, row.top + 6, tw, 19), Weight::Medium, 13, t.text);
        std::wstring sub = (s.artist.empty() ? s.app : s.artist + L"  ·  " + s.app) + L"  ·  " + state;
        c.Text(sub, Rect(tx, row.top + 25, tw, 16), Weight::Light, 11, t.textDim);
        if (s.followed) c.Icon(glyph::Check, {row.right - 16, thumb.y}, 16, t.accentHi);
        if (hit.clicked) pick = &s;
    }
    if (alone) c.Text(L"Nothing else is playing", Rect(box.left, ry, Width(box), kMenuNote), Weight::Light, 11.5f, t.textLow, Align::Center);
    else if (pinned) {
        D2D1_RECT_F back = Rect(box.left + kMenuPad, ry, Width(box) - 2 * kMenuPad, kMenuBack - 2);
        Ui::Hit hit = ui.Button(Ui::Id("md.src.auto"), back);
        float hv = w::RowHover(ui, Ui::Id("md.src.auto.hv"), hit.hover);
        if (hv > 0.01f) c.Fill(back, w::kRowRadius, t.text.Alpha(0.07f * hv));
        c.Text(L"Go back to following what's playing", back, Weight::Regular, 12, t.textDim, Align::Center);
        if (hit.clicked) m.media.Follow(L""), menuOpen = false;
    }
    c.Target()->PopLayer();
    if (pick) {
        if (!pick->followed) m.media.Follow(pick->id); // the page and its lyrics move over to it
        menuOpen = false;
    }
}

D2D1_RECT_F ArtHover(PageCtx& p, const D2D1_RECT_F& art) { // hover: the cover lifts and a tip offers fullscreen, a click goes there; a right click lists what else is playing
    p.spotCover = art;
    if (!p.m.hasTrack) return art;
    uint32_t id = Ui::Id("md.art");
    Ui::Hit h = p.ui.Button(id, art);
    if (h.clicked) p.wantStage = true;
    if (p.ui.RClick(art)) {
        menuOpen = true;
        menuAt = p.ui.In().mouse;
        ++menuNth;
        p.m.media.RefreshSources();
    }
    float lift = p.ui.Smooth(id + 1, h.hover ? 1.0f : 0, 14);
    if (lift > 0.01f) {
        p.hint = L"Fullscreen?";
        p.hintRect = art;
        p.hintFade = lift;
    }
    float g = Width(art) * 0.025f * lift; // very slightly bigger
    return Inset(art, -g, -g);
}

void OnDot(PageCtx& p, const char* id, D2D1_POINT_2F btn, bool on) { // a small dot under shuffle or repeat while it's on, not just a color change
    float k = p.ui.Smooth(Ui::Id(id, 7), on ? 1.0f : 0, 14);
    if (k > 0.01f) p.ui.C().Dot({btn.x, btn.y + 17}, 2.2f * k, theme::Lift(p.media).accent.Alpha(k)); // same lifted color as the button above it
}

void Controls(PageCtx& p, float cx, float cy, float k) { // shuffle, previous, play, next, repeat; k scales the row
    Ui& ui = p.ui;
    const sys::Track& tr = p.m.track;
    bool has = p.m.hasTrack;
    const Theme ct = theme::Lift(p.media); // the play button leans toward the ink, so it stands clear of the glow behind it
    float s1 = 132 * k, s2 = 72 * k;
    if (w::IconBtn(ui, ct, Ui::Id("md.shuffle"), {cx - s1, cy}, 40 * k, glyph::Shuffle, 22 * k, has && tr.canShuf, has && tr.shuffle)) p.m.media.ToggleShuffle();
    if (w::IconBtn(ui, ct, Ui::Id("md.prev"), {cx - s2, cy}, 46 * k, glyph::Prev, 30 * k, has && tr.canPrev)) p.m.media.Previous();
    if (w::PlayBtn(ui, ct, Ui::Id("md.play"), {cx, cy}, 60 * k, has && tr.playing, has)) p.m.media.TogglePlay();
    if (w::IconBtn(ui, ct, Ui::Id("md.next"), {cx + s2, cy}, 46 * k, glyph::Next, 30 * k, has && tr.canNext)) p.m.media.Next();
    if (w::IconBtn(ui, ct, Ui::Id("md.repeat"), {cx + s1, cy}, 40 * k, has && tr.repeat == 1 ? glyph::RepeatOne : glyph::Repeat, 22 * k, has && tr.canRep,
                   has && tr.repeat != 0))
        p.m.media.CycleRepeat();
    OnDot(p, "md.shuffle", {cx - s1, cy}, has && tr.shuffle);
    OnDot(p, "md.repeat", {cx + s1, cy}, has && tr.repeat != 0);
}

constexpr float kLyrSplit = 0.5f, kLyrSplitMin = 380; // beside the words the player goes compact and takes this share of the card
constexpr float kLyrGap = 18, kLyrInset = 22, kLyrMinW = 220, kLyrMinH = 110; // the words' column, and the least it's worth showing in

bool LyricsOn(PageCtx& p, const D2D1_RECT_F& r) { // switched on, room for them, and a song from a music app: the column is meant to go in r
    const sys::Track& tr = p.m.track;
    if (!p.lyrics || !p.m.mediaLyrics || !p.m.hasTrack || !tr.music || Width(r) < kLyrMinW || Height(r) < kLyrMinH) return false;
    p.lyricsAt = r;
    return p.lyrics->Has() || p.lyricsWaiting; // a song without synced lines keeps the plain player
}

void Lyrics(PageCtx& p, const D2D1_RECT_F& r, const D2D1_RECT_F& card) { // the fullscreen player's words, in the card
    const sys::Track& tr = p.m.track;
    Canvas& c = p.ui.C();
    float a = p.ui.SmoothFrom(Ui::Id("md.lyr.in", (int)(tr.coverId & 0x7fffffff)), 1, 0, 8); // each song's words fade in
    c.Target()->PushAxisAlignedClip(card, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE); // the lines far from the sung one stay inside the card
    if (p.lyrics->Has()) {
        double at = tr.Elapsed() / 1e7 - p.lyricsShift;
        double jump = p.lyrics->Draw(p.dc, c, p.ui, r, at, a, p.media, tr.playing);
        if (jump >= 0 && tr.canSeek && tr.duration > 0) p.m.media.Seek(jump * 1e7 / tr.duration); // a line clicked: the song goes there
        if (tr.playing || p.lyrics->Busy()) p.ui.Wake(); // the sung words light up as they go
    } else {
        p.lyrics->Waiting(c, r, a, p.media, p.ui.Now());
        p.ui.Wake();
    }
    c.Target()->PopAxisAlignedClip();
}

void MediaCompact(PageCtx& p, const D2D1_RECT_F& r) { // a smaller cover beside the song, the wave and the controls across r
    Canvas& c = p.ui.C();
    const Theme& t = p.media;
    const sys::Track& tr = p.m.track;
    bool has = p.m.hasTrack;
    constexpr float kArt = 104, kPad = 26;
    D2D1_RECT_F place = Rect(r.left + kPad, r.top + kPad, kArt, kArt), art = ArtHover(p, place); // the rest lays out from where it sits, not from its hover lift
    FlipArt(p, art, 16, 40);
    art = place;
    float x = r.left + kPad + kArt + 22, wdt = r.right - kPad - x, y0 = r.top + kPad + 6;
    c.TextSp(fmt::Upper(has ? tr.app : L"Idle"), Rect(x, y0, wdt, 16), Weight::Medium, 10.5f, t.accent, 1.6f);
    c.Text(has && !tr.title.empty() ? tr.title : L"Nothing playing", Rect(x, y0 + 22, wdt, 36), Weight::Medium, 25, t.text);
    std::wstring sub = !has ? L"Start music or a video in any app" : tr.album.empty() || tr.album == tr.artist ? tr.artist : tr.artist + L"  ·  " + tr.album;
    c.Text(sub, Rect(x, y0 + 60, wdt, 22), Weight::Light, 15, t.textDim);
    D2D1_RECT_F seek = Rect(r.left + kPad, art.bottom + 20, Width(r) - 2 * kPad, 28);
    bool known = !has || tr.duration > 0;
    Wave(p, seek, has ? (float)tr.Progress() : 0, has && tr.playing, has && tr.canSeek, known);
    double elapsed = has ? tr.Elapsed() / 1e7 : 0, total = has ? tr.duration / 1e7 : 0;
    if (preview >= 0) elapsed = total * preview;
    if (known) {
        c.Text(fmt::Clock(elapsed), Rect(seek.left, seek.bottom, 80, 18), Weight::Regular, 11.5f, t.textDim);
        c.Text(total > 0 ? fmt::Clock(total) : L"--:--", Rect(seek.right - 80, seek.bottom, 80, 18), Weight::Regular, 11.5f, t.textDim, Align::Right);
    }
    Controls(p, (r.left + r.right) / 2, (std::min)(seek.bottom + 44, r.bottom - 34), 0.9f);
}

void MediaTall(PageCtx& p) { // sidebar: big centered art, everything else stacked under it
    Ui& ui = p.ui;
    Canvas& c = ui.C();
    const Theme& t = p.media;
    const D2D1_RECT_F& r = p.area;
    const sys::Track& tr = p.m.track;
    bool has = p.m.hasTrack;
    const float radius = 24;
    Backing(p, r, radius);
    float side = (std::min)(Width(r) - 64, Height(r) * 0.46f);
    D2D1_RECT_F place = Rect((r.left + r.right - side) / 2, r.top + 32, side, side), art = ArtHover(p, place);
    c.Glow({(art.left + art.right) / 2, (art.top + art.bottom) / 2 + Height(art) * 0.06f}, Width(art) * 0.62f, Height(art) * 0.62f, Color{0, 0, 0, 0.30f}); // a soft shadow under the art, no ring
    FlipArt(p, art, 18, 64);
    art = place; // the text below stays put while the cover lifts
    float x = r.left + 28, wdt = Width(r) - 56, y = art.bottom + 26;
    c.TextSp(fmt::Upper(has ? tr.app : L"Idle"), Rect(x, y, wdt, 16), Weight::Medium, 10.5f, t.accent, 1.6f, Align::Center);
    c.Text(has && !tr.title.empty() ? tr.title : L"Nothing playing", Rect(x, y + 22, wdt, 36), Weight::Medium, 25, t.text, Align::Center);
    std::wstring sub = !has ? L"Start music or a video in any app" : tr.album.empty() || tr.album == tr.artist ? tr.artist : tr.artist + L"  ·  " + tr.album;
    c.Text(sub, Rect(x, y + 60, wdt, 22), Weight::Light, 16, t.textDim, Align::Center);
    D2D1_RECT_F seek = Rect(x, y + 98, wdt, 28);
    bool known = !has || tr.duration > 0;
    Wave(p, seek, has ? (float)tr.Progress() : 0, has && tr.playing, has && tr.canSeek, known);
    double elapsed = has ? tr.Elapsed() / 1e7 : 0, total = has ? tr.duration / 1e7 : 0;
    if (preview >= 0) elapsed = total * preview;
    if (known) {
        c.Text(fmt::Clock(elapsed), Rect(x, seek.bottom, 80, 18), Weight::Regular, 11.5f, t.textDim);
        c.Text(total > 0 ? fmt::Clock(total) : L"--:--", Rect(seek.right - 80, seek.bottom, 80, 18), Weight::Regular, 11.5f, t.textDim, Align::Right);
    }
    float cy = (std::min)(seek.bottom + 50, r.bottom - 50), cx = (r.left + r.right) / 2; // controls right under the wave
    const Theme ct = theme::Lift(t); // the play button leans toward the ink, so it stands clear of the glow behind it
    if (w::IconBtn(ui, ct, Ui::Id("md.shuffle"), {cx - 132, cy}, 40, glyph::Shuffle, 22, has && tr.canShuf, has && tr.shuffle)) p.m.media.ToggleShuffle();
    if (w::IconBtn(ui, ct, Ui::Id("md.prev"), {cx - 72, cy}, 46, glyph::Prev, 30, has && tr.canPrev)) p.m.media.Previous();
    if (w::PlayBtn(ui, ct, Ui::Id("md.play"), {cx, cy}, 60, has && tr.playing, has)) p.m.media.TogglePlay();
    if (w::IconBtn(ui, ct, Ui::Id("md.next"), {cx + 72, cy}, 46, glyph::Next, 30, has && tr.canNext)) p.m.media.Next();
    if (w::IconBtn(ui, ct, Ui::Id("md.repeat"), {cx + 132, cy}, 40, has && tr.repeat == 1 ? glyph::RepeatOne : glyph::Repeat, 22, has && tr.canRep,
                   has && tr.repeat != 0))
        p.m.media.CycleRepeat();
    OnDot(p, "md.shuffle", {cx - 132, cy}, has && tr.shuffle);
    OnDot(p, "md.repeat", {cx + 132, cy}, has && tr.repeat != 0);
    D2D1_RECT_F lr = {r.left + kLyrInset, cy + 44, r.right - kLyrInset, r.bottom - kLyrInset}; // the room under the controls
    if (LyricsOn(p, lr)) Lyrics(p, lr, r);
}

static void DrawMediaBody(PageCtx& p);

void DrawMedia(PageCtx& p) {
    Ui& ui = p.ui;
    if (ui.Blocked() || menuVisit != p.m.pageVisit) menuOpen = false; // a sheet over the page, or left and come back
    menuVisit = p.m.pageVisit;
    bool menu = menuOpen;
    if (menu) ui.Block(true); // while it's up the page under it takes no clicks
    DrawMediaBody(p);
    if (p.m.hasTrack && p.m.track.music) { // the words popped out to a corner of the screen, over everything: a bare mark, barely there until it's wanted
        constexpr float kPopIcon = 15, kPopHit = 28, kPopInset = 20, kPopRest = 0.28f, kPopHover = 0.75f;
        bool on = p.m.lyricFloat != 0;
        D2D1_POINT_2F at = {p.area.right - kPopInset, p.area.top + kPopInset};
        Ui::Hit h = ui.Button(Ui::Id("md.float"), Rect(at.x - kPopHit / 2, at.y - kPopHit / 2, kPopHit, kPopHit));
        ui.Name(on ? L"Close floating lyrics" : L"Pop the lyrics out");
        float hv = ui.Smooth(Ui::Id("md.float.h"), h.hover ? 1.0f : 0.0f, 16);
        const Theme& t = p.media;
        Color ink = on ? t.accentHi.Alpha(0.55f + 0.35f * hv) : t.text.Alpha(kPopRest + (kPopHover - kPopRest) * hv);
        ui.C().Icon(glyph::OpenNew, at, kPopIcon, ink);
        if (h.clicked) p.m.SetPref(p.m.lyricFloat, L"LyricFloat", on ? 0 : 1), p.wantFloat = true;
    }
    if (menu) {
        ui.Block(false);
        SourceMenu(p);
    }
}

static void DrawMediaBody(PageCtx& p) {
    if (Height(p.area) > Width(p.area)) {
        MediaTall(p);
        return;
    }
    const D2D1_RECT_F& r = p.area;
    const float radius = 24;
    float split = (std::max)(kLyrSplitMin, Width(r) * kLyrSplit);
    D2D1_RECT_F lr = {r.left + split + kLyrGap, r.top + kLyrInset, r.right - kLyrInset, r.bottom - kLyrInset};
    if (LyricsOn(p, lr)) { // the words on the right, the player compact on the left
        Backing(p, r, radius);
        MediaCompact(p, {r.left, r.top, r.left + split, r.bottom});
        Lyrics(p, lr, r);
        return;
    }
    if (p.m.mediaCompact) {
        Backing(p, r, radius);
        MediaCompact(p, r);
        return;
    }
    Ui& ui = p.ui;
    Canvas& c = ui.C();
    const Theme& t = p.media;
    const sys::Track& tr = p.m.track;
    bool has = p.m.hasTrack;

    Backing(p, r, radius);
    float side = Height(r) - 52; // square art, 26px margin top/bottom
    float x = r.left + 26 + side + 30, wdt = r.right - 28 - x; // text column right of art

    D2D1_RECT_F art = ArtHover(p, Rect(r.left + 26, r.top + 26, side, side));
    c.Glow({(art.left + art.right) / 2, (art.top + art.bottom) / 2 + Height(art) * 0.06f}, Width(art) * 0.62f, Height(art) * 0.62f, Color{0, 0, 0, 0.30f}); // a soft shadow under the art, no ring
    FlipArt(p, art, 18, 64);
    const float block = 210; // label, title, artist, wave, controls: one tight stack, centered beside the art
    float y0 = (std::max)(r.top + 26, (r.top + r.bottom - block) / 2);
    c.TextSp(fmt::Upper(has ? tr.app : L"Idle"), Rect(x, y0, wdt, 16), Weight::Medium, 10.5f, t.accent, 1.6f);
    c.Text(has && !tr.title.empty() ? tr.title : L"Nothing playing", Rect(x, y0 + 22, wdt, 44), Weight::Medium, 31, t.text);
    std::wstring sub = !has ? L"Start music or a video in any app" :
                       tr.album.empty() || tr.album == tr.artist ? tr.artist : tr.artist + L"  ·  " + tr.album;
    c.Text(sub, Rect(x, y0 + 66, wdt, 26), Weight::Light, 17, t.textDim);

    D2D1_RECT_F seek = Rect(x, y0 + 102, wdt, 28); // the wave right under the artist
    float cy = seek.bottom + 48, cx = x + wdt / 2; // controls right under the wave, centered in text column, 60/72px steps
    const Theme ct = theme::Lift(t); // the play button leans toward the ink, so it stands clear of the glow behind it
    bool known = !has || tr.duration > 0; // some apps (firefox-based browsers) never report length or position
    Wave(p, seek, has ? (float)tr.Progress() : 0, has && tr.playing, has && tr.canSeek, known);
    double elapsed = has ? tr.Elapsed() / 1e7 : 0, total = has ? tr.duration / 1e7 : 0; // 100ns units -> seconds
    if (preview >= 0) elapsed = total * preview; // clock follows drag preview
    if (known) { // no clock beats a made-up one
        c.Text(fmt::Clock(elapsed), Rect(x, seek.bottom, 80, 18), Weight::Regular, 11.5f, t.textDim);
        c.Text(total > 0 ? fmt::Clock(total) : L"--:--", Rect(seek.right - 80, seek.bottom, 80, 18), Weight::Regular, 11.5f,
               t.textDim, Align::Right);
    }

    if (w::IconBtn(ui, ct, Ui::Id("md.shuffle"), {cx - 132, cy}, 40, glyph::Shuffle, 22, has && tr.canShuf, has && tr.shuffle))
        p.m.media.ToggleShuffle();
    if (w::IconBtn(ui, ct, Ui::Id("md.prev"), {cx - 72, cy}, 46, glyph::Prev, 30, has && tr.canPrev)) p.m.media.Previous();
    if (w::PlayBtn(ui, ct, Ui::Id("md.play"), {cx, cy}, 60, has && tr.playing, has)) p.m.media.TogglePlay();
    if (w::IconBtn(ui, ct, Ui::Id("md.next"), {cx + 72, cy}, 46, glyph::Next, 30, has && tr.canNext)) p.m.media.Next();
    bool repeating = has && tr.repeat != 0;
    if (w::IconBtn(ui, ct, Ui::Id("md.repeat"), {cx + 132, cy}, 40, has && tr.repeat == 1 ? glyph::RepeatOne : glyph::Repeat, 22,
                      has && tr.canRep, repeating))
        p.m.media.CycleRepeat();
    OnDot(p, "md.shuffle", {cx - 132, cy}, has && tr.shuffle);
    OnDot(p, "md.repeat", {cx + 132, cy}, has && tr.repeat != 0);
}

void FlipArt(PageCtx& p, const D2D1_RECT_F& art, float radius, float iconPx) {
    Canvas& c = p.ui.C();
    const Theme& t = p.media;
    bool turning = p.flip < 0.999f, old = turning && p.coverPrev; // the first half still shows the old cover, edge-on at the middle
    float sx = turning ? std::fabs(std::cos(p.flip * kPi)) : 1;
    if (turning) p.ui.Wake(); // frames until it's flat again
    if (sx < 0.02f) return;
    D2D1_POINT_2F o = {(art.left + art.right) / 2, (art.top + art.bottom) / 2};
    D2D1_MATRIX_3X2_F was;
    c.Target()->GetTransform(&was);
    if (turning) c.Target()->SetTransform(D2D1::Matrix3x2F::Scale(sx, 1, o) * *D2D1::Matrix3x2F::ReinterpretBaseType(&was)); // squeezed toward its middle: a card turning over
    c.Fill(art, radius, t.cardHi);
    ID2D1Bitmap* bmp = old ? p.coverPrev : p.cover;
    if (bmp) c.Art(bmp, old ? nullptr : p.coverBlur, art, radius, turning ? 1.0f : p.artFade);
    else c.Icon(glyph::Music, o, iconPx, t.textLow);
    if (turning) c.Fill(art, radius, Color{0, 0, 0, 0.35f * (1 - sx)}); // its far side in shade
    c.Target()->SetTransform(was);
}

void rim::ForgetMedia() { mediaRim.Forget(); }
