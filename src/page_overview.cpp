#include <algorithm>
#include <cmath>
#include <cwchar>
#include <vector>

#include "battery.h"
#include "glyphs.h"
#include "history.h"
#include "page_sheet.h"
#include "pages.h"

namespace {

constexpr float kWxFullH = 150; // the weather card's full layout needs this height: its four lines end at 145
constexpr float kWxTopLine = 42; // a short card's temperature starts under its icon line
constexpr double kTipDelay = 0.45; // hover this long on the battery tile and its details come up
constexpr ULONGLONG kTipReadMs = 5000; // re-read while it stays up: the rate moves
constexpr float kTipW = 236, kTipRow = 19;
D2D1_RECT_F batTile{}; // the battery tile this frame, empty on a desktop
bool batHover = false;
std::vector<D2D1_RECT_F> ownMenu; // what has a right click of its own this frame: everywhere else, a right click edits the home page
bool arranging = false; // drawn in the home editor: shown as they are, their own right clicks left alone
constexpr float kHomeGap = 12;
constexpr float kMinChart = 12; // a graph card shorter than this keeps its number and drops the line
constexpr float kTopRow = 166, kLeftW = 388, kRightX = 400; // the player's height and the left column; the right side starts after it
constexpr int kTopCols = 4, kLowCols = 3, kSideCols = 4, kSideRowsMin = 2, kSideRowsMax = 24; // the right side: a shelf as high as the player, four across, two down (the calendar and the four switches), and one under it, three across (the graphs). a sidebar's one shelf grows down as far as its cards need
constexpr float kLowMinH = 60; // a panel shorter than this under the top shelf gets just the one
constexpr float kPickViewMin = 200; // the editor's gallery at least this high: past that it scrolls
float pickScroll = 0;
constexpr double kArmSecs = 4; // sign out, restart and shut down want a second click within this
constexpr double kNoRoomSecs = 2.5; // how long "no room" shows
int armed = -1; // the power card waiting for its second click
double armedAt = 0;
constexpr float kRemoveSize = 24, kRemoveInset = 6, kDragStart = 6; // a card being arranged
constexpr float kPickMinW = 220, kPickerMaxW = 1000, kPickerPad = 18, kPickerHeadH = 30, kPickerDoneW = 84; // the editor's gallery
constexpr float kBoardW = 588, kBoardH = 360; // the board before the page has been seen
int held = -1; // the spot being dragged
D2D1_POINT_2F heldGrab{};
int picked = -1, pickedRun = -1; // the spot clicked on the board: the gallery fills it
double noRoomAt = -10;
History homeHist; // the editor's undo

std::wstring Wh(int mwh) {
    wchar_t buf[16];
    swprintf_s(buf, L"%.1f", mwh / 1000.0);
    return buf;
}

std::wstring Span(double hours) { // 3 h 12 min, or 45 min
    int mins = (int)std::lround(hours * 60);
    if (mins <= 0) return L"";
    return (mins >= 60 ? std::to_wstring(mins / 60) + L" h " : L"") + std::to_wstring(mins % 60) + L" min";
}

void BatteryTip(PageCtx& p) { // capacity, wear, rate and time, beside the battery tile while the mouse rests on it
    Ui& ui = p.ui;
    Canvas& c = ui.C();
    const Theme& t = p.shell;
    Model& m = p.m;
    static double since = -1;
    static ULONGLONG readAt = 0;
    if (!batHover) since = -1;
    else if (since < 0) since = ui.Now();
    bool show = batHover && ui.Now() - since > kTipDelay;
    if (batHover && !show) ui.KeepAlive(); // a few calm frames until the delay is up
    float a = ui.Smooth(Ui::Id("bat.tip"), show ? 1.0f : 0, w::kPopFade);
    if (a < 0.01f) return;
    if (show && GetTickCount64() - readAt > kTipReadMs) { // the battery's own report, read only while this shows
        m.batInfo = sys::ReadBattery(true);
        readAt = GetTickCount64();
    }
    const sys::BatteryInfo& b = m.batInfo;
    std::vector<std::pair<std::wstring, std::wstring>> rows;
    if (b.report) {
        rows.push_back({L"Capacity", b.remainMwh >= 0 ? Wh(b.remainMwh) + L" of " + Wh(b.fullMwh) + L" Wh" : Wh(b.fullMwh) + L" Wh when full"}); // some batteries don't say what's left
        if (b.designMwh > 0) rows.push_back({L"Health", std::to_wstring((int)std::lround(100.0 * b.fullMwh / b.designMwh)) + L"% of " + Wh(b.designMwh) + L" Wh"});
        if (b.rateMw != 0) {
            wchar_t rate[24];
            swprintf_s(rate, L"%+.1f W", b.rateMw / 1000.0);
            rows.push_back({L"Rate", rate});
        }
    }
    std::wstring left;
    if (b.charging && b.report && b.rateMw > 0 && b.remainMwh >= 0) left = Span((b.fullMwh - b.remainMwh) / (double)b.rateMw); // until full
    else if (!b.ac && b.secsLeft > 0) left = Span(b.secsLeft / 3600.0);
    else if (!b.ac && b.report && b.rateMw < 0 && b.remainMwh >= 0) left = Span(b.remainMwh / (double)-b.rateMw);
    if (!left.empty()) rows.push_back({b.charging ? L"Full in" : L"Time left", left});
    float h = 40 + rows.size() * kTipRow;
    float y = (std::max)(p.area.top, (batTile.top + batTile.bottom) / 2 - h / 2), x = batTile.left - 10 - kTipW + (1 - a) * 6;
    D2D1_RECT_F r = Rect(x, y, kTipW, h);
    w::Pop(c, t, r, w::kPopRadius, a); // a card of rows, so a menu's corners rather than a pill
    std::wstring head = (b.pct >= 0 ? std::to_wstring(b.pct) + L"%" : std::wstring(L"Battery")) + L"  ·  " +
                        (b.charging ? L"Charging" : b.ac ? L"Plugged in" : L"On battery") + (b.saver ? L", energy saver" : L"");
    c.Icon(b.charging ? glyph::BatteryCharging : glyph::Battery, {r.left + 20, r.top + 20}, 18, t.accentHi.Alpha(a), true);
    c.Text(head, Rect(r.left + 36, r.top + 10, kTipW - 46, 20), Weight::Medium, 12.5f, t.text.Alpha(a));
    for (size_t i = 0; i < rows.size(); ++i) {
        float ry = r.top + 34 + i * kTipRow;
        c.Text(rows[i].first, Rect(r.left + 14, ry, 80, 18), Weight::Regular, 11, t.textDim.Alpha(a));
        c.Text(rows[i].second, Rect(r.left + 90, ry, kTipW - 104, 18), Weight::Medium, 11, t.text.Alpha(a), Align::Right);
    }
}

void Player(PageCtx& p, const D2D1_RECT_F& r) {
    Ui& ui = p.ui;
    Canvas& c = ui.C();
    const Theme& t = p.shell; // the home card wears the accent; album colors are for the media page and fullscreen
    const sys::Track& tr = p.m.track;
    bool has = p.m.hasTrack;
    w::Card(ui, t, r);
    if (p.coverBlur) { // blurred art as card backdrop
        c.Image(p.coverBlur, r, 22, 0.55f * p.artFade);
        c.FillH(r, 22, t.veil.Alpha(0.20f), t.veil.Alpha(0.68f)); // wash toward bottom for text contrast
        c.StrokeV(r, 22, t.hairTop, t.hairBot, 1);
    } else {
        c.FillH(r, 22, t.accent.Alpha(0.10f), Color{0, 0, 0, 0}); // no art: faint accent wash
    }
    VizGlow(p, r, 1.15f, t); // glow scaled up a bit for small card

    const float pad = Height(r) < 160 ? 16.0f : 20.0f; // sidebar card is shorter
    float side = Height(r) - 2 * pad; // square art fills card height
    float k = (std::min)(1.0f, (Height(r) - 2 * pad) / 126); // text and transport rows squeeze with the card
    D2D1_RECT_F art = Rect(r.left + pad, r.top + pad, side, side);
    FlipArt(p, art, 16, 40); // turns over when the song changes

    float tx = art.right + 20, tw = r.right - pad - tx; // text column right of art
    float ty = r.top + pad + 4 * k;
    c.TextSp(fmt::Upper(has ? tr.app : L"Idle"), Rect(tx, ty, tw, 16), Weight::Medium, 10.5f, t.accent, 1.4f);
    c.Text(has && !tr.title.empty() ? tr.title : L"Nothing playing", Rect(tx, ty + 21 * k, tw, 24), Weight::Medium, 17, t.text);
    c.Text(has ? tr.artist : L"Play something in any app", Rect(tx, ty + 21 * k + 25, tw, 20), Weight::Light, 13, t.textDim);

    float cy = (std::min)(r.top + 117, r.bottom - pad - 22); // transport row under text, clear of the progress line
    bool slim = Height(r) < 160; // sidebar card: a lighter transport row
    float bs = slim ? 0.78f : 1.0f, step = 54 * bs;
    const Theme ct = theme::Lift(t); // the play button leans toward the ink, so it stands clear of the glow behind it
    if (w::IconBtn(ui, ct, Ui::Id("ov.prev"), {tx + 16 * bs, cy}, 38 * bs, glyph::Prev, 24 * bs, has && tr.canPrev)) p.m.media.Previous();
    if (w::PlayBtn(ui, ct, Ui::Id("ov.play"), {tx + 16 * bs + step, cy}, 44 * bs, has && tr.playing, has)) p.m.media.TogglePlay();
    if (w::IconBtn(ui, ct, Ui::Id("ov.next"), {tx + 16 * bs + 2 * step, cy}, 38 * bs, glyph::Next, 24 * bs, has && tr.canNext)) p.m.media.Next();

    if (!has || tr.duration > 0) { // app reports no length: no bar, a stuck empty one would mislead
        float y = r.bottom - pad + 4, x1 = r.right - pad; // progress line hugs card bottom
        static float preview = -1; // drag preview, committed on release like the media page
        uint32_t id = Ui::Id("ov.seek");
        float f = preview >= 0 ? preview : has ? (float)tr.Progress() : 0;
        bool moved = has && tr.canSeek && ui.Slider(id, {tx, y - 9, x1, y + 9}, f, false);
        if (moved) preview = f; // a tall grab zone around the thin line
        if ((ui.IsActive(id) && ui.In().released) || (moved && !ui.IsActive(id))) { // the keyboard's step at once
            p.m.media.Seek(f);
            preview = -1;
        }
        if (!ui.IsActive(id)) preview = -1;
        float grow = ui.Smooth(id + 1, ui.IsActive(id) || (has && tr.canSeek && Inside({tx, y - 9, x1, y + 9}, ui.In().mouse)) ? 1.0f : 0, 16);
        float thick = 3 + 2 * grow; // line thickens under the mouse, a knob shows where it is
        c.Line({tx, y}, {x1, y}, t.track, thick);
        if (f > 0.002f) c.Line({tx, y}, {tx + (x1 - tx) * f, y}, t.accent, thick); // skip near-zero, avoids stray cap dot
        if (grow > 0.01f) c.Dot({w::ThumbAt(tx, x1, 5.5f, f), y}, 5.5f * grow, t.accentHi);
    }
    Ui::Hit card = ui.Button(Ui::Id("ov.card"), r); // last, so the buttons and the bar above keep their own clicks
    float lift = ui.Smooth(Ui::Id("ov.card", 1), card.hover ? 1.0f : 0, 14);
    if (lift > 0.01f) c.Stroke(r, 22, t.accent.Alpha(0.30f * lift), 1.5f); // the whole card is a way to the media page
    if (card.clicked) p.wantPage = 1; // the media page
}

void WxCard(PageCtx& p, const D2D1_RECT_F& r) {
    Ui& ui = p.ui;
    Canvas& c = ui.C();
    const Theme& t = p.shell;
    const sys::Wx& wx = p.m.wx;
    w::Card(ui, t, r);
    Ui::Hit open = ui.Button(Ui::Id("ov.wx"), r); // the card opens the calendar
    float lift = ui.Smooth(Ui::Id("ov.wx", 1), open.hover ? 1.0f : 0, 14);
    if (lift > 0.01f) c.Stroke(r, 22, t.accent.Alpha(0.30f * lift), 1.5f);
    if (open.clicked) p.m.OpenCal();
    if (!p.m.cfg.weather || !wx.valid) { // no weather yet: show date instead
        SYSTEMTIME st;
        GetLocalTime(&st);
        wchar_t day[64] = {}, date[64] = {};
        GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &st, L"dddd", day, 64, nullptr); // locale-aware day name
        GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &st, L"d MMMM", date, 64, nullptr);
        c.TextSp(fmt::Upper(day), Rect(r.left + 18, r.top + 20, 160, 16), Weight::Medium, 10.5f, t.accent, 1.4f);
        bool compact = Height(r) < 140; // sidebar tile: smaller date, no status line
        float room = Width(r) - 28, size = (std::min)(compact ? 28.0f : 34.0f, room / ((float)wcslen(date) * 0.50f)); // thin digits ~half an em wide: long dates shrink to fit
        c.Text(date, Rect(r.left + 16, r.top + 44, room + 8, 50), Weight::Thin, (std::max)(size, 16.0f), t.text);
        if (!compact)
            c.Text(p.m.cfg.weather ? L"Fetching weather…" : L"Weather is off", Rect(r.left + 18, r.top + 118, 160, 18), Weight::Light, 12, t.textDim);
        return;
    }
    if (Height(r) < kWxFullH) { // a short card, the sidebar's: the icon and the sky on one line, the temperature sized to what's left under them
        c.Icon(fmt::WxIcon(wx.code, wx.isDay), {r.left + 28, r.top + 28}, 24, t.accent, true);
        c.Text(fmt::WxText(wx.code), Rect(r.left + 48, r.top + 19, Width(r) - 62, 18), Weight::Regular, 12.5f, t.textDim);
        float room = Height(r) - kWxTopLine - 6, fs = (std::min)(52.0f, room * 0.82f);
        c.Text(fmt::Temp(wx.tempC, (p.m.fahr != 0)), Rect(r.left + 14, r.top + kWxTopLine, Width(r) - 24, room), Weight::Thin, fs, t.text);
        return;
    }
    c.Icon(fmt::WxIcon(wx.code, wx.isDay), {r.left + 32, r.top + 34}, 30, t.accent, true); // day/night icon variant
    bool clock = Height(r) >= 120 && Width(r) >= 170; // room for the stacked clock in the card's empty right strip
    wchar_t fmt24[4] = {};
    bool h24 = GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, LOCALE_ITIME, fmt24, 4) > 0 && fmt24[0] == L'1'; // the user's 12/24 hour choice
    if (clock) {
        SYSTEMTIME st;
        GetLocalTime(&st);
        int hour = h24 ? st.wHour : (st.wHour + 11) % 12 + 1;
        wchar_t hh[4], mm[4];
        swprintf_s(hh, L"%02d", hour);
        swprintf_s(mm, L"%02d", st.wMinute);
        float fs = (std::min)(Height(r) * 0.36f, 58.0f), lh = fs * 1.3f, cw = fs * 1.6f, right = r.right - 14; // two lines as one block
        float mid = (r.top + r.bottom) / 2, step = fs * 0.47f; // lines hug the card's middle, not its edges
        c.Text(hh, Rect(right - cw, mid - step - lh / 2, cw, lh), Weight::Thin, fs, t.text, Align::Right);
        c.Text(mm, Rect(right - cw, mid + step - lh / 2, cw, lh), Weight::Thin, fs, t.accent, Align::Right);
    }
    float textW = clock ? Width(r) - (std::min)(Height(r) * 0.36f, 58.0f) * 1.25f - 26 : 162; // weather keeps left of the clock
    c.Text(fmt::Temp(wx.tempC, (p.m.fahr != 0)), Rect(r.left + 14, r.top + 52, textW + 8, 62), Weight::Thin, 52, t.text);
    std::wstring now = fmt::WxText(wx.code);
    if (wx.feelsC > sys::kNoTemp) { // in words only where they fit whole
        std::wstring both = now + L", feels " + fmt::Temp(wx.feelsC, (p.m.fahr != 0));
        if (c.Measure(both, Weight::Regular, 13) <= textW) now = both;
    }
    c.Text(now, Rect(r.left + 18, r.top + 110, textW, 18), Weight::Regular, 13, t.text);
    std::wstring soon = sys::WxSoon(wx, h24); // rain on its way matters more than where you are
    std::wstring sub = !soon.empty() ? soon : clock ? wx.place : wx.place + L"  ·  " + fmt::Temp(wx.highC, (p.m.fahr != 0)) + L" / " + fmt::Temp(wx.lowC, (p.m.fahr != 0)); // place · hi / lo
    c.Text(sub, Rect(r.left + 18, r.top + 129, textW, 16), Weight::Light, 11.5f, t.textDim);
}

void SwitchTile(PageCtx& p, int id, const D2D1_RECT_F& r) { // wi-fi, bluetooth, the battery or the output, the mic
    Ui& ui = p.ui;
    const Theme& t = p.shell;
    Model& m = p.m;
    if (id == Model::kHmWifi) {
        const bool here = m.radios.HasWifi() || m.net.wifiLink; // some drivers list no radio at all, though the pc is on wi-fi
        const bool wifi = m.radios.WifiOn() || m.net.wifiLink;
        std::wstring wifiTxt = !here ? L"Unavailable" : !wifi ? L"Off" : !m.net.ssid.empty() ? m.net.ssid : m.net.wifiLink ? L"Connected" : L"On"; // ssid when connected
        if (w::Tile(ui, t, Ui::Id("tg.wifi"), r, wifi ? glyph::Wifi : glyph::WifiOff, L"Wi-Fi", wifiTxt, wifi, here) && m.radios.HasWifi()) m.radios.SetWifi(!wifi);
        if (here && !arranging) {
            ownMenu.push_back(r);
            if (ui.RClick(r)) m.OpenWifi(); // right click: network picker
        }
    } else if (id == Model::kHmBt) {
        bool bt = m.radios.BtOn();
        if (w::Tile(ui, t, Ui::Id("tg.bt"), r, bt ? glyph::Bluetooth : glyph::BluetoothOff, L"Bluetooth",
                    m.radios.HasBt() ? (m.share.Active() ? L"Sharing audio" : bt ? L"On" : L"Off") : L"Unavailable", bt, m.radios.HasBt()))
            m.radios.SetBt(!bt);
        if (m.radios.HasBt() && !arranging) {
            ownMenu.push_back(r);
            if (ui.RClick(r)) m.OpenBt(); // right click: device menu
        }
    } else if (id == Model::kHmPower && m.portable) { // laptop: the battery and power mode
        static const wchar_t* kModes[] = {L"Efficiency", L"Balanced", L"Performance"};
        static const int kModeIcons[] = {glyph::Eco, glyph::Balance, glyph::Bolt};
        int mode = m.pwrMode;
        std::wstring bat = m.batPct >= 0 ? std::to_wstring(m.batPct) + L"%" : L"Power"; // the battery is the title on a laptop
        std::wstring sub = m.charging ? L"Charging" : mode >= 0 ? kModes[mode] : L"Unavailable"; // the icon still shows the mode
        if (w::Tile(ui, t, Ui::Id("tg.power"), r, mode >= 0 ? kModeIcons[mode] : glyph::Bolt, bat.c_str(), sub, mode == 2, mode >= 0)) // lit only in perf
            m.CyclePower();
        if (!arranging) {
            batTile = r;
            batHover = m.batPct >= 0 && Inside(r, ui.In().mouse); // its details come up beside it
        }
    } else if (id == Model::kHmPower) { // desktop: the output device
        const sys::OutDev* current = nullptr;
        for (const auto& d : m.outs)
            if (d.id == m.outId) current = &d;
        bool phones = current && current->headphones;
        if (w::Tile(ui, t, Ui::Id("tg.output"), r, phones ? glyph::Headphones : glyph::Speaker, L"Output", current ? current->name : L"No device", false, m.outs.size() > 1)) // cycling needs 2+ devices
            m.CycleOut();
    } else {
        bool live = m.mic.Ready() && !m.micMuted; // lit when mic open
        if (w::Tile(ui, t, Ui::Id("tg.mic"), r, live ? glyph::Mic : glyph::MicOff, L"Mic", !m.mic.Ready() ? L"None" : live ? L"Live" : L"Muted", live, m.mic.Ready()))
            m.ToggleMic();
    }
}

void Sliders(PageCtx& p, const D2D1_RECT_F& r) {
    Ui& ui = p.ui;
    const Theme& t = p.shell;
    Model& m = p.m;
    w::Card(ui, t, r);
    int rows = 1 + (m.mic.Ready() ? 1 : 0) + (m.brightPct >= 0 ? 1 : 0); // volume always, mic/brightness if present
    const float h = 30, gap = 8;
    float y = r.top + (Height(r) - (rows * h + (rows - 1) * gap)) / 2; // center the stack vertically
    float x = r.left + 16, wdt = Width(r) - 32;
    bool icon = false;

    float v = m.vol;
    if (w::Pill(ui, t, Ui::Id("sl.vol"), Rect(x, y, wdt, h), m.muted || v < 0.005f ? glyph::VolumeOff : glyph::VolumeUp, v, &icon, m.muted)) // ~0 shows muted icon
        m.SetVol(v);
    ownMenu.push_back(Rect(x, y, wdt, h));
    if (icon || ui.RClick(Rect(x, y, wdt, h))) m.OpenMixer(); // the speaker opens every app's own volume
    y += h + gap;

    if (m.mic.Ready()) {
        float mv = m.micVol;
        if (w::Pill(ui, t, Ui::Id("sl.mic"), Rect(x, y, wdt, h), m.micMuted ? glyph::MicOff : glyph::Mic, mv, nullptr, m.micMuted)) // muted: greyed, a drag unmutes; the mic tile mutes
            m.SetMic(mv);
        y += h + gap;
    }
    if (m.brightPct >= 0) {
        float bv = m.brightPct / 100.0f;
        if (w::Pill(ui, t, Ui::Id("sl.light"), Rect(x, y, wdt, h), glyph::Bright, bv, nullptr)) m.SetBright(bv);
    }
}

void Stat(PageCtx& p, const D2D1_RECT_F& r, const wchar_t* label, const std::wstring& value,
              const Hist& h, float maxV, int page) { // page: where a click on the card goes
    Ui& ui = p.ui;
    Canvas& c = ui.C();
    const Theme& t = p.shell;
    w::Card(ui, t, r, 20);
    uint32_t id = Ui::Id("ov.stat", page * 8 + (int)label[0]);
    Ui::Hit hit = ui.Button(id, r);
    float lift = ui.Smooth(id + 1, hit.hover ? 1.0f : 0, 14);
    if (lift > 0.01f) c.Stroke(r, 20, t.accent.Alpha(0.30f * lift), 1.5f); // the card is a way to its page
    if (hit.clicked) p.wantPage = page;
    c.TextSp(label, Rect(r.left + 14, r.top + 14, Width(r) - 28, 14), Weight::Medium, 10, t.textLow, 1.4f);
    c.Text(value, Rect(r.left + 13, r.top + 30, Width(r) - 26, 30), Weight::Light, 22, t.text);
    D2D1_RECT_F chart = {r.left + 1, (std::max)(r.bottom - 58, r.top + 62), r.right - 1, r.bottom - 10}; // sparkline in the bottom 48px, never over the value
    D2D1_ROUNDED_RECT card = D2D1::RoundedRect(Inset(r, 1, 1), 19, 19); // inside the card's rounded corners, not its square bounds: the graph runs edge to edge
    if (Height(chart) >= kMinChart) w::Spark(c, chart, h.Values(), h.Version(), maxV, t.accent, false, &card); // cut to the card once per sample: a masked layer every frame cost more than the rest of the page
}

void PowerCard(PageCtx& p, int id, const D2D1_RECT_F& r) { // lock and sleep at a click; the ones that end the session ask for a second
    Ui& ui = p.ui;
    static const int kGlyphs[] = {glyph::Lock, glyph::Sleep, glyph::SignOut, glyph::Restart, glyph::Power};
    static void (*const kRun[])() = {sys::power::Lock, sys::power::Sleep, sys::power::SignOut, sys::power::Restart, sys::power::Shutdown};
    int k = (std::clamp)(id - Model::kHmLock, 0, (int)std::size(kRun) - 1);
    bool twice = id >= Model::kHmSignOut, primed = armed == id && ui.Now() - armedAt < kArmSecs;
    if (primed) ui.KeepAlive(); // its words go back once the wait is over
    const wchar_t* detail = primed ? L"Click again" : twice ? L"Click twice" : L"Click";
    if (!w::Tile(ui, p.shell, Ui::Id("hm.power", id), r, kGlyphs[k], p.m.HomeName(id), detail, primed)) return;
    if (twice && !primed) {
        armed = id, armedAt = ui.Now();
        return;
    }
    armed = -1;
    p.wantClose = true; // the panel goes before the pc does
    kRun[k]();
}

void HomeCard(PageCtx& p, int id, const D2D1_RECT_F& r) {
    Model& m = p.m;
    if (id == Model::kHmCpu) Stat(p, r, L"CPU", w::Pct(m.cpuHist.Last()), m.cpuHist, 1, 2); // the system page, with the processes
    else if (id == Model::kHmMem) Stat(p, r, L"MEMORY", w::Pct(m.ramHist.Last()), m.ramHist, 1, 2);
    else if (id == Model::kHmDown) Stat(p, r, L"DOWNLOAD", fmt::Rate(m.downHist.Last()), m.downHist, (std::max)(m.downHist.Max(), 64.0f * 1024), 3); // 64 KB/s floor keeps an idle graph flat
    else if (id == Model::kHmWeather) WxCard(p, r);
    else if (id >= Model::kHmWifi) SwitchTile(p, id, r);
    else if (id >= Model::kHmLock) PowerCard(p, id, r);
    else Tile(p, id, r);
}

struct Shelf { // a band of the right side and its cells
    D2D1_RECT_F r{};
    int cols = 1, rows = 1;
    D2D1_RECT_F Cell(int cx, int cy, int w, int h) const {
        float cw = (Width(r) - kHomeGap * (cols - 1)) / cols, ch = (Height(r) - kHomeGap * (rows - 1)) / rows;
        return Rect(r.left + cx * (cw + kHomeGap), r.top + cy * (ch + kHomeGap), w * cw + (w - 1) * kHomeGap, h * ch + (h - 1) * kHomeGap);
    }
};
using HomeGrid = std::vector<Shelf>;

int SpanW(int size) { return size == Model::kHsWide || size == Model::kHsLarge ? 2 : 1; }
int SpanH(int size) { return size == Model::kHsTall || size == Model::kHsLarge ? 2 : 1; }
bool Placed(const D2D1_RECT_F& r) { return r.right > r.left; }

std::vector<D2D1_RECT_F> Pack(const HomeGrid& g, const std::vector<Model::HomeCard>& cards, int* used = nullptr) { // each the first room it fits, shelf by shelf, row by row; empty where none is left
    std::vector<std::vector<uint8_t>> taken;
    for (const Shelf& sh : g) taken.emplace_back((size_t)sh.cols * sh.rows);
    std::vector<D2D1_RECT_F> out;
    int deepest = 0;
    for (const Model::HomeCard& c : cards) {
        D2D1_RECT_F at{};
        for (size_t k = 0; k < g.size() && !Placed(at); ++k) {
            const Shelf& sh = g[k];
            int w = (std::min)(SpanW(c.size), sh.cols), h = (std::min)(SpanH(c.size), sh.rows); // a one-row shelf: every card its full height
            for (int y = 0; y + h <= sh.rows && !Placed(at); ++y)
                for (int x = 0; x + w <= sh.cols && !Placed(at); ++x) {
                    bool open = true;
                    for (int yy = y; yy < y + h && open; ++yy)
                        for (int xx = x; xx < x + w && open; ++xx) open = !taken[k][(size_t)yy * sh.cols + xx];
                    if (!open) continue;
                    for (int yy = y; yy < y + h; ++yy)
                        for (int xx = x; xx < x + w; ++xx) taken[k][(size_t)yy * sh.cols + xx] = 1;
                    at = sh.Cell(x, y, w, h);
                    if (k == 0) deepest = (std::max)(deepest, y + h);
                }
        }
        out.push_back(at);
    }
    if (used) *used = deepest;
    return out;
}

HomeGrid GridFor(const D2D1_RECT_F& area, bool tall, const std::vector<Model::HomeCard>& cards) {
    if (tall) { // a sidebar: one shelf four across, as many rows as the cards need
        int used = 0;
        Pack({Shelf{area, kSideCols, kSideRowsMax}}, cards, &used);
        return {Shelf{area, kSideCols, (std::max)(used, kSideRowsMin)}};
    }
    if (Height(area) - kTopRow - kHomeGap < kLowMinH) return {Shelf{area, kTopCols, 2}};
    return {Shelf{Rect(area.left, area.top, Width(area), kTopRow), kTopCols, 2}, Shelf{Rect(area.left, area.top + kTopRow + kHomeGap, Width(area), Height(area) - kTopRow - kHomeGap), kLowCols, 1}};
}

int IndexOf(const std::vector<Model::HomeCard>& v, int id) {
    for (size_t i = 0; i < v.size(); ++i)
        if (v[i].id == id) return (int)i;
    return -1;
}

bool Filled(const Model& m, const Model::HomeCard& c) { return m.HomeHere(c.id); } // a card this pc can show; anything else leaves its spot empty

void AddCard(PageCtx& p, const D2D1_RECT_F& r) { // every spot emptied: a way to fill them again
    Ui& ui = p.ui;
    Canvas& c = ui.C();
    const Theme& t = p.shell;
    Ui::Hit h = ui.Button(Ui::Id("hm.add"), r);
    ui.Name(L"Add cards");
    float hover = ui.Smooth(Ui::Id("hm.add", 1), h.hover ? 1.0f : 0, 16);
    c.Fill(r, 18, t.track.Alpha(0.20f + 0.30f * hover));
    c.Stroke(r, 18, t.accent.Alpha(0.30f + 0.40f * hover), 1);
    D2D1_POINT_2F o = {(r.left + r.right) / 2, (r.top + r.bottom) / 2 - 10};
    c.Icon(glyph::Add, o, 24, t.accentHi);
    c.Text(L"Add cards", Rect(r.left, o.y + 16, Width(r), 18), Weight::Medium, 12.5f, t.textDim.Mix(t.text, hover), Align::Center);
    if (h.clicked) p.m.studioAsk = Model::kStudioHome;
}

void HomeCards(PageCtx& p, const D2D1_RECT_F& area, bool tall) {
    Model& m = p.m;
    m.homeAreaW = Width(area), m.homeAreaH = Height(area), m.homeTall = tall;
    if (std::none_of(m.home.begin(), m.home.end(), [&](const Model::HomeCard& c) { return Filled(m, c); })) return AddCard(p, area);
    std::vector<D2D1_RECT_F> at = Pack(GridFor(area, tall, m.home), m.home);
    for (size_t i = 0; i < m.home.size(); ++i)
        if (Placed(at[i]) && Filled(m, m.home[i])) HomeCard(p, m.home[i].id, at[i]);
}

void EmptySpot(Ui& ui, const Theme& t, const D2D1_RECT_F& r, bool hover) { // a spot with nothing in it, in the editor
    Canvas& c = ui.C();
    c.Fill(r, 18, t.track.Alpha(hover ? 0.45f : 0.25f));
    c.Stroke(r, 18, t.textLow.Alpha(0.35f), 1);
    c.Icon(glyph::Add, {(r.left + r.right) / 2, (r.top + r.bottom) / 2}, 20, t.textDim);
}

void HomeBoard(PageCtx& p, const D2D1_RECT_F& box) { // the spots as the page has them: click one to fill it from below, drag one onto another to swap them, the x empties it
    Ui& ui = p.ui;
    Canvas& c = ui.C();
    const Theme& t = p.shell;
    Model& m = p.m;
    const Input& in = ui.In();
    std::vector<Model::HomeCard> spots = m.home;
    std::vector<D2D1_RECT_F> at = Pack(GridFor(box, m.homeTall, spots), spots);
    arranging = true;
    int removed = -1, over = -1;
    for (size_t i = 0; i < spots.size(); ++i) {
        const D2D1_RECT_F& r = at[i];
        if (!Placed(r)) continue;
        int slot = (int)i;
        if (slot != held && Inside(r, in.mouse)) over = slot;
        if (slot == held) continue; // drawn last, on top of the rest
        bool filled = Filled(m, spots[i]), hot = held < 0 && Inside(r, in.mouse);
        D2D1_POINT_2F corner = {r.right - kRemoveInset - kRemoveSize / 2, r.top + kRemoveInset + kRemoveSize / 2};
        Ui::Hit xh = hot && filled ? ui.Button(Ui::Id("hm.st.remove", slot), Rect(corner.x - kRemoveSize / 2, corner.y - kRemoveSize / 2, kRemoveSize, kRemoveSize)) : Ui::Hit{}; // these first: the first button under a press takes it, so the card's own never fires
        if (hot && filled) ui.Name(std::wstring(L"Remove ") + m.HomeName(spots[i].id));
        uint32_t body = Ui::Id("hm.st.body", slot);
        Ui::Hit bh = ui.Button(body, r);
        ui.NoStop();
        ui.Name(filled ? std::wstring(m.HomeName(spots[i].id)) : std::wstring(L"Empty spot"));
        if (filled) HomeCard(p, spots[i].id, r);
        else EmptySpot(ui, t, r, hot);
        if (picked == slot) c.Stroke(Inset(r, -3, -3), 21, t.accent, 2.5f); // the spot the gallery fills
        else if (hot) c.Stroke(r, 18, t.accent.Alpha(0.7f), 1.5f);
        if (hot && filled) {
            c.Dot(corner, kRemoveSize / 2, xh.hover ? sheet::kDanger : t.bg.Alpha(0.92f));
            c.Icon(glyph::Close, corner, 13, xh.hover ? Color{1, 1, 1, 1} : t.text);
        }
        if (xh.clicked) removed = slot;
        else if (bh.clicked) picked = picked == slot ? -1 : slot;
        if (filled && held < 0 && ui.IsActive(body) && in.down && std::hypot(in.mouse.x - in.pressPos.x, in.mouse.y - in.pressPos.y) > kDragStart) { // picked up
            held = slot;
            heldGrab = {in.pressPos.x - r.left, in.pressPos.y - r.top};
        }
    }
    if (held >= 0 && held < (int)spots.size()) { // it follows the mouse; let go on another spot and the two swap what's in them, each spot keeping its shape
        ui.Wake();
        if (over >= 0) c.Stroke(Inset(at[(size_t)over], -3, -3), 21, t.accent, 2.5f); // where it would go
        const D2D1_RECT_F& spot = at[(size_t)held];
        D2D1_RECT_F r = Rect(in.mouse.x - heldGrab.x, in.mouse.y - heldGrab.y, Width(spot), Height(spot));
        c.Glow({(r.left + r.right) / 2, (r.top + r.bottom) / 2 + 8}, Width(r) * 0.75f, Height(r) * 0.75f, Color{0, 0, 0, 0.45f});
        ui.Button(Ui::Id("hm.st.body", held), r); // the press stays with it
        ui.NoStop();
        HomeCard(p, spots[(size_t)held].id, r);
        c.Stroke(r, 18, t.accent, 1.8f);
        if (!in.down) { // let go
            if (over >= 0) {
                std::swap(spots[(size_t)held].id, spots[(size_t)over].id);
                m.SetHome(spots);
            }
            held = -1, picked = -1;
        }
    }
    arranging = false;
    if (removed >= 0) {
        spots[(size_t)removed].id = -1;
        m.SetHome(spots);
        if (picked == removed) picked = -1;
    }
}

void HomePicker(PageCtx& p, const D2D1_RECT_F& panel, const std::vector<int>& here, int cols) { // every card this pc can show: a tap fills the picked spot, or the first empty one, or takes it off
    Ui& ui = p.ui;
    Canvas& c = ui.C();
    const Theme& t = p.shell;
    Model& m = p.m;
    D2D1_RECT_F a = Inset(panel, kPickerPad, kPickerPad);
    float resetX = a.right - kPickerDoneW - 8 - history::kResetW, histX = resetX - 8 - history::kW;
    bool noRoom = ui.Now() - noRoomAt < kNoRoomSecs;
    if (noRoom) ui.KeepAlive();
    const wchar_t* head = noRoom ? L"Every spot is taken: click one on the board to change it" : picked >= 0 ? L"Pick a card for that spot" : L"Home cards";
    c.Text(head, Rect(a.left + 2, a.top, histX - a.left - 10, kPickerHeadH), Weight::Semi, noRoom || picked >= 0 ? 13.0f : 15.0f, noRoom ? t.accentHi : t.text);
    if (sheet::Act(ui, t, Ui::Id("hm.st.done"), Rect(a.right - kPickerDoneW, a.top, kPickerDoneW, kPickerHeadH), L"Done", true, false, true)) p.wantClose = true;
    auto load = [&](const History::Snap& snap) {
        std::vector<Model::HomeCard> v;
        for (float f : snap) v.push_back({(int)f - 1, Model::kHsSmall}); // stored one up: an empty spot is 0
        m.SetHome(v);
    };
    if (sheet::Act(ui, t, Ui::Id("hm.st.reset"), Rect(resetX, a.top, history::kResetW, kPickerHeadH), L"Reset", false, false, !(m.home == Model::DefaultHome()))) m.SetHome(Model::DefaultHome()), picked = -1; // undo brings it back
    int go = history::Buttons(ui, t, "hm.st.hist", histX, a.top + kPickerHeadH / 2, homeHist, true);
    if (go < 0) load(homeHist.Undo());
    else if (go > 0) load(homeHist.Redo());
    D2D1_RECT_F view = {a.left, a.top + kPickerHeadH + kPickerPad / 2, a.right, panel.bottom - 4};
    float cw = (Width(a) - (cols - 1) * sheet::kPickGap) / cols;
    int rows = ((int)here.size() + cols - 1) / cols;
    float content = rows * (sheet::kPickH + sheet::kPickGap);
    float scroll = sheet::Scroll(ui, "hm.st.scroll", pickScroll, view, content);
    std::vector<Model::HomeCard> spots = m.home;
    int toggle = -1;
    c.PushClip(view);
    for (int i = 0; i < (int)here.size(); ++i) {
        int id = here[(size_t)i];
        float y = view.top + (i / cols) * (sheet::kPickH + sheet::kPickGap) - scroll;
        if (y + sheet::kPickH < view.top || y > view.bottom) continue; // out of view: not drawn, not hit
        D2D1_RECT_F card = Rect(a.left + (i % cols) * (cw + sheet::kPickGap), y, cw, sheet::kPickH);
        if (sheet::PickCard(ui, t, Ui::Id("hm.st.pick", id), card, m.HomeGlyph(id), m.HomeName(id), m.HomeAbout(id), IndexOf(spots, id) >= 0)) toggle = id;
    }
    c.PopClip();
    sheet::FadesIn(c, t.cardHi, view, scroll, content);
    if (toggle < 0) return;
    int was = IndexOf(spots, toggle);
    if (picked >= 0 && picked < (int)spots.size()) { // into the picked spot; one already on the board trades places with what was there
        if (was == picked) spots[(size_t)picked].id = -1;
        else {
            if (was >= 0) spots[(size_t)was].id = spots[(size_t)picked].id;
            spots[(size_t)picked].id = toggle;
        }
        picked = -1;
    } else if (was >= 0) {
        spots[(size_t)was].id = -1; // nothing picked: a tap takes it off
    } else {
        int open = IndexOf(spots, -1);
        if (open < 0) return void(noRoomAt = ui.Now());
        spots[(size_t)open].id = toggle;
    }
    m.SetHome(spots);
}
}

void DrawHome(PageCtx& p) {
    const D2D1_RECT_F& a = p.area;
    Model& m = p.m;
    batHover = false; // the tile sets it again while the mouse is on it
    batTile = {};
    ownMenu.clear();
    struct Tip {
        PageCtx& p;
        ~Tip() { BatteryTip(p); } // last, over every card
    } tip{p};
    float x = a.left, y = a.top;
    bool tall = Height(a) > Width(a);
    if (tall) { // sidebar: the player, the sliders, then the cards two across
        const float g = kHomeGap, wd = Width(a);
        float row = (Height(a) - 4 * g) / 5.45f; // as the five rows were: the player taller so its controls clear the text
        Player(p, Rect(x, y, wd, row * 1.45f));
        y += row * 1.45f + g;
        Sliders(p, Rect(x, y, wd, row));
        y += row + g;
        HomeCards(p, Rect(x, y, wd, a.bottom - y), true);
    } else {
        Player(p, Rect(x, y, kLeftW, kTopRow));
        Sliders(p, Rect(x, y + kTopRow + kHomeGap, kLeftW, Height(a) - kTopRow - kHomeGap));
        HomeCards(p, Rect(x + kRightX, y, Width(a) - kRightX, Height(a)), false); // the right side: the calendar, the switches and the graphs unless changed
    }
    if (p.ui.RClick(a) && std::none_of(ownMenu.begin(), ownMenu.end(), [&](const D2D1_RECT_F& r) { return Inside(r, p.ui.In().mouse); }))
        m.studioAsk = Model::kStudioHome; // anything without a menu of its own: the home page's editor
}

void DrawHomeStudio(PageCtx& p) {
    Canvas& c = p.ui.C();
    const Theme& t = p.shell;
    Model& m = p.m;
    const D2D1_RECT_F& a = p.area;
    const Input& in = p.ui.In();
    History::Snap snap;
    for (const Model::HomeCard& h : m.home) snap.push_back((float)(h.id + 1)); // one up: an empty spot is 0
    if (m.studioRun != pickedRun) picked = -1, pickedRun = m.studioRun; // a fresh editor starts with nothing picked
    homeHist.Sync(m.studioRun, snap, !in.down && held < 0); // a drag counts once it lands
    std::vector<int> here = {Model::kHmWeather, Model::kHmWifi, Model::kHmBt, Model::kHmPower, Model::kHmMic, Model::kHmCpu, Model::kHmMem, Model::kHmDown,
                             Model::kHmLock, Model::kHmSleep, Model::kHmSignOut, Model::kHmRestart, Model::kHmShutdown};
    for (int i = 0; i < Model::kToolTiles; ++i)
        if (m.TileHere(i)) here.push_back(i);
    float panelW = (std::min)(kPickerMaxW, Width(a) - 2 * sheet::kStudioEdge), inner = panelW - 2 * kPickerPad;
    int cols = (std::max)(2, (int)((inner + sheet::kPickGap) / (kPickMinW + sheet::kPickGap))), rows = ((int)here.size() + cols - 1) / cols;
    float wantW = m.homeAreaW > 0 ? m.homeAreaW : kBoardW, wantH = m.homeAreaH > 0 ? m.homeAreaH : kBoardH;
    float room = Height(a) - 2 * sheet::kStudioEdge - sheet::kPanelGap, chrome = 2 * kPickerPad + kPickerHeadH + kPickerPad / 2;
    float boardW = (std::min)(wantW + 2 * sheet::kBoardPad, Width(a) - 2 * sheet::kStudioEdge);
    float boardH = (std::min)(wantH + 2 * sheet::kBoardPad, room - chrome - kPickViewMin); // the board as the page has it; the gallery gives way and scrolls
    float panelH = (std::min)(chrome + rows * sheet::kPickH + (rows - 1) * sheet::kPickGap, room - boardH);
    float mid = (a.left + a.right) / 2, top = a.top + (Height(a) - boardH - sheet::kPanelGap - panelH) / 2; // the two together, in the middle of the screen
    D2D1_RECT_F board = Rect(mid - boardW / 2, top, boardW, boardH), panel = Rect(mid - panelW / 2, board.bottom + sheet::kPanelGap, panelW, panelH);
    sheet::Surface(c, t, board, t.bg.Alpha(sheet::kBoardFill));
    HomeBoard(p, Inset(board, sheet::kBoardPad, sheet::kBoardPad));
    sheet::Surface(c, t, panel, t.cardHi);
    HomePicker(p, panel, here, cols);
    bool onSheet = Inside(board, in.pressPos) || Inside(panel, in.pressPos);
    if (held < 0 && in.released && !onSheet) p.wantClose = true; // a click away, as in the long pill's editor
    if (in.rclick && !Inside(board, in.mouse) && !Inside(panel, in.mouse)) p.wantClose = true;
}
