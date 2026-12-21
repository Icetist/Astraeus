// What leaves the shelf: drags (files as the originals, images as image files, text and links as text), copies,
// the colour and link variants, saving images to downloads, and showing a file in its folder.
#include "shelf_impl.h"

#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <algorithm>
#include <cwchar>
#include <cwctype>
#include <new>
#include <string_view>

#include "mem.h"

using Microsoft::WRL::ComPtr;

namespace sys {

namespace {

constexpr int kNameTries = 999; // name (2) .. name (999) before giving up on a free one
constexpr ULONGLONG kSureMs = 60000; // a file on the network seen this lately: asking the shell about it won't wait for a dead share
constexpr UINT kPastePx[] = {8192, 4096, 2560}; // by mem::Level: a longer side pastes this big, the file is always whole
constexpr uint64_t kExitPixels = 16000000; // at exit a bigger picture stays on the clipboard as its file only

ComPtr<IDataObject> FilesData(const std::vector<std::wstring>& paths) { // the shell's own object: file drop, id lists, drag image; any mix of folders
    ComPtr<IDataObject> obj;
    std::vector<PIDLIST_ABSOLUTE> ids;
    for (const auto& p : paths) {
        PIDLIST_ABSOLUTE id = nullptr;
        if (SUCCEEDED(SHParseDisplayName(p.c_str(), nullptr, &id, 0, nullptr)) && id) ids.push_back(id); // gone since it was dropped: left out
    }
    ComPtr<IShellItemArray> arr;
    if (!ids.empty() && SUCCEEDED(SHCreateShellItemArrayFromIDLists((UINT)ids.size(), (PCIDLIST_ABSOLUTE_ARRAY)ids.data(), &arr)))
        arr->BindToHandler(nullptr, BHID_DataObject, IID_PPV_ARGS(&obj));
    for (auto id : ids) ILFree(id);
    return obj;
}

bool Put(IDataObject* obj, CLIPFORMAT cf, const void* data, size_t bytes) { // one more format on an object
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    void* p = mem ? GlobalLock(mem) : nullptr;
    if (!p) {
        if (mem) GlobalFree(mem);
        return false;
    }
    memcpy(p, data, bytes);
    GlobalUnlock(mem);
    FORMATETC fe = {cf, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM sm = {TYMED_HGLOBAL};
    sm.hGlobal = mem;
    if (SUCCEEDED(obj->SetData(&fe, &sm, TRUE))) return true; // the object owns mem now
    GlobalFree(mem);
    return false;
}

ComPtr<IDataObject> DropData(const std::vector<std::wstring>& paths) { // the bare list of files: nothing on the disk is asked, so a dead share can't hold it up
    size_t chars = 1;
    for (const auto& p : paths) chars += p.size() + 1;
    std::vector<BYTE> list(sizeof(DROPFILES) + chars * sizeof(wchar_t)); // ends in two nulls
    auto* head = reinterpret_cast<DROPFILES*>(list.data());
    head->pFiles = sizeof(DROPFILES);
    head->fWide = TRUE;
    auto* at = reinterpret_cast<wchar_t*>(list.data() + sizeof(DROPFILES));
    for (const auto& p : paths) {
        wmemcpy(at, p.c_str(), p.size() + 1);
        at += p.size() + 1;
    }
    ComPtr<IDataObject> obj;
    if (paths.empty() || FAILED(SHCreateDataObject(nullptr, 0, nullptr, nullptr, IID_PPV_ARGS(&obj)))) return nullptr;
    return Put(obj.Get(), CF_HDROP, list.data(), list.size()) ? obj : nullptr;
}

ComPtr<IDataObject> TextData(const std::wstring& text) {
    ComPtr<IDataObject> obj;
    if (FAILED(SHCreateDataObject(nullptr, 0, nullptr, nullptr, IID_PPV_ARGS(&obj)))) return nullptr;
    return Put(obj.Get(), CF_UNICODETEXT, text.c_str(), (text.size() + 1) * sizeof(wchar_t)) ? obj : nullptr;
}

std::wstring Safe(std::wstring name) { // a file name windows takes
    for (wchar_t& c : name)
        if (c < 32 || wcschr(L"<>:\"/\\|?*", c)) c = L'_';
    return name.empty() ? L"Image.png" : name;
}

std::wstring Free(const std::wstring& dir, const std::wstring& name) { // name, or name (2), never over something already there
    size_t dot = name.find_last_of(L'.');
    std::wstring stem = dot == std::wstring::npos ? name : name.substr(0, dot), ext = dot == std::wstring::npos ? L"" : name.substr(dot);
    std::wstring path = dir + L"\\" + name;
    for (int i = 2; GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; ++i) {
        if (i > kNameTries) return L"";
        path = dir + L"\\" + stem + L" (" + std::to_wstring(i) + L")" + ext;
    }
    return path;
}

std::vector<size_t> Which(const ShelfItem& it, const std::vector<size_t>& picks) {
    std::vector<size_t> out;
    for (size_t i = 0; i < it.files.size(); ++i)
        if (picks.empty() || std::find(picks.begin(), picks.end(), i) != picks.end()) out.push_back(i);
    return out;
}

std::wstring TempPath(const ShelfFile& f) { // where an image the shelf keeps becomes a real file
    wchar_t sub[24];
    swprintf_s(sub, L"\\%016llx", (unsigned long long)f.hash); // its own folder: the name it had stays the name it drops as
    return shelfio::TempDir() + sub + L"\\" + Safe(f.name);
}

bool WriteReal(const std::wstring& path, std::string& bytes) { // a plain file, as long as this run: swept at the next launch
    bool ok = shelfio::WriteAtomic(path, bytes);
    SecureZeroMemory(bytes.data(), bytes.size());
    return ok;
}

enum class Reach { Ask, Blind, No }; // the disk may be asked about it; not now, it could take long; it isn't there

Reach ReachOf(const ShelfFile& f) {
    if (f.owned || !shelfio::Remote(f.path)) return Reach::Ask; // a drive here answers at once, also when it's out
    if (f.Gone()) return Reach::No;
    return f.where == ShelfFile::kHere && GetTickCount64() - f.looked < kSureMs ? Reach::Ask : Reach::Blind;
}

std::wstring Ext(const std::wstring& name) { // lower case, no dot
    size_t dot = name.find_last_of(L'.');
    std::wstring e = dot == std::wstring::npos ? L"" : name.substr(dot + 1);
    for (wchar_t& c : e) c = (wchar_t)towlower(c);
    return e;
}

template <size_t N>
bool OneOf(const std::wstring& ext, const std::wstring_view (&list)[N]) { return std::find(std::begin(list), std::end(list), ext) != std::end(list); }

bool MaybeClear(const std::wstring& ext) { // can have transparency: worth a png beside the bitmap
    static constexpr std::wstring_view kSolid[] = {L"jpg", L"jpeg", L"jfif", L"bmp", L"heic", L"heif"};
    return !OneOf(ext, kSolid);
}

class PictureData;
PictureData* promised = nullptr; // the one on the clipboard, as long as ole holds it; ui thread only

class PictureData final : public IDataObject { // one picture: its file at once, its pixels when an app asks for them, on that call
public:
    struct Src {
        std::wstring path, temp; // temp: where the shelf's own becomes a real file, when someone wants one
        HANDLE open = INVALID_HANDLE_VALUE; // held for what the shelf itself may delete meanwhile: the picture outlives its card
        bool owned = false, remote = false, clear = false;
    };
    PictureData(Src s, ComPtr<IDataObject> real) : src(std::move(s)), files(std::move(real)) {
        static const CLIPFORMAT kPng = (CLIPFORMAT)RegisterClipboardFormatW(L"PNG");
        png = kPng;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (!out) return E_POINTER;
        *out = riid == IID_IUnknown || riid == IID_IDataObject ? static_cast<IDataObject*>(this) : nullptr;
        if (!*out) return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&refs); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG n = InterlockedDecrement(&refs);
        if (n == 0) delete this;
        return (ULONG)n;
    }

    HRESULT STDMETHODCALLTYPE GetData(FORMATETC* fe, STGMEDIUM* m) override {
        if (!fe || !m) return E_INVALIDARG;
        *m = {};
        if (!Pixels(fe->cfFormat)) {
            IDataObject* real = Files();
            return real ? real->GetData(fe, m) : DV_E_FORMATETC;
        }
        if (HRESULT hr = Fits(fe); hr != S_OK) return hr;
        HANDLE f = src.open != INVALID_HANDLE_VALUE ? src.open : shelfio::OpenShared(src.path);
        if (f == INVALID_HANDLE_VALUE) return STG_E_FILENOTFOUND; // moved since
        UINT px = kPastePx[mem::Now()];
        try {
            m->hGlobal = fe->cfFormat == CF_DIB ? shelfio::PicDib(f, src.owned, px) : shelfio::PicPng(f, src.owned, px);
        } catch (const std::bad_alloc&) { // another app is asking: it gets no picture, nothing ends here
            OutputDebugStringW(L"[shelf] no memory for a pasted picture\n");
        }
        if (f != src.open) CloseHandle(f);
        if (!m->hGlobal) return STG_E_MEDIUMFULL;
        m->tymed = TYMED_HGLOBAL;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC* fe, STGMEDIUM* m) override {
        if (!fe || !m) return E_INVALIDARG;
        IDataObject* real = Pixels(fe->cfFormat) ? nullptr : Files();
        return real ? real->GetDataHere(fe, m) : DV_E_FORMATETC;
    }
    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* fe) override {
        if (!fe) return E_INVALIDARG;
        if (Pixels(fe->cfFormat)) return Fits(fe);
        if (files) return files->QueryGetData(fe);
        for (CLIPFORMAT cf : Plain())
            if (cf == fe->cfFormat) return fe->tymed & TYMED_HGLOBAL ? S_OK : DV_E_TYMED;
        return DV_E_FORMATETC;
    }
    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC* in, FORMATETC* out) override {
        if (!in || !out) return E_INVALIDARG;
        *out = *in;
        out->ptd = nullptr;
        return DATA_S_SAMEFORMATETC;
    }
    HRESULT STDMETHODCALLTYPE SetData(FORMATETC* fe, STGMEDIUM* m, BOOL release) override { return files ? files->SetData(fe, m, release) : E_NOTIMPL; } // explorer notes how a paste went
    HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD dir, IEnumFORMATETC** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (dir != DATADIR_GET) return E_NOTIMPL;
        std::vector<FORMATETC> all;
        auto add = [&all](CLIPFORMAT cf) { all.push_back({cf, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL}); };
        ComPtr<IEnumFORMATETC> from;
        if (files && SUCCEEDED(files->EnumFormatEtc(DATADIR_GET, &from)) && from) {
            FORMATETC fe{};
            while (from->Next(1, &fe, nullptr) == S_OK) {
                CoTaskMemFree(fe.ptd); // none of these are for one printer
                fe.ptd = nullptr;
                if (!Pixels(fe.cfFormat)) all.push_back(fe);
            }
        } else {
            for (CLIPFORMAT cf : Plain()) add(cf);
        }
        if (src.clear) add(png); // first: an app that reads both gets the transparency
        add(CF_DIB);
        return SHCreateStdEnumFmtEtc((UINT)all.size(), all.data(), out);
    }
    HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA**) override { return OLE_E_ADVISENOTSUPPORTED; }

    IDataObject* Files() { // the shelf's own is decrypted into a real file only now
        if (files) return files.Get();
        if (GetFileAttributesW(src.temp.c_str()) == INVALID_FILE_ATTRIBUTES) {
            std::string bytes;
            if (!shelfio::ReadImage(src.open, bytes) || !WriteReal(src.temp, bytes)) return nullptr;
        }
        files = FilesData({src.temp});
        if (!files) files = DropData({src.temp}); // the shell can't always be asked from inside another app's call
        return files.Get();
    }
    bool Big() const { // too much to leave behind at exit, or too slow to get
        if (src.remote) return true;
        HANDLE f = src.open != INVALID_HANDLE_VALUE ? src.open : shelfio::OpenShared(src.path);
        uint64_t n = shelfio::PicSize(f, src.owned);
        if (f != src.open && f != INVALID_HANDLE_VALUE) CloseHandle(f);
        return !n || n > kExitPixels;
    }

private:
    ~PictureData() {
        if (src.open != INVALID_HANDLE_VALUE) CloseHandle(src.open);
        if (promised == this) promised = nullptr;
    }
    bool Pixels(CLIPFORMAT cf) const { return cf == CF_DIB || (src.clear && cf == png); }
    static HRESULT Fits(const FORMATETC* fe) { return fe->dwAspect != DVASPECT_CONTENT ? DV_E_DVASPECT : fe->tymed & TYMED_HGLOBAL ? S_OK : DV_E_TYMED; }
    static const std::vector<CLIPFORMAT>& Plain() { // what the shell's object has that matters, before there is one
        static const std::vector<CLIPFORMAT> v = {(CLIPFORMAT)RegisterClipboardFormatW(CFSTR_SHELLIDLIST), CF_HDROP, (CLIPFORMAT)RegisterClipboardFormatW(CFSTR_FILENAMEW),
                                                  (CLIPFORMAT)RegisterClipboardFormatW(CFSTR_FILENAMEA)};
        return v;
    }

    LONG refs = 1;
    Src src;
    ComPtr<IDataObject> files;
    CLIPFORMAT png = 0;
};

bool Decodes(const PictureData::Src& s, const std::wstring& ext) { // a promise windows can keep: most kinds always, some only with a codec from the store
    static constexpr std::wstring_view kAlways[] = {L"png", L"jpg", L"jpeg", L"jfif", L"gif", L"bmp", L"tif", L"tiff", L"ico"};
    static std::vector<std::wstring> seen; // the others that worked once
    if (OneOf(ext, kAlways) || std::find(seen.begin(), seen.end(), ext) != seen.end()) return true;
    if (s.remote) return false;
    HANDLE f = s.open != INVALID_HANDLE_VALUE ? s.open : shelfio::OpenShared(s.path);
    bool ok = f != INVALID_HANDLE_VALUE && shelfio::PicSize(f, s.owned) != 0; // its header only
    if (f != s.open && f != INVALID_HANDLE_VALUE) CloseHandle(f);
    if (ok) seen.push_back(ext);
    return ok;
}

std::wstring Lines(const std::vector<std::wstring>& v) {
    std::wstring s;
    for (const auto& p : v) s += (s.empty() ? L"" : L"\r\n") + p;
    return s;
}

}

bool shelfio::Promised() { return promised && OleIsCurrentClipboard(promised) == S_OK; }

void shelfio::Settle() {
    if (!Promised()) return;
    ComPtr<PictureData> pic = promised;
    if (pic->Big())
        if (IDataObject* files = pic->Files()) OleSetClipboard(files);
    OleFlushClipboard();
}

std::wstring Shelf::Materialize(const ShelfFile& f) {
    if (!f.owned) return f.path;
    std::wstring path = TempPath(f);
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return path;
    std::string bytes;
    return shelfio::LoadImage(f.path, bytes) && WriteReal(path, bytes) ? path : L"";
}

bool Shelf::Gather(const ShelfItem& it, const std::vector<size_t>& picks, std::vector<std::wstring>& paths) {
    bool blind = false;
    for (size_t i : Which(it, picks)) {
        Reach r = ReachOf(it.files[i]);
        if (r != Reach::Ask) Look(it.id, i); // it may be back by the next try
        if (r == Reach::No) continue;
        std::wstring p = Materialize(it.files[i]); // images kept by the shelf go out as image files
        if (p.empty()) continue;
        blind = blind || r == Reach::Blind;
        paths.push_back(std::move(p));
    }
    return blind;
}

bool Shelf::CopyPicture(const ShelfFile& f) {
    PictureData::Src s;
    const std::wstring ext = Ext(f.name);
    s.path = f.path;
    s.owned = f.owned;
    s.remote = !f.owned && shelfio::Remote(f.path);
    s.clear = MaybeClear(ext);
    if (f.owned || shelfio::Held(f.path)) {
        s.open = shelfio::OpenShared(f.path);
        if (s.open == INVALID_HANDLE_VALUE) return false;
    }
    if (f.owned) s.temp = TempPath(f);
    ComPtr<IDataObject> files = f.owned ? nullptr : FilesData({f.path});
    if ((!f.owned && !files) || !Decodes(s, ext)) { // gone, or a kind with no codec here: the caller copies it as a file
        if (s.open != INVALID_HANDLE_VALUE) CloseHandle(s.open);
        return false;
    }
    ComPtr<PictureData> pic;
    pic.Attach(new PictureData(std::move(s), std::move(files)));
    if (FAILED(OleSetClipboard(pic.Get()))) return false;
    promised = pic.Get(); // not flushed: that would decode it here and now. handed over at exit
    return true;
}

bool Shelf::CanPlain(const ShelfItem& it) const {
    return !it.HasFiles() || std::any_of(it.files.begin(), it.files.end(), [](const ShelfFile& f) { return !f.owned; });
}

bool Shelf::Copy(uint64_t id, CopyHow how, const std::vector<size_t>& picks) {
    const ShelfItem* it = Find(id);
    if (!it) return false;
    std::wstring text;
    ComPtr<IDataObject> obj;
    if (how == kHex || how == kRgb || how == kHsl) {
        text = shelfkind::ColorText(it->rgb, how - kHex);
    } else if (how == kClean) {
        text = shelfkind::CleanLink(it->text);
    } else if (it->HasFiles()) {
        std::vector<std::wstring> paths;
        if (how != kCopy) { // paths as text
            for (size_t i : Which(*it, picks))
                if (!it->files[i].owned) paths.push_back(it->files[i].path);
            if (paths.empty()) return false;
            text = Lines(paths);
        } else {
            std::vector<size_t> which = Which(*it, picks);
            if (which.size() == 1 && it->kind == ShelfKind::Image && ReachOf(it->files[which[0]]) == Reach::Ask && CopyPicture(it->files[which[0]])) { // and as a picture, for apps that take one
                MarkOwn();
                return true;
            }
            bool blind = Gather(*it, picks, paths);
            obj = blind ? DropData(paths) : FilesData(paths); // pasteable in explorer and in anything that takes files
            if (!obj) return false;
        }
    } else if (!Whole(*it, text)) {
        return false; // a long one's file can't be read: nothing, rather than its start passed off as all of it
    }
    if (!obj) obj = TextData(text);
    bool ok = obj && SUCCEEDED(OleSetClipboard(obj.Get())) && SUCCEEDED(OleFlushClipboard()); // flushed: it outlives this object and the app
    if (ok) MarkOwn(); // the listener hears about it: this copy isn't news
    return ok;
}

bool Shelf::Whole(const ShelfItem& it, std::wstring& out) const {
    if (it.Long()) return shelfio::LoadText(it.textBlob, out);
    out = it.text;
    return true;
}

bool Shelf::Own(const std::wstring& path) {
    static const std::wstring temp = shelfio::TempDir() + L"\\";
    return shelfio::Held(path) || (temp.size() > 1 && _wcsnicmp(path.c_str(), temp.c_str(), temp.size()) == 0);
}

std::wstring Shelf::Downloads() {
    PWSTR base = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, 0, nullptr, &base))) dir = base;
    CoTaskMemFree(base);
    return dir;
}

std::vector<std::wstring> Shelf::Paths(uint64_t id, const std::vector<size_t>& picks) {
    std::vector<std::wstring> out;
    const ShelfItem* it = Find(id);
    if (!it) return out;
    if (Gather(*it, picks, out)) return out; // on a share nobody heard from lately: the job finds out, on its own thread
    out.erase(std::remove_if(out.begin(), out.end(), [](const std::wstring& p) { return GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES; }), out.end()); // gone since it was dropped: left out
    return out;
}

bool Shelf::DragOut(uint64_t id, const std::vector<size_t>& picks, HWND owner, DropChoice* choice) {
    const ShelfItem* it = Find(id);
    if (!it) return false;
    ComPtr<IDataObject> obj;
    if (it->HasFiles()) {
        std::vector<std::wstring> paths;
        bool blind = Gather(*it, picks, paths);
        obj = blind ? DropData(paths) : FilesData(paths);
    } else {
        std::wstring text;
        if (!Whole(*it, text)) return false;
        obj = TextData(text);
    }
    if (!obj) return false;
    DWORD effect = DROPEFFECT_NONE;
    ComPtr<IDropSource> source = choice && it->HasFiles() ? shelfio::Chooser(*choice) : nullptr; // text and links: windows' drop only
    HRESULT hr = SHDoDragDrop(owner, obj.Get(), source.Get(), DROPEFFECT_COPY | DROPEFFECT_LINK, &effect); // never a move: the file stays where it is
    if (choice && choice->landed) return true; // the caller runs the shelf's own job where it landed
    return hr == DRAGDROP_S_DROP && effect != DROPEFFECT_NONE;
}

int Shelf::SaveImages(uint64_t id, const std::vector<size_t>& picks) {
    const ShelfItem* it = Find(id);
    std::wstring dir = Downloads();
    if (!it || dir.empty()) return 0;
    int n = 0;
    for (size_t i : Which(*it, picks)) {
        const ShelfFile& f = it->files[i];
        if (f.dir || !(f.owned || shelfkind::IsImageName(f.path)) || ReachOf(f) == Reach::No) continue;
        std::wstring to = Free(dir, Safe(f.name));
        if (to.empty()) continue;
        if (!f.owned) {
            n += CopyFileW(f.path.c_str(), to.c_str(), TRUE) ? 1 : 0;
            continue;
        }
        std::string bytes;
        if (shelfio::LoadImage(f.path, bytes) && shelfio::WriteAtomic(to, bytes)) ++n;
        SecureZeroMemory(bytes.data(), bytes.size());
    }
    return n;
}

void Shelf::ShowInFolder(uint64_t id, size_t pick) {
    const ShelfItem* it = Find(id);
    if (!it || pick >= it->files.size() || it->files[pick].owned || ReachOf(it->files[pick]) == Reach::No) return;
    PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(it->files[pick].path.c_str());
    if (!pidl) return; // gone since it was dropped
    AllowSetForegroundWindow(ASFW_ANY); // the panel never activates: explorer may come to the front on its own
    SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0);
    ILFree(pidl);
}

bool Shelf::OpenLink(uint64_t id) {
    const ShelfItem* it = Find(id);
    if (!it || it->kind != ShelfKind::Link) return false;
    std::wstring url = it->text;
    if (_wcsnicmp(url.c_str(), L"www.", 4) == 0) url = L"https://" + url;
    if (_wcsnicmp(url.c_str(), L"http://", 7) != 0 && _wcsnicmp(url.c_str(), L"https://", 8) != 0) return false; // never another scheme
    AllowSetForegroundWindow(ASFW_ANY);
    return (INT_PTR)ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL) > 32;
}

}
