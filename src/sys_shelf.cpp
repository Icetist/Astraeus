// The shelf's history: cards newest first, repeats moved up with a count, stacks, pins and notes, the limit and the auto-delete,
// and one worker that makes previews and keeps images. Nothing here runs unless something is dropped, copied or looked at.
#include "shelf_impl.h"

#include <objbase.h>
#include <shlwapi.h>

#include <algorithm>
#include <chrono>
#include <thread>
#include <unordered_map>

#include "sys.h"

namespace sys {

namespace {

constexpr size_t kNameMax = 80;
constexpr int64_t kExpireSecs[Shelf::kExpireNever] = {3600, 6 * 3600, 24 * 3600, 7 * 24 * 3600}; // 1h, 6h, 24h, 7d
constexpr int64_t kAgeSlackMs = 500; // the timer lands just after the oldest is due
constexpr ULONGLONG kUndoMs = 10000; // a removed card can come back this long
constexpr int kUndoKeyId = 1;
constexpr ULONGLONG kLookHereMs = 30000, kLookGoneMs = 5000; // a card in view is looked for again after this long; one that's missing sooner, its drive may be back
constexpr ULONGLONG kAwayMs = 5000; // a share that didn't answer isn't asked again for the next of its files

bool AllImages(const std::vector<ShelfFile>& files) {
    return !files.empty() && std::all_of(files.begin(), files.end(), [](const ShelfFile& f) { return !f.dir && (f.owned || shelfkind::IsImageName(f.path)); });
}

bool SameFile(const ShelfFile& a, const ShelfFile& b) {
    if (a.owned || b.owned) return a.owned && b.owned && a.hash == b.hash;
    return _wcsicmp(a.path.c_str(), b.path.c_str()) == 0;
}

bool Same(const ShelfItem& a, const ShelfItem& b) {
    if (a.HasFiles() != b.HasFiles()) return false;
    if (!a.HasFiles()) return a.textBytes == b.textBytes && a.textHash == b.textHash && a.text == b.text;
    if (a.files.size() != b.files.size()) return false;
    for (size_t i = 0; i < a.files.size(); ++i)
        if (!SameFile(a.files[i], b.files[i])) return false;
    return true;
}

ShelfKind FileKind(const std::vector<ShelfFile>& files) { return AllImages(files) ? ShelfKind::Image : ShelfKind::File; }

void ForgetId(Shelf::Work& w, uint64_t id) { // previews of a card that changed or went
    for (auto it = w.ready.begin(); it != w.ready.end();) it = (it->first >> 8) == id ? w.ready.erase(it) : std::next(it);
    for (auto it = w.asked.begin(); it != w.asked.end();) it = (*it >> 8) == id ? w.asked.erase(it) : std::next(it);
}

void DeleteHeld(const std::wstring& path) { // and its drop's folder with the last one
    DeleteFileW(path.c_str());
    RemoveDirectoryW(path.substr(0, path.find_last_of(L'\\')).c_str());
}

uint64_t TextKey(uint64_t id) { return Shelf::ThumbKey(id, 0x7F, true); } // the one slot no file's preview uses

std::wstring Long(const std::wstring& path) { // past the old limit, where windows would say it isn't there
    if (path.size() < MAX_PATH || path.compare(0, 4, L"\\\\?\\") == 0) return path;
    return path.compare(0, 2, L"\\\\") == 0 ? L"\\\\?\\UNC\\" + path.substr(2) : L"\\\\?\\" + path;
}

std::wstring Root(const std::wstring& path) { // its drive or its share; empty when it has neither
    if (path.size() >= 2 && path[1] == L':') return path.substr(0, 2) + L"\\";
    if (path.compare(0, 2, L"\\\\") != 0 || path.compare(0, 4, L"\\\\?\\") == 0) return L"";
    size_t server = path.find(L'\\', 2);
    return server == std::wstring::npos ? L"" : path.substr(0, path.find(L'\\', server + 1)) + L"\\";
}

bool There(const std::wstring& root) { return GetFileAttributesW(root.c_str()) != INVALID_FILE_ATTRIBUTES || GetLastError() == ERROR_ACCESS_DENIED; }

using Shares = std::unordered_map<std::wstring, ULONGLONG>; // those that didn't answer, and when

ShelfFile::Where Spot(const std::wstring& path, bool remote, Shares& away, int& dir) { // worker: where a file is now
    std::wstring root = Root(path);
    if (remote && !root.empty()) { // the share first: a dead one is waited for once, not for each of its files
        auto was = away.find(root);
        if (was != away.end() && GetTickCount64() - was->second < kAwayMs) return ShelfFile::kAway;
        if (!There(root)) {
            away[root] = GetTickCount64();
            return ShelfFile::kAway;
        }
    }
    const std::wstring whole = Long(path);
    DWORD a = GetFileAttributesW(whole.c_str());
    if (a != INVALID_FILE_ATTRIBUTES) {
        dir = (a & FILE_ATTRIBUTE_DIRECTORY) ? 1 : 0;
        return ShelfFile::kHere;
    }
    DWORD why = GetLastError();
    if (!root.empty() && !There(root)) return ShelfFile::kAway;
    if (why == ERROR_FILE_NOT_FOUND || why == ERROR_PATH_NOT_FOUND) return ShelfFile::kMissing;
    return remote && why != ERROR_ACCESS_DENIED ? ShelfFile::kAway : ShelfFile::kHere; // not ours to see, or in use: nothing says it's gone
}

void Keep(Shelf::Work& w, Shelf::Work::Store& store) { // worker: images encrypted and written, or a long text
    Shelf::Work::Stored s;
    s.ticket = store.ticket;
    for (auto& img : store.imgs) {
        ShelfFile f;
        if (shelfio::StoreImage(img, f)) s.files.push_back(std::move(f));
    }
    if (store.tell && s.files.size() < store.imgs.size()) s.news = s.files.empty() ? L"That picture couldn't be kept" : L"Not every picture could be kept";
    if (!store.text.empty()) {
        if (!shelfio::StoreText(store.text, store.item)) store.item.text = std::move(store.text); // no room on disk: whole in memory, never cut short
        else SecureZeroMemory(store.text.data(), store.text.size() * sizeof(wchar_t));
        s.cards.push_back(std::move(store.item));
    }
    std::lock_guard<std::mutex> g(w.lock);
    w.stored.push_back(std::move(s));
    if (w.notify) PostMessageW(w.notify, w.msg, 0, 0);
}

void Spots(Shelf::Work& w, const std::vector<Shelf::Work::Look>& looks, bool remote, Shares& away) {
    std::vector<Shelf::Work::Seen> seen;
    for (const auto& l : looks) {
        Shelf::Work::Seen s;
        static_cast<Shelf::Work::Look&>(s) = l;
        s.remote = remote;
        s.where = Spot(l.path, remote, away, s.dir);
        seen.push_back(std::move(s));
    }
    std::lock_guard<std::mutex> g(w.lock);
    w.seen.insert(w.seen.end(), std::make_move_iterator(seen.begin()), std::make_move_iterator(seen.end()));
    if (w.notify) PostMessageW(w.notify, w.msg, 0, 0);
}

void Make(Shelf::Work& w, const Shelf::Work::Job& job) { // worker: one preview, or a long text's start
    Shelf::Work::Done d;
    d.key = job.key;
    if (job.text) {
        std::wstring whole;
        if (shelfio::LoadText(job.path, whole)) d.text = whole.substr(0, Shelf::kOpenText); // unreadable: the start the card has stays
    } else {
        shelfio::Preview(job.path, job.owned, job.px, d.pix); // a failed one still comes back: the card keeps its glyph, nothing asks again
    }
    std::lock_guard<std::mutex> g(w.lock);
    w.done.push_back(std::move(d));
    if (w.notify) PostMessageW(w.notify, w.msg, 0, 0);
}

bool Step(Shelf::Work& w, bool remote, Shares& away) { // one thing off the lane; false when there's none left and the thread goes
    Shelf::Work::Lane& lane = remote ? w.remote : w.local;
    Shelf::Work::Store store;
    Shelf::Work::Job job;
    std::vector<Shelf::Work::Look> looks;
    bool isStore = false;
    {
        std::lock_guard<std::mutex> g(w.lock);
        if (!remote && !w.stores.empty()) {
            store = std::move(w.stores.front());
            w.stores.pop_front();
            isStore = true;
        } else if (!lane.looks.empty()) {
            auto end = lane.looks.begin() + (ptrdiff_t)(remote ? 1 : (std::min)(lane.looks.size(), Shelf::kLooksMax)); // one by one over the network: each is shown as it's known
            looks.assign(std::make_move_iterator(lane.looks.begin()), std::make_move_iterator(end));
            lane.looks.erase(lane.looks.begin(), end);
        } else if (!lane.todo.empty()) {
            job = std::move(lane.todo.front());
            lane.todo.pop_front();
        } else {
            lane.running = false; // nothing left: the thread is gone, no idle worker
            return false;
        }
    }
    if (isStore) Keep(w, store);
    else if (!looks.empty()) Spots(w, looks, remote, away);
    else Make(w, job);
    return true;
}

void Run(std::shared_ptr<Shelf::Work> w, bool remote) { // a lane's worker
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE); // thumbnail providers want an sta
    SetThreadErrorMode(SEM_FAILCRITICALERRORS, nullptr); // an empty card reader is no reason for a message box
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL); // never in the panel's way
    Shares away;
    while (Step(*w, remote, away)) {}
    if (SUCCEEDED(hr)) CoUninitialize();
}

}

namespace shelfio {
std::vector<ShelfFile> Files(const std::vector<std::wstring>& paths) {
    std::vector<ShelfFile> out;
    for (const auto& p : paths) {
        ShelfFile f;
        f.path = p;
        f.name = PathFindFileNameW(p.c_str());
        out.push_back(std::move(f));
    }
    return out;
}

bool Remote(const std::wstring& path) {
    if (path.compare(0, 2, L"\\\\") == 0) return path.compare(0, 4, L"\\\\?\\") != 0 || path.compare(4, 4, L"UNC\\") == 0;
    if (path.size() < 2 || path[1] != L':') return false;
    const wchar_t drive[] = {path[0], L':', 0};
    wchar_t to[MAX_PATH * 2];
    if (!QueryDosDeviceW(drive, to, (DWORD)(sizeof(to) / sizeof(to[0])))) return false; // no such letter: asking it answers at once
    const std::wstring at = to; // the letter's own name in windows: no drive is touched to read it
    auto starts = [&at](const std::wstring& s) { return at.compare(0, s.size(), s) == 0; };
    return starts(L"\\Device\\Mup") || starts(L"\\Device\\LanmanRedirector") || starts(L"\\??\\UNC\\") || at.find(L';') != std::wstring::npos; // a redirector puts ;Z: in it
}
}

std::wstring ShelfItem::Name() const {
    if (files.size() == 1) return files[0].name;
    if (Stack()) return std::to_wstring(files.size()) + (kind == ShelfKind::Image ? L" images" : L" files");
    size_t a = text.find_first_not_of(L" \t\r\n");
    if (a == std::wstring::npos) return L"";
    size_t b = text.find_first_of(L"\r\n", a);
    return text.substr(a, (std::min)(b == std::wstring::npos ? text.size() - a : b - a, kNameMax));
}

Shelf::Shelf() : work(std::make_shared<Work>()) {}

Shelf::~Shelf() {
    if (listening) RemoveClipboardFormatListener(clipWnd);
    shelfio::Settle();
    if (started) OnWork(); // a picture or a long text the worker just wrote: onto its card, or the next launch sweeps it
    if (saveDue && shelfio::Kept()) Save(); // the last burst; not after a reset took the switch away
    Purge();
    if (!keep) // files that came as data aren't encrypted: nothing of them waits for the next launch
        for (const auto& it : items)
            for (const auto& f : it.files)
                if (!f.owned && shelfio::Held(f.path)) DeleteHeld(f.path);
    if (clipWnd) DestroyWindow(clipWnd);
    work->quit = true;
    std::unique_lock<std::mutex> g(work->lock);
    work->notify = nullptr;
    for (auto* lane : {&work->local, &work->remote}) { // a running worker finishes its current job and leaves
        lane->todo.clear();
        lane->looks.clear();
    }
    if (!work->wrote.wait_for(g, std::chrono::milliseconds(shelfio::kExitWaitMs), [this] { return !work->writing; }))
        OutputDebugStringW(L"[shelf] the last save didn't finish in time, the one before stands\n");
    if (turn) ReleaseMutex(turn), CloseHandle(turn);
}

void Shelf::Start(HWND hwnd, UINT message) {
    notify = hwnd;
    msg = message;
    {
        std::lock_guard<std::mutex> g(work->lock);
        work->notify = hwnd;
        work->msg = message;
    }
    turn = CreateMutexW(nullptr, FALSE, L"Local\\AstraeusShelfStore");
    if (DWORD got = turn ? WaitForSingleObject(turn, shelfio::kTurnWaitMs) : WAIT_FAILED; turn && got != WAIT_OBJECT_0 && got != WAIT_ABANDONED) CloseHandle(turn), turn = nullptr;
    keep = shelfio::Kept(); // off unless asked for: nothing about what you stash stays after you quit
    shelfio::Sweep(!keep);
    if (keep) Load();
    Window();
    started = true;
    Configure(opts);
    ScheduleAge();
}

void Shelf::Configure(const Opts& o) {
    opts = o;
    opts.limit = (std::clamp)(opts.limit, kHistMin, kHistMax);
    opts.expire = (std::clamp)(opts.expire, 0, kExpireNever);
    if (!started) return; // the model reads its settings before the window exists
    bool want = opts.capture && clipWnd;
    if (want != listening) {
        listening = want && AddClipboardFormatListener(clipWnd); // event driven: windows tells us, nothing polls
        if (!want) RemoveClipboardFormatListener(clipWnd);
    }
    size_t before = items.size();
    Trim();
    Age();
    if (items.size() != before) Changed();
    ScheduleAge();
}

const ShelfItem* Shelf::Find(uint64_t id) const {
    for (const auto& it : items)
        if (it.id == id) return &it;
    return nullptr;
}

ShelfItem* Shelf::Get(uint64_t id) { return const_cast<ShelfItem*>(Find(id)); }

bool Shelf::Land(Haul& h) {
    int64_t now = shelfio::Now();
    if (!h.files.empty()) {
        PushFiles(shelfio::Files(h.files), now);
    } else if (!h.images.empty()) { // kept encrypted by the worker first; the card lands when they're written
        std::shared_ptr<Work> w = work;
        {
            std::lock_guard<std::mutex> g(w->lock);
            Work::Store s;
            s.ticket = w->tickets++;
            s.imgs = std::move(h.images);
            s.tell = h.tell;
            w->stores.push_back(std::move(s));
        }
        Previews();
        return true;
    } else {
        size_t a = h.text.find_first_not_of(L" \t\r\n"), b = h.text.find_last_not_of(L" \t\r\n");
        if (a == std::wstring::npos) return false;
        ShelfItem it;
        it.kind = shelfkind::Classify(h.text, it.rgb);
        bool bare = it.kind == ShelfKind::Link || it.kind == ShelfKind::Color; // an address or a colour without the blanks around it
        it.textCut = h.cut && !bare;
        if (!bare && h.text.size() > shelfio::kTextHead) { // a long one: written whole by the worker, then its card lands
            std::shared_ptr<Work> w = work;
            {
                std::lock_guard<std::mutex> g(w->lock);
                Work::Store s;
                s.ticket = w->tickets++;
                s.text = std::move(h.text);
                s.item = std::move(it);
                w->stores.push_back(std::move(s));
            }
            Previews();
            return true;
        }
        it.text = bare ? h.text.substr(a, b - a + 1) : std::move(h.text);
        it.at = now;
        Push(std::move(it));
    }
    Trim();
    Changed();
    return true;
}

void Shelf::PushFiles(std::vector<ShelfFile> files, int64_t at) {
    for (size_t c = (files.size() + kStackMax - 1) / kStackMax; c-- > 0;) { // backwards: the first dropped ends up first
        ShelfItem it;
        it.files.assign(files.begin() + (ptrdiff_t)(c * kStackMax), files.begin() + (ptrdiff_t)(std::min)(files.size(), (c + 1) * kStackMax));
        it.kind = FileKind(it.files);
        it.at = at;
        Push(std::move(it));
    }
}

bool Shelf::AddFiles(const std::vector<std::wstring>& paths) {
    if (paths.empty()) return false;
    Haul h;
    h.files = paths;
    return Land(h);
}

void Shelf::Relocate(const std::wstring& from, const std::wstring& to) {
    bool moved = false;
    for (auto& it : items)
        for (auto& f : it.files) {
            if (f.owned || f.path.size() < from.size() || _wcsnicmp(f.path.c_str(), from.c_str(), from.size()) != 0) continue;
            if (f.path.size() == from.size()) {
                f.path = to;
                f.name = PathFindFileNameW(to.c_str()); // a clash may have renamed it on the way
            } else if (f.path[from.size()] == L'\\') {
                f.path = to + f.path.substr(from.size()); // inside a folder that moved
            } else {
                continue;
            }
            f.where = ShelfFile::kUnsure;
            f.looked = 0;
            moved = true;
        }
    if (moved) Changed();
}

void Shelf::Push(ShelfItem item) {
    auto same = std::find_if(items.begin(), items.end(), [&](const ShelfItem& o) { return Same(o, item); });
    if (same != items.end()) { // again: it moves to the front with its count, keeping its pin, note and previews
        ShelfItem kept = std::move(*same);
        items.erase(same);
        kept.count = (std::min)(kept.count + item.count, 9999);
        kept.at = item.at;
        auto spare = [](std::wstring& have, std::wstring& came) { // the copy that just came in isn't needed, unless the first one is lost
            if (came == have) return;
            if (GetFileAttributesW(have.c_str()) == INVALID_FILE_ATTRIBUTES) have.swap(came);
            DeleteFileW(came.c_str());
        };
        for (size_t i = 0; i < item.files.size() && i < kept.files.size(); ++i)
            if (item.files[i].owned) spare(kept.files[i].path, item.files[i].path);
        if (item.Long()) spare(kept.textBlob, item.textBlob);
        item = std::move(kept);
    } else {
        item.id = nextId++;
    }
    items.insert(items.begin(), std::move(item));
    LookAll(items.front());
}

void Shelf::Trim() {
    for (size_t i = items.size(); items.size() > (size_t)opts.limit && i-- > 0;) // the oldest unkept go; pinned and noted stay whatever the count
        if (!items[i].Kept()) Erase(i);
}

ShelfItem Shelf::Take(size_t at) {
    ShelfItem it = std::move(items[at]);
    uint64_t id = it.id;
    items.erase(items.begin() + (ptrdiff_t)at);
    ForgetId(*work, id);
    std::lock_guard<std::mutex> g(work->lock);
    for (auto* lane : {&work->local, &work->remote}) { // a preview not made yet isn't needed any more
        auto& todo = lane->todo;
        todo.erase(std::remove_if(todo.begin(), todo.end(), [id](const Work::Job& j) { return (j.key >> 8) == id; }), todo.end());
    }
    return it;
}

void Shelf::Erase(size_t at) { Discard(Take(at)); }

bool Shelf::Used(const std::wstring& path) const {
    auto has = [&](const ShelfItem& it) {
        return std::any_of(it.files.begin(), it.files.end(), [&](const ShelfFile& f) { return _wcsicmp(f.path.c_str(), path.c_str()) == 0; });
    };
    return std::any_of(items.begin(), items.end(), has) || std::any_of(gone.begin(), gone.end(), [&](const Gone& g) { return has(g.item); });
}

void Shelf::Discard(const ShelfItem& it) {
    for (const auto& f : it.files) {
        if (f.owned) DeleteFileW(f.path.c_str()); // an image the shelf kept for this card alone
        else if (shelfio::Held(f.path) && !Used(f.path)) DeleteHeld(f.path);
    }
    if (it.Long()) DeleteFileW(it.textBlob.c_str());
}

void Shelf::Toss(ShelfItem item, size_t at, std::vector<size_t> slots) {
    if (!clipWnd) return Discard(item); // no timer to end it: gone at once
    Gone g;
    g.item = std::move(item);
    g.at = at;
    g.slots = std::move(slots);
    g.step = undoStep;
    g.until = GetTickCount64() + kUndoMs;
    gone.push_back(std::move(g));
}

void Shelf::ArmUndo() {
    if (!clipWnd) return;
    if (gone.empty()) {
        KillTimer(clipWnd, shelfio::kUndoTimer);
        HoldUndoKey(false);
        return;
    }
    ULONGLONG now = GetTickCount64(), due = gone.front().until; // the oldest is due first
    SetTimer(clipWnd, shelfio::kUndoTimer, (UINT)(std::max)(due > now ? due - now : 0, (ULONGLONG)USER_TIMER_MINIMUM), nullptr);
}

void Shelf::Expire() {
    ULONGLONG now = GetTickCount64();
    std::vector<ShelfItem> due;
    while (!gone.empty() && gone.front().until <= now) {
        due.push_back(std::move(gone.front().item));
        gone.erase(gone.begin());
    }
    for (const auto& it : due) Discard(it);
    ArmUndo();
    if (!due.empty() && notify) PostMessageW(notify, msg, 0, 0); // the undo button goes
}

void Shelf::Purge() {
    std::vector<Gone> old;
    old.swap(gone);
    for (const auto& g : old) Discard(g.item);
    undoAsk = false;
    ArmUndo();
}

size_t Shelf::Undoable() const {
    size_t n = 0;
    for (size_t i = gone.size(); i-- > 0 && gone[i].step == gone.back().step;) n += gone[i].slots.empty() ? 1 : gone[i].slots.size();
    return n;
}

bool Shelf::Undo() {
    if (gone.empty()) return false;
    bool moved = false;
    for (uint64_t step = gone.back().step; !gone.empty() && gone.back().step == step;) { // backwards through the removal: every place is right again
        Gone g = std::move(gone.back());
        gone.pop_back();
        ShelfItem* stack = g.slots.empty() ? nullptr : Get(g.item.id);
        if (stack && stack->files.size() + g.slots.size() <= kStackMax) {
            for (size_t i = 0; i < g.slots.size(); ++i)
                stack->files.insert(stack->files.begin() + (ptrdiff_t)(std::min)(g.slots[i], stack->files.size()), std::move(g.item.files[i]));
            stack->kind = FileKind(stack->files);
            ForgetId(*work, g.item.id);
            moved = true;
            continue;
        }
        if (stack) g.item.id = nextId++; // the stack filled up meanwhile: a card of its own
        items.insert(items.begin() + (ptrdiff_t)(std::min)(g.at, items.size()), std::move(g.item));
    }
    ArmUndo();
    Changed();
    return moved;
}

void Shelf::AskUndo() {
    if (gone.empty()) return;
    undoAsk = true;
    if (notify) PostMessageW(notify, msg, 0, 0);
}

bool Shelf::TakeUndoAsk() {
    bool ask = undoAsk && !gone.empty();
    undoAsk = false;
    return ask;
}

void Shelf::HoldUndoKey(bool on) { // the panel never has the keyboard on a click: without this the key goes to the app in front
    on = on && clipWnd && !gone.empty();
    if (on == undoKey) return;
    if (on) undoKey = RegisterHotKey(clipWnd, kUndoKeyId, MOD_CONTROL | MOD_NOREPEAT, 'Z') != 0;
    else UnregisterHotKey(clipWnd, kUndoKeyId), undoKey = false;
}

std::wstring Shelf::TakeNews() {
    std::wstring s;
    s.swap(news);
    return s;
}

void Shelf::Changed() {
    ++version;
    if (keep) {
        saveDue = true;
        if (!clipWnd || !SetTimer(clipWnd, shelfio::kSaveTimer, shelfio::kSaveDelayMs, nullptr)) Save();
    }
    ScheduleAge();
}

void Shelf::ScheduleAge() {
    if (!clipWnd) return;
    KillTimer(clipWnd, shelfio::kAgeTimer);
    if (opts.expire >= kExpireNever) return; // never: no timer at all
    int64_t oldest = INT64_MAX;
    for (const auto& it : items)
        if (!it.Kept()) oldest = (std::min)(oldest, it.at);
    if (oldest == INT64_MAX) return;
    int64_t ms = (oldest + kExpireSecs[opts.expire] - shelfio::Now()) * 1000 + kAgeSlackMs;
    SetTimer(clipWnd, shelfio::kAgeTimer, (UINT)(std::clamp)(ms, (int64_t)USER_TIMER_MINIMUM, (int64_t)USER_TIMER_MAXIMUM), nullptr);
}

void Shelf::Age() {
    if (opts.expire >= kExpireNever) return;
    int64_t cutoff = shelfio::Now() - kExpireSecs[opts.expire];
    bool any = false;
    for (size_t i = items.size(); i-- > 0;)
        if (!items[i].Kept() && items[i].at < cutoff) {
            Erase(i);
            any = true;
        }
    if (!any) return;
    Changed();
    if (notify) PostMessageW(notify, msg, 0, 0);
}

void Shelf::Remove(uint64_t id, bool undo) {
    for (size_t i = 0; i < items.size(); ++i)
        if (items[i].id == id) {
            if (undo) {
                ++undoStep;
                Toss(Take(i), i, {});
                ArmUndo();
            } else {
                Erase(i);
            }
            Changed();
            return;
        }
}

void Shelf::Pin(uint64_t id, bool on) {
    if (ShelfItem* it = Get(id); it && it->pinned != on) {
        it->pinned = on;
        Changed();
    }
}

void Shelf::SetNote(uint64_t id, const std::wstring& note) {
    ShelfItem* it = Get(id);
    if (!it) return;
    std::wstring n;
    for (wchar_t c : note)
        if (n.size() < kNoteMax) n += c == L'\r' || c == L'\n' || c == L'\t' ? L' ' : c; // one line
    size_t a = n.find_first_not_of(L' '), b = n.find_last_not_of(L' ');
    n = a == std::wstring::npos ? L"" : n.substr(a, b - a + 1);
    if (n == it->note) return;
    it->note = n;
    Changed();
}

bool Shelf::CanMerge(uint64_t from, uint64_t into) const {
    const ShelfItem *a = Find(from), *b = Find(into);
    return a && b && from != into && a->HasFiles() && b->HasFiles() && a->files.size() + b->files.size() <= kStackMax;
}

bool Shelf::Merge(uint64_t from, uint64_t into) {
    if (!CanMerge(from, into)) return false;
    ShelfItem* b = Get(into);
    const ShelfItem* a = Find(from);
    b->files.insert(b->files.end(), a->files.begin(), a->files.end());
    b->kind = FileKind(b->files);
    b->pinned = b->pinned || a->pinned;
    if (b->note.empty()) b->note = a->note;
    auto at = std::find_if(items.begin(), items.end(), [from](const ShelfItem& o) { return o.id == from; });
    items.erase(at); // not Erase: its files live on in the stack
    ForgetId(*work, into); // its previews are of the smaller stack
    Changed();
    return true;
}

void Shelf::Split(uint64_t id, const std::vector<size_t>& picks) {
    auto at = std::find_if(items.begin(), items.end(), [id](const ShelfItem& o) { return o.id == id; });
    if (at == items.end() || !at->Stack()) return;
    std::vector<bool> out(at->files.size(), picks.empty());
    for (size_t p : picks)
        if (p < out.size()) out[p] = true;
    std::vector<ShelfItem> loose;
    std::vector<ShelfFile> rest;
    for (size_t i = 0; i < at->files.size(); ++i) {
        if (!out[i]) {
            rest.push_back(at->files[i]);
            continue;
        }
        ShelfItem one;
        one.files = {at->files[i]};
        one.kind = FileKind(one.files);
        one.at = at->at;
        one.id = nextId++;
        loose.push_back(std::move(one));
    }
    size_t pos = (size_t)(at - items.begin());
    if (rest.empty()) {
        items.erase(at);
    } else {
        at->files = std::move(rest);
        at->kind = FileKind(at->files);
        ++pos;
    }
    items.insert(items.begin() + (ptrdiff_t)pos, loose.begin(), loose.end()); // right after the stack: they stay where they were
    ForgetId(*work, id);
    Changed();
}

void Shelf::DropFiles(uint64_t id, const std::vector<size_t>& picks, bool undo) {
    ShelfItem* it = Get(id);
    if (!it || picks.empty()) return;
    std::vector<bool> out(it->files.size(), false);
    for (size_t p : picks)
        if (p < out.size()) out[p] = true;
    std::vector<ShelfFile> rest, off;
    std::vector<size_t> slots;
    for (size_t i = 0; i < it->files.size(); ++i) {
        (out[i] ? off : rest).push_back(it->files[i]);
        if (out[i]) slots.push_back(i);
    }
    if (off.empty()) return;
    if (rest.empty()) {
        Remove(id, undo);
        return;
    }
    it->files = std::move(rest);
    it->kind = FileKind(it->files);
    ForgetId(*work, id);
    ShelfItem part = *it; // its pin and note too, should the stack itself be gone by then
    part.files = std::move(off);
    part.kind = FileKind(part.files);
    if (undo) {
        ++undoStep;
        Toss(std::move(part), (size_t)(it - items.data()), std::move(slots));
        ArmUndo();
    } else {
        Discard(part);
    }
    Changed();
}

size_t Shelf::ClearWhere(const std::function<bool(const ShelfItem&)>& match) {
    size_t n = 0;
    ++undoStep;
    for (size_t i = items.size(); i-- > 0;)
        if (!items[i].Kept() && match(items[i])) {
            Toss(Take(i), i, {});
            ++n;
        }
    if (n) ArmUndo(), Changed();
    return n;
}

void Shelf::WantThumb(uint64_t key) {
    if (work->asked.count(key) || work->ready.count(key)) return;
    const ShelfItem* it = Find(key >> 8);
    size_t slot = (size_t)(key >> 1 & 0x7F);
    if (!it || slot >= it->files.size()) return;
    const ShelfFile& f = it->files[slot];
    if (!f.owned && f.where != ShelfFile::kHere) return; // looked for first: there's no picture of what isn't there
    work->asked.insert(key);
    Work::Lane& lane = !f.owned && shelfio::Remote(f.path) ? work->remote : work->local;
    {
        std::lock_guard<std::mutex> g(work->lock);
        lane.todo.push_front({key, f.path, f.owned, (key & 1) ? kBigPx : kThumbPx, false}); // newest wanted first: what's on screen now
    }
    Previews();
}

const std::wstring* Shelf::OpenText(uint64_t id) {
    const ShelfItem* it = Find(id);
    if (!it) return nullptr;
    if (!it->Long()) return &it->text;
    if (work->openId == id) return &work->openText;
    uint64_t key = TextKey(id);
    if (work->asked.insert(key).second) {
        {
            std::lock_guard<std::mutex> g(work->lock);
            work->local.todo.push_front({key, it->textBlob, true, 0, true});
        }
        Previews();
    }
    return nullptr;
}

bool Shelf::TakeThumb(uint64_t key, Pixels& out) {
    auto it = work->ready.find(key);
    if (it == work->ready.end()) return false;
    out = std::move(it->second);
    work->ready.erase(it);
    return true;
}

void Shelf::ForgetThumb(uint64_t key) {
    work->asked.erase(key);
    work->ready.erase(key);
}

void Shelf::ForgetThumbs() {
    work->asked.clear();
    work->ready.clear();
    work->openId = 0;
    std::wstring().swap(work->openText);
    std::lock_guard<std::mutex> g(work->lock);
    work->local.todo.clear();
    work->remote.todo.clear();
}

void Shelf::Previews() {
    std::shared_ptr<Work> w = work;
    for (bool remote : {false, true}) {
        Work::Lane& lane = remote ? w->remote : w->local;
        std::lock_guard<std::mutex> g(w->lock);
        bool idle = lane.todo.empty() && lane.looks.empty() && (remote || w->stores.empty());
        if (idle || lane.running) continue;
        lane.running = true;
        try {
            std::thread(Run, w, remote).detach();
        } catch (...) {
            lane.running = false;
            lane.looks.clear();
            lane.looking.clear(); // asked again later
            OutputDebugStringW(L"[shelf] worker thread failed\n");
        }
    }
}

bool Shelf::Stale(const ShelfFile& f) {
    return !f.owned && (!f.looked || GetTickCount64() - f.looked >= (f.where == ShelfFile::kHere ? kLookHereMs : kLookGoneMs));
}

void Shelf::Look(uint64_t id, size_t slot) {
    ShelfItem* it = Get(id);
    if (!it || slot >= it->files.size() || !Stale(it->files[slot])) return;
    ShelfFile& f = it->files[slot];
    Work::Lane& lane = shelfio::Remote(f.path) ? work->remote : work->local;
    if (lane.looking.size() >= kLooksMax || !lane.looking.insert(f.path).second) return; // the next frame asks again
    f.looked = GetTickCount64();
    {
        std::lock_guard<std::mutex> g(work->lock);
        lane.looks.push_back({id, slot, f.path});
    }
    Previews();
}

void Shelf::LookAll(ShelfItem& it) {
    bool any = false;
    for (size_t i = 0; i < it.files.size(); ++i) {
        ShelfFile& f = it.files[i];
        if (f.owned) continue;
        Work::Lane& lane = shelfio::Remote(f.path) ? work->remote : work->local;
        lane.looking.insert(f.path);
        f.looked = GetTickCount64();
        std::lock_guard<std::mutex> g(work->lock);
        lane.looks.push_back({it.id, i, f.path});
        any = true;
    }
    if (any) Previews();
}

void Shelf::Found() {
    std::vector<Work::Seen> seen;
    {
        std::lock_guard<std::mutex> g(work->lock);
        seen.swap(work->seen);
    }
    bool changed = false;
    ULONGLONG now = GetTickCount64();
    for (const auto& s : seen) {
        (s.remote ? work->remote : work->local).looking.erase(s.path);
        ShelfItem* it = Get(s.id);
        if (!it) continue; // gone meanwhile; one that was stacked or split off is looked for again
        ShelfFile* f = s.slot < it->files.size() && it->files[s.slot].path == s.path ? &it->files[s.slot] : nullptr;
        if (!f) { // the stack changed under it
            auto at = std::find_if(it->files.begin(), it->files.end(), [&](const ShelfFile& o) { return o.path == s.path; });
            if (at == it->files.end()) continue;
            f = &*at;
        }
        if (f->owned) continue;
        f->where = s.where;
        f->looked = now;
        if (s.dir < 0 || f->dir == (s.dir == 1)) continue; // of one that's away, what it was stays known
        f->dir = s.dir == 1;
        it->kind = FileKind(it->files);
        changed = true;
    }
    if (changed) Changed();
}

void Shelf::OnWork() {
    Found();
    std::vector<Work::Done> done;
    std::vector<Work::Stored> stored;
    {
        std::lock_guard<std::mutex> g(work->lock);
        done.swap(work->done);
        stored.swap(work->stored);
    }
    for (auto& d : done) {
        uint64_t id = d.key >> 8;
        if (!Find(id) || !work->asked.count(d.key)) continue; // the card may have gone meanwhile
        if (d.key != TextKey(id)) {
            work->ready[d.key] = std::move(d.pix);
            continue;
        }
        work->asked.erase(d.key);
        work->openId = id;
        work->openText = std::move(d.text);
    }
    if (stored.empty()) return;
    int64_t now = shelfio::Now();
    for (auto& s : stored) {
        if (!s.news.empty()) news = std::move(s.news);
        PushFiles(std::move(s.files), now);
        PushFiles(shelfio::Files(s.paths), now);
        for (auto& card : s.cards) {
            card.at = now;
            Push(std::move(card));
        }
    }
    Trim();
    Changed();
}

}
