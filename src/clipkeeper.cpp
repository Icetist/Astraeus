#include "clipkeeper.h"

#include "mem.h"

#include <objbase.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <iterator>
#include <mutex>
#include <utility>
#include <vector>

using sys::clip::HidesItself;
using sys::clip::Options;
using sys::clip::Recorder;
using sys::clip::State;
using sys::clip::Trouble;

namespace {

constexpr ULONGLONG kSettleMs = 3000; // a game's window is left alone this long: it's busy loading, and often not the last one
constexpr ULONGLONG kRetryMs[] = {1000, 2000, 5000, 15000, 30000}; // after a fault, longer each time; the last one for good
constexpr ULONGLONG kAskMs = 1000; // a minimised game is asked after this often, and a window that couldn't be followed: that costs nothing
constexpr ULONGLONG kGoodMs = 60000; // running for this long: the next fault counts as the first again
constexpr ULONGLONG kLookMs = 900; // looked after once a second, however often a page that draws asks
constexpr ULONGLONG kLastMs = 60000; // an ended game's last stretch is kept this long
constexpr ULONGLONG kNoPictureMs = 3000; // exclusive fullscreen and no picture for this long
constexpr int kTellAfter = 3; // tries in vain before it's said: most faults are over by then
constexpr double kYoungSecs = 5; // started again less than this ago: the moment was before that
constexpr double kLeastSecs = 1; // less than this isn't worth keeping
constexpr std::chrono::milliseconds kGoodbyeMs{4000}; // at most, as astraeus closes
constexpr int kShrinkTo[] = {1440, 1080, 720}; // the sizes a strained game steps down through, the tallest first; never below the last

constexpr wchar_t kExclusive[] = L"Exclusive fullscreen can't be recorded: pick Borderless in the game";

bool OwnsScreen() { // some game has its screen to itself
    QUERY_USER_NOTIFICATION_STATE state{};
    return SUCCEEDED(SHQueryUserNotificationState(&state)) && state == QUNS_RUNNING_D3D_FULL_SCREEN;
}

}

struct ClipKeeper::Answer {
    uint32_t turn = 0;
    bool follow = false, ok = false; // to a window being followed; else to a start
    HWND window = nullptr;
    Options with;
    std::unique_ptr<Recorder> rec; // null: it couldn't be
    Trouble trouble = Trouble::None;
    std::wstring why;
};

struct ClipKeeper::Hand { // shared: a thread stuck in a driver outlives the keeper
    std::mutex mu;
    std::condition_variable due, gone;
    std::deque<std::function<void()>> jobs; // in turn, so a recorder is never reached for after its goodbye
    std::vector<Answer> answers;
    bool quit = false, over = false;
    std::atomic<uint32_t> turn{0}; // the keeper's: a start nobody wants any more is skipped

    void Push(std::function<void()> job) {
        {
            std::lock_guard<std::mutex> lock(mu);
            jobs.push_back(std::move(job));
        }
        due.notify_one();
    }
    void Reply(Answer&& a) {
        std::lock_guard<std::mutex> lock(mu);
        answers.push_back(std::move(a));
    }
    void Work() {
        const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock<std::mutex> lock(mu);
                due.wait(lock, [this] { return quit || !jobs.empty(); });
                if (jobs.empty()) break;
                job = std::move(jobs.front());
                jobs.pop_front();
            }
            job();
        }
        std::vector<Answer> late;
        {
            std::lock_guard<std::mutex> lock(mu);
            late.swap(answers);
        }
        late.clear(); // a recorder that came too late goes here too
        if (SUCCEEDED(com)) CoUninitialize();
        std::lock_guard<std::mutex> lock(mu);
        over = true;
        gone.notify_all();
    }
};

ClipKeeper::~ClipKeeper() {
    Drop(now), Drop(last);
    if (!hand) return;
    hand->turn = ++turn;
    bool over = false;
    {
        std::unique_lock<std::mutex> lock(hand->mu);
        hand->quit = true;
        hand->due.notify_one();
        over = hand->gone.wait_for(lock, kGoodbyeMs, [this] { return hand->over; });
    }
    if (over) thread.join();
    else thread.detach();
}

ClipKeeper::Hand& ClipKeeper::Worker() {
    if (!hand) {
        hand = std::make_shared<Hand>();
        hand->turn = turn;
        thread = std::thread([h = hand] { h->Work(); });
    }
    return *hand;
}

void ClipKeeper::Ask(std::unique_ptr<Recorder>& r, bool finish) {
    if (!r) return;
    if (finish) return Worker().Push([p = r.get()] { p->Finish(); }); // it stays ours: what it kept can be saved meanwhile
    Worker().Push([p = std::shared_ptr<Recorder>(std::move(r))]() mutable { p.reset(); });
}

void ClipKeeper::Retire(bool over) { // the recorder lets go of everything but what it kept: the best moment is often the last one, and the key comes after it
    ++turn;
    if (hand) hand->turn = turn;
    starting = following = exclusive = false;
    followed = nullptr;
    if (!now) return;
    const bool again = last && !lastOver && lastId == id; // it had already been started again
    if (now->Seconds() < (again ? kYoungSecs : kLeastSecs)) { // nothing to show for it: what was before stays
        Drop(now);
        if (again && over) lastOver = true, lastAt = GetTickCount64();
        return;
    }
    Drop(last);
    last = std::move(now);
    Ask(last, true);
    lastAt = GetTickCount64(), lastId = id, lastName = name;
    lastOver = over, lastTaken = false;
}

void ClipKeeper::Expire(ULONGLONG t) {
    if (!last) return;
    const bool mine = now && !lastOver && lastId == id;
    if (mine ? now->Seconds() >= (std::min)((double)opts.keepSecs, now->Room()) : t - lastAt > kLastMs) Drop(last); // one that died is kept till the next has as much
}

void ClipKeeper::ForgetLast() { Drop(last); }

void ClipKeeper::Ended() {
    const ULONGLONG t = GetTickCount64();
    Take(t);
    if (!id.empty()) {
        Retire(true);
        if (last && !lastOver) lastOver = true, lastAt = t; // it died and the game ended before another was up
        id.clear();
        why.clear(), trouble = Trouble::None;
    }
    Expire(t);
}

void ClipKeeper::Off() {
    Take(GetTickCount64());
    if (!id.empty()) {
        Drop(now);
        Retire(true);
        id.clear();
        why.clear(), trouble = Trouble::None;
    }
    Expire(GetTickCount64());
}

void ClipKeeper::Sync(const Game& g, const Options& o) {
    const ULONGLONG t = GetTickCount64();
    if (id != g.id) { // another game took over: its own picture and sound from here
        if (!id.empty()) Retire(true);
        id = g.id, window = nullptr, held = false;
        trouble = Trouble::None, why.clear();
        fails = 0, nextAt = 0;
    }
    if (name != g.name) name = g.name;
    Take(t);
    if (window != g.window) {
        const bool settled = !window && g.secs * 1000ull >= kSettleMs; // switched on in the middle of a game: nothing to wait for
        window = g.window;
        settledAt = settled ? 0 : t + kSettleMs;
        if (!now) trouble = Trouble::None, why.clear(), nextAt = 0; // what went for the old one may not for this
    }
    if (!(opts == o)) {
        opts = o;
        if (now) Worker().Push([r = now.get(), c = Capped(o)] { r->Change(c); }); // it goes on with it, and nothing it kept is lost
        else trouble = Trouble::None, why.clear(), nextAt = 0;
    }
    if (now && t - lookedAt >= kLookMs) {
        lookedAt = t;
        Watch(t);
        Expire(t);
    }
    if (now) return Follow(t);
    Expire(t);
    if (trouble == Trouble::Lasting && why == sys::clip::kHidden && t >= nextAt) { // it may show itself again
        nextAt = t + kAskMs;
        if (!HidesItself(window)) trouble = Trouble::None, why.clear();
    }
    if (starting || unseen || trouble == Trouble::Lasting || t < nextAt || t < settledAt) return;
    if (!IsWindow(window) || IsIconic(window)) { // minimised, or a starter gone before the game's own window is in front: nothing is wrong, and nothing is tried for it
        trouble = Trouble::Passing, why = sys::clip::kWaiting, nextAt = t + kAskMs;
        return;
    }
    Begin();
}

void ClipKeeper::Begin() {
    if (mem::Now() >= mem::Small && last && !last->OnDisk()) Drop(last); // two recordings' memory is too much for a small pc
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    starting = true;
    Hand& h = Worker(); // it outlives its jobs
    h.Push([&h, mine = turn, w = window, pid, o = Capped(opts), to = notify, m = msg] {
        if (h.turn != mine) return;
        Answer a;
        a.turn = mine, a.window = w, a.with = o;
        a.rec = Recorder::Start(w, pid, o, a.why, &a.trouble);
        h.Reply(std::move(a));
        PostMessageW(to, m, kClipAnswered, 0);
    });
}

void ClipKeeper::Take(ULONGLONG t) { // what the thread is done with
    if (!hand) return;
    std::vector<Answer> got;
    {
        std::lock_guard<std::mutex> lock(hand->mu);
        got.swap(hand->answers);
    }
    for (Answer& a : got) {
        if (a.turn != turn) { // for a game or a recorder that's gone
            Drop(a.rec);
            continue;
        }
        if (a.follow) {
            following = false;
            if (a.ok) followed = a.window;
            else followAt = t + kAskMs;
            continue;
        }
        starting = false;
        if (!a.rec) {
            trouble = a.trouble, why = std::move(a.why);
            if (trouble == Trouble::Lasting) Tell();
            else if (why == sys::clip::kWaiting) nextAt = t + kAskMs;
            else Later(t);
            continue;
        }
        now = std::move(a.rec);
        followed = a.window;
        trouble = Trouble::None, why.clear();
        goodAt = lookedAt = picturesAt = t, pictures = 0;
        if (const Options c = Capped(opts); !(a.with == c)) Worker().Push([r = now.get(), c] { r->Change(c); }); // changed while it started
        if (held) now->Pause(true);
        for (int bit : {sys::clip::kLocked, sys::clip::kAsleep, sys::clip::kDark})
            if (unseen & bit) now->Suspend(bit, true);
    }
}

void ClipKeeper::Watch(ULONGLONG t) {
    const State how = now->Health();
    const bool hides = HidesItself(window);
    if (hides || how == State::Lost) {
        Retire(false);
        why = hides ? sys::clip::kHidden : L"Recording stopped by itself and is being started again";
        trouble = hides ? Trouble::Lasting : Trouble::Passing;
        if (hides) return Tell();
        return Later(t);
    }
    if (t - goodAt > kGoodMs) fails = 0;
    if (!opts.steady && now->Strained()) Shrink();
    if (!now->Alive() && IsWindow(window)) followed = nullptr; // windows let go of it, but it's there: taken up again
    const uint32_t count = now->Counts().arrived;
    if (count != pictures) exclusive = false;
    if (count != pictures || held || unseen || GetForegroundWindow() != window) {
        pictures = count, picturesAt = t;
    } else if (!exclusive && t - picturesAt >= kNoPictureMs && OwnsScreen()) {
        exclusive = true;
        Tell();
    }
}

void ClipKeeper::Follow(ULONGLONG t) { // the starter gave way to the game's own window. one that can't be recorded yet is tried again
    if (following || followed == window || t < followAt) return;
    following = true;
    Hand& h = Worker();
    h.Push([&h, mine = turn, r = now.get(), w = window] {
        Answer a;
        a.turn = mine, a.follow = true, a.window = w;
        a.ok = r->Follow(w);
        h.Reply(std::move(a));
    });
}

Options ClipKeeper::Capped(const Options& o) const {
    const auto it = smaller.find(id);
    if (o.steady || it == smaller.end()) return o;
    Options c = o;
    c.height = o.height > 0 ? (std::min)(o.height, it->second) : it->second;
    return c;
}

void ClipKeeper::Shrink() { // the size as it is now stays till the game starts again: a new size now would be a hitch of its own
    const int tall = now->Encoder().height;
    for (int h : kShrinkTo)
        if (h < tall) {
            const auto it = smaller.find(id);
            smaller[id] = it == smaller.end() ? h : (std::min)(it->second, h);
            return;
        }
}

void ClipKeeper::Later(ULONGLONG t) {
    nextAt = t + kRetryMs[(std::min)((size_t)fails, std::size(kRetryMs) - 1)];
    if (++fails == kTellAfter) Tell();
}

void ClipKeeper::Tell() {
    if (!told.insert(id).second) return;
    auto* text = new std::wstring(Why());
    if (!PostMessageW(notify, msg, kClipTrouble, reinterpret_cast<LPARAM>(text))) delete text;
}

bool ClipKeeper::FromLast() const { return last && (!now || (!now->Paused() && lastId == id && now->Seconds() < kYoungSecs)); }

Recorder* ClipKeeper::TakeEarlier() {
    if (!last || lastOver || lastTaken || lastId != id) return nullptr;
    lastTaken = true;
    return last.get();
}

void ClipKeeper::Pause(bool on) {
    held = on;
    if (now) now->Pause(on);
}

void ClipKeeper::Suspend(int bit, bool on) {
    unseen = on ? unseen | bit : unseen & ~bit;
    if (now) now->Suspend(bit, on);
}

void ClipKeeper::LowMemory() {
    if (!now) return;
    now->LowMemory(); // what it keeps goes to the disk from here
    Drop(last); // and the one before it has had its time
}

ClipKeeper::Mood ClipKeeper::Now() const {
    if (id.empty()) return kIdle;
    if (exclusive) return kTrouble;
    if (now) return now->Paused() ? kPaused : now->Health() == State::Ok ? kRecording : kSoon;
    if (trouble == Trouble::None || why == sys::clip::kWaiting) return kSoon;
    return trouble == Trouble::Passing ? kRetrying : kTrouble;
}

std::wstring ClipKeeper::Why() const { return exclusive ? std::wstring(kExclusive) : why; }

bool ClipKeeper::Blind(int secs) const { return exclusive && GetTickCount64() - picturesAt >= (ULONGLONG)secs * 1000; }

std::wstring ClipKeeper::WhyNothing() const {
    if (id.empty()) return L"No game is being recorded";
    if (std::wstring known = Why(); !known.empty()) return known;
    if (now && now->Paused()) return L"Recording is paused";
    return now ? L"Nothing recorded yet" : L"Recording hasn't started yet";
}
