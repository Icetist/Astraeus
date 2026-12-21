#pragma once
#include <windows.h>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// The user's own calendars, from their private calendar links (google's "secret address in ical format", outlook's and
// icloud's published links). The links are kept encrypted for this windows user in %LOCALAPPDATA%\Astraeus\accounts,
// shared by astraeus island and halobar: connect in either, both show it. Same file in both apps.
namespace sys::cal {

struct Event {
    int64_t start = 0, end = 0; // unix seconds; an all-day event spans local midnight to midnight
    bool allDay = false;
    std::wstring title, where;
    std::wstring link; // a meeting to join: teams, zoom, meet and the like, found in the event; empty for anything else
};

constexpr int kJoinLead = 10 * 60; // seconds: a call can be joined from this long before it starts, until it ends
int64_t EndOf(const Event& e); // one with no length still counts for a few minutes
uint64_t Epoch(); // goes up as events are fetched, added or taken off: what was read before may be out of date
std::wstring TimeText(int64_t unix); // "3:30 PM" or "15:30", as this pc tells time

struct Next { // what's on now, or coming within a day
    bool any = false, on = false, open = false; // on: it has started; open: from kJoinLead before until its end
    Event ev;
    int64_t turns = 0; // when any of this, or its countdown, next changes
    bool CanJoin() const { return open && !ev.link.empty(); }
};
std::wstring Countdown(const Next& n, int64_t now); // "In 12 min", "In 2 h 5 min", "Now"

struct Link {
    std::wstring url, name; // name: which service it came from, for the list of connected calendars
};

bool AddMine(const Event& e); // your own, kept on this pc: a game added from the scores; shows beside the linked calendars' events
bool HasMine(int64_t start, const std::wstring& title); // matched by start and title, the same way add skips a repeat
bool RemoveMine(int64_t start, const std::wstring& title);

class Calendars {
public:
    Calendars();
    ~Calendars();
    Calendars(const Calendars&) = delete;
    Calendars& operator=(const Calendars&) = delete;

    void Sync(HWND notify, UINT msg, int maxAge); // fetches on a worker if the last fetch is older than maxAge seconds (0: now); msg is posted when events change
    bool Linked() const; // at least one calendar is connected
    bool Busy() const;
    std::vector<Link> Links() const;
    std::vector<Event> Day(int y, int m, int d) const; // that local day's events, all-day first, then by start
    bool HasEvents(int y, int m, int d) const;
    std::vector<Event> Upcoming(int64_t from, int64_t to) const; // timed events starting in [from, to), soonest first
    Next NextUp(int64_t now) const; // the one on now, until another is about to start; none on: the soonest
    bool Call(int64_t now, Event& out) const; // the call to join right now; false: none
    bool Add(const std::wstring& url, HWND notify, UINT msg); // a link the user copied: saved, encrypted, and fetched
    void Remove(size_t i, HWND notify, UINT msg);
    static bool LooksLikeCalendar(const std::wstring& text, std::wstring* url = nullptr); // a calendar link, cleaned up
    static const wchar_t* GoogleSettings() { return L"https://calendar.google.com/calendar/r/settings"; } // where the secret address lives
    static std::wstring NewEventUrl(int y, int m, int d); // google's own new-event page for that day: saving there puts it in the user's account
    static constexpr int kEvery = 5 * 60, kOnOpen = 60; // background re-check, and the most a just-opened calendar may be behind

private:
    struct Impl;
    std::shared_ptr<Impl> impl; // shared with the worker, so a late finish never touches a freed object
};

} // namespace sys::cal
