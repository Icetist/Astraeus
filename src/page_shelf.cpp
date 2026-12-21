// The shelf: whatever was dropped on the island and, when switched on, everything copied. Cards newest first, pinned ones on top of
// each filter. Tap a card to copy it, right-click for the rest, carry one onto another to stack them, out of the panel to drop it anywhere.
#include <windows.h>
#include <shellapi.h>

#include <cmath>
#include <thread>

#include "anim.h"
#include "shelf_ui.h"

using namespace shelfui;

namespace {

bool RecycleCard(Model& m, uint64_t id);

constexpr float kRowH = 30; // the search field and the clear button
constexpr float kChipH = 26;
constexpr float kSearchW = 210; // a wide panel: the search beside the filters
constexpr float kClearW = 66;
constexpr float kChipPadMin = 10, kChipPadMax = 22, kChipGap = 6;
constexpr float kCardMin = 132, kCardH = 116, kCardTallH = 124;
constexpr float kHeadH = 22; // the pinned and recent labels
constexpr float kBtn = 24; // a card's hover buttons
constexpr double kCopiedSec = 1.4; // the tick that says it's on the clipboard
constexpr double kAgeEvery = 1.0; // seconds between auto-delete looks while the page shows
constexpr float kGhostW = 150, kGhostH = 40; // a carried card under the mouse
constexpr float kToastH = 30, kUndoW = 58; // the word at the bottom, and the button on it
constexpr float kPreviewLift = 44, kNoteLift = 56; // it stays off an open card's buttons and the note being typed
constexpr float kOutSlack = 8; // past the page this far while carrying: the drag leaves the panel
const wchar_t* const kFilters[] = {L"All", L"Text", L"Links", L"Images", L"Files", L"Colors", L"Code"};
constexpr int kFilterN = (int)(sizeof(kFilters) / sizeof(kFilters[0]));

void Refilter(View& v, Model& m) { // only when the shelf, the filter or the search changed
    if (v.seenVer == m.shelf.Version() && v.seenFilter == v.filter && v.seenQuery == m.shelfQuery) return;
    v.seenVer = m.shelf.Version();
    v.seenFilter = v.filter;
    v.seenQuery = m.shelfQuery;
    v.pinned.clear();
    v.recent.clear();
    const auto& items = m.shelf.Items();
    for (size_t i = 0; i < items.size(); ++i)
        if (Matches(items[i], v.filter, m.shelfQuery)) (items[i].pinned ? v.pinned : v.recent).push_back(i);
}

void SearchField(PageCtx& p, const D2D1_RECT_F& r, bool live) {
    Ui& ui = p.ui;
    Canvas& c = ui.C();
    const Theme& t = p.shell;
    Model& m = p.m;
    bool focus = m.shelfField == Model::kShelfSearch;
    bool clear = !m.shelfQuery.empty();
    D2D1_RECT_F field = {r.left, r.top, r.right - (clear ? 30 : 0), r.bottom};
    Ui::Hit h = live ? ui.Button(Ui::Id("sh.search"), field) : Ui::Hit{};
    float rad = Height(r) / 2;
    c.Fill(r, rad, t.track.Alpha(0.7f));
    c.Stroke(r, rad, focus ? t.accent : h.hover ? t.text.Alpha(0.4f) : t.hairTop, focus ? 1.5f : 1);
    c.Icon(kSearchGlyph, {r.left + 15, (r.top + r.bottom) / 2}, 16, focus ? t.accentHi : t.textDim);
    D2D1_RECT_F text = {r.left + 30, r.top, field.right - 8, r.bottom};
    if (focus) {
        float w = m.shelfQuery.empty() ? 0 : c.TextOnce(m.shelfQuery, text, Weight::Regular, 12, t.text); // typed text isn't cached
        if (std::fmod(ui.Now(), 1.0) < 0.55) c.Line({text.left + w + 1.5f, r.top + 8}, {text.left + w + 1.5f, r.bottom - 8}, t.text, 1.5f); // caret
        ui.KeepAlive();
        if (ui.In().pressed && !Inside(r, ui.In().mouse)) m.shelfField = Model::kShelfNone; // clicked away: the search stays, the keyboard goes back
    } else {
        c.Text(clear ? m.shelfQuery : L"Search", text, Weight::Regular, 12, clear ? t.text : t.textLow);
    }
    if (h.clicked && !focus) {
        if (m.shelfField == Model::kShelfNote) m.CommitShelfNote();
        m.shelfField = Model::kShelfSearch;
    }
    if (clear && w::IconBtn(ui, t, Ui::Id("sh.search.x"), {r.right - 15, (r.top + r.bottom) / 2}, 26, glyph::Close, 15, live)) m.shelfQuery.clear();
}

float ChipsWidth(Canvas& c, float pad) {
    float w = (kFilterN - 1) * kChipGap;
    for (const wchar_t* f : kFilters) w += c.Measure(f, Weight::Medium, 11.5f) + 2 * pad;
    return w;
}

void Filters(PageCtx& p, const D2D1_RECT_F& r, bool live) {
    Ui& ui = p.ui;
    Canvas& c = ui.C();
    View& v = V();
    float text = ChipsWidth(c, 0);
    float pad = (std::clamp)((Width(r) - text) / (2 * kFilterN), kChipPadMin, kChipPadMax); // as roomy as the row allows
    float x = r.left;
    for (int i = 0; i < kFilterN; ++i) {
        float w = c.Measure(kFilters[i], Weight::Medium, 11.5f) + 2 * pad;
        if (w::Chip(ui, p.shell, Ui::Id("sh.filter", i), Rect(x, r.top, w, Height(r)), kFilters[i], v.filter == i) && live) {
            v.filter = i;
            v.scroll = 0;
        }
        x += w + kChipGap;
    }
}

void HoverButtons(PageCtx& p, const D2D1_RECT_F& r, const sys::ShelfItem& it, const Ui::Hit& xh, const Ui::Hit& oh) {
    Canvas& c = p.ui.C();
    const Theme& t = p.shell;
    D2D1_POINT_2F xc = {r.right - 16, r.top + 16}, oc = {r.right - 16, r.bottom - 16};
    bool art = it.kind == sys::ShelfKind::Image;
    Color back = art ? Color{0, 0, 0, 0.5f} : t.track.Alpha(0.9f);
    c.Dot(xc, 11, back);
    c.Icon(glyph::Close, xc, 14, (art ? Color{1, 1, 1, 0.8f} : t.textDim).Mix(art ? Color{1, 1, 1, 1} : t.text, xh.hover ? 1.0f : 0));
    c.Dot(oc, 11, oh.hover ? t.accent : back);
    c.Icon(kOpenGlyph, oc, 16, oh.hover ? t.onAccent : art ? Color{1, 1, 1, 0.9f} : t.textDim);
}

bool Slot(PageCtx& p, const D2D1_RECT_F& r, const D2D1_RECT_F& view, const sys::ShelfItem& it, bool live, uint64_t& target) { // false once the card is gone
    Ui& ui = p.ui;
    Canvas& c = ui.C();
    const Theme& t = p.shell;
    Model& m = p.m;
    View& v = V();
    uint32_t id = Ui::Id("sh.card", (int)it.id);
    D2D1_POINT_2F ms = ui.In().mouse, ps = ui.In().pressPos;
    D2D1_RECT_F seen = {r.left, (std::max)(r.top, view.top), r.right, (std::min)(r.bottom, view.bottom)}; // only the part in view takes clicks
    bool over = live && !v.carry && Inside(seen, ms);
    D2D1_RECT_F xr = Rect(r.right - 16 - kBtn / 2, r.top + 16 - kBtn / 2, kBtn, kBtn), orr = Rect(r.right - 16 - kBtn / 2, r.bottom - 16 - kBtn / 2, kBtn, kBtn);
    Ui::Hit xh = over && Inside(view, {xr.left, xr.top}) ? ui.Button(Ui::Id("sh.x", (int)it.id), xr) : Ui::Hit{}; // first, so a press on them isn't the card's
    Ui::Hit oh = over && Inside(view, {orr.right - 1, orr.bottom - 1}) ? ui.Button(Ui::Id("sh.open", (int)it.id), orr) : Ui::Hit{};
    Ui::Hit h = live ? ui.Button(id, seen) : Ui::Hit{};
    h.hover = h.hover && !xh.hover && !oh.hover;
    if (ui.IsActive(id) && ui.In().down && !v.carried && std::hypot(ms.x - ps.x, ms.y - ps.y) > kDragStart) {
        v.carry = it.id; // carried inside the panel first: onto another card it stacks, out of the panel it drops anywhere
        v.carried = true;
    }
    bool aimed = v.carry && v.carrySlot < 0 && v.carry != it.id && Inside(seen, ms) && m.shelf.CanMerge(v.carry, it.id);
    if (aimed) target = it.id;
    float hover = ui.Smooth(id + 1, h.hover || (ui.IsActive(id) && !v.carry) ? 1.0f : 0, 16);
    float press = ui.Smooth(id + 2, h.down && !v.carried ? 1.0f : 0, 26);
    D2D1_RECT_F body = Inset(r, 1.5f * press, 1.5f * press);
    Card(p, body, it, hover, aimed);
    if (it.textCut) { // said on the card: this isn't all that was copied
        constexpr float kW = 124, kH = 18, kUp = 28;
        D2D1_RECT_F chip = Rect(body.left + 8, body.bottom - kUp - kH, (std::min)(kW, Width(body) - 16), kH);
        Color back = t.accent;
        back.a = 1;
        c.Fill(chip, kH / 2, back);
        c.Text(L"Only the first 16 MB", chip, Weight::Medium, 10, t.onAccent, Align::Center);
    }
    if (v.carry == it.id) c.Fill(body, kRadius, t.card.Alpha(0.6f)); // its place, while it's carried
    if (v.copiedId == it.id && ui.Now() - v.copiedAt < kCopiedSec) { // a tick while it's fresh on the clipboard
        D2D1_POINT_2F o = {(r.left + r.right) / 2, (r.top + r.bottom) / 2};
        c.Dot(o, 20, t.accent);
        c.Icon(glyph::Check, o, 22, t.onAccent, true);
        ui.KeepAlive();
    }
    if (over || xh.hover || oh.hover) HoverButtons(p, r, it, xh, oh);
    if (xh.clicked) {
        if (v.preview == it.id) v.preview = 0;
        m.shelf.Remove(it.id); // the card goes; a file stays where it was
        ui.Wake();
        return false;
    }
    if (oh.clicked) {
        v.preview = it.id;
        v.picks.assign(it.files.size(), false);
        v.pvScroll = 0;
    }
    if (h.clicked && !v.carried) Do(p, it.id, kCopy);
    if (live && !v.carry && ui.RClick(seen)) {
        v.menu = it.id;
        v.clearMenu = v.convMenu = false;
        v.front = it.HasFiles() ? sys::FileJob::FrontFolder(nullptr) : L""; // asked once, as it opens: the window behind may change after
        v.menuAt = ms;
        v.menuSince = ui.Now();
    }
    return true;
}

void Grid(PageCtx& p, const D2D1_RECT_F& view, bool live) {
    Ui& ui = p.ui;
    Canvas& c = ui.C();
    const Theme& t = p.shell;
    Model& m = p.m;
    View& v = V();
    const auto& items = m.shelf.Items();
    bool tall = Height(p.area) > Width(p.area);
    int cols = tall ? 2 : (std::max)(2, (int)((Width(view) + kGap) / (kCardMin + kGap)));
    float cw = (Width(view) - (cols - 1) * kGap) / cols, ch = tall ? kCardTallH : kCardH;
    auto rows = [&](size_t n) { return (float)((n + cols - 1) / cols); };
    bool heads = !v.pinned.empty();
    float content = (heads ? kHeadH + rows(v.pinned.size()) * (ch + kGap) + (v.recent.empty() ? 0 : kHeadH) : 0) + rows(v.recent.size()) * (ch + kGap) - kGap;
    float off = sheet::Scroll(ui, "sh.scroll", v.scroll, view, content, live);
    c.PushClip({view.left - 4, view.top, view.right + 4, view.bottom});
    float y = view.top - off;
    uint64_t target = 0;
    bool alive = true;
    auto section = [&](const std::vector<size_t>& list, const wchar_t* label) {
        if (heads && !list.empty()) {
            if (y + kHeadH > view.top) c.TextSp(label, Rect(view.left + 4, y + 4, 160, 14), Weight::Medium, 10, t.textLow, 1.4f);
            y += kHeadH;
        }
        for (size_t k = 0; k < list.size() && alive; ++k) {
            D2D1_RECT_F r = Rect(view.left + (k % cols) * (cw + kGap), y + (k / cols) * (ch + kGap), cw, ch);
            if (r.bottom < view.top || r.top > view.bottom) continue; // out of view: not drawn, not asked for its preview
            if (list[k] < items.size()) alive = Slot(p, r, view, items[list[k]], live, target);
        }
        y += rows(list.size()) * (ch + kGap);
    };
    section(v.pinned, L"PINNED");
    if (alive) section(v.recent, L"RECENT");
    c.PopClip();
    sheet::Fades(c, t, view, off, content);
    if (!alive || v.carrySlot >= 0) return; // one went: the rest moves up next frame; a file carried out of the open stack is the preview's
    const float* z = m.binZone;
    if (v.carry && ui.In().released && z[2] > z[0] && Inside({z[0], z[1], z[2], z[3]}, ui.In().mouse)) { // let go on the bin: its files are recycled, the card goes
        Toast(v, ui.Now(), RecycleCard(m, v.carry) ? L"Sent to the Recycle Bin" : L"Taken off the shelf");
        v.carry = 0;
        return;
    }
    if (v.carry && ui.In().released) { // let go inside the panel: onto a card it stacks, anywhere else nothing happens
        if (target && m.shelf.Merge(v.carry, target)) Toast(v, ui.Now(), L"Stacked");
        v.carry = 0;
    } else if (v.carry && ui.In().down && !Inside(Inset(p.area, -kOutSlack, -kOutSlack), ui.In().mouse)) {
        m.shelfDrag = v.carry; // out of the panel: the shell's drag takes over, after this frame
        m.shelfPicks.clear();
        v.carry = 0;
    }
}

void Ghost(PageCtx& p) { // the carried card, small, under the mouse
    View& v = V();
    const sys::ShelfItem* it = v.carry ? p.m.shelf.Find(v.carry) : nullptr;
    if (!it) return;
    bool file = v.carrySlot >= 0 && (size_t)v.carrySlot < it->files.size(); // one file out of an open stack
    Canvas& c = p.ui.C();
    const Theme& t = p.shell;
    D2D1_POINT_2F ms = p.ui.In().mouse;
    D2D1_RECT_F g = Rect(ms.x - kGhostW / 2, ms.y - kGhostH - 6, kGhostW, kGhostH);
    c.Fill(Inset(g, -2, -2), kGhostH / 2 + 2, Color{0, 0, 0, 0.18f});
    c.Fill(g, kGhostH / 2, t.cardHi.Mix(t.accent, 0.18f));
    c.Stroke(g, kGhostH / 2, t.accent.Alpha(0.7f), 1);
    c.Icon(file ? (it->kind == sys::ShelfKind::Image ? glyph::Image : glyph::File) : KindGlyph(*it), {g.left + 20, (g.top + g.bottom) / 2}, 17, t.accentHi);
    c.Text(file ? it->files[(size_t)v.carrySlot].name : it->Name(), Rect(g.left + 36, g.top, kGhostW - 48, kGhostH), Weight::Medium, 12, t.text);
    p.ui.Wake();
}

bool RecycleCard(Model& m, uint64_t id) { // a card's own files to the recycle bin, the card off the shelf; true when anything was recycled
    const sys::ShelfItem* it = m.shelf.Find(id);
    if (!it) return false;
    std::wstring list;
    std::vector<size_t> binned;
    for (size_t i = 0; i < it->files.size(); ++i) {
        const sys::ShelfFile& f = it->files[i];
        if (f.owned || f.path.empty() || sys::Shelf::Own(f.path)) continue; // the shelf's own copies aren't the user's files: they just go with the card
        list += f.path + L'\0';
        binned.push_back(i);
    }
    if (!binned.empty()) m.shelf.DropFiles(id, binned, false); // undone in the bin, not here
    m.shelf.Remove(id); // what only the shelf had can still come back
    if (list.empty()) return false;
    std::thread([list = list + L'\0'] { // windows' own engine: its prompts, undo from the bin, never gone for good
        HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        SHFILEOPSTRUCTW op = {};
        op.wFunc = FO_DELETE;
        op.pFrom = list.c_str();
        op.fFlags = FOF_ALLOWUNDO | FOF_WANTNUKEWARNING;
        SHFileOperationW(&op);
        if (SUCCEEDED(co)) CoUninitialize();
    }).detach();
    return true;
}

void Hot(PageCtx& p, const D2D1_RECT_F& grid) { // something is being carried over from outside: the shelf lights up to take it
    Ui& ui = p.ui;
    Canvas& c = ui.C();
    const Theme& t = p.shell;
    Model& m = p.m;
    bool card = V().carry && ui.In().down; // a shelf card picked up: the bin takes it too
    bool show = m.shelfHot || card;
    float hot = ui.Smooth(Ui::Id("sh.hot"), show ? 1.0f : 0, 14);
    if (!show) m.binZone[0] = m.binZone[1] = m.binZone[2] = m.binZone[3] = 0, m.binOver = false; // nothing carried: no bin to land in
    if (hot <= 0.01f) return;
    constexpr float kBinW = 170, kBinH = 58, kBinIn = 14; // files carried here go to the recycle bin instead
    D2D1_RECT_F zone = Rect(grid.right - kBinIn - kBinW, grid.bottom - kBinIn - kBinH, kBinW, kBinH);
    m.binZone[0] = zone.left, m.binZone[1] = zone.top, m.binZone[2] = zone.right, m.binZone[3] = zone.bottom;
    if (card) m.binOver = Inside(zone, ui.In().mouse);
    bool bin = m.binOver;
    if (m.shelfHot) { // from outside: the whole shelf lights up to take it
        c.PushClip(grid);
        c.Glow({(grid.left + grid.right) / 2, grid.bottom}, Width(grid) * 0.6f, Height(grid) * 0.9f, t.accent.Alpha((bin ? 0.08f : 0.22f) * hot));
        c.PopClip();
        c.Stroke(Inset(grid, 1, 1), 22, t.accent.Alpha((bin ? 0.3f : 0.8f) * hot), 2);
    }
    float over = ui.Smooth(Ui::Id("sh.bin"), bin ? 1.0f : 0, 18);
    const Color red = {0.93f, 0.33f, 0.36f, 1};
    c.Fill(zone, kBinH / 2, t.cardHi.Mix(red.Alpha(0.85f), over).Alpha(hot));
    c.Stroke(zone, kBinH / 2, red.Alpha((0.45f + 0.55f * over) * hot), 1.5f);
    c.Icon(glyph::Delete, {zone.left + 30, (zone.top + zone.bottom) / 2}, 22 + 4 * over, (over > 0.5f ? Color{1, 1, 1, 1} : red).Alpha(hot), over > 0.5f);
    c.Text(bin ? L"Let go to recycle" : L"Recycle Bin", {zone.left + 50, zone.top, zone.right - 10, zone.bottom}, Weight::Medium, 12.5f,
           (over > 0.5f ? Color{1, 1, 1, 1} : t.text).Alpha(hot));
}

constexpr float kJobW = 300, kJobH = 40, kJobStop = 26;

struct JobHits { // the progress pill's presses, taken before the cards under it can
    bool on = false;
    D2D1_RECT_F r{}, stop{};
    Ui::Hit x;
};

JobHits JobPress(PageCtx& p, bool take) {
    JobHits h;
    if (!p.m.fileJob.Busy() || !p.m.fileJob.Now().running) return h;
    h.on = true;
    h.r = Rect((p.area.left + p.area.right - kJobW) / 2, p.area.bottom - kJobH - 4, kJobW, kJobH);
    h.stop = Rect(h.r.right - kJobStop - 8, (h.r.top + h.r.bottom - kJobStop) / 2, kJobStop, kJobStop);
    if (!take) return h; // a menu over it takes the presses instead
    h.x = p.ui.Button(Ui::Id("sh.job.stop"), h.stop);
    p.ui.Button(Ui::Id("sh.job"), h.r); // the rest of the pill: nothing under it
    return h;
}

void JobPill(PageCtx& p, const JobHits& h) { // a copy, move, zip or convert under way: how far, and a way to stop it
    Model& m = p.m;
    if (!h.on) return;
    sys::FileJob::State s = m.fileJob.Now();
    Ui& ui = p.ui;
    Canvas& c = ui.C();
    const Theme& t = p.shell;
    constexpr float kBarH = 3, kPad = 16;
    static const wchar_t* const kVerbs[] = {L"Copying", L"Moving", L"Zipping", L"Converting"};
    float k = s.total ? (float)((double)s.bytes / (double)s.total) : 0;
    float shown = ui.Smooth(Ui::Id("sh.job.bar"), k, 10);
    const D2D1_RECT_F& r = h.r;
    c.Fill(Inset(r, -2, -2), kJobH / 2 + 2, Color{0, 0, 0, 0.18f});
    c.Fill(r, kJobH / 2, t.cardHi.Mix(t.bg, 0.2f).Alpha(1));
    c.Stroke(r, kJobH / 2, t.hairTop, 1);
    std::wstring line = kVerbs[(std::clamp)((int)s.kind, 0, 3)];
    if (s.count > 1) line += L" " + std::to_wstring((std::min)(s.files + 1, s.count)) + L" of " + std::to_wstring(s.count);
    else if (!s.now.empty()) line += L" " + s.now;
    line += L"  ·  " + std::to_wstring((int)(shown * 100 + 0.5f)) + L"%";
    c.Text(line, {r.left + kPad, r.top, h.stop.left - 6, r.bottom - kBarH}, Weight::Medium, 12, t.text);
    D2D1_RECT_F track = {r.left + kPad, r.bottom - 9, h.stop.left - 6, r.bottom - 9 + kBarH};
    c.Fill(track, kBarH / 2, t.track);
    c.Fill({track.left, track.top, track.left + (track.right - track.left) * shown, track.bottom}, kBarH / 2, t.accent);
    D2D1_POINT_2F o = {(h.stop.left + h.stop.right) / 2, (h.stop.top + h.stop.bottom) / 2};
    float hv = ui.Smooth(Ui::Id("sh.job.stop.h"), h.x.hover ? 1.0f : 0, 16);
    c.Dot(o, kJobStop / 2, sheet::kDanger.Alpha(0.22f * hv));
    c.Icon(glyph::Close, o, 14, t.textDim.Mix(sheet::kDanger, hv));
    if (h.x.clicked) m.fileJob.Cancel(); // what's done stays; a half-written file goes
    if (shown < k - 0.002f) ui.KeepAlive(); // the bar catches up between the worker's notices
}

struct ToastHits { // the word at the bottom, and undo on it while something can come back; pressed before the cards under it
    float a = 0;
    bool undo = false;
    D2D1_RECT_F r{}, btn{};
    Ui::Hit h;
};
std::wstring toastText; // kept while it fades
bool toastUndo = false;
uint64_t toastStep = 0; // the removal it last spoke of

ToastHits ToastPress(PageCtx& p, float lift, bool take) {
    View& v = V();
    Ui& ui = p.ui;
    ToastHits th;
    size_t n = p.m.shelf.Undoable();
    uint64_t step = p.m.shelf.UndoStep();
    if (step > toastStep) v.toast.clear(); // something was just removed: that's the news, not what came before
    toastStep = step;
    bool fresh = !v.toast.empty() && ui.Now() - v.toastAt <= kToastSec;
    if (fresh || n) {
        toastText = fresh ? v.toast : n == 1 ? std::wstring(L"Removed") : L"Removed " + std::to_wstring(n);
        toastUndo = n > 0;
    }
    if (fresh) ui.KeepAlive(); // till its time is up; with only undo showing nothing is drawn, the shelf's timer ends it
    th.a = ui.SmoothFrom(Ui::Id("sh.toast"), fresh || n ? 1.0f : 0, 0, 14);
    if (th.a <= 0.01f || toastText.empty()) {
        th.a = 0;
        return th;
    }
    constexpr float kToastSlack = 8, kBtnIn = 4; // a box exactly the measured width trims its end
    float undoW = toastUndo ? kUndoW + kBtnIn : 0;
    float w = (std::min)(ui.C().Measure(toastText, Weight::Medium, 12) + 40 + kToastSlack + undoW, Width(p.area)); // a long reason is cut, not spilled
    th.r = Rect((p.area.left + p.area.right - w) / 2, p.area.bottom - kToastH - 10 - lift, w, kToastH);
    th.btn = {th.r.right - undoW, th.r.top + kBtnIn, th.r.right - kBtnIn, th.r.bottom - kBtnIn};
    th.undo = toastUndo;
    if (!take || !n) return th;
    th.h = ui.Button(Ui::Id("sh.undo"), th.btn);
    ui.Name(L"Undo");
    return th;
}

void ToastPill(PageCtx& p, const ToastHits& th) {
    if (th.a <= 0) return;
    Canvas& c = p.ui.C();
    const Theme& t = p.shell;
    const D2D1_RECT_F& r = th.r;
    c.Fill(r, kToastH / 2, t.accent.Alpha(th.a));
    c.Icon(glyph::Check, {r.left + 18, (r.top + r.bottom) / 2}, 15, t.onAccent.Alpha(th.a), true);
    c.Text(toastText, {r.left + 30, r.top, th.undo ? th.btn.left - 4 : r.right - 10, r.bottom}, Weight::Medium, 12, t.onAccent.Alpha(th.a));
    if (!th.undo) return;
    float hover = p.ui.Smooth(Ui::Id("sh.undo.h"), th.h.hover ? 1.0f : 0, 16);
    c.Fill(th.btn, Height(th.btn) / 2, t.onAccent.Alpha((0.14f + 0.14f * hover) * th.a));
    c.Text(L"Undo", th.btn, Weight::Medium, 12, t.onAccent.Alpha(th.a), Align::Center);
}

bool Reach(PageCtx& p) { // ctrl+z is meant for the shelf: the mouse is on the page, or the keyboard in this app
    if (p.ui.Blocked() || p.m.shelfField == Model::kShelfNote) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId() || Inside(p.area, p.ui.In().mouse);
}

}

namespace {
std::wstring toastAsk; // from outside the frame: shown on the next one
bool shut = false; // the panel went up since the last frame
}

void ShelfToast(const wchar_t* text) { toastAsk = text; }

void ShelfClosed() {
    View& v = V();
    v.preview = v.menu = v.carry = 0;
    v.clearMenu = v.convMenu = false;
    v.carrySlot = -1;
    shut = true;
}

void DrawShelf(PageCtx& p) {
    Ui& ui = p.ui;
    Canvas& c = ui.C();
    const Theme& t = p.shell;
    Model& m = p.m;
    View& v = V();
    const D2D1_RECT_F& a = p.area;
    Tick(m);
    if (shut) shut = false, m.shelf.Purge(); // closed: what was removed is gone now
    if (std::wstring word = m.shelf.TakeNews(); !word.empty()) Toast(v, ui.Now(), word);
    if (!toastAsk.empty()) Toast(v, ui.Now(), toastAsk), toastAsk.clear();
    if (ui.Now() - v.agedAt > kAgeEvery) { // a timer does this too; the clock may have jumped past it in sleep
        v.agedAt = ui.Now();
        m.shelf.Age();
    }
    if (ui.In().pressed) v.carried = false; // a new press starts clean
    if (!ui.In().down && !ui.In().released) v.carry = 0, v.carrySlot = -1;
    if (v.preview && !m.shelf.Find(v.preview)) v.preview = 0;
    if (v.menu && !m.shelf.Find(v.menu)) v.menu = 0;
    bool noting = m.shelfField == Model::kShelfNote;
    JobHits job = v.preview || noting ? JobHits{} : JobPress(p, !v.menu && !v.clearMenu); // an open card or a note owns the bottom edge
    ToastHits toast = ToastPress(p, noting ? kNoteLift : v.preview ? kPreviewLift : job.on ? kJobH + 8 : 0, !v.menu && !v.clearMenu);
    if (bool key = m.shelf.TakeUndoAsk(); key || toast.h.clicked) {
        if (m.shelf.Undo()) { // into a stack: its previews moved
            Forget();
            if (const sys::ShelfItem* open = m.shelf.Find(v.preview)) v.picks.assign(open->files.size(), false);
        }
        Toast(v, ui.Now(), L"Back on the shelf");
        ui.Wake();
    }
    uint64_t was = m.shelf.Version();
    bool live = !v.preview && !v.menu && !v.clearMenu && !noting; // an overlay up: the grid under it is still
    const auto& items = m.shelf.Items();

    // the head: search, filters, clear. one row on a wide panel, two in the sidebar
    float wideNeed = kSearchW + 10 + ChipsWidth(c, kChipPadMin) + 10 + kClearW;
    bool oneRow = Width(a) >= wideNeed;
    D2D1_RECT_F search = oneRow ? Rect(a.left, a.top, kSearchW, kRowH) : Rect(a.left, a.top, Width(a) - kClearW - 10, kRowH);
    D2D1_RECT_F clearR = Rect(a.right - kClearW, a.top + (kRowH - 28) / 2, kClearW, 28);
    D2D1_RECT_F chips = oneRow ? D2D1_RECT_F{search.right + 10, a.top + (kRowH - kChipH) / 2, clearR.left - 10, a.top + (kRowH + kChipH) / 2}
                               : Rect(a.left, a.top + kRowH + 8, Width(a), kChipH);
    SearchField(p, search, live);
    if (sheet::Act(ui, t, Ui::Id("sh.clear"), clearR, L"Clear", false, false, live && !items.empty())) {
        v.clearMenu = true;
        v.menuSince = ui.Now();
        v.menu = 0;
        v.menuAt = {clearR.right, clearR.bottom + 4};
    }
    Filters(p, chips, live);
    Refilter(v, m);

    D2D1_RECT_F grid = {a.left, chips.bottom + 12, a.right, a.bottom};
    if (items.empty()) {
        if (!m.shelfHot) c.Stroke(Inset(grid, 1, 1), 22, t.hairTop, 1);
        sheet::Empty(c, t, grid, m.shelfHot ? glyph::Drop : glyph::Shelf, m.shelfHot ? L"Let go to keep it here" : L"Drop files, links or text here",
                     m.shelfCapture ? L"Everything you copy lands here too" : L"Onto the top of the screen, anytime");
    } else if (v.pinned.empty() && v.recent.empty()) {
        sheet::Empty(c, t, grid, kSearchGlyph, L"Nothing matches", m.shelfQuery.empty() ? L"Nothing of this kind yet" : L"Try another word, or All");
    } else {
        Grid(p, grid, live);
    }
    Hot(p, grid); // over the cards: the bin must stay in sight
    if (v.preview) Preview(p, a, !v.menu && !v.clearMenu && !noting);
    Ghost(p); // over the open card too: a file carried out of it
    JobPill(p, job); // under the menus
    ToastPill(p, toast);
    if (v.menu || v.clearMenu) Menu(p, a);
    if (noting) NoteBar(p, a);
    if (m.shelf.Version() != was) ui.Wake(); // one went: the next frame offers it back
    m.shelf.HoldUndoKey(m.shelf.Undoable() && Reach(p));
}
