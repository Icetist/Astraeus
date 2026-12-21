#pragma once
#include <windows.h>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct IDataObject;

namespace sys {

enum class ShelfKind : uint8_t { Text, Link, Image, File, Color, Code, kCount }; // the filter bar's order, after all

struct ShelfFile { // one file of a card: a path and never a copy, or an image the shelf keeps itself
    std::wstring path; // the original; an owned image's encrypted copy in the shelf's own folder
    std::wstring name; // what it's called on the card
    uint64_t hash = 0; // owned images: their bytes, so the same picture twice is one card
    bool dir = false, owned = false;
    enum Where : uint8_t { kUnsure, kHere, kMissing, kAway }; // not looked yet, there, gone from a drive that's there, its drive or share isn't
    Where where = kUnsure; // as last looked, on a worker; never saved
    ULONGLONG looked = 0; // when that was asked for
    bool Gone() const { return !owned && (where == kMissing || where == kAway); }
};

struct ShelfItem {
    uint64_t id = 0; // stable while it's on the shelf: previews and ui ids follow it
    ShelfKind kind = ShelfKind::Text;
    std::vector<ShelfFile> files; // files and images; more than one is a stack
    std::wstring text; // text, a link, a colour or code; a long one's start only
    std::wstring textBlob; // a long text whole, encrypted beside the kept images; empty: text is all of it
    uint64_t textBytes = 0, textHash = 0; // the whole of a long one, as utf-16
    bool textCut = false; // even longer than the shelf takes: its first part
    std::wstring note; // the user's own words, short
    bool pinned = false;
    int count = 1; // how often it was added: re-adding moves it up instead of doubling
    int64_t at = 0; // last added, unix seconds
    uint32_t rgb = 0; // a colour's value
    bool HasFiles() const { return !files.empty(); }
    bool Stack() const { return files.size() > 1; }
    bool Long() const { return !textBlob.empty(); }
    bool Kept() const { return pinned || !note.empty(); } // never aged out or cleared
    std::wstring Name() const; // file name, the first line, or the stack's size
};

namespace shelfkind { // offline reading of what was copied: nothing is ever fetched
bool ParseColor(const std::wstring& s, uint32_t& rgb); // #rgb, #rrggbb(aa), rgb(), rgba(), hsl(), hsla()
std::wstring ColorText(uint32_t rgb, int how); // 0 hex, 1 rgb(), 2 hsl()
bool IsLink(const std::wstring& s); // one http(s) or www address and nothing else
struct Link {
    std::wstring site, title, type; // example.com, "How to bake bread", "Article"
};
Link ReadLink(const std::wstring& url); // from the address alone
std::wstring CleanLink(const std::wstring& url); // tracking parameters taken off
bool LooksLikeCode(const std::wstring& s);
ShelfKind Classify(const std::wstring& text, uint32_t& rgb);
bool IsImageName(const std::wstring& name); // by extension
enum Role : uint8_t { kPlain, kKeyword, kString, kComment, kNumber, kPunct };
struct Span {
    uint32_t at, len;
    Role role;
};
std::vector<Span> Highlight(const std::wstring& code); // a light tokenizer, good enough for a preview
}

struct DropChoice { // a drag out of the shelf: windows' own copy where it lands, or one of the shelf's own, picked with space on the way
    enum Mode { kWindows, kFast, kMove, kZip, kConvert, kModes };
    int mode = kWindows;
    bool canMove = false; // its files are the user's own, not pictures the shelf keeps
    std::vector<int> formats; // what its files can become; empty: no converting
    int format = 0; // into formats
    bool landed = false; // let go in one of the shelf's own modes
    POINT at{}; // where, on screen
    uint32_t back = 0x202020, text = 0xFFFFFF, accent = 0x4C8BF5; // the hint's colours, 0xrrggbb
};

class Shelf { // the shelf's history, newest first; costs nothing while nobody drops or copies
public:
    static constexpr size_t kStackMax = 2000; // files or images in one card: one drop is one card
    static constexpr size_t kThumbSlots = 60; // files of a card that get a preview, the rest their type's icon; a key's slot has 7 bits, the last is OpenText's
    static constexpr size_t kOpenText = 64 * 1024; // characters of a long text an open card shows
    static constexpr int kHistMin = 100, kHistMax = 1000, kHistDef = 250, kHistStep = 50; // cards kept
    static constexpr int kExpireNever = 4; // auto-delete steps: 1h, 6h, 24h, 7d, never
    static constexpr size_t kNoteMax = 120;
    static constexpr UINT kThumbPx = 128, kBigPx = 1024; // card previews, and the one open full size
    static constexpr size_t kLooksMax = 50; // files being looked for at once, so many on drives here and so many on the network
    struct Opts {
        bool capture = false; // everything copied lands here too
        int limit = kHistDef;
        int expire = kExpireNever;
        bool clearStart = false; // unkept cards go at launch
    };
    struct Pixels {
        UINT w = 0, h = 0;
        std::vector<uint32_t> px; // premultiplied bgra
        bool icon = false; // a type's icon rather than the thing itself: drawn on frosted glass
    };
    enum CopyHow { kCopy, kPlain, kPath, kHex, kRgb, kHsl, kClean };

    Shelf();
    ~Shelf();
    Shelf(const Shelf&) = delete;
    Shelf& operator=(const Shelf&) = delete;

    void Start(HWND notify, UINT msg); // loads a kept shelf; msg is posted when a preview or a stored image is ready
    void Configure(const Opts& o); // starts or stops listening to the clipboard, trims to the limit
    static bool Accepts(IDataObject* data); // files, text, links or images
    bool Add(IDataObject* data); // true when something landed
    void OnWork(); // ui thread: previews and stored images the worker finished
    void Age(); // the auto-delete pass; cheap, also run on a timer
    void OnClip(); // the clipboard changed: read it a moment later

    const std::vector<ShelfItem>& Items() const { return items; }
    const ShelfItem* Find(uint64_t id) const;
    uint64_t Version() const { return version; } // bumps on every change: views re-filter only then
    void Remove(uint64_t id, bool undo = true); // undo: it can come back for a few seconds
    void Pin(uint64_t id, bool on);
    void SetNote(uint64_t id, const std::wstring& note);
    bool CanMerge(uint64_t from, uint64_t into) const;
    bool Merge(uint64_t from, uint64_t into); // one card dropped on another: one stack
    void Split(uint64_t id, const std::vector<size_t>& picks); // picks empty: every file its own card
    void DropFiles(uint64_t id, const std::vector<size_t>& picks, bool undo = true); // out of a stack, gone from the shelf
    size_t ClearWhere(const std::function<bool(const ShelfItem&)>& match); // unkept matches go; returns how many
    size_t Undoable() const; // cards or files the last removal took that can still come back
    uint64_t UndoStep() const { return gone.empty() ? 0 : gone.back().step; } // which removal that was, newer is higher
    bool Undo(); // the last removal back where it was; true when files went back into a stack: its previews moved
    void AskUndo(); // from a key: the page does it on its next frame
    bool TakeUndoAsk();
    void HoldUndoKey(bool on); // ctrl+z is the shelf's while this holds and something can come back
    void Purge(); // what was removed is gone for good, now
    std::wstring TakeNews(); // a word about what just came in, or didn't; once
    bool Keep() const { return keep; }
    void SetKeep(bool on); // off deletes what's on disk

    std::vector<std::wstring> Paths(uint64_t id, const std::vector<size_t>& picks); // its files as real files: a kept image becomes one in temp
    bool AddFiles(const std::vector<std::wstring>& paths); // what a zip or a convert made, as new cards
    void Relocate(const std::wstring& from, const std::wstring& to); // moved: cards follow their files, folders and all
    bool DragOut(uint64_t id, const std::vector<size_t>& picks, HWND owner, DropChoice* choice = nullptr); // modal shell drag, true if dropped somewhere; choice: space picks the shelf's own
    bool Copy(uint64_t id, CopyHow how, const std::vector<size_t>& picks); // onto the clipboard, never read back into the shelf
    int SaveImages(uint64_t id, const std::vector<size_t>& picks); // into downloads, returns how many
    void ShowInFolder(uint64_t id, size_t pick);
    bool OpenLink(uint64_t id); // http and https only
    bool CanPlain(const ShelfItem& it) const; // paste as plain text means something different here
    const std::wstring* OpenText(uint64_t id); // up to kOpenText of a text for an open card; null while the worker reads a long one
    static bool Own(const std::wstring& path); // a file in the shelf's own folders: beside it is no place to leave anything
    static std::wstring Downloads(); // the user's downloads folder, empty if unknown

    static bool Stale(const ShelfFile& f); // nobody has looked for it lately
    void Look(uint64_t id, size_t slot); // is it still there: asked of a worker when that's stale, the answer is in the file

    static uint64_t ThumbKey(uint64_t id, size_t slot, bool big) { return id << 8 | (uint64_t)(slot & 0x7F) << 1 | (big ? 1 : 0); }
    void WantThumb(uint64_t key); // queued once; the worker posts when it's ready
    bool TakeThumb(uint64_t key, Pixels& out); // a finished one, handed over: the page keeps its bitmap, not the pixels
    void ForgetThumb(uint64_t key); // its bitmap went: it may be asked for again
    void ForgetThumbs();

    struct Haul; // what one drop or copy brought, before it becomes cards; both only in shelf_impl.h
    struct Work;

private:
    bool Land(Haul& h); // cards from a haul; images go to the worker first
    void Push(ShelfItem item); // to the front; a repeat moves up with its count instead of doubling
    void Trim(); // over the limit: the oldest unkept go
    struct Gone { // removed, but not for good yet
        ShelfItem item;
        size_t at = 0; // where it stood
        std::vector<size_t> slots; // only files out of a stack: their places in it
        uint64_t step = 0; // removed together, back together
        ULONGLONG until = 0;
    };
    ShelfItem Take(size_t at); // off the list, its previews with it; what it owns on disk stays
    void Erase(size_t at); // one card for good, and whatever the shelf held for it
    void Toss(ShelfItem item, size_t at, std::vector<size_t> slots); // off the list into gone
    void Discard(const ShelfItem& it); // what the shelf held on disk for a card it no longer has
    bool Used(const std::wstring& path) const; // another card has that file too
    void ArmUndo(); // a timer for the earliest of them, none when there's nothing
    void Expire();
    void PushFiles(std::vector<ShelfFile> files, int64_t at); // cards of kStackMax, first first
    bool Whole(const ShelfItem& it, std::wstring& out) const; // a text, all of it; false when its file can't be read
    void Changed(); // version, a save soon, the next age check
    void ScheduleAge();
    void LookAll(ShelfItem& it); // just landed: is each a folder, is it there
    void Found(); // what the workers saw, into the cards
    bool Gather(const ShelfItem& it, const std::vector<size_t>& picks, std::vector<std::wstring>& paths); // its files as real ones, without waiting for a share that's away; true: some can't be vouched for
    bool CopyPicture(const ShelfFile& f); // the file at once, its pixels only when an app asks
    void Previews(); // starts a worker for each lane with work; they're gone once their queue is empty
    void Save(bool dropOld = false); // a snapshot, written encrypted and atomic by a worker; dropOld: the plain file of before goes once that's done
    void Load();
    void ReadClip(); // the clipboard, unless it's private or our own
    bool OwnClip(); // what's on the clipboard is what the shelf just put there
    void MarkOwn(); // remember the clipboard as ours after a copy
    void Window(); // the message-only window: clipboard notices and the timers
    static LRESULT CALLBACK ClipProc(HWND, UINT, WPARAM, LPARAM);
    ShelfItem* Get(uint64_t id);
    std::wstring Materialize(const ShelfFile& f); // an owned image as a real file in temp, for drags and pastes

    std::vector<ShelfItem> items;
    std::vector<Gone> gone; // oldest removal first
    uint64_t undoStep = 0;
    bool undoKey = false, undoAsk = false;
    std::wstring news;
    bool keep = false, started = false, listening = false, saveDue = false;
    Opts opts;
    uint64_t nextId = 1, version = 1;
    DWORD ownSeq = 0; // the clipboard's sequence number right after our own copy
    int clipTries = 0;
    HWND notify = nullptr, clipWnd = nullptr;
    HANDLE turn = nullptr; // held while the store is this process's: after a restart the new one waits for the last save of the old
    UINT msg = 0;
    std::shared_ptr<Work> work; // shared with the worker so a late finish never touches a freed shelf
};

void ShelfWipe(); // reset: the kept shelf and its images, gone from disk

}
