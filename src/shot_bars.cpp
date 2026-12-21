// The screenshot editor's bars: the tools across the top, related ones sharing a tile, and along the bottom which of those
// it is, the ink, the sizes and what to do with the picture. What each one does shows when the mouse rests on it. Each is drawn on its own surface, in the window's dips, and only when something in it changed.
#include "shot_editor.h"

#include <algorithm>
#include <cmath>

#include "glyphs.h"
#include "page_sheet.h"

using namespace shot;

namespace {

constexpr float kToolBtn = 40, kToolPad = 6, kToolR = 26, kToolIcon = 18;
constexpr float kBreak = 17; // between the tools and what's done to the whole picture
constexpr float kKindBtn = 36, kSwatch = 22, kSwatchGap = 10, kSizeDot = 26, kSizeGap = 10, kBackSwatch = 24;
constexpr float kTightKind = 34, kTightGap = 4; // the same on a narrow screen
constexpr float kActW = 92, kActMinW = 64, kActH = 36, kActGap = 8, kIconBtn = 36, kIconGap = 4; // kActMinW: on a narrow screen, so they stay off the sizes
constexpr float kActEdge = 14, kActBreak = 8; // the bar's end to the last button, and the first one to undo and redo
constexpr float kStyleIn = 22, kAfter = 16; // the bar's start to its first control, and a hairline to the next group
constexpr float kLeftMost = 536; // the most the left side takes: two kinds, every colour and the sizes. the buttons keep their width whatever the tool
constexpr float kNarrow = 1000; // dips: on a narrower screen that would meet the buttons, so save and copy become icons
constexpr int kActs = 4, kIcons = 2;
constexpr float kInfoSlack = 8;
constexpr float kStroke = 1.8f, kActIcon = 18;
constexpr float kPi = 3.14159265f;
constexpr float kTipPad = 12, kTipSlack = 4, kTipEdge = 12;
constexpr double kTipDelay = 0.4; // a pass over a control isn't a question: a moment's rest is
const wchar_t* const kColourNames[] = {L"Red", L"Orange", L"Yellow", L"Green", L"Blue", L"Purple", L"White", L"Black", L"Picked colour"}; // the palette's, then the one taken off the picture
const wchar_t* const kSizeNames[] = {L"Small", L"Medium", L"Large"};
const wchar_t* const kToolNames[kTools] = {L"Select", L"Crop", L"Pen", L"Highlighter", L"Arrow", L"Line", L"Rectangle", L"Ellipse",
                                           L"Text", L"Blur", L"Pixelate", L"Numbered steps", L"Spotlight", L"Cover"};
const wchar_t* const kToolHints[kTools] = {L"Click a mark to pick it, drag to move it, Delete removes it",
                                           L"Drag the part to keep. Enter or another tool shows only that part",
                                           L"Draw freely",
                                           L"Paint over what matters",
                                           L"Drag from where it starts to what it points at. Pull its middle to bend it",
                                           L"Drag a line. Pull its middle to bend it",
                                           L"Drag a box. Shift makes it square",
                                           L"Drag an ellipse. Shift makes it round",
                                           L"Click where the words go, then type. Shift+Enter starts a new line",
                                           L"Drag over a part to soften it. It's a look: for anything private, use Cover",
                                           L"Drag over a part to turn it into blocks. It's a look: for anything private, use Cover",
                                           L"Click to place 1, 2, 3 in order",
                                           L"Drag the part to keep bright. The rest dims",
                                           L"Drag over anything private. Nothing under it is left in the picture you save"};

struct ToolTile { // one button for tools that do much the same; the first is what it starts with
    const wchar_t* name;
    int n;
    int kinds[4];
};
constexpr ToolTile kTiles[] = {{L"Select", 1, {kSelect}}, {L"Crop", 1, {kCrop}}, {L"Arrow", 2, {kArrow, kLine}}, {L"Shape", 2, {kRect, kEllipse}}, {L"Text", 1, {kText}}, {L"Step", 1, {kNumber}},
                           {L"Pen", 1, {kPen}}, {L"Highlighter", 1, {kMarker}}, {L"Cover", 4, {kCover, kBlur, kPixel, kSpot}}};
constexpr int kTileN = (int)std::size(kTiles);

const ToolTile& TileOf(int kind) {
    for (const ToolTile& k : kTiles)
        if (std::find(k.kinds, k.kinds + k.n, kind) != k.kinds + k.n) return k;
    return kTiles[0];
}

bool Sized(int kind) { return kind != kSelect && kind != kCrop && kind != kSpot && kind != kCover; }

bool Same(Color a, Color b) { return std::lround(a.r * 255) == std::lround(b.r * 255) && std::lround(a.g * 255) == std::lround(b.g * 255) && std::lround(a.b * 255) == std::lround(b.b * 255); }

void ToolIcon(Canvas& c, int tool, D2D1_POINT_2F o, float s, Color ink) { // drawn: the font's subset has none of these
    float h = s / 2;
    switch (tool) {
    case kSelect: // a pointer
        c.Line({o.x - h * 0.5f, o.y - h}, {o.x - h * 0.5f, o.y + h * 0.7f}, ink, kStroke);
        c.Line({o.x - h * 0.5f, o.y - h}, {o.x + h * 0.7f, o.y + h * 0.25f}, ink, kStroke);
        c.Line({o.x - h * 0.5f, o.y + h * 0.7f}, {o.x - h * 0.05f, o.y + h * 0.25f}, ink, kStroke);
        c.Line({o.x - h * 0.05f, o.y + h * 0.25f}, {o.x + h * 0.7f, o.y + h * 0.25f}, ink, kStroke);
        c.Line({o.x - h * 0.05f, o.y + h * 0.25f}, {o.x + h * 0.4f, o.y + h}, ink, kStroke);
        break;
    case kCrop:
        c.Line({o.x - h * 0.55f, o.y - h}, {o.x - h * 0.55f, o.y + h * 0.55f}, ink, kStroke);
        c.Line({o.x - h * 0.55f, o.y + h * 0.55f}, {o.x + h, o.y + h * 0.55f}, ink, kStroke);
        c.Line({o.x - h, o.y - h * 0.55f}, {o.x + h * 0.55f, o.y - h * 0.55f}, ink, kStroke);
        c.Line({o.x + h * 0.55f, o.y - h * 0.55f}, {o.x + h * 0.55f, o.y + h}, ink, kStroke);
        break;
    case kPen:
        c.Line({o.x - h * 0.8f, o.y + h * 0.8f}, {o.x + h * 0.6f, o.y - h * 0.6f}, ink, kStroke * 1.2f);
        c.Line({o.x + h * 0.35f, o.y - h * 0.85f}, {o.x + h * 0.85f, o.y - h * 0.35f}, ink, kStroke * 1.2f);
        c.Dot({o.x - h * 0.85f, o.y + h * 0.85f}, 1.6f, ink);
        break;
    case kMarker:
        c.Line({o.x - h * 0.7f, o.y + h * 0.3f}, {o.x + h * 0.7f, o.y - h * 0.3f}, ink.Alpha(0.55f), s * 0.36f);
        c.Line({o.x - h * 0.9f, o.y + h * 0.95f}, {o.x + h * 0.9f, o.y + h * 0.95f}, ink, kStroke);
        break;
    case kArrow:
        c.Line({o.x - h * 0.8f, o.y + h * 0.8f}, {o.x + h * 0.75f, o.y - h * 0.75f}, ink, kStroke);
        c.Line({o.x + h * 0.8f, o.y - h * 0.8f}, {o.x + h * 0.8f, o.y - h * 0.05f}, ink, kStroke);
        c.Line({o.x + h * 0.8f, o.y - h * 0.8f}, {o.x + h * 0.05f, o.y - h * 0.8f}, ink, kStroke);
        break;
    case kLine: c.Line({o.x - h * 0.8f, o.y + h * 0.8f}, {o.x + h * 0.8f, o.y - h * 0.8f}, ink, kStroke); break;
    case kRect: c.Stroke({o.x - h * 0.85f, o.y - h * 0.65f, o.x + h * 0.85f, o.y + h * 0.65f}, 2, ink, kStroke); break;
    case kEllipse: c.Ring(o, h * 0.82f, ink, kStroke); break;
    case kText: c.Text(L"T", {o.x - h, o.y - h - 1, o.x + h, o.y + h}, Weight::Semi, s * 1.05f, ink, Align::Center); break;
    case kBlur:
        for (int i = 0; i < 3; ++i) c.Dot({o.x - h * 0.6f + i * h * 0.6f, o.y}, 1.6f + i * 0.9f, ink.Alpha(0.45f + i * 0.25f));
        c.Ring(o, h * 0.95f, ink.Alpha(0.5f), 1.2f);
        break;
    case kPixel: {
        float k = s * 0.3f;
        for (int y = 0; y < 3; ++y)
            for (int x = 0; x < 3; ++x)
                if ((x + y) % 2 == 0) c.Fill({o.x - 1.5f * k + x * k, o.y - 1.5f * k + y * k, o.x - 0.5f * k + x * k, o.y - 0.5f * k + y * k}, 0.5f, ink);
        c.Stroke({o.x - 1.5f * k, o.y - 1.5f * k, o.x + 1.5f * k, o.y + 1.5f * k}, 1, ink.Alpha(0.6f), 1);
        break;
    }
    case kNumber:
        c.Ring(o, h * 0.9f, ink, kStroke);
        c.Text(L"1", {o.x - h, o.y - h, o.x + h, o.y + h}, Weight::Semi, s * 0.7f, ink, Align::Center);
        break;
    case kCover: c.Fill({o.x - h * 0.9f, o.y - h * 0.6f, o.x + h * 0.9f, o.y + h * 0.6f}, 2.5f, ink); break;
    case kSpot:
        c.Ring(o, h * 0.6f, ink, kStroke);
        for (int i = 0; i < 8; ++i) {
            float a = (float)i * kPi / 4;
            c.Line({o.x + std::cos(a) * h * 0.82f, o.y + std::sin(a) * h * 0.82f}, {o.x + std::cos(a) * h, o.y + std::sin(a) * h}, ink, 1.3f);
        }
        break;
    }
}

float Divide(Canvas& c, const Theme& t, float x, float mid) { // a hairline between two groups; gives back where the next one starts
    c.Line({x, mid - 14}, {x, mid + 14}, t.line, 1, false);
    return x + kAfter;
}

}

void ShotEditor::Tip(Bar& b, const D2D1_RECT_F& r, const std::wstring& text) const {
    if (!b.in.down && Inside(r, b.in.mouse)) b.tipNow = text, b.tipRect = r;
}

void ShotEditor::DrawTip(Bar& b, const Theme& t, bool below) {
    if (b.tipNow != b.tipWas) b.tipWas = b.tipNow, b.tipSince = b.ui.Now();
    const bool asks = !b.tipNow.empty() && (below || said.empty()); // a word about what just happened sits in the same place, and goes first
    const bool show = asks && b.ui.Now() - b.tipSince >= kTipDelay;
    if (show) b.tipText = b.tipNow, b.tipAt = b.tipRect;
    if (asks && !show) b.ui.Wake(); // the moment runs out with the mouse still
    const float a = b.ui.Smooth(Ui::Id("se.tip"), show ? 1.0f : 0, w::kPopFade);
    if (a < 0.01f || b.tipText.empty()) return;
    Canvas& c = *canvas;
    const float wide = (std::min)(c.Measure(b.tipText, Weight::Regular, 12) + kTipSlack + 2 * kTipPad, W - 2 * kTipEdge);
    const float y = below ? kToolBarTop + kToolBarH + kTipGap - (1 - a) * 4 : H - kStyleBottom - kStyleH - kTipGap - kTipH + (1 - a) * 4; // out of its bar
    const D2D1_RECT_F r = Rect((std::clamp)((b.tipAt.left + b.tipAt.right - wide) / 2, kTipEdge, W - kTipEdge - wide), y, wide, kTipH);
    w::Pop(c, t, r, kTipH / 2, a);
    c.Text(b.tipText, Inset(r, kTipPad, 0), Weight::Regular, 12, t.text.Alpha(a), Align::Center);
}

bool ShotEditor::DrawTool(Bar& b, const Theme& t, uint32_t id, const D2D1_RECT_F& r, int which, bool on) {
    Canvas& c = *canvas;
    const D2D1_RECT_F in = Inset(r, 2, 0);
    const Ui::Hit h = b.ui.Button(id, in);
    b.ui.Name(kToolNames[which]);
    b.ui.Mark(Ui::Role::Toggle, on);
    const float lit = b.ui.Smooth(id + 1, h.hover ? 1.0f : 0, 18), round = (std::min)(Width(in), Height(in)) / 2;
    if (on) c.Fill(in, round, t.accent);
    else if (lit > 0.01f) c.Fill(in, round, t.track.Alpha(lit));
    ToolIcon(c, which, {(r.left + r.right) / 2, (r.top + r.bottom) / 2}, kToolIcon, on ? t.onAccent : t.text);
    Tip(b, in, std::wstring(kToolNames[which]) + L" (" + kToolKeys[which] + L")  ·  " + kToolHints[which]);
    return h.clicked;
}

void ShotEditor::DrawTools(Bar& b, const Theme& t) {
    Canvas& c = *canvas;
    const float wide = (float)(kTileN + 2) * kToolBtn + kBreak + 2 * kToolPad; // the two past the tools: the backdrop and the light
    const D2D1_RECT_F at = {(W - wide) / 2, kToolBarTop, (W + wide) / 2, kToolBarTop + kToolBarH};
    c.Fill({at.left, at.top + 3, at.right, at.bottom + 5}, kToolR, Color{0, 0, 0, 0.22f});
    c.Fill(at, kToolR, t.cardHi.Mix(t.bg, 0.35f).Alpha(1));
    c.StrokeV(at, kToolR, t.hairTop, t.hairBot, 1);
    float x = at.left + kToolPad;
    const ToolTile& used = TileOf(tool);
    for (int i = 0; i < kTileN; ++i, x += kToolBtn) {
        const ToolTile& k = kTiles[i];
        const bool on = &k == &used;
        const int which = on ? tool : k.kinds[0]; // it shows the one in use
        const bool hit = DrawTool(b, t, Ui::Id("se.tool", i), {x, at.top + kToolPad, x + kToolBtn, at.bottom - kToolPad}, which, on);
        b.ui.Name(k.n > 1 ? std::wstring(k.name) + L": " + kToolNames[which] : kToolNames[which]);
        if (hit) Choose(which);
    }
    const float mid = (at.top + at.bottom) / 2;
    c.Line({x + kBreak / 2, mid - 14}, {x + kBreak / 2, mid + 14}, t.line, 1, false);
    x += kBreak;
    DrawBackdrop(b, t, {x, at.top + kToolPad, x + kToolBtn, at.bottom - kToolPad});
    x += kToolBtn;
    DrawLightTile(b, t, {x, at.top + kToolPad, x + kToolBtn, at.bottom - kToolPad});
}

void ShotEditor::DrawLightTile(Bar& b, const Theme& t, const D2D1_RECT_F& tile) {
    Canvas& c = *canvas;
    const D2D1_RECT_F in = Inset(tile, 2, 0);
    const uint32_t id = Ui::Id("se.light");
    const Ui::Hit h = b.ui.Button(id, in);
    b.ui.Name(L"Light and colour");
    b.ui.Mark(Ui::Role::Toggle, lightOpen);
    const float lit = b.ui.Smooth(id + 1, h.hover ? 1.0f : 0, 18);
    if (lightOpen) c.Fill(in, Width(in) / 2, t.accent);
    else if (lit > 0.01f) c.Fill(in, Width(in) / 2, t.track.Alpha(lit));
    const bool changed = !grade::Plain(now.light);
    c.Icon(glyph::Tune, {(tile.left + tile.right) / 2, (tile.top + tile.bottom) / 2}, kToolIcon + 2, lightOpen ? t.onAccent : changed ? t.accentHi : t.text); // lit while the picture's light is changed
    Tip(b, in, L"Light and colour (E)  ·  Hold \\ to see the picture as it came");
    if (h.clicked) OpenLight(!lightOpen);
}

void ShotEditor::DrawPanel(Bar& b, const Theme& t) {
    const D2D1_RECT_F k = shot::Kept(now, *pic);
    const shot::Levels::Level l = easel->Few(LightPanel::kFew * pic->w * pic->h / (std::max)((double)(k.right - k.left) * (k.bottom - k.top), 1.0)); // a small part wants a bigger copy
    const float sx = (float)l.w / (float)pic->w, sy = (float)l.h / (float)pic->h;
    grade::Pixels few;
    few.w = l.w, few.h = l.h, few.px = l.px, few.pitch = (size_t)l.w * 4;
    light.Of(few, {k.left * sx, k.top * sy, k.right * sx, k.bottom * sy});
    Relight(light.Draw(b.ui, t, PanelAt(), now.light));
}

void ShotEditor::DrawBackdrop(Bar& b, const Theme& t, const D2D1_RECT_F& tile) { // off, then each gradient in turn
    Canvas& c = *canvas;
    const D2D1_RECT_F in = Inset(tile, 2, 0);
    const uint32_t id = Ui::Id("se.back");
    const Ui::Hit h = b.ui.Button(id, in);
    b.ui.Name(L"Backdrop");
    b.ui.Mark(Ui::Role::Toggle, now.backdrop != 0);
    const float lit = b.ui.Smooth(id + 1, h.hover ? 1.0f : 0, 18);
    if (lit > 0.01f) c.Fill(in, Width(in) / 2, t.track.Alpha(lit));
    const D2D1_POINT_2F o = {(tile.left + tile.right) / 2, (tile.top + tile.bottom) / 2};
    const D2D1_RECT_F r = {o.x - kBackSwatch / 2, o.y - kBackSwatch / 2, o.x + kBackSwatch / 2, o.y + kBackSwatch / 2};
    if (now.backdrop) {
        const uint32_t* g = kBackdrops[(now.backdrop - 1) % kBackdropN];
        c.FillH(r, 7, Color::Rgb(g[0]), Color::Rgb(g[1]));
        c.Fill(Inset(r, 6, 6), 2, Color{1, 1, 1, 0.9f}); // the picture on it
    } else {
        c.Stroke(Inset(r, 1, 1), 6, t.text, 1.5f);
        c.Stroke(Inset(r, 7, 7), 1.5f, t.text, 1.5f);
    }
    Tip(b, in, L"Backdrop (G)  ·  Puts a colourful edge round the picture, another each time, then none");
    if (h.clicked) NextBackdrop();
}

float ShotEditor::DrawKinds(Bar& b, const Theme& t, float x, float mid) {
    const int shown = Shows();
    const ToolTile& k = TileOf(shown);
    if (k.n < 2) return x;
    const float side = W < kNarrow ? kTightKind : kKindBtn;
    for (int i = 0; i < k.n; ++i, x += side)
        if (DrawTool(b, t, Ui::Id("se.kind", k.kinds[i]), {x, mid - side / 2 + 1, x + side, mid + side / 2 - 1}, k.kinds[i], k.kinds[i] == shown)) Kind(k.kinds[i]);
    return Inked(shown) || Sized(shown) ? Divide(*canvas, t, x + kSwatchGap, mid) : x;
}

float ShotEditor::DrawSwatches(Bar& b, const Theme& t, float x, float mid) {
    Canvas& c = *canvas;
    static_assert(std::size(kColourNames) == std::size(kPalette) + 1);
    const int shown = Shows();
    if (!Inked(shown)) return x;
    const bool picks = Picked();
    const Color its = picks ? now.marks[(size_t)selected]->col : Ink(); // before anything here changes it
    const float gap = W < kNarrow ? kTightGap : kSwatchGap;
    for (int i = 0; i < kColours + (hasPicked ? 1 : 0); ++i) { // the palette, then the colour taken off the picture
        if (i == kColours) x += 4; // the picked one stands a little apart
        const D2D1_POINT_2F o = {x + kSwatch / 2, mid};
        const float reach = kSwatch / 2 + (std::min)(gap / 2, 3.0f);
        const D2D1_RECT_F r = {o.x - reach, mid - reach, o.x + reach, mid + reach};
        const Color col = i < kColours ? Color::Rgb(kPalette[i]) : picked;
        const bool on = picks ? Same(col, its) : colour == i;
        const Ui::Hit h = b.ui.Button(Ui::Id("se.col", i), r);
        b.ui.Name(kColourNames[i]);
        b.ui.Mark(Ui::Role::Toggle, on);
        Tip(b, r, i < kColours ? std::wstring(kColourNames[i]) : L"Picked colour (I)  ·  Press I over the picture to take another");
        if (on) c.Ring(o, kSwatch / 2 + (gap > 5 ? 3.5f : 2), t.accentHi, 2);
        c.Dot(o, kSwatch / 2 * (h.hover ? 1.1f : 1.0f) - (on && gap <= 5 ? 2 : 0), col);
        c.Ring(o, kSwatch / 2, Color{1, 1, 1, 0.18f}, 1);
        if (h.clicked) Colour(i);
        x += kSwatch + gap;
    }
    return Sized(shown) ? Divide(c, t, x, mid) : x;
}

float ShotEditor::DrawSizes(Bar& b, const Theme& t, float x, float mid) {
    Canvas& c = *canvas;
    static_assert((int)std::size(kSizeNames) == kSizes);
    if (!Sized(Shows())) return x;
    const int its = Picked() ? SizeOf(*now.marks[(size_t)selected]) : size;
    for (int i = 0; i < kSizes; ++i) {
        const D2D1_RECT_F r = {x, mid - kSizeDot / 2, x + kSizeDot, mid + kSizeDot / 2}, round = Inset(r, -2, -2);
        const Ui::Hit h = b.ui.Button(Ui::Id("se.size", i), round);
        b.ui.Name(kSizeNames[i]);
        b.ui.Mark(Ui::Role::Toggle, its == i);
        Tip(b, round, kSizeNames[i]);
        if (its == i) c.Fill(round, kSizeDot / 2 + 2, t.accent.Alpha(0.25f));
        else if (h.hover) c.Fill(round, kSizeDot / 2 + 2, t.track);
        c.Dot({(r.left + r.right) / 2, mid}, 2.5f + (float)i * 2.5f, t.text);
        if (h.clicked) Size(i);
        x += kSizeDot + (W < kNarrow ? kTightGap : kSizeGap);
    }
    return x;
}

float ShotEditor::DrawActs(Bar& b, const Theme& t, const D2D1_RECT_F& at) {
    Canvas& c = *canvas;
    const bool narrow = W < kNarrow;
    const float mid = (at.top + at.bottom) / 2;
    float rx = at.right - kActEdge;
    const float actW = narrow ? kActMinW : (std::clamp)((rx - at.left - kLeftMost - kActBreak - (float)kIcons * (kIconBtn + kIconGap)) / (float)kActs - kActGap, kActMinW, kActW);
    auto act = [&](const char* id, const wchar_t* label, const wchar_t* tip, int icon, bool primary) { // icon: what it is on a narrow screen; 0 keeps its word
        const bool bare = narrow && icon;
        rx -= bare ? kIconBtn : actW;
        const D2D1_RECT_F r = {rx, mid - kActH / 2, rx + (bare ? kIconBtn : actW), mid + kActH / 2};
        const bool hit = sheet::Act(b.ui, t, Ui::Id(id), r, bare ? L"" : label, primary, false, true);
        b.ui.Name(label);
        if (bare) c.Icon(icon, {(r.left + r.right) / 2, mid}, kActIcon, primary ? t.onAccent : t.text);
        Tip(b, r, tip);
        rx -= kActGap;
        return hit;
    };
    if (act("se.done", L"Done", L"Close the editor  ·  Esc", 0, false)) { // all of these after the frame: a dialog or a close never comes in the middle of one
        if (pending) leaving = true; // what's waiting for the worker isn't forgotten
        else pending = kPendDone;
    }
    if (act("se.save", L"Save", L"Save  ·  Ctrl+S", glyph::Drop, true)) pending = kPendSave;
    if (act("se.saveas", L"Save as…", L"Save as another file  ·  Ctrl+Shift+S", 0, false)) pending = kPendSaveAs;
    if (act("se.copy", L"Copy", L"Copy the picture  ·  Ctrl+C", glyph::Copy, false)) pending = kPendCopy;
    rx -= kActBreak;
    auto icon = [&](const char* id, const wchar_t* label, const wchar_t* name, const wchar_t* tip, bool live) {
        rx -= kIconBtn;
        const D2D1_RECT_F r = {rx, mid - kIconBtn / 2, rx + kIconBtn, mid + kIconBtn / 2};
        const Ui::Hit h = live ? b.ui.Button(Ui::Id(id), r) : Ui::Hit{};
        if (live) b.ui.Name(name), Tip(b, r, tip);
        if (h.hover) c.Fill(r, kIconBtn / 2, t.track);
        c.Text(label, r, Weight::Medium, 17, live ? t.text : t.textLow, Align::Center);
        rx -= kIconGap;
        return h.clicked;
    };
    const bool redo = icon("se.redo", L"↷", L"Redo", L"Redo  ·  Ctrl+Y", steps.CanRedo()), undo = icon("se.undo", L"↶", L"Undo", L"Undo  ·  Ctrl+Z", steps.CanUndo() || nudging);
    if (redo) Redo();
    if (undo) Undo();
    return rx;
}

void ShotEditor::DrawStyle(Bar& b, const Theme& t) { // what the tool or the picked mark can be on the left, what to do with the picture on the right
    Canvas& c = *canvas;
    const D2D1_RECT_F at = {kSide, H - kStyleBottom - kStyleH, W - kSide, H - kStyleBottom};
    c.Fill({at.left, at.top + 3, at.right, at.bottom + 5}, kStyleH / 2, Color{0, 0, 0, 0.2f});
    c.Fill(at, kStyleH / 2, t.cardHi.Mix(t.bg, 0.35f).Alpha(1));
    c.StrokeV(at, kStyleH / 2, t.hairTop, t.hairBot, 1);
    const float mid = (at.top + at.bottom) / 2;
    float x = DrawKinds(b, t, at.left + kStyleIn, mid);
    x = DrawSwatches(b, t, x, mid);
    x = DrawSizes(b, t, x, mid);
    const float rx = DrawActs(b, t, at);
    wchar_t info[64];
    const D2D1_RECT_F k = shot::Kept(now, *pic);
    shownPct = (int)std::lround(goal.zoom * 100); // where it's going: the number doesn't race
    swprintf_s(info, L"%d × %d  ·  %d%%", (int)(k.right - k.left), (int)(k.bottom - k.top), shownPct);
    const float iw = c.Measure(info, Weight::Regular, 11.5f);
    if (x + 20 < rx - iw) c.Text(info, {rx - iw - 12 - kInfoSlack, at.top, rx - 12, at.bottom}, Weight::Regular, 11.5f, t.textDim, Align::Right); // slack: a box exactly the measured width trims its end
}

void ShotEditor::DrawSaid(const Theme& t) {
    if (said.empty()) return;
    Canvas& c = *canvas;
    const float w = c.Measure(said, Weight::Medium, 12.5f) + 36, bottom = H - kStyleBottom - kStyleH - kSaidGap;
    const D2D1_RECT_F r = {(W - w) / 2, bottom - kSaidH, (W + w) / 2, bottom};
    c.Fill(r, kSaidH / 2, t.accent);
    c.Text(said, r, Weight::Medium, 12.5f, t.onAccent, Align::Center);
}
