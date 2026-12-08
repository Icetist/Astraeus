// The capture page: screenshots and screen recording. The first visit asks before taking printscreen and win + shift + r
// from windows (or lets other keys be picked first). Then: the two actions, what was caught lately, what a recording takes
// (its sounds; what it shows is picked on the screen), and every setting the recorder and the screenshots have.
#include <windows.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <wincodec.h>

#include <algorithm>
#include <cmath>
#include <map>

#include "glyphs.h"
#include "page_sheet.h"
#include "sys_clips.h"
#include "sys_keys.h"
#include "sys_rec.h"

using namespace sheet;

namespace {

constexpr float kLine = 30, kGap = 14, kSideW = 330, kTwoCols = 760;
constexpr float kNoticeW = 560, kNoticeH = 300, kMarkR = 18, kBtnH = 34, kNoticeBtnW = 170;
constexpr float kActH = 96, kActR = 20, kTileFoot = 34; // the tiles' bottom strip holds their small buttons
constexpr float kRecentH = 150, kThumbW = 156, kThumbH = 96, kThumbGap = 10;
constexpr float kSegH = 26, kSegW = 230, kChipW = 150, kChipH = 26;
constexpr size_t kRecentMax = 12, kArtCap = 32, kAppNameMax = 34;
constexpr float kMenuW = 196, kMenuRow = 30, kMenuPad = 5; // a thumbnail's right-click menu // a long window title is cut to this
constexpr float kChooseHead = 22, kChooseGap = 10, kKindGap = 12; // under the screenshots/recordings switch
constexpr float kFoldW = 96; // the lately fold's button: its word and chevron
constexpr UINT kThumbPx = 320;
const int kDelays[] = {0, 3, 5, 10};
const int kFpsChoices[] = {30, 60, 120, 144};
const int kHeights[] = {0, 1440, 1080, 720};

struct Item {
    std::wstring path;
    bool video = false;
    FILETIME at{};
};
std::vector<Item> recent;
int listedEpoch = -1, listedVisit = -1;
std::map<std::wstring, ComPtr<ID2D1Bitmap>> art;
std::map<std::wstring, ULONGLONG> artTried; // when a picture was last asked for
constexpr ULONGLONG kArtRetryMs = 2000;
float scrollMain = 0, scrollSide = 0, mainH = 0, sideH = 0;
bool showVideos = false; // the recordings shown rather than the screenshots
std::wstring menuPath; // the screenshot or recording right-clicked; empty: no menu
bool menuVideo = false;
D2D1_POINT_2F menuAt{};
double menuSince = -1; // the frame it opened on: the click that opened it doesn't close it

bool Row(Ui& ui, const Theme& t, const char* id, const D2D1_RECT_F& r, const wchar_t* label, bool on, bool enabled = true) { // label left, switch right; the words flip it too
    Canvas& c = ui.C();
    Ui::Hit h = enabled ? ui.Button(Ui::Id(id, 1), {r.left, r.top, r.right - 52, r.bottom}) : Ui::Hit{};
    c.Text(label, {r.left, r.top, r.right - 56, r.bottom}, Weight::Regular, 11.5f, enabled ? t.text : t.textLow);
    bool flip = w::Switch(ui, t, Ui::Id(id), {r.right - 24, (r.top + r.bottom) / 2}, on, enabled);
    if (enabled) ui.Name(label);
    return flip || h.clicked;
}

void Flip(Model& m, int& field, const wchar_t* key) { m.SetPref(field, key, field ? 0 : 1); }

std::wstring Short(std::wstring s) { // a window's title, cut to fit a chip
    if (s.size() > kAppNameMax) s = s.substr(0, kAppNameMax - 1) + L"…";
    return s;
}

int Choice(Ui& ui, const Theme& t, const char* id, float& y, const D2D1_RECT_F& in, const wchar_t* label, const wchar_t* const* names, int n, int cur, bool live = true) {
    Canvas& c = ui.C();
    c.Text(label, Rect(in.left, y, 110, kLine), Weight::Regular, 11.5f, live ? t.text : t.textLow);
    float widest = 0;
    for (int i = 0; i < n; ++i) widest = (std::max)(widest, c.Measure(names[i], Weight::Medium, 11.5f));
    float w = (std::min)((std::max)(kSegW, n * (widest + 28)), Width(in) - 110);
    int pick = Segmented(ui, t, id, Rect(in.right - w, y + (kLine - kSegH) / 2, w, kSegH), names, n, cur, live);
    y += kLine;
    return pick;
}

void Folder(Ui& ui, const Theme& t, const char* id, float& y, const D2D1_RECT_F& in, const wchar_t* label, const std::wstring& dir) {
    Canvas& c = ui.C();
    c.Text(label, Rect(in.left, y, Width(in) - 70, kLine), Weight::Light, 11, t.textDim);
    if (Act(ui, t, Ui::Id(id), Rect(in.right - 64, y + 3, 64, kLine - 6), L"Open", false, false, !dir.empty())) ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    y += kLine;
}

void KeyRow(Ui& ui, const Theme& t, Model& m, const char* id, float& y, const D2D1_RECT_F& in, const wchar_t* label, int which, int combo) {
    Canvas& c = ui.C();
    c.Text(label, Rect(in.left, y, Width(in) - kChipW - 8, kLine), Weight::Regular, 11.5f, t.text);
    bool waiting = m.capKeyWhich == which;
    D2D1_RECT_F chip = Rect(in.right - kChipW, y + (kLine - kChipH) / 2, kChipW, kChipH);
    if (w::Chip(ui, t, Ui::Id(id), chip, waiting ? L"Press the keys…" : sys::keys::Name(combo), waiting)) m.capKeyWhich = waiting ? 0 : which;
    if (waiting && ui.In().pressed && !Inside(chip, ui.In().mouse)) m.capKeyWhich = 0; // clicked away: the keys stay as they were
    y += kLine;
}

void List(Model& m) { // the newest screenshots and the newest recordings, each kept to its own few
    recent.clear();
    auto scan = [&](const std::wstring& dir, std::initializer_list<const wchar_t*> exts, bool video) {
        if (dir.empty()) return;
        for (const wchar_t* ext : exts) {
            WIN32_FIND_DATAW fd;
            HANDLE h = FindFirstFileExW((dir + L"\\*" + ext).c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
            if (h == INVALID_HANDLE_VALUE) continue;
            do recent.push_back({dir + L"\\" + fd.cFileName, video, fd.ftLastWriteTime});
            while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    };
    scan(Model::ShotFolder(), {L".png", L".jpg", L".jxr"}, false);
    scan(sys::rec::Folder(), {L".mp4"}, true);
    std::sort(recent.begin(), recent.end(), [](const Item& a, const Item& b) { return CompareFileTime(&a.at, &b.at) > 0; });
    std::vector<Item> kept;
    size_t shots = 0, videos = 0;
    for (Item& it : recent) {
        if (m.recorder && it.path == m.recPath) continue; // still being written: it shows up once it's stopped
        if ((it.video ? videos : shots)++ < kRecentMax) kept.push_back(std::move(it));
    }
    recent = std::move(kept);
}

ID2D1Bitmap* Thumb(Ui& ui, const Item& it) { // a picture's own pixels, or a video's frame from windows' thumbnail cache
    Canvas& c = ui.C();
    auto f = art.find(it.path);
    if (f != art.end() && (f->second || GetTickCount64() - artTried[it.path] < kArtRetryMs)) return f->second.Get(); // none yet: windows may still be making it, asked again shortly
    if (art.size() >= kArtCap) art.clear(), artTried.clear();
    ComPtr<ID2D1Bitmap> bmp;
    if (!it.video) {
        if (ComPtr<IWICBitmapSource> src = gfx::DecodeFile(it.path.c_str(), kThumbPx)) c.Target()->CreateBitmapFromWicBitmap(src.Get(), nullptr, &bmp);
    } else {
        ComPtr<IShellItemImageFactory> sh;
        HBITMAP hb = nullptr;
        ComPtr<IWICImagingFactory> wic;
        ComPtr<IWICBitmap> wb;
        if (SUCCEEDED(SHCreateItemFromParsingName(it.path.c_str(), nullptr, IID_PPV_ARGS(&sh))) && SUCCEEDED(sh->GetImage({(LONG)kThumbPx, (LONG)kThumbPx}, SIIGBF_BIGGERSIZEOK, &hb)) &&
            SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) && SUCCEEDED(wic->CreateBitmapFromHBITMAP(hb, nullptr, WICBitmapIgnoreAlpha, &wb))) {
            ComPtr<IWICFormatConverter> conv;
            if (SUCCEEDED(wic->CreateFormatConverter(&conv)) && SUCCEEDED(conv->Initialize(wb.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
                c.Target()->CreateBitmapFromWicBitmap(conv.Get(), nullptr, &bmp);
        }
        if (hb) DeleteObject(hb);
    }
    art[it.path] = bmp;
    artTried[it.path] = GetTickCount64();
    if (!bmp) ui.KeepAlive(); // a frame again soon, to ask once more
    return bmp.Get();
}

void Notice(PageCtx& p) { // first: what the page takes from windows, and a choice
    Ui& ui = p.ui;
    Canvas& c = ui.C();
    const Theme& t = p.shell;
    Model& m = p.m;
    const D2D1_RECT_F& a = p.area;
    float w = (std::min)(kNoticeW, Width(a) - 24), h = (std::min)(kNoticeH, Height(a)); // never past the panel's edge
    D2D1_RECT_F card = Rect((a.left + a.right - w) / 2, (std::max)(a.top, (a.top + a.bottom - h) / 2), w, h);
    c.Fill(card, 18, CardFill(t));
    D2D1_POINT_2F mark = {(card.left + card.right) / 2, card.top + 44};
    c.Dot(mark, kMarkR + 4, t.accent.Alpha(0.16f));
    c.Icon(glyph::Camera, mark, 24, t.accentHi);
    float y = mark.y + kMarkR + 16;
    c.Text(m.capChoosing ? L"Choose your keys" : L"Screenshots and recording", Rect(card.left, y, w, 24), Weight::Semi, 17, t.text, Align::Center);
    y += 34;
    if (!m.capChoosing) {
        const std::wstring lines[] = {L"Astraeus takes over PrtScn for screenshots, sharper than the Snipping Tool's,",
                                      L"and " + sys::keys::Name(m.capKeyRec) + L" to record your screen. While Astraeus runs, the",
                                      L"Snipping Tool steps aside; close Astraeus and the keys are Windows' again.",
                                      L"Everything stays on this PC."};
        for (const auto& line : lines) {
            c.Text(line, Rect(card.left + 16, y, w - 32, 18), Weight::Light, 12, t.textDim, Align::Center);
            y += 19;
        }
        y += 22;
        float bw = kNoticeBtnW, gap = 10, x = (card.left + card.right - 2 * bw - gap) / 2;
        if (Act(ui, t, Ui::Id("cp.notice.yes"), Rect(x, y, bw, kBtnH), L"Use these keys", true, false, true)) m.SetPref(m.capOn, L"CapOn", 1);
        if (Act(ui, t, Ui::Id("cp.notice.own"), Rect(x + bw + gap, y, bw, kBtnH), L"Choose my own keys", false, false, true)) m.capChoosing = true;
        y += kBtnH + 12;
        D2D1_RECT_F hide = Rect((card.left + card.right - 160) / 2, y, 160, 22);
        Ui::Hit hh = ui.Button(Ui::Id("cp.notice.no"), hide);
        c.Text(L"Not now, hide this page", hide, Weight::Regular, 11.5f, hh.hover ? t.text : t.textLow, Align::Center);
        if (hh.clicked) {
            std::vector<int> pages = m.pages;
            pages.erase(std::remove(pages.begin(), pages.end(), (int)Model::kPgCapture), pages.end());
            if (!pages.empty()) m.SetPages(pages); // the rail editor brings it back
        }
        return;
    }
    c.Text(L"Click a key below, then press the keys you want, with Win, Ctrl, Alt or Shift if you like.", Rect(card.left + 16, y, w - 32, 18), Weight::Light, 12, t.textDim, Align::Center);
    y += 34;
    D2D1_RECT_F in = {card.left + 40, y, card.right - 40, y + 2 * kLine};
    KeyRow(ui, t, m, "cp.key.shot", y, in, L"Take a screenshot", 1, m.capKeyShot);
    KeyRow(ui, t, m, "cp.key.rec", y, in, L"Start or stop recording", 2, m.capKeyRec);
    y += 22;
    float bw = kNoticeBtnW, gap = 10, x = (card.left + card.right - 2 * bw - gap) / 2;
    if (Act(ui, t, Ui::Id("cp.choose.done"), Rect(x, y, bw, kBtnH), L"Done", true, false, !m.capKeyWhich)) m.capChoosing = false, m.SetPref(m.capOn, L"CapOn", 1);
    if (Act(ui, t, Ui::Id("cp.choose.back"), Rect(x + bw + gap, y, bw, kBtnH), L"Back", false, false, true)) m.capChoosing = false, m.capKeyWhich = 0;
}

void Recording(PageCtx& p, const D2D1_RECT_F& r) { // while it records: its time, pause, stop, and what it's taking
    Ui& ui = p.ui;
    Canvas& c = ui.C();
    const Theme& t = p.shell;
    Model& m = p.m;
    Color red = {0.95f, 0.25f, 0.28f, 1};
    c.Fill(r, kActR, red.Alpha(0.14f));
    c.Stroke(r, kActR, red.Alpha(0.5f), 1);
    bool paused = m.recorder->Paused();
    double s = m.recorder->Seconds();
    wchar_t time[32];
    swprintf_s(time, L"%d:%02d", (int)s / 60, (int)s % 60);
    c.Dot({r.left + 30, r.top + 30}, 7, paused ? t.textDim : red);
    c.Text(paused ? L"Paused" : L"Recording", Rect(r.left + 46, r.top + 14, 200, 18), Weight::Semi, 14, t.text);
    c.Text(std::wstring(time) + L"  ·  " + std::to_wstring(m.recorder->Bytes() / 1048576) + L" MB", Rect(r.left + 46, r.top + 34, 260, 16), Weight::Regular, 11.5f, t.textDim);
    if (Act(ui, t, Ui::Id("cp.rec.stop"), Rect(r.right - 96, r.top + 16, 82, 32), L"Stop", true, false, true)) m.capAsk = Model::kCapStop;
    if (Act(ui, t, Ui::Id("cp.rec.pause"), Rect(r.right - 186, r.top + 16, 82, 32), paused ? L"Go on" : L"Pause", false, false, true)) m.recorder->Pause(!paused);
    std::wstring what = Short(m.recWindowName); // a window's title, a screen or an area
    c.Text(what, Rect(r.left + 46, r.bottom - 30, Width(r) - 62, 16), Weight::Regular, 11.5f, t.textDim);
    ui.KeepAlive();
}

void Actions(PageCtx& p, const D2D1_RECT_F& r) {
    Ui& ui = p.ui;
    Canvas& c = ui.C();
    const Theme& t = p.shell;
    Model& m = p.m;
    if (m.recorder) return Recording(p, r);
    float half = (Width(r) - kGap) / 2;
    auto tile = [&](const char* id, D2D1_RECT_F b, const wchar_t* title, const std::wstring& sub, bool rec) {
        Ui::Hit h = ui.Button(Ui::Id(id), Rect(b.left, b.top, Width(b), Height(b) - kTileFoot)); // the strip along the bottom is its own buttons'
        float hv = ui.Smooth(Ui::Id(id, 1), h.hover ? 1.0f : 0, 16);
        c.Fill(b, kActR, CardFill(t).Mix(t.accent, 0.1f * hv));
        c.StrokeV(b, kActR, t.hairTop, t.hairBot, 1);
        D2D1_POINT_2F o = {b.left + 38, (b.top + b.bottom) / 2};
        c.Dot(o, 20, rec ? Color{0.95f, 0.25f, 0.28f, 0.16f + 0.1f * hv} : t.accent.Alpha(0.16f + 0.1f * hv));
        if (rec) c.Dot(o, 8, Color{0.95f, 0.25f, 0.28f, 1});
        else c.Icon(glyph::Camera, o, 22, t.accentHi);
        c.Text(title, Rect(o.x + 32, b.top + 22, Width(b) - 80, 20), Weight::Semi, 14.5f, t.text);
        c.Text(sub, Rect(o.x + 32, b.top + 44, Width(b) - 80, 16), Weight::Regular, 11.5f, t.textDim);
        ui.Name(title);
        return h.clicked;
    };
    D2D1_RECT_F shot = Rect(r.left, r.top, half, kActH), rec = Rect(r.left + half + kGap, r.top, half, kActH);
    std::wstring when = m.capDelay ? L"in " + std::to_wstring(m.capDelay) + L" s" : L"now";
    if (tile("cp.shot", shot, L"Screenshot", sys::keys::Name(m.capKeyShot) + L"  ·  " + when, false)) m.capAsk = Model::kCapShot;
    if (tile("cp.rec", rec, L"Record", sys::keys::Name(m.capKeyRec), true)) m.capAsk = Model::kCapRecord;
    float x = shot.left + 70, y = shot.bottom - 26; // the delay, under the screenshot's words
    for (int i = 0; i < 4; ++i) {
        std::wstring label = kDelays[i] ? std::to_wstring(kDelays[i]) + L" s" : L"Now";
        float cw = c.Measure(label, Weight::Medium, 10.5f) + 16;
        Ui::Hit h = ui.Button(Ui::Id("cp.delay", i), Rect(x, y, cw, 18));
        bool on = m.capDelay == kDelays[i];
        c.Fill(Rect(x, y, cw, 18), 9, on ? t.accent : h.hover ? t.track : t.track.Alpha(0.5f));
        c.Text(label, Rect(x, y, cw, 18), Weight::Medium, 10.5f, on ? t.onAccent : t.textDim, Align::Center);
        if (h.clicked) m.SetPref(m.capDelay, L"CapDelay", kDelays[i]);
        x += cw + 5;
    }
}

void Open(PageCtx& p, const Item& it) {
    if (it.video) p.wantClip = it.path; // into the clip studio: trim, speed, size and turn, sound
    else p.m.capOpen = it.path;
}

void ItemMenu(PageCtx& p) { // right-click on a screenshot or a recording: drawn last, over everything
    if (menuPath.empty()) return;
    Ui& ui = p.ui;
    Canvas& c = ui.C();
    const Theme& t = p.shell;
    Model& m = p.m;
    enum { kOpen, kShow, kCopy, kDelete, kItems };
    const wchar_t* labels[] = {menuVideo ? L"Open in Clip Studio" : L"Open in the editor", L"Show in File Explorer", L"Copy", L"Delete"};
    float h = 2 * kMenuPad + (float)kItems * kMenuRow;
    float x = (std::clamp)(menuAt.x, p.area.left, p.area.right - kMenuW), y = menuAt.y;
    if (y + h > p.area.bottom) y = (std::max)(p.area.top, menuAt.y - h); // no room below: it opens upward
    float k = ui.SmoothFrom(Ui::Id("cp.menu.in"), 1, 0, w::kPopFade);
    D2D1_RECT_F box = Rect(x, y + (1 - k) * 6, kMenuW, h);
    w::Pop(c, t, box, w::kPopRadius, k);
    for (int i = 0; i < kItems; ++i) {
        D2D1_RECT_F row = Rect(box.left + kMenuPad, box.top + kMenuPad + i * kMenuRow, kMenuW - 2 * kMenuPad, kMenuRow);
        uint32_t id = Ui::Id("cp.menu.row", i);
        Ui::Hit hit = ui.Button(id, row);
        float hv = w::RowHover(ui, id, hit.hover);
        bool danger = i == kDelete;
        if (hv > 0.01f) c.Fill(row, w::kRowRadius, (danger ? kDanger.Alpha(0.22f) : t.track).Alpha(hv));
        c.Text(labels[i], Inset(row, 10, 0), Weight::Regular, 12, danger ? kDanger : t.text);
        ui.Name(labels[i]);
        if (!hit.clicked) continue;
        Item it{menuPath, menuVideo, {}};
        menuPath.clear();
        if (i == kOpen) Open(p, it);
        else if (i == kShow) sys::clips::Show(it.path), p.wantClose = true;
        else if (i == kCopy) sys::clips::Copy(m.notify, it.path); // as a file: pasted into a chat or a folder
        else if (sys::clips::Recycle(it.path)) art.erase(it.path), ++m.capEpoch; // the recycle bin has it back if it was a mistake
        return;
    }
    bool away = (ui.In().pressed || ui.RClick(p.area)) && !Inside(box, ui.In().mouse);
    if (away && ui.Now() != menuSince) menuPath.clear(); // a click anywhere else closes it
}

float Recent(PageCtx& p, const D2D1_RECT_F& r, bool draw, bool videos) { // the screenshots, or the recordings; returns its height
    Ui& ui = p.ui;
    Canvas& c = ui.C();
    const Theme& t = p.shell;
    Model& m = p.m;
    float y = r.top;
    const wchar_t* kinds[] = {L"Screenshots", L"Recordings"};
    bool open = m.capRecentOpen != 0;
    if (draw) { // a fold: the page stays short until the pictures are wanted
        D2D1_RECT_F head = Rect(r.left, y, kFoldW, kSegH);
        Ui::Hit h = ui.Button(Ui::Id("cp.fold"), head);
        ui.Name(open ? L"Hide what was caught lately" : L"Show what was caught lately");
        if (h.hover) c.Fill(head, kSegH / 2, t.track);
        c.TextSp(L"LATELY", Rect(head.left + 10, y + 6, kFoldW, 14), Weight::Medium, 10, h.hover ? t.text : t.textLow, 1.4f);
        c.Icon(open ? glyph::Less : glyph::More, {head.right - 14, y + kSegH / 2}, 18, h.hover ? t.text : t.textDim);
        if (h.clicked) m.SetPref(m.capRecentOpen, L"CapRecentOpen", open ? 0 : 1);
        if (open) {
            int got = Segmented(ui, t, "cp.kind", Rect(head.right + kChooseGap, y, kSegW, kSegH), kinds, 2, videos ? 1 : 0, true);
            if (got >= 0) showVideos = got == 1;
        }
    }
    y += kSegH + kKindGap;
    if (!open) return kSegH + kKindGap;
    size_t count = (size_t)std::count_if(recent.begin(), recent.end(), [&](const Item& it) { return it.video == videos; });
    if (!count) {
        std::wstring none = videos ? L"No recordings yet. " + sys::keys::Name(m.capKeyRec) + L" starts one." : L"No screenshots yet. " + sys::keys::Name(m.capKeyShot) + L" takes one.";
        if (draw) c.Text(none, Rect(r.left + 4, y, Width(r), 18), Weight::Light, 12, t.textDim);
        return kSegH + kKindGap + 26;
    }
    int cols = (std::max)(1, (int)((Width(r) + kThumbGap) / (kThumbW + kThumbGap)));
    float tw = (Width(r) - (cols - 1) * kThumbGap) / cols, th = tw * kThumbH / kThumbW;
    int rows = ((int)count + cols - 1) / cols;
    if (draw)
        for (size_t i = 0, k = 0; i < recent.size(); ++i) {
            const Item& it = recent[i];
            if (it.video != videos) continue;
            D2D1_RECT_F b = Rect(r.left + (k % cols) * (tw + kThumbGap), y + (k / cols) * (th + kThumbGap), tw, th); // k: its place in this section; i keeps its ids apart from the other's
            ++k;
            bool over = Inside(b, ui.In().mouse);
            D2D1_POINT_2F dir = {b.right - 18, b.top + 18};
            Ui::Hit fh = over ? ui.Button(Ui::Id("cp.recent.dir", (int)i), Rect(dir.x - 12, dir.y - 12, 24, 24)) : Ui::Hit{}; // first, so the corner's press isn't the picture's
            Ui::Hit h = ui.Button(Ui::Id("cp.recent", (int)i), b);
            ID2D1Bitmap* bmp = Thumb(ui, it);
            c.Fill(b, 12, t.track);
            if (bmp) c.Image(bmp, b, 12);
            if (over) c.Fill(b, 12, Color{1, 1, 1, 0.08f});
            if (it.video) {
                D2D1_POINT_2F o = {b.left + 18, b.bottom - 18};
                c.Dot(o, 11, Color{0, 0, 0, 0.55f});
                c.Icon(glyph::Play, o, 14, Color{1, 1, 1, 1});
            }
            if (over) { // its folder, from a corner
                c.Dot(dir, 12, fh.hover ? t.accent : Color{0, 0, 0, 0.55f});
                c.Icon(glyph::Folder, dir, 14, Color{1, 1, 1, 1});
                if (fh.clicked) {
                    std::wstring arg = L"/select,\"" + it.path + L"\"";
                    ShellExecuteW(nullptr, L"open", L"explorer.exe", arg.c_str(), nullptr, SW_SHOWNORMAL);
                    p.wantClose = true;
                    continue;
                }
            }
            if (h.clicked) Open(p, it);
            if (menuPath.empty() && ui.RClick(b)) menuPath = it.path, menuVideo = it.video, menuAt = ui.In().mouse, menuSince = ui.Now();
            ui.Name(it.path.substr(it.path.find_last_of(L'\\') + 1));
        }
    return kSegH + kKindGap + rows * (th + kThumbGap);
}

float Sound(PageCtx& p, const D2D1_RECT_F& r, bool draw) { // which sounds a recording takes; what it shows is picked on the screen. returns its height
    Ui& ui = p.ui;
    Canvas& c = ui.C();
    const Theme& t = p.shell;
    Model& m = p.m;
    float y = r.top;
    bool live = !m.recorder; // a recording keeps the sounds it started with
    if (draw) c.TextSp(L"RECORDING SOUND", Rect(r.left + 4, y, 240, 14), Weight::Medium, 10, t.textLow, 1.4f);
    y += kChooseHead;
    if (draw && Row(ui, t, "cp.snd.mic", Rect(r.left, y, Width(r), kLine), L"Microphone", m.recMic != 0, live)) Flip(m, m.recMic, L"RecMic");
    y += kLine;
    if (draw && Row(ui, t, "cp.snd.app", Rect(r.left, y, Width(r), kLine), L"App sound: only that app's for a window, the whole PC's otherwise", m.recSound != 0, live))
        Flip(m, m.recSound, L"RecSound");
    y += kLine;
    return y - r.top + kChooseGap;
}

float Settings(PageCtx& p, const D2D1_RECT_F& r, bool draw) { // returns its height
    Ui& ui = p.ui;
    Canvas& c = ui.C();
    const Theme& t = p.shell;
    Model& m = p.m;
    float y = r.top;
    D2D1_RECT_F in = r;
    auto head = [&](const wchar_t* s) {
        if (draw) c.TextSp(s, Rect(in.left, y + 4, 240, 14), Weight::Medium, 10, t.textLow, 1.4f);
        y += 24;
    };
    auto row = [&](const char* id, const wchar_t* label, int& field, const wchar_t* key) {
        if (draw && Row(ui, t, id, Rect(in.left, y, Width(in), kLine), label, field != 0)) Flip(m, field, key);
        y += kLine;
    };
    if (!draw) { // the height only: what the drawing below adds up to
        float rows = 4 + 2 + 3 + 6 + 2 + 3;
        return 24 * 2 + rows * kLine + (m.capFormat == 1 ? kSlideH + 6 : 0) + kSlideH * 2 + 20 + 16;
    }
    head(L"SCREENSHOTS");
    KeyRow(ui, t, m, "cp.set.keyshot", y, in, L"Key", 1, m.capKeyShot);
    row("cp.set.copy", L"Copy to the clipboard", m.capCopy, L"CapCopy");
    row("cp.set.save", L"Save to Pictures › Screenshots", m.capSave, L"CapSave");
    row("cp.set.edit", L"Open in the editor every time", m.capEdit, L"CapEdit");
    row("cp.set.cursor", L"Include the mouse pointer", m.capCursor, L"CapCursor");
    const wchar_t* formats[] = {L"PNG", L"JPG", L"JXR (HDR)"};
    if (int got = Choice(ui, t, "cp.set.fmt", y, in, L"Format", formats, 3, m.capFormat); got >= 0) m.SetPref(m.capFormat, L"CapFormat", got);
    if (m.capFormat == 1) {
        float v = (m.capQuality - 50) / 50.0f;
        bool released = false;
        if (Knob(ui, t, Ui::Id("cp.set.q"), Rect(in.left, y, Width(in), kSlideH), L"JPG quality", std::to_wstring(m.capQuality), v, true, released, 0.02f))
            m.capQuality = 50 + (int)std::lround(v * 50);
        if (released) m.SetPref(m.capQuality, L"CapQuality", m.capQuality);
        y += kSlideH + 6;
    }
    Folder(ui, t, "cp.set.shotdir", y, in, L"Saved in Pictures › Screenshots", Model::ShotFolder());
    y += 10;
    head(L"RECORDING");
    KeyRow(ui, t, m, "cp.set.keyrec", y, in, L"Key: start and stop", 2, m.capKeyRec);
    const wchar_t* codecs[] = {L"H.264", L"HEVC", L"AV1"};
    if (int got = Choice(ui, t, "cp.set.codec", y, in, L"Encoder", codecs, 3, m.recCodec); got >= 0) m.SetPref(m.recCodec, L"RecCodec", got);
    if (!sys::rec::CanEncode(m.recCodec)) {
        c.Text(L"This graphics card has no " + std::wstring(codecs[m.recCodec]) + L" encoder: the processor does it, slower", Rect(in.left, y - 6, Width(in), 16), Weight::Light, 10.5f, t.textDim);
        y += 14;
    }
    const wchar_t* rates[] = {L"Constant", L"Variable", L"Quality"};
    if (int got = Choice(ui, t, "cp.set.rate", y, in, L"Rate control", rates, 3, m.recRate); got >= 0) m.SetPref(m.recRate, L"RecRate", got);
    {
        bool q = m.recRate == 2, released = false;
        float v = q ? (m.recQuality - 1) / 99.0f : (m.recMbps - 1) / 99.0f;
        std::wstring val = q ? std::to_wstring(m.recQuality) : std::to_wstring(m.recMbps) + L" Mbps";
        if (Knob(ui, t, Ui::Id("cp.set.bits"), Rect(in.left, y, Width(in), kSlideH), q ? L"Quality" : L"Bitrate", val, v, true, released, 0.01f)) {
            if (q) m.recQuality = 1 + (int)std::lround(v * 99);
            else m.recMbps = 1 + (int)std::lround(v * 99);
        }
        if (released) q ? m.SetPref(m.recQuality, L"RecQuality", m.recQuality) : m.SetPref(m.recMbps, L"RecMbps", m.recMbps);
        y += kSlideH + 4;
    }
    const wchar_t* fps[] = {L"30", L"60", L"120", L"144"};
    int fpsAt = (int)(std::find(std::begin(kFpsChoices), std::end(kFpsChoices), m.recFps) - std::begin(kFpsChoices));
    if (int got = Choice(ui, t, "cp.set.fps", y, in, L"Frame rate", fps, 4, fpsAt); got >= 0) m.SetPref(m.recFps, L"RecFps", kFpsChoices[got]);
    const wchar_t* sizes[] = {L"Source", L"1440p", L"1080p", L"720p"};
    int hAt = (int)(std::find(std::begin(kHeights), std::end(kHeights), m.recHeight) - std::begin(kHeights));
    if (int got = Choice(ui, t, "cp.set.size", y, in, L"Size", sizes, 4, hAt); got >= 0) m.SetPref(m.recHeight, L"RecHeight", kHeights[got]);
    {
        float v = (m.recKeySecs - 1) / 9.0f;
        bool released = false;
        if (Knob(ui, t, Ui::Id("cp.set.key"), Rect(in.left, y, Width(in), kSlideH), L"Keyframe every", std::to_wstring(m.recKeySecs) + L" s", v, true, released, 1.0f / 9))
            m.recKeySecs = 1 + (int)std::lround(v * 9);
        if (released) m.SetPref(m.recKeySecs, L"RecKeySecs", m.recKeySecs);
        y += kSlideH + 4;
    }
    row("cp.set.rcursor", L"The mouse pointer", m.recCursor, L"RecCursor");
    row("cp.set.clicks", L"Show clicks", m.recClicks, L"RecClicks");
    row("cp.set.frag", L"Safe if Astraeus or Windows crashes", m.recFrag, L"RecFrag");
    Folder(ui, t, "cp.set.recdir", y, in, L"Saved in Videos › Screen Recordings", sys::rec::Folder());
    return y - r.top + 16;
}

void Column(PageCtx& p, const D2D1_RECT_F& view, float& scroll, float& height, const char* id, const std::function<float(D2D1_RECT_F)>& body) {
    Ui& ui = p.ui;
    Canvas& c = ui.C();
    float off = Scroll(ui, id, scroll, view, height, !OverSlider(ui));
    c.PushClip({view.left - 6, view.top, view.right + 6, view.bottom});
    height = body({view.left, view.top - off, view.right, view.top - off + 1e5f});
    c.PopClip();
    Fades(c, p.shell, view, off, height);
}

}

void ForgetCaptureArt() { art.clear(), artTried.clear(); }

void DrawCapture(PageCtx& p) {
    Model& m = p.m;
    const D2D1_RECT_F& a = p.area;
    if (!m.capOn) return Notice(p);
    if (m.capEpoch != listedEpoch || m.pageVisit != listedVisit) listedEpoch = m.capEpoch, listedVisit = m.pageVisit, List(m), art.clear(), artTried.clear();
    bool two = Width(a) >= kTwoCols && Width(a) > Height(a);
    p.ui.Block(!menuPath.empty()); // a menu up: nothing under it takes its presses
    auto main = [&](D2D1_RECT_F r) {
        float y = r.top;
        Actions(p, Rect(r.left, y, Width(r), kActH));
        y += kActH + kGap + 4;
        y += Recent(p, Rect(r.left, y, Width(r), kRecentH), true, showVideos) + kGap;
        y += Sound(p, Rect(r.left, y, Width(r), 0), true) + kGap;
        if (!two) y += Settings(p, Rect(r.left, y, Width(r), 0), true);
        return y - r.top;
    };
    if (two) {
        D2D1_RECT_F left = {a.left, a.top, a.right - kSideW - kGap, a.bottom}, side = {a.right - kSideW, a.top, a.right, a.bottom};
        Column(p, left, scrollMain, mainH, "cp.scroll", main);
        Column(p, side, scrollSide, sideH, "cp.scroll.side", [&](D2D1_RECT_F r) { return Settings(p, r, true); });
    } else {
        Column(p, a, scrollMain, mainH, "cp.scroll", main);
    }
    p.ui.Block(false);
    ItemMenu(p);
}
