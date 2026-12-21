// The games page: the game being played or the last one with how it went, the games found on this pc with the time spent in
// each, and how detection, its pills and its sounds behave. Its settings live here, not in astraeus' settings: they're about this page.
#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <cmath>
#include <ctime>
#include <iterator>
#include <map>
#include <unordered_set>

#include "artqueue.h"
#include "cues.h"
#include "glyphs.h"
#include "history.h"
#include "mem.h"
#include "page_sheet.h"
#include "stageprefs.h"

using namespace sheet;

namespace {

constexpr float kGap = 10;
constexpr float kNowH = 100, kArtBig = 64, kArtBigR = 14; // the card on top: the game now, or the last one
constexpr float kRowH2 = 46, kArtRow = 30, kArtRowR = 8; // a game in the list
constexpr float kLine = 30; // a switch row
constexpr float kSegH = 26;
constexpr float kSegMinW = 230, kSegPad = 14, kSegLabelW = 96; // a choice row: at least this wide, this much room each side of a word, the label's share on the left
constexpr float kBtnH = 28, kBtnW = 108;
constexpr float kListHead = 34; // a list's title line and its buttons
constexpr float kSideW = 340; // the settings column beside the list, when the panel is wide enough
constexpr float kTwoCols = 720; // and this wide it is
constexpr float kPlay = 26; // a sound's preview button
constexpr int kTopPlayed = 5; // most played, shown above the library
constexpr UINT kCoverPx = 192; // launcher art decoded this small: it's drawn at 64 at most
constexpr size_t kArtCap[] = {128, 64, 32}; // pictures kept, by mem::Level; past it the one unseen longest goes
constexpr int kIconPx = 32;
constexpr float kInfoR = 7, kTipPad = 12, kTipLine = 18, kTipSlack = 8; // the ⓘ by the sounds, and its tip
const wchar_t* const kInfoLines[] = {L"Some fullscreen games cover the pill.", L"The sound tells you Astraeus has noticed the game."};
const wchar_t* const kPauseLines[] = {L"A shortcut that stops recording, and starts it again.", L"While paused nothing is kept: a clip after it starts there."};
const wchar_t* const kLongLines[] = {L"Saves the last 2 minutes, whatever the usual length is.", L"Once it's set, 2 minutes are kept while you play."};
const wchar_t* const kMarkLines[] = {L"How a save shows while a game fills the screen:", L"a small mark for a moment and the sound, or just the sound."};
const wchar_t* const kAfterLines[] = {L"Keeps recording this long after you press the key,", L"so the clip has the moment and what came of it."};
constexpr float kSortH = 22, kSortText = 11, kSortGap = 14; // the list's order: three quiet words under its title
constexpr float kMenuW = 184, kMenuRow = 30, kMenuPad = 5; // a game's right-click menu
constexpr float kRowBtns = 80; // a library row's rename and not-a-game buttons
constexpr float kHoldSec = 0.8f, kHoldW = 132; // removing a hidden game for good: held, there's no undo

float scrollMain = 0, scrollSide = 0;
History hist; // the page's settings, undone and redone together
bool adding = false; // the list shows programs with a window, to pick one that's a game
struct Running {
    std::wstring exe, name;
};
std::vector<Running> running;
int visitSeen = -1;
D2D1_POINT_2F tipAt{};
float tipFade = 0;
const wchar_t* const* tipLines = kInfoLines; // the hovered i's two lines
bool showHidden = false; // the hidden ones listed under the library
std::wstring menuFor; // the game whose right-click menu is open, empty: none
D2D1_POINT_2F menuAt{};
double menuSince = -1; // the frame it opened on: the click that opened it doesn't close it
int artSeen = -1; // the covers' epoch the pictures were made from
std::vector<sys::games::Game> hiddenList; // read again when the count changes: naming one can read its program's file

struct Pref {
    int Model::*field;
    const wchar_t* key;
    int def;
};
const Pref kPrefs[] = {{&Model::gamePill, L"GamePill", 1}, {&Model::gameSummary, L"GameSummary", 1}, {&Model::gameQuiet, L"GameQuiet", 0},
                       {&Model::cueStyle, L"CueStyle", 0}, {&Model::cueVol, L"CueVolume", sys::cues::kVolDef}, {&Model::cueOn, L"CueGameOn", 1}, {&Model::cueOff, L"CueGameOff", 1},
                       {&Model::cueAlways, L"CueAlways", 1}, {&Model::clipSecs, L"ClipSeconds", 30}, {&Model::clipQuality, L"ClipQuality", 1},
                       {&Model::clipAudio, L"ClipAudio", 1}, {&Model::clipCursor, L"ClipCursor", 0},
                       {&Model::clipFps, L"ClipFps", 60}, {&Model::clipHeight, L"ClipHeight", 0}, {&Model::clipMic, L"ClipMic", 0}, {&Model::clipAfter, L"ClipAfter", 0}, {&Model::clipMark, L"ClipMark", 1},
                       {&Model::clipVoice, L"ClipVoice", 0}, {&Model::clipFull, L"ClipFull", 0}}; // not the master switch: reset never turns recording off
const wchar_t* const kFullLines[] = {L"Off: when the PC is full, the clip eases off first, to 30 fps and then fewer bits,", L"so the game stays smooth. On: the clip never does."};
const wchar_t* const kVoiceLines[] = {L"Say it while a game records and a clip is saved, as the shortcut does. Heard on this PC only.",
                                      L"Needs Windows' speech pack, and Settings › Privacy › Microphone › desktop apps on."};
constexpr float kPhraseRowH = 46, kPhraseBig = 19, kPhraseBoxH = 32, kPhrasePad = 8, kPhraseMinW = 70, kPhraseGap = 4; // the phrase, big enough to read off while playing
constexpr size_t kWakeLen = 6; // "Astra ": fixed, only the words after it change
constexpr float kNoteH = 34; // two short lines under the clip settings
constexpr float kMicChipW = 190; // the microphone's name, on the right of its row
constexpr float kNoticeW = 600, kNoticeH = 300, kNoticeBtnW = 170, kMarkR = 18; // the page while recording is off
constexpr ULONGLONG kNotShowMs = 15000; // why there was no clip stays this long in the note
constexpr float kClipBtnW = 104; // save clip, on the card on top
constexpr float kChipW = 128; // the clip key's capture chip
constexpr double kAudioMbPerSec = 0.19; // the sound kept as plain samples

double MbPerSec(const Model& m) { // what recording with these settings takes, megabytes
    sys::clip::Options o;
    o.fps = m.clipFps, o.quality = m.clipQuality, o.height = m.clipHeight;
    return sys::clip::Estimate(o) / 8e6 + kAudioMbPerSec;
}

History::Snap Snap(const Model& m) {
    History::Snap s;
    for (const Pref& p : kPrefs) s.push_back((float)(m.*p.field));
    return s;
}

History::Snap Defaults() {
    History::Snap s;
    for (const Pref& p : kPrefs) s.push_back((float)p.def);
    return s;
}

void Load(Model& m, const History::Snap& s) {
    for (size_t i = 0; i < std::size(kPrefs) && i < s.size(); ++i)
        if (m.*kPrefs[i].field != (int)s[i]) m.SetPref(m.*kPrefs[i].field, kPrefs[i].key, (int)s[i]);
}

bool SwitchRow(Ui& ui, const Theme& t, const char* id, const D2D1_RECT_F& r, const wchar_t* label, bool on, bool enabled = true) { // label left, switch right; the words flip it too
    Canvas& c = ui.C();
    Ui::Hit h = enabled ? ui.Button(Ui::Id(id, 1), {r.left, r.top, r.right - 52, r.bottom}) : Ui::Hit{};
    if (enabled) ui.NoStop();
    c.Text(label, {r.left, r.top, r.right - 56, r.bottom}, Weight::Regular, 11.5f, enabled ? t.text : t.textLow);
    bool flip = w::Switch(ui, t, Ui::Id(id), {r.right - 24, (r.top + r.bottom) / 2}, on, enabled);
    if (enabled) ui.Name(label);
    return flip || h.clicked;
}

void Flip(Model& m, int& field, const wchar_t* key) { m.SetPref(field, key, field ? 0 : 1); }

std::shared_ptr<std::vector<uint32_t>> IconPixels(const std::wstring& exe) { // the program's own icon, 32 px premultiplied bgra
    SHFILEINFOW sfi{};
    if (!SHGetFileInfoW(exe.c_str(), 0, &sfi, sizeof(sfi), SHGFI_ICON | SHGFI_LARGEICON) || !sfi.hIcon) return nullptr;
    BITMAPINFO bi{};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), kIconPx, -kIconPx, 1, 32, BI_RGB}; // top-down rows
    void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP dib = dc ? CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
    std::shared_ptr<std::vector<uint32_t>> out;
    if (dib && bits) {
        HGDIOBJ old = SelectObject(dc, dib);
        DrawIconEx(dc, 0, 0, sfi.hIcon, kIconPx, kIconPx, 0, nullptr, DI_NORMAL); // into a zeroed dib: comes out premultiplied
        GdiFlush();
        out = std::make_shared<std::vector<uint32_t>>(static_cast<uint32_t*>(bits), static_cast<uint32_t*>(bits) + kIconPx * kIconPx);
        bool alpha = std::any_of(out->begin(), out->end(), [](uint32_t px) { return (px >> 24) != 0; });
        if (!alpha) // an old icon without alpha: what was drawn is opaque
            for (uint32_t& px : *out)
                if (px & 0xFFFFFF) px |= 0xFF000000;
        SelectObject(dc, old);
    }
    if (dib) DeleteObject(dib);
    if (dc) DeleteDC(dc);
    DestroyIcon(sfi.hIcon);
    return out;
}

std::wstring When(int64_t start) { // "today 14:32", "yesterday 21:05", or the date
    time_t t = (time_t)start, nowT = time(nullptr);
    tm at{}, now{};
    localtime_s(&at, &t), localtime_s(&now, &nowT);
    wchar_t buf[48];
    int days = (now.tm_year - at.tm_year) * 366 + now.tm_yday - at.tm_yday;
    if (days == 0) swprintf_s(buf, L"today %02d:%02d", at.tm_hour, at.tm_min);
    else if (days == 1) swprintf_s(buf, L"yesterday %02d:%02d", at.tm_hour, at.tm_min);
    else wcsftime(buf, 48, L"%d %b", &at);
    return buf;
}

void Art(Canvas& c, const Theme& t, const D2D1_RECT_F& r, float radius, const std::wstring& cover, const std::wstring& exe) { // the game's picture, or a pad where it has none
    if (ID2D1Bitmap* bmp = GameArt(c, cover, exe)) {
        c.Image(bmp, r, radius);
        return;
    }
    c.Fill(r, radius, t.track);
    c.Icon(glyph::Pad, {(r.left + r.right) / 2, (r.top + r.bottom) / 2}, Width(r) * 0.5f, t.textDim);
}

void NowCard(PageCtx& p, const D2D1_RECT_F& r) {
    Canvas& c = p.ui.C();
    const Theme& t = p.shell;
    Model& m = p.m;
    c.Fill(r, 16, CardFill(t));
    bool live = m.games.Playing();
    if (!live && !m.games.HasLast()) {
        c.Icon(glyph::Pad, {r.left + 48, (r.top + r.bottom) / 2}, 34, t.textLow);
        c.Text(m.clipOn ? L"No game played yet" : L"Game detection is off", Rect(r.left + 84, r.top + 30, Width(r) - 100, 20), Weight::Medium, 14, t.text);
        c.Text(m.clipOn ? L"Start one: it shows up here, with how long you play" : L"Switch it on below to see what you play", Rect(r.left + 84, r.top + 52, Width(r) - 100, 18), Weight::Light, 12, t.textDim);
        return;
    }
    const GameLog::Session& s = live ? m.games.Now() : m.games.Last();
    float cy = (r.top + r.bottom) / 2;
    D2D1_RECT_F art = Rect(r.left + 18, cy - kArtBig / 2, kArtBig, kArtBig);
    Art(c, t, art, kArtBigR, s.cover, s.exe);
    bool rec = live && m.clip;
    const ClipKeeper::Mood mood = m.clip.Now();
    size_t kept = ClipCount(m, s.name); // what's in its folder now: clips deleted since don't count, one saved after the game ended does
    bool clips = !live && kept > 0;
    float x = art.right + 16, tw = r.right - x - 16 - (rec ? 2 * kClipBtnW + 20 : clips ? kClipBtnW + 12 : 0);
    c.TextSp(rec ? (mood == ClipKeeper::kPaused ? L"PLAYING NOW  ·  PAUSED" : mood == ClipKeeper::kRecording ? L"PLAYING NOW  ·  RECORDING" : L"PLAYING NOW  ·  WAITING") : live ? L"PLAYING NOW" : L"LAST PLAYED", Rect(x, cy - 36, tw, 14), Weight::Medium, 10, live ? t.accent : t.textLow, 1.4f);
    D2D1_RECT_F btn = Rect(r.right - kClipBtnW - 16, cy - kBtnH / 2, kClipBtnW, kBtnH);
    if (rec && Act(p.ui, t, Ui::Id("gm.clip.save"), btn, L"Save clip", true, false, !m.clip->Paused())) m.ClipSave();
    if (rec && Act(p.ui, t, Ui::Id("gm.clip.pause"), Rect(btn.left - kClipBtnW - 8, btn.top, kClipBtnW, kBtnH), m.clip->Paused() ? L"Resume" : L"Pause", false, false, true)) m.clip.Pause(!m.clip->Paused()); // paused, nothing is kept
    if (clips && Act(p.ui, t, Ui::Id("gm.clip.open"), btn, L"Its clips", false, false, true)) OpenRecordings(s.name);
    c.Text(s.name, Rect(x, cy - 20, tw, 24), Weight::Semi, 17, t.text);
    std::wstring line = live ? GameLog::Span(s.secs) + L" so far" : L"Played " + GameLog::Span(s.secs) + L"  ·  " + When(s.start);
    if (kept > 0) line += L"  ·  " + std::to_wstring(kept) + (kept == 1 ? L" clip" : L" clips");
    c.Text(line, Rect(x, cy + 6, tw, 18), Weight::Light, 12, t.textDim);
    if (const GameLog::Total* tot = m.games.TotalOf(s.id))
        c.Text(L"Today " + GameLog::Span(tot->today + (live ? s.secs : 0)) + L"  ·  this week " + GameLog::Span(tot->week + (live ? s.secs : 0)), Rect(x, cy + 24, tw, 18), Weight::Light, 11.5f, t.textLow);
    if (live) m.facesDue = true; // its clock counts up: the next second draws too
}

void ListRunning() { // programs with a window of their own right now, once each
    running.clear();
    struct Ask { std::vector<Running>* out; std::unordered_set<std::wstring> seen; } ask{&running, {}};
    EnumWindows([](HWND w, LPARAM lp) -> BOOL {
        Ask& a = *reinterpret_cast<Ask*>(lp);
        if (!IsWindowVisible(w) || GetWindow(w, GW_OWNER) || (GetWindowLongW(w, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) || GetWindowTextLengthW(w) == 0) return TRUE;
        DWORD pid = sys::games::WindowPid(w); // a store game's frame: the game inside it, as detection sees it
        if (pid == GetCurrentProcessId()) return TRUE;
        std::wstring exe = sys::games::Lower(sys::games::ExeOf(pid));
        if (exe.empty() || exe.find(L"\\windows\\") != std::wstring::npos || !a.seen.insert(exe).second) return TRUE; // windows' own: never a game
        wchar_t title[256] = {};
        GetWindowTextW(w, title, (int)std::size(title));
        a.out->push_back({exe, *title ? std::wstring(title) : sys::games::ProductName(exe)}); // what its window is called, as the taskbar shows it
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ask));
    std::sort(running.begin(), running.end(), [](const Running& x, const Running& y) { return sys::games::Lower(x.name) < sys::games::Lower(y.name); });
}

void InfoDot(Ui& ui, const Theme& t, D2D1_POINT_2F at, const char* id, const wchar_t* const* lines) { // ⓘ: hovered, its two lines say what the setting beside it is for
    Canvas& c = ui.C();
    D2D1_RECT_F r = {at.x - kInfoR, at.y - kInfoR, at.x + kInfoR, at.y + kInfoR};
    bool hover = ui.Button(Ui::Id(id, 1), Inset(r, -4, -4)).hover;
    ui.Name(std::wstring(lines[0]) + L" " + lines[1]);
    float a = ui.Smooth(Ui::Id(id), hover ? 1.0f : 0, w::kPopFade);
    Color ink = t.textDim.Mix(t.text, a);
    c.Stroke(r, kInfoR, ink, 1.2f);
    c.Text(L"i", Rect(r.left, r.top - 0.5f, 2 * kInfoR, 2 * kInfoR), Weight::Semi, 10.5f, ink, Align::Center);
    if (a > tipFade) tipAt = at, tipFade = a, tipLines = lines; // the one fading in, or still fading out, has the tip
}

void InfoTip(Canvas& c, const Theme& t, const D2D1_RECT_F& area) { // drawn last, over both columns
    if (tipFade < 0.01f) return;
    float wide = 0;
    for (int i = 0; i < 2; ++i) wide = (std::max)(wide, c.Measure(tipLines[i], Weight::Regular, 12));
    wide += kTipSlack; // drawn in exactly its measured width, the line is trimmed to "…"
    float w = wide + 2 * kTipPad, h = 2 * kTipLine + 2 * kTipPad - 6;
    float x = (std::clamp)(tipAt.x - 24, area.left, area.right - w), y = tipAt.y + kInfoR + 8;
    D2D1_RECT_F r = Rect(x, y, w, h);
    w::Pop(c, t, r, w::kPopRadius, tipFade);
    for (int i = 0; i < 2; ++i) c.Text(tipLines[i], Rect(x + kTipPad, y + kTipPad - 3 + i * kTipLine, wide, kTipLine), Weight::Regular, 12, (i ? t.textDim : t.text).Alpha(tipFade));
}

float SettingsH() { return 30 + 4 * kLine + 8 + kLine + kSlideH + 3 * kLine + 12 + 8 + kSlideH + 4 + 14 * kLine + kPhraseRowH + kNoteH; } // the card's title, four switches, the sound's look, its volume, three switches; then clips: the length, six choices, the microphone, four switches, the phrase, three keys, a note

void NextMic(Model& m) { // voice chat's, then each microphone windows has, then voice chat's again. only on a click: listing them asks windows
    std::wstring def;
    const std::vector<sys::OutDev> mics = sys::ListIns(def);
    size_t at = 0; // 0 voice chat's, else one past its place in the list
    for (size_t i = 0; i < mics.size() && !m.clipMicId.empty(); ++i)
        if (mics[i].id == m.clipMicId) at = i + 1;
    const size_t next = (at + 1) % (mics.size() + 1);
    m.clipMicId = next ? mics[next - 1].id : std::wstring(), m.clipMicName = next ? mics[next - 1].name : std::wstring();
    sys::SaveText(L"ClipMicId", m.clipMicId), sys::SaveText(L"ClipMicName", m.clipMicName); // the recorder takes it with the next second's look
}

void NameField(Ui& ui, const Theme& t, Model& m, const D2D1_RECT_F& r);

void Settings(PageCtx& p, const D2D1_RECT_F& r) {
    Ui& ui = p.ui;
    Canvas& c = ui.C();
    const Theme& t = p.shell;
    Model& m = p.m;
    D2D1_RECT_F in = Box(c, t, r, L"Settings");
    float resetX = in.right - history::kResetW, histX = resetX - 8 - history::kW, headY = r.top + 4;
    if (Act(ui, t, Ui::Id("gm.reset"), Rect(resetX, headY, history::kResetW, 24), L"Reset", false, false, Snap(m) != Defaults())) Load(m, Defaults()); // undo brings it back
    int go = history::Buttons(ui, t, "gm.hist", histX, headY + 12, hist, true);
    if (go < 0) Load(m, hist.Undo());
    else if (go > 0) Load(m, hist.Redo());
    float y = in.top;
    auto row = [&](const char* id, const wchar_t* label, int& field, const wchar_t* key, bool enabled = true) {
        if (SwitchRow(ui, t, id, Rect(in.left, y, Width(in), kLine), label, field != 0, enabled)) Flip(m, field, key);
        y += kLine;
    };
    bool on = m.clipOn != 0;
    row("gm.detect", L"Record games", m.clipOn, L"ClipOn"); // off: the page goes back to what it's for and asks again
    row("gm.pill", L"A pill when a game starts", m.gamePill, L"GamePill", on);
    row("gm.summary", L"A pill with the time played when it closes", m.gameSummary, L"GameSummary", on);
    row("gm.quiet", L"Do not disturb while playing", m.gameQuiet, L"GameQuiet", on);
    y += 8;
    c.Text(L"Sounds", Rect(in.left, y, 80, kLine), Weight::Regular, 11.5f, t.text);
    InfoDot(ui, t, {in.left + c.Measure(L"Sounds", Weight::Regular, 11.5f) + kInfoR + 8, y + kLine / 2}, "gm.info", kInfoLines);
    const wchar_t* styles[sys::cues::kStyles];
    for (int i = 0; i < sys::cues::kStyles; ++i) styles[i] = sys::cues::StyleName(i);
    float segW = (std::min)(220.0f, Width(in) - 90);
    int pick = Segmented(ui, t, "gm.style", Rect(in.right - segW, y + (kLine - kSegH) / 2, segW, kSegH), styles, sys::cues::kStyles, m.cueStyle, true);
    if (pick >= 0) m.SetPref(m.cueStyle, L"CueStyle", pick), sys::cues::Play(sys::cues::kGameOn, pick, m.cueVol); // heard as it's picked
    y += kLine;
    float v = m.cueVol / (float)sys::cues::kVolMax;
    bool done = false;
    if (Knob(ui, t, Ui::Id("gm.vol"), Rect(in.left, y, Width(in), kSlideH), L"Volume", std::to_wstring(m.cueVol) + L"%", v, true, done, 0.05f)) m.cueVol = (int)std::lround(v * sys::cues::kVolMax);
    if (done) m.SetPref(m.cueVol, L"CueVolume", m.cueVol), sys::cues::Play(sys::cues::kGameOn, m.cueStyle, m.cueVol);
    y += kSlideH;
    auto cue = [&](const char* id, const wchar_t* label, int& field, const wchar_t* key, sys::cues::Cue which) { // a switch, and a button to hear it
        if (SwitchRow(ui, t, id, Rect(in.left, y, Width(in) - kPlay - 6, kLine), label, field != 0)) Flip(m, field, key);
        if (w::IconBtn(ui, t, Ui::Id(id, 7), {in.right - kPlay / 2, y + kLine / 2}, kPlay, glyph::Play, 16)) sys::cues::Play(which, m.cueStyle, m.cueVol);
        ui.Name(std::wstring(L"Hear: ") + label);
        y += kLine;
    };
    cue("gm.cue.on", L"Sound when a game starts", m.cueOn, L"CueGameOn", sys::cues::kGameOn);
    cue("gm.cue.off", L"Sound when it closes", m.cueOff, L"CueGameOff", sys::cues::kGameOff);
    row("gm.cue.always", L"Even when the pill can be seen", m.cueAlways, L"CueAlways");
    y += 8;
    bool rec = on;
    auto choice = [&](const char* id, const wchar_t* label, const wchar_t* const* names, int n, int cur) { // a label left, its choices right
        c.Text(label, Rect(in.left, y, 90, kLine), Weight::Regular, 11.5f, rec ? t.text : t.textLow);
        float widest = 0;
        for (int i = 0; i < n; ++i) widest = (std::max)(widest, c.Measure(names[i], Weight::Medium, 11.5f));
        float w = (std::min)((std::max)(kSegMinW, n * (widest + 2 * kSegPad)), Width(in) - kSegLabelW); // every option with room round its word: the lit one never hugs its text
        int pick = Segmented(ui, t, id, Rect(in.right - w, y + (kLine - kSegH) / 2, w, kSegH), names, n, cur, rec);
        y += kLine;
        return pick;
    };
    { // the length on a slider, fifteen seconds to thirty minutes: set when it's let go, so the recorder starts again once, not on every step
        constexpr int kSteps = (int)std::size(Model::kClipSecs);
        static float drag = -1; // where the slider is while it's held
        int at = (int)(std::find(std::begin(Model::kClipSecs), std::end(Model::kClipSecs), m.clipSecs) - std::begin(Model::kClipSecs));
        float pos = drag >= 0 ? drag : (float)at / (kSteps - 1);
        int shown = (int)std::lround(pos * (kSteps - 1));
        int mb = (int)std::lround(MbPerSec(m) * Model::kClipSecs[shown]);
        std::wstring value = Model::ClipSpan(Model::kClipSecs[shown]) + L"  ·  " + (mb >= 1024 ? std::to_wstring((mb + 512) / 1024) + L" GB" : std::to_wstring(mb) + L" MB"); // short: it shares the row with the label
        bool released = false;
        if (sheet::Knob(ui, t, Ui::Id("gm.clip.len"), Rect(in.left, y, Width(in), sheet::kSlideH), L"Length kept", value, pos, rec, released, 1.0f / (kSteps - 1))) drag = pos;
        if (released && drag >= 0) {
            m.SetPref(m.clipSecs, L"ClipSeconds", Model::kClipSecs[(int)std::lround(drag * (kSteps - 1))]);
            drag = -1;
        }
        y += sheet::kSlideH + 4;
    }
    const wchar_t* qualities[] = {L"Light", L"Balanced", L"High", L"Max"};
    if (int got = choice("gm.clip.q", L"Quality", qualities, Model::kClipQualities, m.clipQuality); got >= 0) m.SetPref(m.clipQuality, L"ClipQuality", got);
    const wchar_t* afters[] = {L"Off", L"5 s", L"10 s"};
    int afterAt = (int)(std::find(std::begin(Model::kClipAfters), std::end(Model::kClipAfters), m.clipAfter) - std::begin(Model::kClipAfters));
    float afterY = y;
    if (int got = choice("gm.clip.after", L"After the key", afters, 3, afterAt); got >= 0) m.SetPref(m.clipAfter, L"ClipAfter", Model::kClipAfters[got]);
    InfoDot(ui, t, {in.left + c.Measure(L"After the key", Weight::Regular, 11.5f) + kInfoR + 8, afterY + kLine / 2}, "gm.info.after", kAfterLines);
    const wchar_t* rates[] = {L"30 fps", L"60 fps", L"120 fps"};
    int fpsAt = (int)(std::find(std::begin(Model::kClipFpss), std::end(Model::kClipFpss), m.clipFps) - std::begin(Model::kClipFpss));
    if (int got = choice("gm.clip.fps", L"Frame rate", rates, (int)std::size(Model::kClipFpss), fpsAt); got >= 0) m.SetPref(m.clipFps, L"ClipFps", Model::kClipFpss[got]);
    const wchar_t* sizes[] = {L"Game's", L"1440p", L"1080p", L"720p"};
    int sizeAt = (int)(std::find(std::begin(Model::kClipHeights), std::end(Model::kClipHeights), m.clipHeight) - std::begin(Model::kClipHeights));
    if (int got = choice("gm.clip.size", L"Size", sizes, 4, sizeAt); got >= 0) m.SetPref(m.clipHeight, L"ClipHeight", Model::kClipHeights[got]); // only ever scaled down
    const wchar_t* sounds[] = {L"None", L"The game", L"All"};
    if (int got = choice("gm.clip.snd", L"Sound", sounds, 3, m.clipAudio); got >= 0) m.SetPref(m.clipAudio, L"ClipAudio", got);
    const wchar_t* marks[] = {L"Sound only", L"Mark and sound"}; // by clipMark
    float markY = y;
    if (int got = choice("gm.clip.mark", L"In the game", marks, 2, m.clipMark); got >= 0) m.SetPref(m.clipMark, L"ClipMark", got);
    InfoDot(ui, t, {in.left + c.Measure(L"In the game", Weight::Regular, 11.5f) + kInfoR + 8, markY + kLine / 2}, "gm.info.mark", kMarkLines);
    row("gm.clip.mic", L"Your microphone too", m.clipMic, L"ClipMic", rec);
    { // which one: a click goes on to the next windows has
        const bool live = rec && m.clipMic;
        const std::wstring name = m.clipMicId.empty() ? std::wstring(L"Same as voice chat") : m.clipMicName;
        c.Text(L"Microphone", Rect(in.left, y, 90, kLine), Weight::Regular, 11.5f, live ? t.text : t.textLow);
        const D2D1_RECT_F chip = Rect(in.right - kMicChipW, y + (kLine - kSegH) / 2, kMicChipW, kSegH);
        if (live) {
            if (w::Chip(ui, t, Ui::Id("gm.clip.micpick"), chip, name, false)) NextMic(m);
            ui.Name(L"Microphone: " + name + L". Click for the next one");
        } else {
            c.Text(name, Inset(chip, 10, 0), Weight::Medium, 11.5f, t.textLow, Align::Center);
        }
        y += kLine;
    }
    row("gm.clip.cursor", L"Show the mouse pointer", m.clipCursor, L"ClipCursor", rec);
    row("gm.clip.full", L"Always full quality", m.clipFull, L"ClipFull", rec);
    InfoDot(ui, t, {in.left + c.Measure(L"Always full quality", Weight::Regular, 11.5f) + kInfoR + 8, y - kLine / 2}, "gm.info.full", kFullLines);
    row("gm.clip.voice", L"Say a phrase to save a clip", m.clipVoice, L"ClipVoice", rec);
    InfoDot(ui, t, {in.left + c.Measure(L"Say a phrase to save a clip", Weight::Regular, 11.5f) + kInfoR + 8, y - kLine / 2}, "gm.info.voice", kVoiceLines);
    {
        bool live = rec && m.clipVoice, editing = m.field == Model::kFieldClipPhrase;
        float mid = y + kPhraseRowH / 2;
        c.Text(L"Phrase", Rect(in.left, mid - kLine / 2, 90, kLine), Weight::Regular, 11.5f, live ? t.text : t.textLow);
        std::wstring tail = m.clipPhrase.size() > kWakeLen ? m.clipPhrase.substr(kWakeLen) : L"";
        const std::wstring& words = editing ? m.fieldEdit : tail;
        float boxW = (std::max)(c.Measure(words, Weight::Medium, kPhraseBig) + 2 * kPhrasePad + (editing ? 4 : 0), kPhraseMinW);
        D2D1_RECT_F box = Rect(in.right - boxW, mid - kPhraseBoxH / 2, boxW, kPhraseBoxH);
        float wakeW = c.Measure(L"Astra", Weight::Medium, kPhraseBig) + 2;
        c.Text(L"Astra", Rect(box.left - kPhraseGap - wakeW, box.top, wakeW, kPhraseBoxH), Weight::Medium, kPhraseBig, live ? t.accentHi : t.textLow); // fixed: the word that wakes it
        Ui::Hit h = live && !editing ? ui.Button(Ui::Id("gm.clip.phrase"), box) : Ui::Hit{};
        float hov = ui.Smooth(Ui::Id("gm.clip.phrase.h"), h.hover ? 1.0f : 0, 16);
        if (editing) {
            c.Fill(box, 9, t.track.Mix(t.cardHi, 0.5f));
            c.Stroke(box, 9, t.accent.Alpha(0.8f), 1);
            ui.KeepAlive(); // the caret blinks
        } else if (hov > 0.002f) {
            c.Fill(box, 9, t.track.Alpha(0.8f * hov));
        }
        bool caret = editing && (int)(ui.Now() * 2) % 2 == 0;
        c.Text(words + (caret ? L"|" : L""), Rect(box.left + kPhrasePad, box.top, boxW - kPhrasePad, kPhraseBoxH), Weight::Medium, kPhraseBig, live ? t.text : t.textLow);
        if (!editing && live) c.Line({box.left + kPhrasePad, box.bottom - 5}, {box.right - kPhrasePad, box.bottom - 5}, t.textLow.Alpha(0.5f + 0.5f * hov), 1); // can be changed
        if (h.clicked) m.field = Model::kFieldClipPhrase, m.fieldEdit = tail;
        ui.Name(L"Phrase: " + m.clipPhrase);
        y += kPhraseRowH;
    }
    auto keyChip = [&](const char* id, const wchar_t* label, int which, int combo) { // click, then press the key; esc keeps it
        c.Text(label, Rect(in.left, y, 140, kLine), Weight::Regular, 11.5f, rec ? t.text : t.textLow);
        if (which >= 2) InfoDot(ui, t, {in.left + c.Measure(label, Weight::Regular, 11.5f) + kInfoR + 8, y + kLine / 2}, which == 2 ? "gm.info.pause" : "gm.info.long", which == 2 ? kPauseLines : kLongLines); // what the key is for
        D2D1_RECT_F chip = Rect(in.right - kChipW, y + (kLine - kSegH) / 2, kChipW, kSegH);
        bool waiting = m.clipKeyWhich == which;
        std::wstring shown = waiting ? L"Press a key" : (combo & 0xFF) ? StagePrefs::Name((UINT)combo) : L"None";
        if (w::Chip(ui, t, Ui::Id(id), chip, shown, waiting) && rec) m.clipKeyWhich = waiting ? 0 : which;
        if (waiting && ui.In().pressed && !Inside(chip, ui.In().mouse)) m.clipKeyWhich = 0; // clicked away: the key stays as it was
        y += kLine;
    };
    keyChip("gm.clip.key", L"Save shortcut", 1, m.clipKey);
    keyChip("gm.clip.pkey", L"Pause shortcut", 2, m.clipKeyPause);
    keyChip("gm.clip.lkey", L"Long clip shortcut", 3, m.clipKeyLong);
    const double perSec = MbPerSec(m); // megabytes
    const std::wstring why = m.clip.Why();
    const bool noClip = !m.clipNot.empty() && GetTickCount64() - m.clipNotAt < kNotShowMs;
    std::wstring note, sub;
    if (m.clipKeyWhich) note = m.clipKeyWhich >= 2 ? L"Press the key, with Ctrl, Alt or Shift if you like. Backspace: none" : L"Press the key, with Ctrl, Alt or Shift if you like. Esc keeps the old one";
    else if (m.clipKeyClash) note = L"Already taken: " + m.ClipKeysTaken() + L". Pick a different one";
    else if (noClip) note = m.clipNot;
    else if (!why.empty()) note = why;
    else if (m.field == Model::kFieldClipPhrase) note = L"Up to two short words after Astra, then Enter. Esc keeps the old ones";
    else if (rec && m.clipVoice && !m.PhraseWhy().empty()) note = m.PhraseWhy();
    else if (m.clip) note = L"Only the game's window is recorded. " + std::to_wstring((int)std::lround(m.clip->Bytes() / 1048576.0)) + L" MB kept " + (m.clip->OnDisk() ? L"on disk" : L"in memory") + (m.clip->HardwareEncoder() ? L"" : L", encoded by the processor");
    else note = L"Only the game's window is recorded, never the screen. About " + std::to_wstring((int)std::lround(perSec * m.ClipKeep())) + L" MB of " + (sys::clip::FitsMemory(perSec * 1e6, m.ClipKeep()) ? L"memory" : L"disk") + L" while playing";
    sub = L"Saved to Videos\\Astraeus, a folder for each game";
    if (m.clip)
        if (const sys::clip::Setup got = m.clip->Encoder(); got.hardware && got.step > 0) sub = L"Recorded at " + std::to_wstring(got.height) + L"p, " + std::to_wstring(got.fps) + L" fps: this graphics card takes no more";
    if (m.clip)
        if (const sys::clip::Ease e = m.clip->Eased(); e.fps || e.lighter) sub = e.fps ? L"Recording at " + std::to_wstring(e.fps) + L" fps to keep the game smooth" : L"Recording lighter to keep the game smooth";
    if (m.clip) {
        const sys::clip::Hearing h = m.clip->Hears();
        if (m.clipMic && h.headset) sub = L"The headset's microphone is left out: it would thin the game's sound. Pick it by name to use it";
        else if (m.clipAudio && !h.game.open && FAILED(h.game.hr) && h.game.hr != HRESULT_FROM_WIN32(ERROR_NOT_FOUND)) { // not found: the game's process ended, it's followed to its next
            wchar_t said[96];
            swprintf_s(said, L"The game's sound can't be recorded just now (0x%08lX)", (unsigned long)h.game.hr);
            sub = said;
        }
    }
    if (m.clip && m.clip->Room() < m.ClipKeep()) sub = L"The disk is nearly full: there's room for the last " + Model::ClipSpan((int)m.clip->Room()) + L" only";
    bool bad = m.clipKeyClash || noClip || (!why.empty() && m.clip.Now() != ClipKeeper::kSoon) || (rec && m.clipVoice && !m.PhraseWhy().empty() && m.field != Model::kFieldClipPhrase && !m.clipKeyWhich);
    c.Text(note, Rect(in.left, y + 2, Width(in), 16), Weight::Light, 11, bad ? kDanger : t.textDim);
    c.Text(sub, Rect(in.left, y + 18, Width(in), 16), Weight::Light, 11, t.textLow);
}

std::vector<const GameLog::Total*> TopPlayed(Model& m) { // most played of what's still installed: an uninstalled game leaves the page
    std::vector<const GameLog::Total*> top;
    for (const auto& t : m.games.Totals()) {
        if (top.size() >= (size_t)kTopPlayed) break;
        if (m.games.Installed(t.id)) top.push_back(&t);
    }
    return top;
}

float LibraryH(Model& m) {
    if (adding) return kListHead + (float)(running.size() + 1) * kRowH2;
    size_t top = TopPlayed(m).size();
    size_t hidden = m.games.Hidden() ? 1 + (showHidden ? m.games.Hidden() : 0) : 0;
    return (top ? kListHead + top * kRowH2 + kGap : 0) + kListHead + kSortH + (float)(std::max)((size_t)1, m.games.Library().size()) * kRowH2 + (float)hidden * kRowH2;
}

bool RowBase(Ui& ui, const Theme& t, uint32_t id, const D2D1_RECT_F& r, const std::wstring& cover, const std::wstring& exe, const std::wstring& name, const std::wstring& sub, float right);

void NameField(Ui& ui, const Theme& t, Model& m, const D2D1_RECT_F& r) { // the game's new name being typed, in place of its name
    Canvas& c = ui.C();
    c.Fill(r, 7, t.track.Mix(t.cardHi, 0.5f));
    c.Stroke(r, 7, t.accent.Alpha(0.8f), 1);
    bool caret = (int)(ui.Now() * 2) % 2 == 0;
    c.Text(m.fieldEdit + (caret ? L"|" : L""), {r.left + 6, r.top, r.right - 6, r.bottom}, Weight::Medium, 13, t.text);
    ui.KeepAlive();
}

bool HoldRemove(Ui& ui, const Theme& t, uint32_t id, const D2D1_RECT_F& r) { // fills red while held, fires when full
    Canvas& c = ui.C();
    float prog = 0;
    bool fire = ui.Hold(id, r, kHoldSec, prog);
    bool hover = Inside(r, ui.In().mouse);
    float rad = Height(r) / 2;
    c.Fill(r, rad, kDanger.Alpha(hover ? 0.16f : 0.0f));
    c.Stroke(r, rad, (hover ? kDanger : t.hairTop).Alpha(hover ? 0.7f : 1.0f), 1);
    if (prog > 0) c.Fill(Rect(r.left, r.top, Width(r) * prog, Height(r)), rad, kDanger.Alpha(0.30f));
    c.Text(L"Hold to remove", r, Weight::Medium, 11.5f, hover ? kDanger : t.textDim, Align::Center);
    ui.Name(L"Hold to remove for good");
    return fire;
}

void HiddenRows(PageCtx& p, float& y, const D2D1_RECT_F& col) { // hidden as not games: held, one is forgotten entirely
    Ui& ui = p.ui;
    Model& m = p.m;
    if (hiddenList.size() != m.games.Hidden()) hiddenList = m.games.HiddenGames();
    for (size_t i = 0; i < hiddenList.size(); ++i, y += kRowH2) {
        const sys::games::Game& g = hiddenList[i];
        D2D1_RECT_F row = Rect(col.left, y, Width(col), kRowH2 - 4);
        if (row.bottom < p.area.top || row.top > p.area.bottom) continue;
        RowBase(ui, p.shell, Ui::Id("gm.hid", (int)i), row, g.cover, g.exe, g.name, L"Hidden as not a game", kHoldW + 12);
        if (HoldRemove(ui, p.shell, Ui::Id("gm.hid.rm", (int)i), Rect(row.right - kHoldW - 6, (row.top + row.bottom) / 2 - kBtnH / 2, kHoldW, kBtnH))) {
            m.games.Remove(g.id); // the list changes under the loop: the next frame draws the new one
            hiddenList.clear();
            return;
        }
    }
}

bool RowBase(Ui& ui, const Theme& t, uint32_t id, const D2D1_RECT_F& r, const std::wstring& cover, const std::wstring& exe, const std::wstring& name, const std::wstring& sub, float right) { // picture, name, a line under it; true when hovered
    Canvas& c = ui.C();
    bool hover = Inside(r, ui.In().mouse);
    c.Fill(r, 12, t.text.Alpha(0.05f * ui.Smooth(id, hover ? 1.0f : 0, w::kRowFade)));
    float cy = (r.top + r.bottom) / 2;
    Art(c, t, Rect(r.left + 8, cy - kArtRow / 2, kArtRow, kArtRow), kArtRowR, cover, exe);
    float x = r.left + 8 + kArtRow + 12, tw = r.right - right - x;
    c.Text(name, Rect(x, cy - 17, tw, 18), Weight::Medium, 13, t.text);
    c.Text(sub, Rect(x, cy + 1, tw, 16), Weight::Light, 11.5f, t.textDim);
    return hover;
}

void Adding(PageCtx& p, float& y, const D2D1_RECT_F& col) {
    Ui& ui = p.ui;
    const Theme& t = p.shell;
    Model& m = p.m;
    Head(ui, t, Rect(col.left, y, Width(col), kListHead), L"OPEN RIGHT NOW", false);
    if (Act(ui, t, Ui::Id("gm.add.cancel"), Rect(col.right - kBtnW, y + 3, kBtnW, kBtnH), L"Cancel", false, false, true)) adding = false;
    if (Act(ui, t, Ui::Id("gm.add.browse"), Rect(col.right - 2 * kBtnW - 8, y + 3, kBtnW, kBtnH), L"Browse…", true, false, true)) adding = false, PostMessageW(m.notify, WM_APP_GAMEPICK, 0, 0);
    y += kListHead;
    for (size_t i = 0; i < running.size(); ++i, y += kRowH2) {
        const Running& r = running[i];
        D2D1_RECT_F row = Rect(col.left, y, Width(col), kRowH2 - 4);
        if (row.bottom < p.area.top || row.top > p.area.bottom) continue;
        RowBase(ui, t, Ui::Id("gm.run", (int)i), row, L"", r.exe, r.name, r.exe.substr(r.exe.find_last_of(L'\\') + 1), kBtnW + 12);
        if (Act(ui, t, Ui::Id("gm.run.add", (int)i), Rect(row.right - kBtnW - 6, (row.top + row.bottom) / 2 - kBtnH / 2, kBtnW, kBtnH), L"It's a game", false, false, true)) {
            m.games.Mark(r.exe, r.name);
            adding = false;
            return;
        }
    }
    if (running.empty()) ui.C().Text(L"Nothing has a window open. Start the game, or browse for it", Rect(col.left + 8, y, Width(col) - 16, kRowH2), Weight::Light, 12, t.textDim);
}

void Library(PageCtx& p, float& y, const D2D1_RECT_F& col) {
    Ui& ui = p.ui;
    Canvas& c = ui.C();
    const Theme& t = p.shell;
    Model& m = p.m;
    auto visible = [&](const D2D1_RECT_F& r) { return r.bottom >= p.area.top && r.top <= p.area.bottom; };
    std::vector<const GameLog::Total*> top = TopPlayed(m);
    if (!top.empty()) {
        Head(ui, t, Rect(col.left, y, Width(col), kListHead), L"MOST PLAYED", false);
        y += kListHead;
        for (size_t i = 0; i < top.size(); ++i, y += kRowH2) {
            const GameLog::Total& g = *top[i];
            D2D1_RECT_F row = Rect(col.left, y, Width(col), kRowH2 - 4);
            if (!visible(row)) continue;
            const sys::games::Game* own = m.games.GameOf(g.id);
            std::wstring cover = own ? own->cover : L"";
            RowBase(ui, t, Ui::Id("gm.top", (int)i), row, cover, g.exe, g.name, L"Today " + GameLog::Span(g.today) + L"  ·  this week " + GameLog::Span(g.week), 120);
            c.Text(GameLog::Span(g.all), Rect(row.right - 120, row.top, 108, Height(row)), Weight::Medium, 12.5f, t.text, Align::Right);
        }
        y += kGap;
    }
    const auto& lib = m.games.Library();
    std::wstring head = L"ON THIS PC  ·  " + std::to_wstring(lib.size());
    Head(ui, t, Rect(col.left, y, Width(col), kListHead), head.c_str(), m.games.Scanning());
    if (Act(ui, t, Ui::Id("gm.add"), Rect(col.right - kBtnW, y + 3, kBtnW, kBtnH), L"Add a game", true, false, true)) adding = true, ListRunning(), scrollMain = 0; // to the top: the list's header, with Browse, in view
    if (Act(ui, t, Ui::Id("gm.rescan"), Rect(col.right - 2 * kBtnW - 8, y + 3, kBtnW, kBtnH), L"Look again", false, m.games.Scanning(), true)) m.games.Rescan();
    y += kListHead;
    const wchar_t* sorts[] = {L"A to Z", L"Last played", L"Most played"};
    float sx = col.right - 4;
    for (int i = 2; i >= 0; --i) { // plain words, right to left: the one in use reads as text, the rest stay quiet
        float w = c.Measure(sorts[i], Weight::Medium, kSortText) + kTipSlack;
        D2D1_RECT_F r = Rect(sx - w, y, w, kSortH);
        Ui::Hit hit = ui.Button(Ui::Id("gm.sort", i), r);
        bool on = m.gameSort == i;
        if (hit.clicked && !on) m.SetPref(m.gameSort, L"GameSort", i);
        ui.Name(std::wstring(L"Sort by ") + sorts[i]);
        c.Text(sorts[i], r, on ? Weight::Medium : Weight::Regular, kSortText, on ? t.text : hit.hover ? t.textDim : t.textLow, Align::Right);
        sx -= w + (i ? kSortGap : 0);
        if (i) c.Text(L"·", Rect(sx, y, kSortGap, kSortH), Weight::Regular, kSortText, t.textLow, Align::Center);
    }
    y += kSortH;
    if (lib.empty()) {
        c.Text(m.games.Scanning() ? L"Looking through your launchers…" : L"No launcher games found. Add one by hand", Rect(col.left + 8, y, Width(col) - 16, kRowH2), Weight::Light, 12, t.textDim);
        y += kRowH2;
    }
    const std::vector<int>& order = m.games.Order(m.gameSort);
    bool menuOpen = !menuFor.empty();
    for (size_t k = 0; k < order.size(); ++k, y += kRowH2) {
        size_t i = (size_t)order[k];
        const sys::games::Game& g = lib[i];
        D2D1_RECT_F row = Rect(col.left, y, Width(col), kRowH2 - 4);
        if (!visible(row)) continue;
        const GameLog::Total* tot = m.games.TotalOf(g.id);
        std::wstring sub = sys::games::SourceName(g.source);
        if (tot) sub += m.gameSort == GameLog::kByRecent ? L"  ·  " + When(tot->last) : L"  ·  " + GameLog::Span(tot->all) + L" played";
        else if (m.gameSort != GameLog::kByName) sub += L"  ·  never played";
        if (!menuOpen && ui.RClick(row)) menuFor = g.id, menuAt = ui.In().mouse, menuSince = ui.Now();
        bool naming = m.field == Model::kFieldGameName && m.gameNaming == g.id;
        bool hover = RowBase(ui, t, Ui::Id("gm.lib", (int)i), row, g.cover, g.exe.empty() && tot ? tot->exe : g.exe, naming ? L"" : g.name, naming ? L"Enter keeps it, its cover is looked for  ·  Esc cancels" : sub, kRowBtns);
        if (naming) NameField(ui, t, m, Rect(row.left + 8 + kArtRow + 6, (row.top + row.bottom) / 2 - 21, Width(row) - kArtRow - 20 - kRowBtns, 22));
        if (!naming && !menuOpen && (hover || ui.Hovered() == Ui::Id("gm.lib.x", (int)i) || ui.Hovered() == Ui::Id("gm.lib.name", (int)i))) {
            if (w::IconBtn(ui, t, Ui::Id("gm.lib.name", (int)i), {row.right - 56, (row.top + row.bottom) / 2}, 28, glyph::Edit, 15)) m.field = Model::kFieldGameName, m.gameNaming = g.id, m.fieldEdit = g.name;
            ui.Name(L"Rename: " + g.name);
            if (w::IconBtn(ui, t, Ui::Id("gm.lib.x", (int)i), {row.right - 22, (row.top + row.bottom) / 2}, 28, glyph::Close, 16)) {
                m.games.Forget(g); // the list changes under the loop: stop here, the next frame draws the new one
                return;
            }
            ui.Name(L"Not a game: " + g.name);
        }
    }
    if (m.games.Hidden()) {
        std::wstring n = std::to_wstring(m.games.Hidden()) + (m.games.Hidden() == 1 ? L" hidden as not a game" : L" hidden as not games");
        c.Text(n, Rect(col.left + 8, y, Width(col) - kBtnW - 24, kRowH2), Weight::Light, 12, t.textDim);
        if (Act(ui, t, Ui::Id("gm.unhide"), Rect(col.right - kBtnW, y + (kRowH2 - kBtnH) / 2, kBtnW, kBtnH), showHidden ? L"Hide list" : L"Show them", false, false, true)) showHidden = !showHidden, hiddenList.clear();
        y += kRowH2;
        if (showHidden) HiddenRows(p, y, col);
    } else {
        showHidden = false;
    }
}

void GameMenu(PageCtx& p) { // right-click on a game: drawn last, over everything
    if (menuFor.empty()) return;
    Ui& ui = p.ui;
    Canvas& c = ui.C();
    const Theme& t = p.shell;
    Model& m = p.m;
    const sys::games::Game* g = m.games.GameOf(menuFor);
    if (!g || adding) {
        menuFor.clear();
        return;
    }
    enum { kClips, kCover, kOwn, kRename, kRecord, kNotGame, kItems };
    bool off = m.clipsOff.count(g->id) != 0;
    const wchar_t* labels[] = {L"Recordings", L"Get its cover again", L"Use my own picture…", L"Rename", off ? L"Record this game" : L"Don't record this game", L"Not a game"};
    float h = 2 * kMenuPad + (float)kItems * kMenuRow;
    float x = (std::clamp)(menuAt.x, p.area.left, p.area.right - kMenuW), y = menuAt.y;
    if (y + h > p.area.bottom) y = (std::max)(p.area.top, menuAt.y - h); // no room below: it opens upward
    float k = ui.SmoothFrom(Ui::Id("gm.menu.in"), 1, 0, w::kPopFade);
    D2D1_RECT_F box = Rect(x, y + (1 - k) * 6, kMenuW, h);
    w::Pop(c, t, box, w::kPopRadius, k);
    for (int i = 0; i < kItems; ++i) {
        D2D1_RECT_F row = Rect(box.left + kMenuPad, box.top + kMenuPad + i * kMenuRow, kMenuW - 2 * kMenuPad, kMenuRow);
        uint32_t id = Ui::Id("gm.menu.row", i);
        Ui::Hit hit = ui.Button(id, row);
        float hv = w::RowHover(ui, id, hit.hover);
        bool danger = i == kNotGame;
        if (hv > 0.01f) c.Fill(row, w::kRowRadius, (danger ? kDanger.Alpha(0.22f) : t.track).Alpha(hv));
        c.Text(labels[i], Inset(row, 10, 0), Weight::Regular, 12, danger ? kDanger : t.text);
        if (!hit.clicked) continue;
        sys::games::Game pick = *g; // the actions below change the list it lives in
        menuFor.clear();
        if (i == kClips) OpenRecordings(pick.name);
        else if (i == kRecord) m.ClipOff(pick.id, !off);
        else if (i == kCover) m.games.Refetch(pick);
        else if (i == kOwn) PostMessageW(m.notify, WM_APP_GAMEPICK, GameLog::kPickCover, (LPARAM) new std::wstring(pick.id)); // the picker is modal: after the frame
        else if (i == kRename) m.field = Model::kFieldGameName, m.gameNaming = pick.id, m.fieldEdit = pick.name;
        else m.games.Forget(pick);
        return;
    }
    bool away = (ui.In().pressed || ui.RClick(p.area)) && !Inside(box, ui.In().mouse);
    if (away && ui.Now() != menuSince) menuFor.clear(); // a click anywhere else closes it
}

void Column(PageCtx& p, const D2D1_RECT_F& view, float& scroll, const char* id, float content, bool now, bool list, bool side) {
    Canvas& c = p.ui.C();
    float shown = Scroll(p.ui, id, scroll, view, content, !OverSlider(p.ui));
    c.PushClip(view);
    float y = view.top - shown;
    if (now) NowCard(p, Rect(view.left, y, Width(view), kNowH)), y += kNowH + kGap;
    if (list && !adding) {
        float before = y;
        ClipsRow(p, y, view);
        if (y > before) y += kGap;
    }
    if (side) Settings(p, Rect(view.left, y, Width(view), SettingsH())), y += SettingsH() + kGap;
    if (list) {
        if (adding) Adding(p, y, view);
        else Library(p, y, view);
    }
    c.PopClip();
    Fades(c, p.shell, view, shown, content);
}

}

namespace {

ArtQueue art(kArtCap[mem::Roomy], 0); // no picture: not looked for again until the device goes
std::map<std::wstring, uint64_t> coverStamps; // each cover's file as its picture was asked for

uint64_t FileStamp(const std::wstring& path) { // changes when the file does, 0 when it's not there
    WIN32_FILE_ATTRIBUTE_DATA d{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d)) return 0;
    uint64_t at = ((uint64_t)d.ftLastWriteTime.dwHighDateTime << 32) | d.ftLastWriteTime.dwLowDateTime;
    return at ^ ((uint64_t)d.nFileSizeLow << 32);
}

bool GamePic(const std::wstring& key, ArtQueue::Picture& out) { // "cover|program": the cover, else the program's icon
    std::wstring cover = ArtQueue::Path(key), exe = key.substr(cover.size() + 1);
    if (!cover.empty() && ArtQueue::Decode(cover, kCoverPx, out)) return true;
    auto px = exe.empty() ? nullptr : IconPixels(exe);
    if (!px) return false;
    out.px = std::move(*px);
    out.w = out.h = (UINT)kIconPx;
    return true;
}

HWND PanelWindow() { // told when a picture is in: a pill asks for one without the page ever having been opened
    static HWND panel = nullptr;
    if (!IsWindow(panel)) panel = FindWindowW(L"AstraeusDrawer", nullptr);
    return panel;
}

void DropChangedArt() { // a cover came in or was dropped: only pictures made from a file that changed go, the rest don't blink
    std::unordered_set<std::wstring> changed;
    for (auto it = coverStamps.begin(); it != coverStamps.end();) {
        if (FileStamp(it->first) == it->second) {
            ++it;
            continue;
        }
        changed.insert(it->first);
        it = coverStamps.erase(it);
    }
    if (!changed.empty()) art.DropIf([&](const std::wstring& key) { return changed.count(ArtQueue::Path(key)) != 0; });
}

}

void ForgetGameArt() { art.Forget(), ForgetClipArt(); } // the device is going: its bitmaps go first, or they'd keep it alive and draw blank on the next one

ID2D1Bitmap* GameArt(Canvas& c, const std::wstring& cover, const std::wstring& exe) {
    if (cover.empty() && exe.empty()) return nullptr;
    if (!cover.empty() && !coverStamps.count(cover)) coverStamps[cover] = FileStamp(cover); // before it's read: a change after this one is noticed
    art.Cap(kArtCap[mem::Now()]);
    return art.Get(c, PanelWindow(), cover + L"|" + exe, GamePic);
}

void Notice(PageCtx& p) { // recording off: what the page is for, what it costs, and a choice
    Ui& ui = p.ui;
    Canvas& c = ui.C();
    const Theme& t = p.shell;
    Model& m = p.m;
    const D2D1_RECT_F& a = p.area;
    float w = (std::min)(kNoticeW, Width(a) - 24), h = kNoticeH;
    D2D1_RECT_F card = Rect((a.left + a.right - w) / 2, (std::max)(a.top, (a.top + a.bottom - h) / 2), w, h);
    c.Fill(card, 18, CardFill(t));
    D2D1_POINT_2F mark = {(card.left + card.right) / 2, card.top + 44};
    c.Stroke({mark.x - kMarkR, mark.y - kMarkR, mark.x + kMarkR, mark.y + kMarkR}, kMarkR, t.accent, 2);
    c.Text(L"!", Rect(mark.x - kMarkR, mark.y - kMarkR - 1, 2 * kMarkR, 2 * kMarkR), Weight::Semi, 20, t.accent, Align::Center);
    float y = mark.y + kMarkR + 16;
    c.Text(L"Record your games", Rect(card.left, y, w, 24), Weight::Semi, 17, t.text, Align::Center);
    y += 34;
    const double perSec = MbPerSec(m);
    const int mb = (int)std::lround(perSec * m.clipSecs);
    const bool inMemory = sys::clip::FitsMemory(perSec * 1e6, m.clipSecs); // a long one, or a small pc: on the disk
    const std::wstring lines[] = {L"This page notices the games you play, and keeps the last " + Model::ClipSpan(m.clipSecs),
                                  std::wstring(L"of each ") + (inMemory ? L"in memory" : L"in a temporary file") + L", so a shortcut can save it as a clip.",
                                  L"While a game runs that's about " + std::to_wstring(mb) + L" MB of " + (inMemory ? L"memory" : L"disk") + L" and a little of the graphics card.",
                                  L"With no game open, nothing runs. Only the game's window is ever recorded,",
                                  L"never the rest of your screen, and nothing leaves this PC."};
    for (const auto& line : lines) {
        c.Text(line, Rect(card.left + 16, y, w - 32, 18), Weight::Light, 12, t.textDim, Align::Center);
        y += 19;
    }
    y += 18;
    float bw = kNoticeBtnW, gap = 10, x = (card.left + card.right - 2 * bw - gap) / 2;
    if (Act(ui, t, Ui::Id("gm.notice.yes"), Rect(x, y, bw, kBtnH), L"Use it", true, false, true)) m.SetPref(m.clipOn, L"ClipOn", 1);
    if (Act(ui, t, Ui::Id("gm.notice.no"), Rect(x + bw + gap, y, bw, kBtnH), L"No, hide this page", false, false, true)) {
        std::vector<int> pages = m.pages;
        pages.erase(std::remove(pages.begin(), pages.end(), (int)Model::kPgGames), pages.end());
        if (!pages.empty()) m.SetPages(pages); // the rail editor brings it back
    }
}

void DrawGames(PageCtx& p) {
    Model& m = p.m;
    const D2D1_RECT_F& a = p.area;
    if (!m.clipOn) {
        ClipsClose();
        Notice(p);
        return;
    }
    if (m.games.ArtEpoch() != artSeen || m.pageVisit != visitSeen) artSeen = m.games.ArtEpoch(), DropChangedArt(); // on a visit too: a launcher can renew its own picture in place
    if (m.pageVisit != visitSeen) { // a fresh visit: the list read again, and undo starts over
        visitSeen = m.pageVisit;
        adding = false, showHidden = false;
        menuFor.clear();
        ClipsClose();
        m.games.Rescan();
    }
    hist.Sync(m.pageVisit, Snap(m), !p.ui.In().down);
    m.ClipSync(); // a switch flipped here starts or stops recording now, not at the next second
    if (ClipViews(p)) return; // a game's clips or the editor has the page
    bool two = Width(a) >= kTwoCols && Width(a) > Height(a);
    if (two) {
        D2D1_RECT_F main = {a.left, a.top, a.right - kSideW - kGap, a.bottom}, side = {a.right - kSideW, a.top, a.right, a.bottom};
        float clipsH = ClipsRowH(m, Width(main));
        Column(p, main, scrollMain, "gm.scroll", kNowH + kGap + (clipsH > 0 ? clipsH + kGap : 0) + LibraryH(m), true, true, false);
        Column(p, side, scrollSide, "gm.scroll.side", SettingsH(), false, false, true);
    } else {
        float clipsH = ClipsRowH(m, Width(a));
        Column(p, a, scrollMain, "gm.scroll", kNowH + kGap + SettingsH() + kGap + (clipsH > 0 ? clipsH + kGap : 0) + LibraryH(m), true, true, true);
    }
    InfoTip(p.ui.C(), p.shell, a);
    GameMenu(p);
    tipFade = 0; // the dot sets it again next frame while it's on screen
}
