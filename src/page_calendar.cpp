// A month at a glance, opened from the weather card: today big on the left with the weather, the month beside it.
#include <algorithm>
#include <cmath>
#include <ctime>
#include <cwchar>

#include "anim.h"
#include "glyphs.h"
#include "page_sheet.h"
#include "stageprefs.h"
#include "theme.h"

#include <shellapi.h>

using namespace sheet;

namespace {

constexpr float kTallR = 24, kTallRingGap = 7; // the sidebar's date ring: badge at 46 from the edge, so it ends inside the sheet and short of the title at 92
constexpr float kPlaceX = 136; // the forecast's place, right of its title
constexpr float kNarrow = 460; // a list narrower than this, the sidebar's: smaller month heading, the day line and its action stacked
constexpr float kFoot = 34, kFootNarrow = 58; // the space under the month grid: one line, or two stacked
int viewYear = 0, viewMonth = 0; // the month on show, 1..12
int pickY = 0, pickM = 0, pickD = 0; // the day tapped, 0 = today

bool Leap(int y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }
int DaysIn(int y, int m) { return m == 2 ? (Leap(y) ? 29 : 28) : (m == 4 || m == 6 || m == 9 || m == 11) ? 30 : 31; }

int Weekday(int y, int m, int d) { // 0 sunday .. 6 saturday
    static const int t[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
    if (m < 3) y -= 1;
    return (y + y / 4 - y / 100 + y / 400 + t[m - 1] + d) % 7;
}

long DayIndex(int y, int m, int d) { // days since a fixed point, for "in 3 days"
    if (m < 3) y -= 1, m += 12;
    return 365L * y + y / 4 - y / 100 + y / 400 + (153 * (m - 3) + 2) / 5 + d;
}

std::wstring Format(int y, int m, int d, const wchar_t* pattern) { // the user's own words for dates
    SYSTEMTIME st = {};
    st.wYear = (WORD)y;
    st.wMonth = (WORD)m;
    st.wDay = (WORD)d;
    st.wDayOfWeek = (WORD)Weekday(y, m, d);
    wchar_t buf[96] = {};
    GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &st, pattern, buf, 96, nullptr);
    return buf;
}

int NthWeekday(int y, int m, int wd, int n) { // the nth given weekday of a month, e.g. the second sunday of may
    int first = 1 + (wd - Weekday(y, m, 1) + 7) % 7;
    return first + (n - 1) * 7;
}

void Easter(int y, int& m, int& d) { // anonymous gregorian computus
    int a = y % 19, b = y / 100, c = y % 100, e = b / 4, f = b % 4, g = (b + 8) / 25, h = (b - g + 1) / 3;
    int i = (19 * a + b - e - h + 15) % 30, k = c / 4, l = c % 4, n = (32 + 2 * f + 2 * k - i - l) % 7, q = (a + 11 * i + 22 * n) / 451;
    m = (i + n - 7 * q + 114) / 31;
    d = (i + n - 7 * q + 114) % 31 + 1;
}

struct Feast { const wchar_t* name; const wchar_t* greet; };

const Feast* Holiday(int y, int m, int d) { // days the world marks; the moon-led ones are a table and can differ by a day where you are
    static const Feast kNewYear{L"New Year's Day", L"Happy New Year!"}, kValentine{L"Valentine's Day", L"Happy Valentine's Day!"},
        kLanguage{L"Mother Language Day", L"Celebrate every mother tongue!"}, kWomen{L"Women's Day", L"Happy Women's Day!"},
        kPatrick{L"St Patrick's Day", L"Happy St Patrick's Day!"}, kEarth{L"Earth Day", L"Happy Earth Day!"},
        kWorkers{L"Workers' Day", L"Happy Workers' Day!"}, kHalloween{L"Halloween", L"Happy Halloween!"},
        kXmasEve{L"Christmas Eve", L"Merry Christmas Eve!"}, kXmas{L"Christmas Day", L"Merry Christmas!"},
        kNyEve{L"New Year's Eve", L"See you next year!"}, kEaster{L"Easter Sunday", L"Happy Easter!"},
        kGoodFriday{L"Good Friday", L"A blessed Good Friday"}, kMother{L"Mother's Day", L"Happy Mother's Day!"},
        kFather{L"Father's Day", L"Happy Father's Day!"}, kLunar{L"Lunar New Year", L"Happy Lunar New Year!"},
        kFitr{L"Eid al-Fitr", L"Eid Mubarak!"}, kAdha{L"Eid al-Adha", L"Eid Mubarak!"}, kDiwali{L"Diwali", L"Happy Diwali!"};
    struct Fixed { int m, d; const Feast* f; };
    static const Fixed kFixed[] = {{1, 1, &kNewYear}, {2, 14, &kValentine}, {2, 21, &kLanguage}, {3, 8, &kWomen}, {3, 17, &kPatrick},
                                   {4, 22, &kEarth}, {5, 1, &kWorkers}, {10, 31, &kHalloween}, {12, 24, &kXmasEve}, {12, 25, &kXmas},
                                   {12, 31, &kNyEve}};
    for (const Fixed& f : kFixed)
        if (f.m == m && f.d == d) return f.f;
    int em, ed;
    Easter(y, em, ed);
    long easter = DayIndex(y, em, ed), day = DayIndex(y, m, d);
    if (day == easter) return &kEaster;
    if (day == easter - 2) return &kGoodFriday;
    if (m == 5 && d == NthWeekday(y, 5, 0, 2)) return &kMother;
    if (m == 6 && d == NthWeekday(y, 6, 0, 3)) return &kFather;
    struct Moon { int y, m, d; const Feast* f; };
    static const Moon kMoon[] = {
        {2025, 1, 29, &kLunar}, {2026, 2, 17, &kLunar}, {2027, 2, 6, &kLunar}, {2028, 1, 26, &kLunar}, {2029, 2, 13, &kLunar}, {2030, 2, 3, &kLunar},
        {2025, 3, 31, &kFitr}, {2026, 3, 20, &kFitr}, {2027, 3, 10, &kFitr}, {2028, 2, 27, &kFitr}, {2029, 2, 14, &kFitr}, {2030, 2, 4, &kFitr},
        {2025, 6, 7, &kAdha}, {2026, 5, 27, &kAdha}, {2027, 5, 17, &kAdha}, {2028, 5, 5, &kAdha}, {2029, 4, 24, &kAdha}, {2030, 4, 13, &kAdha},
        {2025, 10, 20, &kDiwali}, {2026, 11, 8, &kDiwali}, {2027, 10, 29, &kDiwali}, {2028, 10, 17, &kDiwali}, {2029, 11, 5, &kDiwali}, {2030, 10, 26, &kDiwali}};
    for (const Moon& x : kMoon)
        if (x.y == y && x.m == m && x.d == d) return x.f;
    return nullptr;
}

int FirstDay() { // the locale's first day of the week, 0 sunday .. 6 saturday
    wchar_t v[4] = {};
    if (!GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, LOCALE_IFIRSTDAYOFWEEK, v, 4)) return 1;
    return (_wtoi(v) + 1) % 7; // windows counts from monday
}

void Chevron(Canvas& c, D2D1_POINT_2F o, bool right, Color ink) {
    float s = right ? 1.0f : -1.0f;
    c.Line({o.x - 3 * s, o.y - 6}, {o.x + 3 * s, o.y}, ink, 2);
    c.Line({o.x + 3 * s, o.y}, {o.x - 3 * s, o.y + 6}, ink, 2);
}

bool Arrow(Ui& ui, const Theme& t, uint32_t id, D2D1_POINT_2F o, bool right) {
    D2D1_RECT_F r = {o.x - 16, o.y - 16, o.x + 16, o.y + 16};
    Ui::Hit h = ui.Button(id, r);
    float hover = ui.Smooth(id, h.hover ? 1.0f : 0, 16);
    if (hover > 0.01f) ui.C().Dot(o, 16, t.text.Alpha(0.08f * hover));
    Chevron(ui.C(), o, right, t.textDim.Mix(t.text, hover));
    return h.clicked;
}

void Hero(PageCtx& p, const Frame& f, const SYSTEMTIME& now) { // today, huge, inside a ring that fills as the month goes by
    Canvas& c = p.ui.C();
    const Theme& t = p.shell;
    float R = f.tall ? kTallR : 62.0f, ring = R + (f.tall ? kTallRingGap : 10.0f), stroke = f.tall ? 4.0f : 6.0f; // the sidebar's header: the ring fits beside the title, inside the sheet
    D2D1_POINT_2F o = f.tall ? f.badge : D2D1_POINT_2F{f.badge.x, f.badge.y + 22};
    float today = now.wDay - 1 + (now.wHour * 60 + now.wMinute) / 1440.0f; // days gone, with the hours of this one
    int doy = 0;
    for (int mo = 1; mo < now.wMonth; ++mo) doy += DaysIn(now.wYear, mo);
    float month = today / DaysIn(now.wYear, now.wMonth), year = (doy + today) / (Leap(now.wYear) ? 366.0f : 365.0f); // how much is behind us
    Ui::Hit h = p.ui.Button(Ui::Id("cal.flip"), {o.x - ring, o.y - ring, o.x + ring, o.y + ring}); // hover: the date turns over to the year
    float flip = p.ui.Smooth(Ui::Id("cal.flip", 1), h.hover ? 1.0f : 0, 7), turn = flip * flip * (3 - 2 * flip);
    bool back = turn > 0.5f;
    float sx = (std::max)(0.02f, std::fabs(std::cos(turn * kPi))); // squeezes to an edge, then opens on the other face
    float in = p.ui.SmoothFrom(Ui::Id(back ? "cal.ringy" : "cal.ring"), back ? year : month, 0.0f, 4); // each face's ring sweeps up when it shows
    D2D1_MATRIX_3X2_F was;
    c.Target()->GetTransform(&was);
    c.Target()->SetTransform(D2D1::Matrix3x2F::Scale(sx, 1, o) * was);
    c.Ring(o, ring, t.track, stroke);
    c.Arc(o, ring, -kPi / 2, (std::max)(0.02f, in) * 2 * kPi, back ? t.accentHi : t.accent, stroke);
    float tip = -kPi / 2 + in * 2 * kPi;
    c.Dot({o.x + std::cos(tip) * ring, o.y + std::sin(tip) * ring}, stroke, back ? t.accent : t.accentHi); // where we are on the ring
    if (!back) {
        c.Text(std::to_wstring(now.wDay), Rect(o.x - R, o.y - R, 2 * R, 2 * R), Weight::Semi, R * 1.15f, t.text, Align::Center);
    } else { // the year: how much of it is gone
        c.Text(std::to_wstring((int)(year * 100)) + L"%", Rect(o.x - R, o.y - R * 0.95f, 2 * R, 1.5f * R), Weight::Semi, R * 0.72f, t.text, Align::Center);
        c.TextSp(L"OF " + std::to_wstring(now.wYear), Rect(o.x - R, o.y + R * 0.38f, 2 * R, 16), Weight::Medium, 10, t.accentHi, 2.0f, Align::Center);
    }
    c.Target()->SetTransform(was);
    if (flip > 0.01f && flip < 0.99f) p.ui.Wake();
    if (!f.tall) {
        c.TextSp(fmt::Upper(Format(now.wYear, now.wMonth, now.wDay, L"dddd")), Rect(f.title.left, o.y + ring + 18, Width(f.title), 16), Weight::Medium, 12, t.accentHi, 3.0f, Align::Center);
        c.Text(Format(now.wYear, now.wMonth, now.wDay, L"MMMM yyyy"), Rect(f.title.left, o.y + ring + 38, Width(f.title), 18), Weight::Light, 12.5f, t.textDim, Align::Center);
    } else {
        c.TextSp(fmt::Upper(Format(now.wYear, now.wMonth, now.wDay, L"dddd")), f.title, Weight::Medium, 13, t.accentHi, 2.5f, f.align);
        c.Text(Format(now.wYear, now.wMonth, now.wDay, L"MMMM yyyy"), f.sub, Weight::Light, 12, t.textDim, f.align);
    }
    const sys::Wx& wx = p.m.wx;
    if (!p.m.cfg.weather || !wx.valid) return;
    D2D1_RECT_F card = f.pill; // the weather where the sheets keep their main button; a click shows the days ahead
    Ui::Hit wh = wx.nDays > 0 ? p.ui.Button(Ui::Id("cal.wx"), card) : Ui::Hit{};
    if (wh.clicked) p.m.calForecast = !p.m.calForecast;
    float sel = p.ui.Smooth(Ui::Id("cal.wx", 1), p.m.calForecast ? 1.0f : wh.hover ? 0.5f : 0, 14);
    c.Fill(card, Height(card) / 2, t.accent.Alpha(0.16f + 0.16f * sel));
    c.Stroke(card, Height(card) / 2, t.accentHi.Alpha(0.35f + 0.35f * sel), 1);
    float cy = (card.top + card.bottom) / 2;
    c.Icon(fmt::WxIcon(wx.code, wx.isDay), {card.left + 24, cy}, 22, t.accentHi, true);
    c.Text(fmt::Temp(wx.tempC, (p.m.fahr != 0)), Rect(card.left + 44, card.top, 56, Height(card)), Weight::Semi, 15, t.text);
    c.Text(fmt::WxText(wx.code), Rect(card.left + 94, card.top, Width(card) - 106, Height(card)), Weight::Light, 12, t.textDim);
}

}

std::wstring HourText(int hour) { // "3 PM" or "15", as this pc tells time
    SYSTEMTIME st{};
    st.wYear = 2024, st.wMonth = 1, st.wDay = 1, st.wHour = (WORD)hour;
    wchar_t buf[32];
    if (!GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOMINUTESORSECONDS, &st, nullptr, buf, 32)) return std::to_wstring(hour);
    return buf;
}

void Forecast(PageCtx& p, const D2D1_RECT_F& list) { // the hours and days ahead, where the month was
    Ui& ui = p.ui;
    Canvas& c = ui.C();
    const Theme& t = p.shell;
    Model& m = p.m;
    const sys::Wx& wx = m.wx;
    bool fahr = m.fahr != 0;
    c.Text(L"Forecast", Rect(list.left + 2, list.top - 6, 200, 40), Weight::Semi, 26, t.text);
    if (w::IconBtn(ui, t, Ui::Id("cal.close"), {list.right - 14, list.top + 15}, 30, glyph::Close, 18)) m.CloseCal();
    D2D1_RECT_F back = Rect(list.right - 120, list.top + 3, 86, 24); // back to the month
    c.Text(wx.place, Rect(list.left + kPlaceX, list.top + 4, (std::max)(0.0f, back.left - 8 - (list.left + kPlaceX)), 26), Weight::Thin, 20, t.accentHi); // up to the button, however narrow the sheet
    Ui::Hit bh = ui.Button(Ui::Id("cal.month.back"), back);
    c.Fill(back, 12, t.accent.Alpha(0.16f + (bh.hover ? 0.10f : 0.0f)));
    c.Text(L"Calendar", back, Weight::Medium, 11.5f, t.accentHi, Align::Center);
    if (bh.clicked) m.calForecast = false;

    float top = list.top + 46;
    c.TextSp(L"NEXT HOURS", Rect(list.left + 4, top, 200, 14), Weight::Medium, 10, t.textLow, 1.4f);
    float cw = Width(list) / (std::max)(1, wx.nHours);
    for (int i = 0; i < wx.nHours; ++i) {
        const sys::WxHour& h = wx.hours[i];
        float x = list.left + i * cw;
        c.Text(HourText(h.hour), Rect(x, top + 20, cw, 16), Weight::Regular, 11, t.textDim, Align::Center);
        c.Icon(fmt::WxIcon(h.code, h.day), {x + cw / 2, top + 50}, 20, t.accentHi, true);
        c.Text(fmt::Temp(h.tempC, fahr), Rect(x, top + 66, cw, 18), Weight::Semi, 13, t.text, Align::Center);
    }

    top += 104;
    c.Line({list.left + 4, top - 10}, {list.right - 4, top - 10}, t.line, 1, false);
    c.TextSp(L"NEXT DAYS", Rect(list.left + 4, top, 200, 14), Weight::Medium, 10, t.textLow, 1.4f);
    float dw = Width(list) / (std::max)(1, wx.nDays);
    for (int i = 0; i < wx.nDays; ++i) {
        const sys::WxDay& d = wx.days[i];
        float x = list.left + i * dw;
        c.Text(Format(d.y, d.m, d.d, L"ddd"), Rect(x, top + 20, dw, 16), Weight::Medium, 11.5f, t.textDim, Align::Center);
        c.Icon(fmt::WxIcon(d.code, true), {x + dw / 2, top + 50}, 20, t.accentHi, true);
        c.Text(fmt::Temp(d.hiC, fahr), Rect(x, top + 68, dw, 18), Weight::Semi, 13, t.text, Align::Center);
        c.Text(fmt::Temp(d.loC, fahr), Rect(x, top + 86, dw, 16), Weight::Light, 11.5f, t.textDim, Align::Center);
    }
}

namespace {

// ---- the user's own calendars: the picked day's events, and what's connected ----
constexpr float kRowH = 42, kRowGapH = 6, kHeadH = 40, kJoinW = 62;

std::wstring HostOf(const std::wstring& url) { // which calendar it is, without the private part of its link
    size_t cal = url.find(L"/ical/");
    if (cal != std::wstring::npos) { // google: the calendar's own address
        size_t b = cal + 6, e = url.find(L'/', b);
        std::wstring id = url.substr(b, e == std::wstring::npos ? std::wstring::npos : e - b);
        for (size_t at; (at = id.find(L"%40")) != std::wstring::npos;) id.replace(at, 3, L"@");
        return id.size() > 34 ? id.substr(0, 31) + L"..." : id;
    }
    size_t b = url.find(L"://");
    b = b == std::wstring::npos ? 0 : b + 3;
    return url.substr(b, url.find(L'/', b) - b);
}

bool TextBtn(Ui& ui, const Theme& t, const char* id, const D2D1_RECT_F& r, const std::wstring& label, bool strong) { // a pill with words, as the sheets' own
    uint32_t k = Ui::Id(id);
    Ui::Hit h = ui.Button(k, r);
    float hov = ui.Smooth(k + 1, h.hover ? 1.0f : 0, 16);
    Canvas& c = ui.C();
    c.Fill(r, Height(r) / 2, t.accent.Alpha((strong ? 0.22f : 0.10f) + 0.12f * hov));
    c.Text(label, r, Weight::Medium, 11.5f, strong ? t.text : t.accentHi, Align::Center);
    return h.clicked;
}

void Agenda(PageCtx& p, const D2D1_RECT_F& list, int y, int mo, int d) { // the picked day's events, where the month was
    Ui& ui = p.ui;
    Canvas& c = ui.C();
    const Theme& t = p.shell;
    Model& m = p.m;
    if (Arrow(ui, t, Ui::Id("cal.ag.back"), {list.left + 14, list.top + 15}, false)) m.calAgenda = false;
    c.Text(Format(y, mo, d, L"dddd, d MMMM"), Rect(list.left + 36, list.top + 2, Width(list) - 170, 26), Weight::Semi, 17, t.text);
    if (TextBtn(ui, t, "cal.ag.cals", Rect(list.right - 128, list.top + 3, 82, 24), L"Calendars", false)) m.calLinks = true;
    if (w::IconBtn(ui, t, Ui::Id("cal.ag.new"), {list.right - 18, list.top + 15}, 30, glyph::Add, 19)) { // google's own new-event page: saved there, it's in the account
        ShellExecuteW(nullptr, L"open", sys::cal::Calendars::NewEventUrl(y, mo, d).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        m.CloseCal();
    }
    auto events = m.cals.Day(y, mo, d);
    D2D1_RECT_F view = {list.left, list.top + kHeadH + 4, list.right, list.bottom};
    std::vector<int> due; // the to-dos due this day, read straight from the list: no copy to fall out of step
    int ymd = y * 10000 + mo * 100 + d;
    for (int i = 0; i < (int)m.todos.size(); ++i)
        if (m.todos[i].due == ymd) due.push_back(i);
    if (events.empty() && due.empty()) {
        c.Text(m.cals.Busy() ? L"Syncing\u2026" : L"Nothing on this day", Rect(list.left + 4, view.top, Width(list) - 8, 24), Weight::Light, 13, t.textDim);
        return;
    }
    static float target = 0;
    static int shownDay = 0;
    if (shownDay != ymd) shownDay = ymd, target = 0; // another day starts at its top
    float content = (due.size() + events.size()) * kRowH - kRowGapH, off = Scroll(ui, "cal.ag.scroll", target, view, content);
    bool reach = Inside(view, ui.In().mouse) || ui.Keyed(); // a row half out of view lies under the header: only what shows takes a click
    c.PushClip(view);
    float ry = view.top - off;
    auto seen = [&] { return ry + kRowH >= view.top && ry <= view.bottom; }; // the rest isn't drawn, and the keyboard scrolls on to it
    for (int i : due) { // a to-do: tick it off here too
        if (seen()) {
            auto& todo = m.todos[i];
            D2D1_RECT_F row = Rect(list.left, ry, Width(list), kRowH - kRowGapH);
            Ui::Hit h = reach ? ui.Button(Ui::Id("cal.ag.todo", i), row) : Ui::Hit{};
            if (reach) ui.Mark(Ui::Role::Toggle, todo.done), ui.Name(todo.text);
            c.Fill(row, 12, t.text.Alpha(h.hover ? 0.07f : 0.04f));
            c.Icon(todo.done ? glyph::BoxOn : glyph::Box, {row.left + 20, (row.top + row.bottom) / 2}, 18, todo.done ? t.accentHi : t.textDim, todo.done);
            c.Text(todo.text, Rect(row.left + 38, row.top + 3, Width(row) - 46, 18), Weight::Medium, 13, todo.done ? t.textLow : t.text);
            c.Text(todo.done ? L"To-do, done" : L"To-do", Rect(row.left + 38, row.top + 19, Width(row) - 46, 16), Weight::Light, 11.5f, t.accentHi);
            if (h.clicked) todo.done = !todo.done, m.SaveTodos();
        }
        ry += kRowH;
    }
    int64_t now = std::time(nullptr);
    for (size_t i = 0; i < events.size(); ++i, ry += kRowH) {
        if (!seen()) continue;
        const auto& e = events[i];
        D2D1_RECT_F row = Rect(list.left, ry, Width(list), kRowH - kRowGapH);
        float cy = (row.top + row.bottom) / 2, right = row.right - 8;
        std::wstring title = e.title.empty() ? L"(No title)" : e.title, when = e.allDay ? L"All day" : sys::cal::TimeText(e.start) + L" \u2013 " + sys::cal::TimeText(e.end);
        bool over = sys::cal::EndOf(e) <= now;
        if (ui.Keyed()) ui.Button(Ui::Id("cal.ag.row", (int)i), row), ui.Name(title, when); // a stop for the keyboard and a reader: the list scrolls along with it
        c.Fill(row, 12, t.text.Alpha(0.04f));
        c.Fill(Rect(row.left + 8, row.top + 9, 3, Height(row) - 18), 1.5f, t.accent.Alpha(over ? 0.4f : 1.0f));
        if (sys::cal::HasMine(e.start, e.title)) { // added here, not from a linked calendar: it can go from here too
            if (w::IconBtn(ui, t, Ui::Id("cal.ag.rm", (int)i), {row.right - 20, cy}, 28, glyph::Delete, 17, reach)) sys::cal::RemoveMine(e.start, e.title);
            if (reach) ui.Name(L"Remove " + title);
            right -= 32;
        } else if (!e.link.empty() && !over) { // the way into its call, lit once it's about to start
            bool open = e.allDay || e.start - sys::cal::kJoinLead <= now;
            if (Act(ui, t, Ui::Id("cal.ag.join", (int)i), Rect(right - kJoinW, cy - 13, kJoinW, 26), L"Join", open, false, reach)) {
                sys::OpenUri(e.link.c_str());
                m.CloseCal();
            }
            if (reach) ui.Name(L"Join " + title);
            right -= kJoinW;
        }
        float textW = right - 8 - (row.left + 20);
        c.Text(title, Rect(row.left + 20, row.top + 3, textW, 18), Weight::Medium, 13, over ? t.textDim : t.text);
        bool place = !e.where.empty() && e.where.find(L"://") == std::wstring::npos; // a place, not the link again
        c.Text(place ? when + L"  \u00B7  " + e.where : when, Rect(row.left + 20, row.top + 19, textW, 16), Weight::Light, 11.5f, over ? t.textDim : t.accentHi);
    }
    c.PopClip();
    Fades(c, t, view, off, content);
}

int HeldKey() { // the key down now, modifiers and mouse buttons aside; 0 none
    for (int vk = VK_BACK; vk < 0xFF; ++vk) {
        bool modifier = (vk >= VK_SHIFT && vk <= VK_MENU) || (vk >= VK_LSHIFT && vk <= VK_RMENU) || vk == VK_LWIN || vk == VK_RWIN;
        if (!modifier && GetAsyncKeyState(vk) < 0) return vk;
    }
    return 0;
}

void JoinKey(PageCtx& p, const D2D1_RECT_F& r) { // the shortcut into a call: click, then press it. esc keeps the old one, backspace clears it
    constexpr float kChipW = 128;
    Ui& ui = p.ui;
    const Theme& t = p.shell;
    Model& m = p.m;
    static bool ready = false, refused = false, front = false;
    static int pressed = 0;
    D2D1_RECT_F chip = {r.right - kChipW, r.top, r.right, r.bottom};
    std::wstring shown = m.joinPicking ? L"Press the keys\u2026" : (m.joinKey & 0xFF) ? StagePrefs::Name((UINT)m.joinKey) : L"None";
    const wchar_t* says = m.joinPicking && refused ? L"Ctrl or Alt with a key, or an F key" : !m.joinPicking && m.joinKeyClash ? L"Another app holds that shortcut" : L"Join the current or next call";
    ui.C().Text(says, {r.left + 4, r.top, chip.left - 8, r.bottom}, Weight::Medium, 12, t.text);
    bool hit = w::Chip(ui, t, Ui::Id("cal.ln.key"), chip, shown, m.joinPicking);
    ui.Name(L"Shortcut to join the current or next call", shown);
    if (hit) m.PickJoinKey(!m.joinPicking), ready = refused = front = false, pressed = 0;
    else if (m.joinPicking && ui.In().pressed && !Inside(chip, ui.In().mouse)) m.PickJoinKey(false); // clicked away: the key stays as it was
    if (!m.joinPicking) return;
    if (GetForegroundWindow() == m.notify) front = true;
    else if (front) return m.PickJoinKey(false); // they went to another app: what's typed there is never read
    ui.Wake(); // looked at every frame, only while it waits
    int vk = HeldKey();
    if (!ready) { // the enter that pressed the chip is let go first
        ready = vk == 0;
        return;
    }
    if (vk) {
        auto held = [](int key, UINT bit) { return GetAsyncKeyState(key) < 0 ? (int)bit : 0; };
        if (!pressed) pressed = vk | held(VK_CONTROL, StagePrefs::kCtrl) | held(VK_MENU, StagePrefs::kAlt) | held(VK_SHIFT, StagePrefs::kShift);
        return;
    }
    if (!pressed) return; // taken as it's let go: its press has passed through the panel by then, and closes nothing
    int combo = pressed, key = combo & 0xFF;
    pressed = 0;
    if (key == VK_ESCAPE) m.PickJoinKey(false);
    else if (key == VK_BACK) m.SetJoinKey(0);
    else if (!(combo & (int)(StagePrefs::kCtrl | StagePrefs::kAlt)) && !(key >= VK_F1 && key <= VK_F24)) refused = true; // held everywhere: never a key that's typed
    else m.SetJoinKey(combo);
}

void Links(PageCtx& p, const D2D1_RECT_F& list) { // what's connected: remove one, or connect another
    Ui& ui = p.ui;
    Canvas& c = ui.C();
    const Theme& t = p.shell;
    Model& m = p.m;
    if (Arrow(ui, t, Ui::Id("cal.ln.back"), {list.left + 14, list.top + 15}, false)) m.calLinks = false;
    c.Text(L"Calendars", Rect(list.left + 36, list.top + 2, 200, 26), Weight::Semi, 17, t.text);
    auto links = m.cals.Links();
    float ry = list.top + kHeadH + 4;
    if (links.empty()) {
        c.Text(L"None connected yet", Rect(list.left + 4, ry, Width(list) - 8, 22), Weight::Light, 13, t.textDim);
        ry += 30;
    }
    for (size_t i = 0; i < links.size() && ry + kRowH < list.bottom - 72; ++i, ry += kRowH) {
        D2D1_RECT_F row = Rect(list.left, ry, Width(list), kRowH - 6);
        c.Fill(row, 12, t.text.Alpha(0.04f));
        c.Text(links[i].name, Rect(row.left + 14, row.top + 3, Width(row) - 60, 18), Weight::Medium, 13, t.text);
        c.Text(HostOf(links[i].url), Rect(row.left + 14, row.top + 19, Width(row) - 60, 16), Weight::Light, 11.5f, t.textDim);
        if (w::IconBtn(ui, t, Ui::Id("cal.ln.rm", (int)i), {row.right - 20, (row.top + row.bottom) / 2}, 28, glyph::Delete, 17))
            m.cals.Remove(i, m.notify, WM_APP_CAL); // gone from this app and halobar alike
    }
    JoinKey(p, Rect(list.left, list.bottom - 66, Width(list), 26));
    float by = list.bottom - 30, bw = (Width(list) - 10) / 2;
    if (m.calWaiting) {
        c.Text(L"Copy a calendar link: it connects on its own", Rect(list.left + 4, by, Width(list) - 90, 24), Weight::Medium, 12, t.text);
        if (TextBtn(ui, t, "cal.ln.stop", Rect(list.right - 80, by, 80, 24), L"Cancel", false)) m.StopCalWait();
        return;
    }
    if (TextBtn(ui, t, "cal.ln.google", Rect(list.left, by, bw, 26), L"Connect Google Calendar", true)) m.StartCalWait(true);
    if (TextBtn(ui, t, "cal.ln.any", Rect(list.left + bw + 10, by, bw, 26), L"Use a copied link", false)) m.StartCalWait(false);
}

}

void DrawCalendar(PageCtx& p, float k) {
    Ui& ui = p.ui;
    Canvas& c = ui.C();
    const Theme& t = p.shell;
    Model& m = p.m;
    const D2D1_RECT_F& s = p.area;
    SYSTEMTIME now;
    GetLocalTime(&now);
    if (m.calFresh) { // each time it opens: this month, today picked
        viewYear = now.wYear;
        viewMonth = now.wMonth;
        pickY = pickM = pickD = 0;
        m.calFresh = false;
    }
    Frame frame = Begin(p, k);
    Hero(p, frame, now);
    if (m.calForecast && m.wx.valid && m.wx.nDays > 0) { // the weather pill swapped the month for the days ahead
        Forecast(p, frame.list);
        if (ui.RClick(s)) m.CloseCal();
        End(p, frame);
        return;
    }
    int sy = pickD ? pickY : now.wYear, sm = pickD ? pickM : now.wMonth, sd = pickD ? pickD : now.wDay; // the picked day, today until one is tapped
    if (m.calLinks || m.calAgenda) { // the connected calendars, or the day's events, in the month's place
        if (m.calLinks) Links(p, frame.list);
        else Agenda(p, frame.list, sy, sm, sd);
        if (m.joinPicking && !m.calLinks) m.PickJoinKey(false); // left by the back arrow or a link that came in
        if (ui.RClick(s)) (m.calLinks ? m.calLinks : m.calAgenda) = false; // right click steps back
        End(p, frame);
        return;
    }

    D2D1_RECT_F list = frame.list;
    bool narrow = Width(list) < kNarrow; // the sidebar: the heading shrinks, the foot stacks
    float monthPt = narrow ? 21.0f : 26.0f, yearPt = narrow ? 16.0f : 20.0f;
    std::wstring month = Format(viewYear, viewMonth, 1, L"MMMM");
    float monthW = month.size() * 15.0f; // measured, so the year never runs into a long name
    ComPtr<IDWriteTextLayout> lay;
    DWRITE_TEXT_METRICS tm{};
    if (SUCCEEDED(gfx::DWrite()->CreateTextLayout(month.c_str(), (UINT32)month.size(), gfx::TextFmt(Weight::Semi, monthPt, Align::Left), 1000, 40, &lay)) && SUCCEEDED(lay->GetMetrics(&tm)))
        monthW = tm.widthIncludingTrailingWhitespace;
    c.Text(month, Rect(list.left + 2, list.top - 6, monthW + 4, 40), Weight::Semi, monthPt, t.text);
    c.Text(std::to_wstring(viewYear), Rect(list.left + 2 + monthW + 8, list.top + (narrow ? 6.0f : 4.0f), 60, 26), Weight::Thin, yearPt, t.accentHi);
    float ax = list.right - 104;
    if (Arrow(ui, t, Ui::Id("cal.prev"), {ax, list.top + 15}, false) && --viewMonth < 1) viewMonth = 12, --viewYear;
    if (Arrow(ui, t, Ui::Id("cal.next"), {ax + 34, list.top + 15}, true) && ++viewMonth > 12) viewMonth = 1, ++viewYear;
    if (w::IconBtn(ui, t, Ui::Id("cal.close"), {list.right - 14, list.top + 15}, 30, glyph::Close, 18)) m.CloseCal();
    bool away = viewYear != now.wYear || viewMonth != now.wMonth;
    float back = ui.Smooth(Ui::Id("cal.back"), away ? 1.0f : 0, 14);
    if (back > 0.01f) { // somewhere else in time: a way home
        D2D1_RECT_F r = Rect(ax - 86, list.top + 3, 66, 24);
        Ui::Hit h = away ? ui.Button(Ui::Id("cal.today"), r) : Ui::Hit{};
        c.Fill(r, 12, t.accent.Alpha((0.16f + (h.hover ? 0.10f : 0.0f)) * back));
        c.Text(L"Today", r, Weight::Medium, 11.5f, t.accentHi.Alpha(back), Align::Center);
        if (h.clicked) viewYear = now.wYear, viewMonth = now.wMonth, pickY = pickM = pickD = 0;
    }

    float foot = narrow ? kFootNarrow : kFoot;
    D2D1_RECT_F grid = {list.left, list.top + 42, list.right, list.bottom - foot};
    int first = FirstDay();
    float cw = Width(grid) / 7, rh = (Height(grid) - 22) / 6;
    for (int i = 0; i < 7; ++i) { // weekends sit in their own quiet columns
        int wd = (first + i) % 7;
        if (wd == 0 || wd == 6) c.Fill(Rect(grid.left + i * cw + 3, grid.top - 4, cw - 6, Height(grid) + 6), 14, t.text.Alpha(0.035f));
    }
    if (viewYear == now.wYear && viewMonth == now.wMonth) { // this week as a band
        int lead0 = (Weekday(viewYear, viewMonth, 1) - first + 7) % 7, row = (now.wDay - 1 + lead0) / 7;
        float top = grid.top + 22 + row * rh;
        c.Fill(Rect(grid.left, top + 2, Width(grid), rh - 4), (rh - 4) / 2, t.accent.Alpha(0.09f));
    }
    for (int i = 0; i < 7; ++i) { // weekday initials, in the locale's order
        int wd = (first + i) % 7;
        int d = 1 + ((wd - Weekday(2024, 1, 1) + 7) % 7); // a date in jan 2024 that falls on that weekday
        bool weekend = wd == 0 || wd == 6;
        c.Text(fmt::Upper(Format(2024, 1, d, L"ddd")).substr(0, 2), Rect(grid.left + i * cw, grid.top, cw, 16), Weight::Medium, 10, weekend ? t.textLow : t.textDim, Align::Center);
    }
    int lead = (Weekday(viewYear, viewMonth, 1) - first + 7) % 7, days = DaysIn(viewYear, viewMonth);
    int py = viewMonth == 1 ? viewYear - 1 : viewYear, pm = viewMonth == 1 ? 12 : viewMonth - 1, prevDays = DaysIn(py, pm);
    float in = ui.SmoothFrom(Ui::Id("cal.month", viewYear * 12 + viewMonth), 1.0f, 0.0f, 10); // a new month fades in
    const Feast* greet = nullptr; // the holiday under the mouse, greeted above its day
    D2D1_POINT_2F greetAt{};
    for (int cell = 0; cell < 42; ++cell) {
        int d = cell - lead + 1, y = viewYear, mo = viewMonth;
        bool outside = d < 1 || d > days;
        if (d < 1) d += prevDays, mo = pm, y = py;
        else if (d > days) d -= days, mo = viewMonth == 12 ? 1 : viewMonth + 1, y = viewMonth == 12 ? viewYear + 1 : viewYear;
        D2D1_POINT_2F o = {grid.left + (cell % 7 + 0.5f) * cw, grid.top + 22 + (cell / 7 + 0.5f) * rh};
        float rad = (std::min)(cw, rh) * 0.40f;
        uint32_t id = Ui::Id("cal.day", cell);
        Ui::Hit h = ui.Button(id, {o.x - rad, o.y - rad, o.x + rad, o.y + rad});
        float hover = ui.Smooth(id, h.hover ? 1.0f : 0, 18);
        bool today = y == now.wYear && mo == now.wMonth && d == now.wDay;
        bool picked = pickD && y == pickY && mo == pickM && d == pickD;
        if (today) {
            c.Dot(o, rad * 1.08f, t.accent.Alpha(in)); // flat accent, no glow
        } else if (hover > 0.01f) {
            c.Dot(o, rad, t.text.Alpha(0.08f * hover * in));
        }
        if (picked && !today) c.Ring(o, rad, t.accentHi.Alpha(in), 1.5f);
        int wd = Weekday(y, mo, d);
        bool past = DayIndex(y, mo, d) < DayIndex(now.wYear, now.wMonth, now.wDay);
        const Feast* feast = Holiday(y, mo, d);
        Color ink = today ? t.onAccent : outside ? t.textLow.Alpha(0.45f) : past ? t.textLow : (wd == 0 || wd == 6) ? t.textDim : t.text; // what's gone fades back
        if (feast) { // a holiday: an accent-tinted disc with a fine rim, its number in the accent and no ornament
            float lit = (outside ? 0.35f : past ? 0.55f : 1.0f) * in;
            if (!today) {
                c.Dot(o, rad, t.accent.Alpha((0.20f + 0.10f * hover) * lit)); // a flat tint
                if (!picked) c.Ring(o, rad, t.accentHi.Alpha((0.40f + 0.30f * hover) * lit), 1);
                ink = t.accentHi.Alpha(outside ? 0.5f : past ? 0.7f : 1.0f);
            }
            if (today) c.Ring(o, rad * 1.34f, t.accentHi.Alpha(0.7f * lit), 1.2f); // a holiday that is today: a fine ring around its circle
            if (h.hover && !outside) greet = feast, greetAt = {o.x, o.y - rad};
        }
        c.Text(std::to_wstring(d), Rect(o.x - rad, o.y - rad, 2 * rad, 2 * rad), today || feast ? Weight::Semi : past ? Weight::Light : Weight::Medium, today ? 15.0f : 13.5f, ink.Alpha(in), Align::Center);
        if (m.cals.HasEvents(y, mo, d) || m.TodoDueOn(y, mo, d)) c.Dot({o.x, o.y + rad * 0.68f}, 1.8f, (today ? t.onAccent : t.accentHi).Alpha((outside ? 0.45f : 1.0f) * in)); // something on that day
        if (h.clicked) {
            pickY = y, pickM = mo, pickD = d;
            if (outside) viewYear = y, viewMonth = mo; // a day from the next or last month takes you there
        }
    }
    if (in < 0.999f) ui.Wake();
    static const Feast* shown = nullptr; // keeps the last greeting while it fades out
    static D2D1_POINT_2F shownAt{};
    if (greet) shown = greet, shownAt = greetAt;
    float ga = ui.Smooth(Ui::Id("cal.greet"), greet ? 1.0f : 0, w::kPopFade);
    if (shown && ga > 0.01f) {
        std::wstring hi = shown->greet;
        float gw = 42, gh = 26, lift = (1 - ga) * 6;
        ComPtr<IDWriteTextLayout> gl;
        DWRITE_TEXT_METRICS gm{};
        if (SUCCEEDED(gfx::DWrite()->CreateTextLayout(hi.c_str(), (UINT32)hi.size(), gfx::TextFmt(Weight::Medium, 12, Align::Left), 1000, 30, &gl)) && SUCCEEDED(gl->GetMetrics(&gm)))
            gw += gm.widthIncludingTrailingWhitespace;
        float gx = std::clamp(shownAt.x - gw / 2, grid.left, grid.right - gw);
        D2D1_RECT_F r = Rect(gx, shownAt.y - gh - 6 + lift, gw, gh);
        w::Pop(c, t, r, gh / 2, ga); // a quiet tag, like the rail's
        c.Icon(glyph::Sparkle, {r.left + 16, (r.top + r.bottom) / 2}, 12, t.accentHi.Alpha(ga), true);
        c.Text(hi, Rect(r.left + 26, r.top, gw - 36, gh), Weight::Medium, 12, t.text.Alpha(ga), Align::Center);
    }

    long diff = DayIndex(sy, sm, sd) - DayIndex(now.wYear, now.wMonth, now.wDay);
    std::wstring when = diff == 0 ? L"Today" : diff == 1 ? L"Tomorrow" : diff == -1 ? L"Yesterday"
                      : diff > 0 ? L"In " + std::to_wstring(diff) + L" days" : std::to_wstring(-diff) + L" days ago";
    const Feast* feast = Holiday(sy, sm, sd);
    std::wstring day = Format(sy, sm, sd, L"dddd, d MMMM");
    float dayY = narrow ? list.bottom - 52 : list.bottom - 28; // narrow: the day on its own line, its action under it
    c.Text(day, Rect(list.left + 4, dayY, narrow ? Width(list) - 8 : Width(list) * 0.6f, 20), Weight::Medium, 13, t.text);
    D2D1_RECT_F right = narrow ? Rect(list.left + 4, list.bottom - 30, Width(list) - 8, 24) : Rect(list.left + Width(list) * 0.4f, list.bottom - 30, Width(list) * 0.6f - 4, 24);
    D2D1_RECT_F connect = Rect(list.right - 150, list.bottom - 30, 150, 24);
    size_t count = m.cals.Day(sy, sm, sd).size(); // linked and your own: a game added from the scores counts without a link too
    if (m.calWaiting) { // connecting: what to copy, and a way out
        c.Text(L"Copy the “Secret address in iCal format”", Rect(list.left + 4, list.bottom - 28, Width(list) - 90, 20), Weight::Medium, narrow ? 11.0f : 12.5f, t.accentHi);
        if (TextBtn(ui, t, "cal.wait.x", Rect(list.right - 80, list.bottom - 30, 80, 24), L"Cancel", false)) m.StopCalWait();
    } else if (!m.cals.Linked() && count == 0) { // nothing connected, nothing of your own that day: one tap opens google calendar's settings, the copied link does the rest
        if (TextBtn(ui, t, "cal.connect", connect, L"Connect calendar", true)) m.StartCalWait(true);
        if (ui.RClick(connect)) m.calLinks = true; // outlook, icloud, any link
    } else if (count > 0) { // the day has events: they open in the month's place
        if (TextBtn(ui, t, "cal.events", Rect(right.right - 110, right.top, 110, 24), std::to_wstring(count) + (count == 1 ? L" event" : L" events"), true)) m.calAgenda = true;
    } else {
        c.Text(feast ? std::wstring(feast->name) : when, Rect(right.left, list.bottom - 28, Width(right), 20), Weight::Semi, 13, t.accentHi, narrow ? Align::Left : Align::Right); // a holiday names itself
        if (ui.RClick(right)) m.calAgenda = true; // the day's view, with its calendars and +, even when empty
    }

    if (ui.RClick(s)) m.CloseCal(); // right click closes, like the other sheets
    End(p, frame);
}
