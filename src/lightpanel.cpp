#include "lightpanel.h"

#include <d2d1_1helper.h>

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <utility>

#include "glyphs.h"
#include "looks.h"
#include "sys.h"

namespace {

constexpr float kPad = 14, kRadius = 22, kGap = 10;
constexpr float kGraphH = 56, kGraphLeast = 34; // the least on a low screen
constexpr int kAcross = 5; // tiles in a row
constexpr float kTileGap = 6, kTileH = 36, kTileR = 9;
constexpr float kRowH = 31, kRowLeast = 23;
constexpr float kNameW = 78, kNumW = 46;
constexpr float kThumb = 6, kThumbHot = 1.5f, kTrack = 4;
constexpr float kGripHit = 10; // a press this near the thumb takes hold of it where it is; farther off it jumps
constexpr float kTapSlack = 3; // moved more than this it was a drag, not half of a double click
constexpr float kSnap = 0.012f; // of the slider's length: this near its rest is its rest
constexpr float kKeyStep = 0.025f; // of its range, a press of an arrow
constexpr float kGraphPull = 0.4f; // of the range, across the whole graph
constexpr float kKeepBtn = 28, kKeepIcon = 16;
constexpr double kCountEvery = 1 / 15.0; // seconds
constexpr float kRoot = 0.5f; // the graph's heights: small amounts still show
constexpr double kHintDelay = 0.4;
constexpr float kHintH = 28, kHintPad = 11;
constexpr uint32_t kTileW = 96, kTileTall = 72; // a tile's picture, pixels
constexpr size_t kMostTyped = 6;
constexpr uint8_t kSeen = 128; // clearer than this isn't counted
const wchar_t* const kMineKey = L"LightLook"; // one's own look, the same for pictures and clips

struct Row {
    const wchar_t* name;
    float grade::Grade::*at;
    float lo, hi, rest;
    float per; // what's shown for 1
    int lost; // which end it pushes things past: 1 the bright, 2 the dark
};
constexpr Row kRows[] = {
    {L"Strength", &grade::Grade::strength, 0, 1, 1, 100, 1},
    {L"Exposure", &grade::Grade::exposure, -5, 5, 0, 1, 1},
    {L"Contrast", &grade::Grade::contrast, -1, 1, 0, 100, 1},
    {L"Highlights", &grade::Grade::highlights, -1, 1, 0, 100, 1},
    {L"Shadows", &grade::Grade::shadows, -1, 1, 0, 100, 2},
    {L"Warmth", &grade::Grade::warmth, -1, 1, 0, 100, 1},
    {L"Tint", &grade::Grade::tint, -1, 1, 0, 100, 1},
    {L"Vibrance", &grade::Grade::vibrance, -1, 1, 0, 100, 1},
    {L"Clarity", &grade::Grade::clarity, -1, 1, 0, 100, 1},
};
constexpr int kRowN = (int)(sizeof kRows / sizeof *kRows), kStrength = 0;
constexpr int kThirds[3] = {4, 1, 3}; // the graph's dark, middle and bright part: whose slider each is
const Color kInks[3] = {Color::Rgb(0xFF5A52), Color::Rgb(0x3CCB6C), Color::Rgb(0x4C8DFF)};

std::string Narrow(const std::wstring& s) { // a grade is plain ascii
    std::string out;
    for (wchar_t c : s) out += c < 128 ? (char)c : '?';
    return out;
}

std::wstring Widen(const std::string& s) { return std::wstring(s.begin(), s.end()); }

bool Alike(grade::Grade a, const grade::Grade& b) { // however strong
    a.strength = b.strength;
    return a == b;
}

bool Nothing(grade::Grade g) {
    g.strength = 1;
    return grade::Plain(g);
}

std::wstring Said(const Row& k, float v) {
    wchar_t b[24];
    if (k.per == 1) {
        if (std::fabs(v) < 0.005f) return L"0";
        swprintf_s(b, L"%+.2f", v);
        return b;
    }
    const int n = (int)std::lround(v * k.per);
    if (k.lo < 0 && n) swprintf_s(b, L"%+d", n);
    else swprintf_s(b, L"%d", n);
    return b;
}

float Rounded(float v) { return std::round(v * 100) / 100; } // what the number beside it says is what it is

}

LightPanel::LightPanel(const wchar_t* lastKey) {
    static_assert(kLooks == looks::kCount);
    for (int i = 0; i < kLooks; ++i) tiles[i + 1].there = grade::Load(looks::kAll[i].how, tiles[i + 1].how);
    tiles[0].there = true;
    tiles[kLast].there = grade::Load(Narrow(sys::ReadText(lastKey)), tiles[kLast].how) && !Nothing(tiles[kLast].how);
    tiles[kMine].there = grade::Load(Narrow(sys::ReadText(kMineKey)), tiles[kMine].how) && !Nothing(tiles[kMine].how);
}

void LightPanel::Remember(const wchar_t* lastKey, const grade::Grade& g) { sys::SaveText(lastKey, Widen(grade::Save(g))); }

void LightPanel::Drop() {
    for (Tile& k : tiles) k.bmp.Reset(), k.brush.Reset();
}

grade::Pixels LightPanel::Few() const {
    grade::Pixels p;
    p.w = fewW, p.h = fewH, p.px = few.data(), p.pitch = (size_t)fewW * 4;
    return p;
}

void LightPanel::Of(const grade::Pixels& pic, const grade::Box& part) {
    if (pic.px == ofPx && part.l == ofPart.l && part.t == ofPart.t && part.r == ofPart.r && part.b == ofPart.b) return;
    const double wide = (std::max)(part.r - part.l, 1.0f), high = (std::max)(part.b - part.t, 1.0f), k = (std::min)(1.0, std::sqrt(kFew / (wide * high)));
    fewW = (uint32_t)(std::max)(1.0, wide * k), fewH = (uint32_t)(std::max)(1.0, high * k);
    few.assign((size_t)fewW * fewH * 4, 0);
    ofPx = pic.px, ofPart = part; // even when it can't be made: it isn't tried every frame
    grade::Paint(pic, nullptr, nullptr, nullptr, grade::Fit(part, {0, 0, (float)fewW, (float)fewH}), {few.data(), (size_t)fewW * 4, fewW, fewH});
    base = grade::MakeBase(Few());
    for (Tile& i : tiles)
        if (i.there) Bake(i);
    fresh = true;
}

void LightPanel::Bake(Tile& k) const { // the middle of the picture in that look
    k.bmp.Reset(), k.brush.Reset();
    if (few.empty()) return;
    k.px.assign((size_t)kTileW * kTileTall * 4, 0);
    const float tw = (float)kTileW, th = (float)kTileTall, pw = (float)fewW, ph = (float)fewH;
    const float s = (std::min)(pw / tw, ph / th), x = (pw - s * tw) / 2, y = (ph - s * th) / 2;
    const grade::View v = grade::Fit({x, y, x + s * tw, y + s * th}, {0, 0, tw, th});
    const bool plain = grade::Plain(k.how);
    const grade::Table t = plain ? grade::Table{} : grade::Bake(k.how, grade::kTableDrag);
    grade::Paint(Few(), plain ? nullptr : &k.how, plain ? nullptr : &t, &base, v, {k.px.data(), (size_t)kTileW * 4, kTileW, kTileTall});
}

float LightPanel::Tall(float room) { return (std::min)(room, 2 * kPad + kGraphH + 2 * kGap + 2 * kTileH + kTileGap + kRowN * kRowH); }

LightPanel::Did LightPanel::Draw(Ui& ui, const Theme& t, const D2D1_RECT_F& r, grade::Grade& g) {
    Canvas& c = ui.C();
    Did did = kNothing;
    hintNow.clear();
    losing = 0;
    if (typing >= 0 && ui.In().pressed && !Inside(typeAt, ui.In().pressPos)) Finish(true);
    if (giveRow >= 0) {
        float& v = g.*kRows[giveRow].at;
        if (v != giveTo) v = giveTo, did = kSet;
        giveRow = -1;
    }
    c.Fill({r.left, r.top + 3, r.right, r.bottom + 5}, kRadius, Color{0, 0, 0, 0.2f});
    c.Fill(r, kRadius, t.cardHi.Mix(t.bg, 0.35f).Alpha(1));
    c.StrokeV(r, kRadius, t.hairTop, t.hairBot, 1);

    const D2D1_RECT_F in = Inset(r, kPad, kPad);
    constexpr float kFixed = 2 * kGap + 2 * kTileH + kTileGap;
    const float graph = (std::clamp)(Height(in) - kFixed - kRowN * kRowH, kGraphLeast, kGraphH), row = (std::clamp)((Height(in) - kFixed - graph) / kRowN, kRowLeast, kRowH);
    did = (std::max)(did, Graph(ui, t, Rect(in.left, in.top, Width(in), graph), g));
    float y = in.top + graph + kGap;
    did = (std::max)(did, Looks(ui, t, {in.left, y, in.right, y + 2 * kTileH + kTileGap}, g));
    y += 2 * kTileH + kTileGap + kGap;
    for (int i = 0; i < kRowN; ++i, y += row) {
        const bool keeps = i == kStrength;
        did = (std::max)(did, Slide(ui, t, i, {in.left, y, in.right - (keeps ? kKeepBtn : 0), y + row}, g));
        if (!keeps) continue;
        const D2D1_POINT_2F o = {in.right - kKeepBtn / 2 + 4, y + row / 2};
        Tile& mine = tiles[kMine];
        const bool can = !Nothing(g) && !(mine.there && Alike(g, mine.how));
        const bool hit = w::IconBtn(ui, t, Ui::Id("lp.keep"), o, kKeepBtn - 4, glyph::Add, kKeepIcon, can);
        if (can) ui.Name(L"Keep this as my look"), Hint(ui, {o.x - kKeepBtn / 2, o.y - kKeepBtn / 2, o.x + kKeepBtn / 2, o.y + kKeepBtn / 2}, L"Keep this as my look");
        if (!hit) continue;
        mine.how = g, mine.how.strength = 1, mine.there = true;
        Bake(mine);
        sys::SaveText(kMineKey, Widen(grade::Save(mine.how)));
        ui.Wake();
    }
    DrawHint(ui, t, r);
    return did;
}

// ---- the looks

void LightPanel::Picture(Ui& ui, Tile& k, const D2D1_RECT_F& r, float radius) {
    ID2D1RenderTarget* rt = ui.C().Target();
    const D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
    if (!k.brush && !k.px.empty() && SUCCEEDED(rt->CreateBitmap(D2D1::SizeU(kTileW, kTileTall), k.px.data(), kTileW * 4, bp, k.bmp.ReleaseAndGetAddressOf())))
        rt->CreateBitmapBrush(k.bmp.Get(), k.brush.ReleaseAndGetAddressOf());
    if (!k.brush) return;
    const float tw = (float)kTileW, th = (float)kTileTall, s = (std::max)(Width(r) / tw, Height(r) / th);
    k.brush->SetTransform(D2D1::Matrix3x2F::Scale(s, s) * D2D1::Matrix3x2F::Translation((r.left + r.right - s * tw) / 2, (r.top + r.bottom - s * th) / 2));
    rt->FillRoundedRectangle({r, radius, radius}, k.brush.Get());
}

LightPanel::Did LightPanel::Looks(Ui& ui, const Theme& t, const D2D1_RECT_F& r, grade::Grade& g) {
    Canvas& c = ui.C();
    Did did = kNothing;
    const float wide = (Width(r) - (kAcross - 1) * kTileGap) / kAcross;
    int place = 0;
    const auto next = [&] {
        const D2D1_RECT_F at = Rect(r.left + (float)(place % kAcross) * (wide + kTileGap), r.top + (float)(place / kAcross) * (kTileH + kTileGap), wide, kTileH);
        ++place;
        return at;
    };
    const D2D1_RECT_F first = next();
    const uint32_t id = Ui::Id("lp.auto");
    const Ui::Hit a = ui.Button(id, first);
    ui.Name(L"Auto");
    c.Fill(first, kTileR, t.track.Mix(t.text, 0.12f * ui.Smooth(id + 1, a.hover ? 1.0f : 0, 18)));
    c.Text(L"Auto", first, Weight::Semi, 12, t.text, Align::Center);
    Hint(ui, first, L"Auto  \u00B7  Sets the light to suit the picture");
    if (a.clicked && !few.empty()) {
        const grade::Grade to = Auto(Few(), base, g);
        if (!(to == g)) g = to, did = kSet;
    }
    const bool none = Nothing(g);
    bool found = false; // two alike: only the first is lit
    for (int i = 0; i < kTiles; ++i) {
        Tile& k = tiles[i];
        if (!k.there) continue;
        const D2D1_RECT_F at = next();
        const uint32_t one = Ui::Id("lp.look", i);
        const Ui::Hit h = ui.Button(one, at);
        const bool on = !found && (i == 0 ? none : !none && Alike(g, k.how));
        found = found || on;
        std::wstring name = L"As it came";
        if (i == kLast) name = L"Same as last time";
        else if (i == kMine) name = L"My look";
        else if (i > 0) name = looks::kAll[i - 1].name;
        ui.Mark(Ui::Role::Toggle, on);
        ui.Name(name);
        if (i > 0 && i <= kLooks) name += std::wstring(L"  \u00B7  ") + looks::kAll[i - 1].about;
        Hint(ui, at, name);
        const float lit = ui.Smooth(one + 1, on ? 1.0f : 0, 18), over = ui.Smooth(one + 2, h.hover ? 1.0f : 0, 18);
        Picture(ui, k, at, kTileR);
        c.Stroke(at, kTileR, t.text.Alpha(0.14f + 0.3f * over * (1 - lit)), 1);
        if (lit > 0.01f) c.Stroke(Inset(at, -2, -2), kTileR + 2, t.accentHi.Alpha(lit), 2);
        if (!h.clicked) continue;
        const grade::Grade to = on ? grade::Grade{} : k.how; // pressed again it's taken off
        if (!(to == g)) g = to, did = kSet;
    }
    return did;
}

// ---- what the picture holds

void LightPanel::Count(const grade::Grade& g) {
    bins.assign((size_t)kBins * 3, 0);
    std::vector<uint8_t> made;
    const uint8_t* s = few.data();
    if (!grade::Plain(g)) {
        made.resize(few.size());
        const grade::Table t = grade::Bake(g, grade::kTableDrag);
        const grade::Box all = {0, 0, (float)fewW, (float)fewH};
        if (grade::Paint(Few(), &g, &t, &base, grade::Fit(all, all), {made.data(), (size_t)fewW * 4, fewW, fewH})) s = made.data();
    }
    for (size_t i = 0; i < few.size(); i += 4, s += 4) {
        if (s[3] < kSeen) continue;
        for (size_t k = 0; k < 3; ++k) ++bins[k * kBins + (size_t)s[2 - k] * kBins / 256];
    }
    for (auto& h : hills) h.Reset();
}

LightPanel::Did LightPanel::Graph(Ui& ui, const Theme& t, const D2D1_RECT_F& r, grade::Grade& g) {
    Canvas& c = ui.C();
    Did did = kNothing;
    const Input& in = ui.In();
    c.Fill(r, kTileR, t.track.Alpha(0.7f));
    const float third = Width(r) / 3;
    for (int i = 0; i < 3; ++i) {
        const D2D1_RECT_F part = Rect(r.left + (float)i * third, r.top, third, Height(r));
        const Row& k = kRows[kThirds[i]];
        const uint32_t id = Ui::Id("lp.third", i);
        const Ui::Hit h = ui.Button(id, part);
        ui.NoStop(); // its slider is one already
        Hint(ui, part, std::wstring(k.name) + L"  \u00B7  Drag across to change");
        const float lit = ui.Smooth(id + 1, h.hover || h.down ? 1.0f : 0, 18);
        if (lit > 0.01f) c.Fill(part, kTileR, t.text.Alpha(0.07f * lit));
        if (!ui.IsActive(id)) continue;
        if (in.pressed) began = g;
        float& v = g.*k.at;
        const float to = Rounded((std::clamp)(began.*k.at + (in.mouse.x - in.pressPos.x) / Width(r) * (k.hi - k.lo) * kGraphPull, k.lo, k.hi));
        if (to != v && (in.mouse.x != in.pressPos.x || v != began.*k.at)) v = to, did = kMoved;
        if (in.released) did = g == began ? kRest : kSet;
        else if (GetKeyState(VK_MENU) < 0) losing = k.lost;
    }
    if (few.empty()) return did;
    if (fresh || !(counted == g)) {
        if (fresh || ui.Now() - countedAt >= kCountEvery) Count(g), counted = g, countedAt = ui.Now(), fresh = false;
        else ui.Wake(); // in a moment
    }
    const D2D1_RECT_F at = Inset(r, 4, 4);
    if (at.left != hillsAt.left || at.top != hillsAt.top || at.right != hillsAt.right || at.bottom != hillsAt.bottom) {
        for (auto& h : hills) h.Reset();
        hillsAt = at;
    }
    uint32_t most = 1;
    for (int k = 0; k < 3; ++k)
        for (int i = 1; i + 1 < kBins; ++i) most = (std::max)(most, bins[(size_t)(k * kBins + i)]); // not by the ends: a page's white would flatten the rest
    for (int k = 0; k < 3; ++k) {
        if (!hills[k]) {
            ComPtr<ID2D1PathGeometry> made;
            ComPtr<ID2D1GeometrySink> s;
            if (FAILED(gfx::D2D()->CreatePathGeometry(&made)) || FAILED(made->Open(&s))) continue;
            s->BeginFigure({at.left, at.bottom}, D2D1_FIGURE_BEGIN_FILLED);
            for (int i = 0; i < kBins; ++i) {
                const float tall = (std::min)(std::pow((float)bins[(size_t)(k * kBins + i)] / (float)most, kRoot), 1.0f);
                s->AddLine({at.left + Width(at) * (float)i / (float)(kBins - 1), at.bottom - Height(at) * tall});
            }
            s->AddLine({at.right, at.bottom});
            s->EndFigure(D2D1_FIGURE_END_CLOSED);
            if (FAILED(s->Close())) continue;
            hills[k] = made;
        }
        c.FillGeometry(hills[k].Get(), kInks[k].Alpha(0.5f));
    }
    return did;
}

// ---- the sliders

LightPanel::Did LightPanel::Slide(Ui& ui, const Theme& t, int row, const D2D1_RECT_F& r, grade::Grade& g) {
    Canvas& c = ui.C();
    const Input& in = ui.In();
    const Row& k = kRows[row];
    float& v = g.*k.at;
    Did did = kNothing;
    const bool live = row != kStrength || !Nothing(g); // nothing to be strong about
    const float x0 = r.left + kNameW, x1 = r.right - kNumW, mid = (r.top + r.bottom) / 2, span = x1 - x0 - 2 * kThumb, range = k.hi - k.lo, rest = (k.rest - k.lo) / range;
    const uint32_t id = Ui::Id("lp.row", row);
    const Ui::Hit h = live ? ui.Button(id, {r.left, r.top, x1 + kThumb, r.bottom}) : Ui::Hit{};
    if (live) {
        float to = (v - k.lo) / range;
        ui.Mark(Ui::Role::Slider, false, to);
        ui.Name(k.name, Said(k, v));
        if (ui.KeyMove(id, to, kKeyStep)) v = Rounded(k.lo + to * range), did = kStepped;
    }
    const bool mine = live && ui.IsActive(id);
    if (mine && in.pressed) {
        began = g;
        put = tapped == row && ui.Now() - tappedAt < GetDoubleClickTime() / 1000.0;
        tapped = put ? -1 : row, tappedAt = ui.Now();
        const float off = in.pressPos.x - (x0 + kThumb + span * (v - k.lo) / range);
        grip = std::fabs(off) < kGripHit || in.pressPos.x < x0 - kThumb ? off : 0; // by its name it's dragged from where it is
        if (put && v != k.rest) v = k.rest, did = kMoved;
    }
    if (mine && !put && (in.down || in.released) && (in.mouse.x != in.pressPos.x || grip == 0 || tapped < 0)) {
        if (std::fabs(in.mouse.x - in.pressPos.x) > kTapSlack) tapped = -1; // and back to the very place it began
        const float at = (std::clamp)((in.mouse.x - grip - x0 - kThumb) / span, 0.0f, 1.0f), to = std::fabs(at - rest) < kSnap ? k.rest : Rounded(k.lo + at * range);
        if (to != v) v = to, did = kMoved;
    }
    if (mine && in.released) {
        put = false;
        did = g == began ? kRest : kSet;
    } else if (mine && GetKeyState(VK_MENU) < 0) {
        losing = k.lost;
    }

    const float hot = ui.Smooth(id + 1, live && (h.hover || mine) ? 1.0f : 0, 16), shown = ui.Smooth(id + 2, (v - k.lo) / range, mine && !put ? 60.0f : 16.0f), dim = live ? 1.0f : 0.4f;
    const float x = x0 + kThumb + span * shown, start = row == kStrength ? x0 : x0 + kThumb + span * rest; // filled from where it changes nothing; how strong, from none
    c.Text(k.name, {r.left, r.top, x0, r.bottom}, Weight::Regular, 12, t.textDim.Mix(t.text, hot).Alpha(dim));
    c.Fill({x0, mid - kTrack / 2, x1, mid + kTrack / 2}, kTrack / 2, t.track.Alpha(dim));
    if (std::fabs(x - start) > 1) c.Fill({(std::min)(start, x), mid - kTrack / 2, (std::max)(start, x), mid + kTrack / 2}, kTrack / 2, t.accent.Alpha(dim));
    if (hot > 0.01f) c.Dot({x, mid}, kThumb + (kThumbHot + 4) * hot, t.accent.Alpha(0.18f * hot));
    c.Dot({x, mid}, kThumb + kThumbHot * hot, t.text.Alpha(dim));
    if (live) Number(ui, t, row, {x1 + kThumb + 2, r.top, r.right, r.bottom}, v);
    return did;
}

void LightPanel::Number(Ui& ui, const Theme& t, int row, const D2D1_RECT_F& r, float v) {
    Canvas& c = ui.C();
    const std::wstring now = Said(kRows[row], v);
    const uint32_t id = Ui::Id("lp.num", row);
    const Ui::Hit h = ui.Button(id, r);
    ui.NoStop(); // the slider says it and takes the keys
    const float mid = (r.top + r.bottom) / 2;
    const D2D1_RECT_F box = {r.left, mid - 10, r.right + 4, mid + 10};
    if (h.clicked && typing != row) typing = row, typed = now, whole = true, ui.Wake();
    if (typing != row) {
        const float hot = ui.Smooth(id + 1, h.hover ? 1.0f : 0, 18);
        if (hot > 0.01f) c.Fill(box, 6, t.track.Alpha(0.6f * hot));
        c.Text(now, r, Weight::Medium, 12, t.textDim.Mix(t.text, hot), Align::Right);
        return;
    }
    typeAt = r;
    c.Fill(box, 6, t.track);
    c.Stroke(box, 6, t.accent, 1.5f);
    const float wide = c.Measure(typed, Weight::Medium, 12);
    if (whole && wide > 0) c.Fill({r.right - wide - 2, box.top + 3, r.right + 1, box.bottom - 3}, 3, t.accent.Alpha(0.4f));
    else c.Line({r.right + 1, box.top + 4}, {r.right + 1, box.bottom - 4}, t.accentHi, 1.5f);
    c.Text(typed, r, Weight::Medium, 12, t.text, Align::Right);
}

void LightPanel::Key(WPARAM key) {
    if (key == VK_RETURN || key == VK_TAB) Finish(true);
    else if (key == VK_ESCAPE) Finish(false);
    else if (key == VK_DELETE) typed.clear(), whole = false;
}

void LightPanel::Char(wchar_t c) {
    if (typing < 0) return;
    if (c == L',') c = L'.';
    const bool fits = (c >= L'0' && c <= L'9') || c == L'.' || c == L'-' || c == L'+', back = c == 8;
    if (!fits && !back) return;
    if (std::exchange(whole, false)) typed.clear();
    else if (back && !typed.empty()) typed.pop_back();
    if (fits && typed.size() < kMostTyped) typed += c;
}

void LightPanel::Finish(bool keep) {
    if (typing < 0) return;
    const Row& k = kRows[typing];
    const int row = std::exchange(typing, -1);
    wchar_t* end = nullptr;
    const float v = std::wcstof(typed.c_str(), &end);
    if (!keep || end == typed.c_str()) return;
    giveRow = row, giveTo = (std::clamp)(Rounded(v / k.per), k.lo, k.hi);
}

// ---- what a tile does

void LightPanel::Hint(Ui& ui, const D2D1_RECT_F& r, const std::wstring& words) {
    if (!ui.In().down && Inside(r, ui.In().mouse)) hintNow = words, hintRect = r;
}

void LightPanel::DrawHint(Ui& ui, const Theme& t, const D2D1_RECT_F& in) {
    if (hintNow != hintWas) hintWas = hintNow, hintSince = ui.Now();
    const bool show = !hintNow.empty() && ui.Now() - hintSince >= kHintDelay;
    if (show) hintText = hintNow, hintAt = hintRect;
    else if (!hintNow.empty()) ui.Wake(); // the moment runs out with the mouse still
    const float a = ui.Smooth(Ui::Id("lp.hint"), show ? 1.0f : 0, w::kPopFade);
    if (a < 0.01f || hintText.empty()) return;
    Canvas& c = ui.C();
    const float wide = (std::min)(c.Measure(hintText, Weight::Regular, 12) + 2 * kHintPad + 4, Width(in) - 8);
    const float x = (std::clamp)((hintAt.left + hintAt.right - wide) / 2, in.left + 4, in.right - 4 - wide);
    const D2D1_RECT_F r = Rect(x, hintAt.bottom + 4 - (1 - a) * 3, wide, kHintH);
    w::Pop(c, t, r, kHintH / 2, a);
    c.Text(hintText, Inset(r, kHintPad, 0), Weight::Regular, 12, t.text.Alpha(a), Align::Center);
}

// ---- auto

namespace {

constexpr int kNearWhite = 252, kNearBlack = 3; // a pixel past either has no light left to change
constexpr float kOpenLeast = 0.04f; // of the picture, or there's nothing to go by: a blank page
constexpr float kPageWhite = 0.25f; // with more pure white than this, or of one tone near it, it's a page: never darkened, or it would go grey
constexpr int kPaper = 230; // most apps' pages are a shade under white: from here up a tone may be one
constexpr float kAim = 0.46f; // the middle, on coded values
constexpr float kStopsUp = 3, kStopsDown = 2.5f;
constexpr float kLossAim = 0.004f; // a little inside what's allowed: the whole picture differs from a small copy of it
static_assert(kLossAim < LightPanel::kAutoLoss);
constexpr int kTries = 7;
constexpr float kFlat = 0.55f, kFull = 0.72f, kContrastMost = 0.35f; // a picture spread over less than the first gets contrast, towards the second
constexpr float kShadowsMost = 0.5f, kBrightBack = -0.35f, kBright = 0.94f; // brought back when the brightest came up past the last
constexpr float kLowEnd = 0.02f, kHighEnd = 0.98f; // where the spread is measured: a speck says nothing

struct Tones {
    float low = 0, mid = 0, high = 0; // brightness at kLowEnd, the middle and kHighEnd of what's open
    float lost = 0, white = 0, open = 0; // of the open pixels, gone at either end; of all, the page's white, and open
};

int Peak(const uint8_t* s) { return (std::max)(s[0], (std::max)(s[1], s[2])); }

Tones Measured(const grade::Pixels& few, const grade::Base& base, const grade::Grade& g) {
    const size_t size = (size_t)few.w * few.h * 4;
    std::vector<uint8_t> made;
    const uint8_t* after = few.px;
    if (!grade::Plain(g)) {
        made.resize(size);
        const grade::Table t = grade::Bake(g, grade::kTableDrag);
        const grade::Box all = {0, 0, (float)few.w, (float)few.h};
        if (grade::Paint(few, &g, &t, &base, grade::Fit(all, all), {made.data(), (size_t)few.w * 4, few.w, few.h})) after = made.data();
    }
    uint32_t tones[256] = {}, open = 0, lost = 0, white = 0;
    for (size_t i = 0; i < size; i += 4) {
        const uint8_t *was = few.px + i, *is = after + i;
        const int peak = Peak(was);
        if (was[3] < kSeen) continue;
        if (peak > kNearWhite || peak < kNearBlack) {
            white += peak > kNearWhite ? 1 : 0;
            continue;
        }
        ++open;
        lost += Peak(is) == 255 || Peak(is) == 0 ? 1 : 0;
        ++tones[(std::min)(std::lround(is[2] * 0.2126f + is[1] * 0.7152f + is[0] * 0.0722f), 255L)];
    }
    Tones s;
    const float all = (float)(size / 4);
    for (size_t i = kPaper; i < 255; ++i) white = (std::max)(white, tones[i - 1] + tones[i] + tones[i + 1]); // a photo's bright parts are spread over many
    s.white = (float)white / all, s.open = (float)open / all;
    if (!open) return s;
    s.lost = (float)lost / (float)open;
    const auto at = [&](float share) {
        uint32_t n = 0;
        for (int i = 0; i < 256; ++i) {
            n += tones[i];
            if ((float)n >= share * (float)open) return (float)i / 255;
        }
        return 1.0f;
    };
    s.low = at(kLowEnd), s.mid = at(0.5f), s.high = at(kHighEnd);
    return s;
}

}

grade::Grade LightPanel::Auto(const grade::Pixels& copy, const grade::Base& around, grade::Grade g) {
    g.exposure = g.contrast = g.highlights = g.shadows = 0;
    g.strength = 1;
    grade::Grade to; // judged on the picture itself: a warm look stays warm
    const Tones was = Measured(copy, around, to);
    if (was.open < kOpenLeast) return g;
    float stops = std::log2(fx::Decode(kAim) / (std::max)(fx::Decode(was.mid), 1e-4f));
    stops = (std::clamp)(stops, was.white > kPageWhite ? 0.0f : -kStopsDown, kStopsUp);
    if (was.mid >= kAutoLow && was.mid <= kAutoHigh) stops = 0; // it's right already
    to.exposure = Rounded(stops);
    if (stops != 0 && Measured(copy, around, to).lost > kLossAim) { // as far as it goes without losing anything
        float fine = 0, over = stops;
        for (int i = 0; i < kTries; ++i) {
            to.exposure = (fine + over) / 2;
            (Measured(copy, around, to).lost > kLossAim ? over : fine) = to.exposure;
        }
        to.exposure = std::trunc(fine * 100) / 100;
    }
    const Tones then = Measured(copy, around, to);
    if (then.mid < kAutoLow) to.shadows = Rounded((std::min)((kAutoLow - then.mid) / kAutoLow, kShadowsMost)); // the rest of the way from the dark end
    if (to.exposure > 0 && then.high > kBright) to.highlights = kBrightBack;
    if (then.high - then.low < kFlat) to.contrast = Rounded((std::min)(kFull - (then.high - then.low), kContrastMost));
    for (int i = 0; i < 3 && Measured(copy, around, to).lost > kLossAim; ++i) to.contrast = Rounded(to.contrast / 2), to.shadows = Rounded(to.shadows / 2);
    if (Measured(copy, around, to).lost > kLossAim) to.contrast = to.shadows = to.highlights = 0;
    g.exposure = to.exposure, g.contrast = to.contrast, g.highlights = to.highlights, g.shadows = to.shadows;
    return g;
}
