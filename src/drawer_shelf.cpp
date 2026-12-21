// The island as a drop target: files and text dragged onto the top strip, the pill or the open panel land on the shelf page.
#include "drawer.h"

#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <shobjidl.h>

#include <thread>
#include <vector>

#include "glyphs.h"

namespace {
constexpr UINT kPasteDelayMs = 60; // the app in front settles with the keyboard before ctrl+v is sent
constexpr size_t kQueryMax = 80; // the shelf's search field

std::vector<std::wstring> Files(IDataObject* data) { // the paths a drag carries, if it carries files
    std::vector<std::wstring> out;
    FORMATETC fmt = {CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM med = {};
    if (!data || FAILED(data->GetData(&fmt, &med))) return out;
    if (HDROP drop = (HDROP)GlobalLock(med.hGlobal)) {
        UINT n = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
        for (UINT i = 0; i < n; ++i) {
            wchar_t path[MAX_PATH * 4] = {};
            if (DragQueryFileW(drop, i, path, (UINT)std::size(path))) out.push_back(path);
        }
        GlobalUnlock(med.hGlobal);
    }
    ReleaseStgMedium(&med);
    return out;
}

struct Second { // a convert of both loose files and the shelf's own runs as two jobs: what waits, and how the first went
    bool waits = false;
    sys::FileJob::Spec spec;
    uint32_t made = 0, failed = 0;
    std::wstring error;
} second; // one panel, one job at a time

bool IsFolder(const std::wstring& path) {
    DWORD a = path.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

void Recycle(std::vector<std::wstring> files) { // into the recycle bin, through windows' own copy engine: its progress, its prompts, undo from the bin
    std::thread([files = std::move(files)] {
        HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        std::wstring list;
        for (const auto& f : files) list += f + L'\0';
        list += L'\0'; // the list ends with two nulls
        SHFILEOPSTRUCTW op = {};
        op.wFunc = FO_DELETE;
        op.pFrom = list.c_str();
        op.fFlags = FOF_ALLOWUNDO | FOF_WANTNUKEWARNING; // the bin, never gone for good: too big for the bin, windows asks first
        SHFileOperationW(&op);
        if (SUCCEEDED(co)) CoUninitialize();
    }).detach();
}
}

struct Drawer::DropSink final : IDropTarget {
    explicit DropSink(Drawer* owner) : d(owner) {
        CoCreateInstance(CLSID_DragDropHelper, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&helper)); // the shell keeps drawing the drag image over us
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (!out) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IDropTarget) {
            *out = static_cast<IDropTarget*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&refs); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG n = InterlockedDecrement(&refs);
        if (n == 0) delete this;
        return (ULONG)n;
    }

    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* data, DWORD, POINTL pt, DWORD* effect) override {
        ok = d && !d->dragSelf && sys::Shelf::Accepts(data) && d->DropEnter();
        FORMATETC fmt = {CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        files = ok && data->QueryGetData(&fmt) == S_OK; // only files can go in the bin
        *effect = ok ? DROPEFFECT_COPY : DROPEFFECT_NONE; // copy: a file is only remembered by its path, the source keeps it
        POINT p = {pt.x, pt.y};
        if (helper && d) helper->DragEnter(d->hwnd, data, &p, *effect); // d is gone once the drawer is: ole may still call in
        return S_OK;
    }
    void Track(POINTL pt) { // over the shelf's recycle bin or not: it lights up
        if (!d || !ok) return;
        POINT p = {pt.x, pt.y};
        ScreenToClient(d->hwnd, &p);
        D2D1_POINT_2F org = d->BodyOrg((std::clamp)(d->spring.value, 0.0f, d->Depth() + d->overshoot));
        float x = p.x / d->scale - org.x, y = p.y / d->scale - org.y;
        const float* z = d->model.binZone;
        bool over = files && z[2] > z[0] && x >= z[0] && x < z[2] && y >= z[1] && y < z[3];
        if (over != d->model.binOver) d->model.binOver = over, d->Redraw();
    }
    HRESULT STDMETHODCALLTYPE DragOver(DWORD, POINTL pt, DWORD* effect) override {
        Track(pt);
        *effect = ok ? DROPEFFECT_COPY : DROPEFFECT_NONE; // copy even into the bin: the source never deletes anything on our word
        POINT p = {pt.x, pt.y};
        if (helper) helper->DragOver(&p, *effect);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DragLeave() override {
        if (helper) helper->DragLeave();
        if (ok && d) d->DropLeave();
        ok = false;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Drop(IDataObject* data, DWORD, POINTL pt, DWORD* effect) override {
        *effect = ok ? DROPEFFECT_COPY : DROPEFFECT_NONE;
        POINT p = {pt.x, pt.y};
        if (helper) helper->Drop(data, &p, *effect);
        if (ok && d) d->DropDone(data);
        ok = false;
        return S_OK;
    }

    Drawer* d; // cleared before the drawer goes, ole may still hold a reference
    LONG refs = 1;
    bool ok = false; // this drag carries something the shelf takes
    bool files = false; // and it's files
    ComPtr<IDropTargetHelper> helper;
};

void Drawer::StartShelf() {
    if (drop) return;
    drop = new DropSink(this);
    if (FAILED(RegisterDragDrop(hwnd, drop))) { // ole not up on this thread: the shelf still works, it just can't be dropped on
        drop->d = nullptr;
        drop->Release();
        drop = nullptr;
    }
}

void Drawer::StopShelf() {
    if (!drop) return;
    RevokeDragDrop(hwnd);
    drop->d = nullptr;
    drop->Release();
    drop = nullptr;
}

bool Drawer::DropEnter() {
    if (hidden || stage || !model.HasPage(kShelfPage)) return false; // a game has the screen, the fullscreen player is up, or the shelf page was taken off
    KillTimer(hwnd, kHoverTimer);
    KillTimer(hwnd, kCloseTimer);
    armed = false;
    if (!opened) { // closed: it drops open straight onto the shelf, no slide from another page
        if (page != kShelfPage) prevPage = page, page = kShelfPage, pageT = 1, pageAuto = true;
        pageSet = true; // a fixed opening page picked in settings mustn't take the drop's place
        Open();
    } else {
        AutoPage(kShelfPage);
    }
    model.shelfHot = opened; // lit only if the panel really came down
    Redraw();
    return opened;
}

void Drawer::DropLeave() {
    model.shelfHot = false;
    if (opened && !MouseIn()) SetTimer(hwnd, kCloseTimer, (UINT)cfg.closeMs, nullptr); // carried past it: it goes again
    Redraw();
}

void Drawer::DropDone(IDataObject* data) {
    model.shelfHot = false;
    if (model.binOver) { // let go over the bin: recycled, not kept
        model.binOver = false;
        std::vector<std::wstring> files = Files(data);
        if (!files.empty()) {
            size_t n = files.size();
            Recycle(std::move(files));
            ShelfToast(n == 1 ? L"Sent to the Recycle Bin" : (std::to_wstring(n) + L" items sent to the Recycle Bin").c_str());
        }
    } else {
        model.shelf.Add(data);
        if (std::wstring word = model.shelf.TakeNews(); !word.empty()) ShelfToast(word.c_str()); // why nothing landed, or not all of it
    }
    TrackLeave(); // the drag kept mouse messages from us: the panel learns where the mouse is now
    if (!MouseIn()) SetTimer(hwnd, kCloseTimer, (UINT)cfg.closeMs, nullptr);
    Redraw();
}

void Drawer::ShelfOut() {
    uint64_t id = model.shelfDrag;
    model.shelfDrag = 0;
    if (!id || !opened) return;
    if (GetCapture() == hwnd) ReleaseCapture(); // ole's drag loop takes the mouse from here
    dragSelf = true;
    sys::DropChoice choice;
    std::vector<size_t> picks = model.shelfPicks;
    const sys::ShelfItem* it = model.shelf.Find(id);
    bool offer = it && it->HasFiles() && !model.fileJob.Busy(); // one job at a time: while one runs, windows' drop only
    if (offer) {
        choice.canMove = std::any_of(it->files.begin(), it->files.end(), [](const sys::ShelfFile& f) { return !f.owned; });
        int media = sys::FileJob::kNoMedia;
        for (const auto& f : it->files) {
            int m = f.dir ? sys::FileJob::kNoMedia : f.owned ? sys::FileJob::kPicture : sys::FileJob::MediaOf(f.path);
            media = &f == &it->files[0] || m == media ? m : sys::FileJob::kNoMedia;
        }
        for (int f = 0; f < sys::FileJob::kFormats && media != sys::FileJob::kNoMedia; ++f)
            if (sys::FileJob::Fits(media, f) && sys::FileJob::CanMake(f) &&
                !std::all_of(it->files.begin(), it->files.end(), [&](const sys::ShelfFile& sf) { return !sf.owned && sys::FileJob::FormatOf(sf.path) == f; })) // already that: nothing to make
                choice.formats.push_back(f);
        Theme t = Shell();
        auto rgb = [](const Color& c) { return (uint32_t)(c.r * 255 + 0.5f) << 16 | (uint32_t)(c.g * 255 + 0.5f) << 8 | (uint32_t)(c.b * 255 + 0.5f); };
        choice.back = rgb(t.cardHi.Mix(t.bg, 0.3f)), choice.text = rgb(t.text), choice.accent = rgb(t.accent);
    }
    model.shelf.DragOut(id, picks, hwnd, offer ? &choice : nullptr); // returns once it's dropped or called off
    model.shelfPicks.clear();
    dragSelf = false;
    if (choice.landed) ShelfLand(id, picks, choice);
    if (!MouseIn()) SetTimer(hwnd, kCloseTimer, (UINT)cfg.closeMs, nullptr);
    Redraw();
}

void Drawer::ShelfPaste() {
    uint64_t id = model.shelfPaste;
    model.shelfPaste = 0;
    auto how = (sys::Shelf::CopyHow)model.shelfPasteHow;
    bool ok = id && model.shelf.Copy(id, how, model.shelfPicks);
    model.shelfPicks.clear();
    if (!ok) return;
    HWND front = GetForegroundWindow(); // the panel never activates on a click: the app in front still has the keyboard
    if (front == hwnd) front = typing ? typingFrom : keys ? keysFrom : nullptr; // the search or the shortcut took it: it goes back where it came from
    model.shelfField = Model::kShelfNone;
    Close(); // hands the keyboard back first, then the paste lands where the user was
    if (!front || !IsWindow(front) || front == hwnd) return; // nowhere sensible: it's on the clipboard
    pasteTo = front;
    SetTimer(hwnd, kPasteTimer, kPasteDelayMs, nullptr);
}

void Drawer::ShelfSend() {
    Model::ShelfSend s = std::move(model.shelfSend);
    model.shelfSend = {};
    if (!s.id || model.fileJob.Busy()) return;
    sys::FileJob::Spec spec;
    spec.kind = (sys::FileJob::Kind)s.kind;
    spec.format = s.format;
    spec.maxSide = s.maxSide;
    std::vector<std::wstring> loose, own; // the user's files, and what only the shelf has
    if (const sys::ShelfItem* it = model.shelf.Find(s.id)) {
        std::vector<bool> want(it->files.size(), s.picks.empty());
        for (size_t p : s.picks)
            if (p < want.size()) want[p] = true;
        for (size_t i = 0; i < want.size(); ++i)
            if (want[i])
                for (auto& path : model.shelf.Paths(s.id, {i})) {
                    (sys::Shelf::Own(path) ? own : loose).push_back(path);
                    spec.from.push_back(std::move(path));
                }
    }
    if (spec.from.empty()) {
        ShelfToast(L"Its files aren't there any more");
        Redraw();
        return;
    }
    auto ask = [&] { // windows' folder picker; empty: called off
        if (GetCapture() == hwnd) ReleaseCapture();
        KillTimer(hwnd, kCloseTimer);
        return sys::FileJob::PickFolder(hwnd);
    };
    second = {};
    if (IsFolder(s.to)) {
        spec.to = s.to;
    } else if (spec.kind != sys::FileJob::kConvert) { // no explorer window in front, or it closed since
        spec.to = ask();
        if (spec.to.empty()) return;
    } else if (!own.empty() && !loose.empty() && spec.format == sys::FileJob::kPdf) { // one pdf of them all: beside the first that's somewhere
        spec.to = loose[0].substr(0, loose[0].find_last_of(L'\\'));
    } else if (!own.empty()) { // beside the shelf's own copy is a folder that gets emptied: downloads instead. the rest go beside their originals
        std::wstring down = sys::Shelf::Downloads();
        if (!IsFolder(down)) down = ask();
        if (down.empty()) return;
        if (loose.empty()) {
            spec.to = down;
        } else {
            second.spec = spec;
            second.spec.to = down;
            second.spec.from = std::move(own);
            second.waits = true;
            spec.from = std::move(loose);
        }
    }
    if (!model.fileJob.Start(std::move(spec), hwnd, WM_APP_FILEJOB)) {
        second = {};
        ShelfToast(L"That couldn't start");
    }
    Redraw();
}

void Drawer::ShelfLand(uint64_t id, const std::vector<size_t>& picks, const sys::DropChoice& c) {
    std::wstring to = sys::FileJob::FolderAt(c.at, hwnd);
    if (to.empty()) {
        Peek(L"Nowhere to put it", L"Let go over a folder or the desktop", glyph::Close, kShelfPage);
        return;
    }
    static const int kKinds[sys::DropChoice::kModes] = {sys::FileJob::kCopy, sys::FileJob::kCopy, sys::FileJob::kMove, sys::FileJob::kZip, sys::FileJob::kConvert};
    model.shelfSend = {id, kKinds[c.mode], c.formats.empty() ? 0 : c.formats[(size_t)c.format], 0, to, picks}; // a convert lands where it was let go too
    ShelfSend();
}

void Drawer::FileJobNews() {
    sys::FileJob::State s = model.fileJob.Now();
    if (!s.done) {
        if (opened && page == kShelfPage) Redraw(); // the bar
        return;
    }
    for (const auto& [from, to] : s.moved) model.shelf.Relocate(from, to);
    if (!s.made.empty()) model.shelf.AddFiles(s.made); // zips and converted pictures land as new cards
    if (second.waits && !s.cancelled) { // the first half is done: the other one goes on, and the word comes once
        second.waits = false;
        second.made = (uint32_t)s.made.size(), second.failed = s.failed, second.error = s.error;
        uint32_t left = (uint32_t)second.spec.from.size();
        model.fileJob.Seen();
        if (model.fileJob.Start(std::move(second.spec), hwnd, WM_APP_FILEJOB)) {
            Redraw();
            return;
        }
        second.made = 0, second.failed = left; // what's in s is already counted
        second.error = L"that couldn't start";
    }
    uint32_t good = (s.files > s.failed ? s.files - s.failed : 0) + second.made, made = (uint32_t)s.made.size() + second.made;
    bool both = second.made && !s.to.empty();
    s.failed += second.failed;
    if (s.error.empty()) s.error = second.error;
    second = {};
    std::wstring where = s.to.empty() ? L"" : s.to.substr(s.to.find_last_of(L'\\') + 1);
    if (where.empty()) where = s.to;
    auto many = [](uint32_t n, const wchar_t* one, const wchar_t* more) { return n == 1 ? std::wstring(L"1 ") + one : std::to_wstring(n) + L" " + more; };
    std::wstring title, detail;
    int icon = glyph::Check;
    if (s.cancelled) {
        title = L"Stopped";
        detail = good ? many(good, L"file was done before it stopped", L"files were done before it stopped") : L"Nothing was changed";
        icon = glyph::Close;
    } else if (good == 0 && s.failed) {
        static const wchar_t* const kFailed[] = {L"Couldn't copy that", L"Couldn't move that", L"Couldn't zip that", L"Couldn't convert that"};
        title = kFailed[(std::clamp)((int)s.kind, 0, 3)];
        detail = s.error;
        icon = glyph::Close;
    } else {
        switch (s.kind) {
        case sys::FileJob::kCopy: title = L"Copied " + many(good, L"file", L"files"), detail = L"Into " + where; break;
        case sys::FileJob::kMove: title = L"Moved " + many(good, L"file", L"files"), detail = L"Into " + where + L", the shelf follows them"; break;
        case sys::FileJob::kZip:
            title = L"Zipped " + many(good, L"file", L"files");
            detail = s.made.empty() ? where : s.made[0].substr(s.made[0].find_last_of(L'\\') + 1) + L", on the shelf now";
            break;
        default:
            title = L"Made " + many(made, L"new file", L"new files");
            detail = both ? L"Beside the originals and into " + where + L", and on the shelf" : s.to.empty() ? L"Beside the originals, and on the shelf" : L"Into " + where + L", and on the shelf";
            break;
        }
        if (s.failed) detail = many(s.failed, L"didn't: ", L"didn't, the first: ") + s.error; // some went, some didn't: the reason matters more
        icon = s.kind == sys::FileJob::kConvert ? glyph::Image : glyph::Folder;
    }
    model.fileJob.Seen();
    bool say = s.failed || s.cancelled || (s.kind == sys::FileJob::kConvert && !s.to.empty()); // into a folder nobody picked: it's named
    if (opened && page == kShelfPage) ShelfToast((title + (say ? L"  ·  " + detail : L"")).c_str());
    else Peek(title, detail, icon, kShelfPage);
    Redraw();
}

void Drawer::ShelfKey(WPARAM wp) {
    wchar_t ch = (wchar_t)wp;
    bool note = model.shelfField == Model::kShelfNote;
    std::wstring& s = note ? model.shelfEdit : model.shelfQuery;
    size_t cap = note ? sys::Shelf::kNoteMax : kQueryMax;
    if (ch == 26) { // ctrl+z: a card taken off comes back
        model.shelf.AskUndo();
    } else if (ch == 22) { // ctrl+v, the first line
        for (wchar_t c : sys::ClipText()) {
            if (c == L'\r' || c == L'\n') break;
            if (c >= 32 && s.size() < cap) s += c;
        }
    } else if (ch == 8) {
        if (!s.empty()) s.pop_back();
    } else if (ch == 127) { // ctrl+backspace: the last word
        while (!s.empty() && s.back() == L' ') s.pop_back();
        while (!s.empty() && s.back() != L' ') s.pop_back();
    } else if (ch >= 32 && s.size() < cap) {
        s += ch;
    }
}
