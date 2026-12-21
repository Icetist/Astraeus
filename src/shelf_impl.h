#pragma once
// the shelf's insides, shared by its sys_shelf*.cpp files only
#include "shelf.h"

#include <ole2.h>
#include <wrl/client.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace sys {

struct Shelf::Work {
    struct Img { // an image that arrived as bytes, not as a file
        std::wstring name;
        std::string bytes;
        bool dib = false; // a raw clipboard bitmap: made into a png before it's kept
    };
    struct Job { // a preview to make
        uint64_t key = 0;
        std::wstring path;
        bool owned = false;
        UINT px = 0;
        bool text = false; // a long text's start instead
    };
    struct Look { // is a file still there
        uint64_t id = 0;
        size_t slot = 0;
        std::wstring path;
    };
    struct Seen : Look {
        ShelfFile::Where where = ShelfFile::kUnsure;
        int dir = -1; // a folder or not, as far as windows would say
        bool remote = false;
    };
    struct Lane { // what one worker goes through; a share that hangs holds up only its own
        std::deque<Look> looks; // before the previews: those need the answer
        std::deque<Job> todo; // newest wanted first: the cards on screen now
        bool running = false;
        std::unordered_set<std::wstring> looking; // the ui thread's alone, no lock: asked and not answered yet
    };
    struct Draft { // the shelf as it was when it was to be saved
        std::vector<ShelfItem> items;
        bool dropOld = false;
    };
    struct Piece { // a file that exists only as data in a drag: an attachment, something in an open zip
        LONG index = 0;
        std::wstring name; // made safe
        uint64_t size = 0;
        bool sized = false; // the source said how big
    };
    struct Store { // images to encrypt and keep, then one card or a few; or one long text
        uint64_t ticket = 0;
        std::vector<Img> imgs;
        std::wstring text;
        ShelfItem item; // the text's card, all but the text
        bool tell = false; // dropped, not caught: say so when it can't be kept
    };
    struct Stored {
        uint64_t ticket = 0;
        std::vector<ShelfFile> files; // the ones that were kept
        std::vector<ShelfItem> cards; // long texts
        std::vector<std::wstring> paths; // files that came as data
        std::wstring news;
    };
    struct Done {
        uint64_t key = 0;
        Pixels pix;
        std::wstring text;
    };
    std::mutex lock; // guards everything below
    Lane local, remote;
    std::deque<Store> stores; // local's, before anything else: the card is waiting for them
    std::vector<Done> done;
    std::vector<Seen> seen;
    std::vector<Stored> stored;
    std::unique_ptr<Draft> draft; // the next save; a newer one takes its place
    bool writing = false; // one save at a time, on a thread of its own: a slow preview never keeps it waiting
    std::condition_variable wrote; // none left
    HWND notify = nullptr;
    UINT msg = 0;
    std::atomic<bool> quit{false}; // the shelf is going: a long copy stops
    // the ui thread's alone, no lock: previews handed over but not yet taken, and the ones asked for
    std::unordered_map<uint64_t, Pixels> ready;
    std::unordered_set<uint64_t> asked;
    uint64_t openId = 0; // the long text last opened, and its start
    std::wstring openText;
    uint64_t tickets = 1;
};

struct Shelf::Haul {
    std::vector<std::wstring> files;
    std::vector<Work::Img> images;
    std::vector<Work::Piece> pieces; // still to be copied out of the drag
    std::wstring text;
    bool cut = false; // the text went on past kTextMax
    bool tell = false; // dropped here, not caught from the clipboard
    std::wstring news;
};

namespace shelfio {
constexpr UINT_PTR kClipTimer = 1, kSaveTimer = 2, kAgeTimer = 3, kUndoTimer = 4; // the shelf window's one-shot timers
constexpr UINT kSaveDelayMs = 800; // a burst of copies is one write
constexpr DWORD kExitWaitMs = 2000; // the last save gets this long when the app goes
constexpr DWORD kTurnWaitMs = 5000; // and a restarted app waits this long for it: reading sooner would miss that save, and sweep its files
constexpr size_t kImageMax = 48u << 20; // a bigger picture isn't kept: the shelf is no photo library
constexpr size_t kTextMax = 8u << 20; // characters, 16 mb of them: a longer text keeps its start, and its card says so
constexpr size_t kTextHead = 4 * 1024; // a longer text keeps only this much in memory, the whole of it in a file
std::wstring Dir(); // %LOCALAPPDATA%\Astraeus, empty if unknown
std::wstring ImageDir(); // where owned images live, encrypted
std::wstring FilesDir(); // where files that came only as data live: a folder a drop
bool Held(const std::wstring& path); // under FilesDir: it goes with its card
std::wstring TempDir(); // where an owned image becomes a real file for a drag or a paste
std::string Utf8(const std::wstring& s);
std::wstring Wide(const std::string& s);
bool Protect(const std::string& plain, std::string& blob); // dpapi, this windows user only
bool Unprotect(const std::string& blob, std::string& plain);
bool ReadAll(const std::wstring& path, std::string& out, size_t max);
bool WriteAtomic(const std::wstring& path, const std::string& bytes); // temp and replace: a torn write never replaces the last good one
int64_t Now(); // unix seconds
uint64_t Hash(const void* data, size_t n);
bool StoreImage(Shelf::Work::Img& img, ShelfFile& out); // worker: png if needed, encrypt, write
bool LoadImage(const std::wstring& path, std::string& bytes); // decrypted
HANDLE OpenShared(const std::wstring& path); // to read, in nobody's way: it can be moved or deleted meanwhile, and what's open stays readable
bool ReadImage(HANDLE file, std::string& bytes); // LoadImage, of one already open
bool StoreText(const std::wstring& text, ShelfItem& out); // worker: the whole encrypted in a file, its start into the card
bool LoadText(const std::wstring& path, std::wstring& text);
bool Preview(const std::wstring& path, bool owned, UINT px, Shelf::Pixels& out); // worker: shell thumbnail, or a decoded owned image
uint64_t PicSize(HANDLE file, bool owned); // pixels in a picture, from its header; 0: windows can't read it
HGLOBAL PicDib(HANDLE file, bool owned, UINT maxPx); // a 32 bit bottom-up dib for pasting into apps, no side longer than maxPx
HGLOBAL PicPng(HANDLE file, bool owned, UINT maxPx); // the same as a png, with its transparency; one that is a png already as it is
bool Promised(); // a picture the shelf copied is still what's on the clipboard, its pixels not made yet
void Settle(); // at exit: what was promised is handed over, so it outlives the app
bool Remote(const std::wstring& path); // on a share or a mapped drive: touching it may wait for the network. asks no disk itself
void Write(Shelf::Work& w); // worker: saves what's waiting until nothing is
std::wstring Serialize(const std::vector<ShelfItem>& items);
bool Parse(const std::wstring& body, std::vector<ShelfItem>& out); // false: not this format
void ParseOld(const std::wstring& body, std::vector<ShelfItem>& out); // the plain file of before
void Sweep(bool images); // at launch: last run's temp copies, and everything the shelf held when nothing was kept
bool Kept(); // the keep switch as saved, for a last save at exit after a reset
std::vector<ShelfFile> Files(const std::vector<std::wstring>& paths); // dropped paths as card files; a worker tells the folders later, no disk is asked here
Microsoft::WRL::ComPtr<IDropSource> Chooser(DropChoice& c); // the drag's source: reads space, tab and esc, and shows which on a hint by the mouse
}

}
