// The shelf on disk: one dpapi-encrypted file written atomically, images it keeps encrypted beside it, and the previews the worker makes.
#include "shelf_impl.h"

#include <dpapi.h>
#include <objbase.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <cwchar>
#include <thread>
#include <unordered_set>

#include "sys.h"

#pragma comment(lib, "crypt32.lib")

using Microsoft::WRL::ComPtr;

namespace sys {

namespace {

constexpr wchar_t kKeepVal[] = L"ShelfKeep";
constexpr wchar_t kDatName[] = L"\\shelf.dat", kOldName[] = L"\\shelf.txt"; // the old plain file is read once, then gone
constexpr wchar_t kImgExt[] = L".img";
constexpr wchar_t kTextName[] = L"%016llx-%016llx-%llx-%u-%08x.txt"; // its start's hash, all of its hash, its bytes, cut or not, when: enough to find its card again
constexpr wchar_t kTextScan[] = L"%16llx-%16llx-%llx-%u-%8x";
constexpr wchar_t kFilesDir[] = L"\\files", kOnward[] = L"+"; // a line that goes on with the card before it
constexpr char kSalt[] = "Astraeus shelf"; // entropy: another app running as you can't just ask dpapi for it
constexpr wchar_t kHeader[] = L"astraeus-shelf 2";
constexpr size_t kLineFiles = 10; // files under one line: an older version takes no more, and reads a long stack as several cards instead of losing the rest
constexpr size_t kTextFileMax = 2 * shelfio::kTextMax * sizeof(wchar_t); // encrypted, with room to spare
constexpr size_t kFileMax = 512u << 20, kOldMax = 1u << 20; // nothing longer is written either: it couldn't be read back
constexpr int kReadTries = 10;
constexpr DWORD kReadWaitMs = 50; // a backup or a virus scan has the file open: it's let go soon
constexpr UINT kStripRows = 64; // a picture is decoded this many rows at a time, straight into what's handed over
constexpr char kPngSign[] = "\x89PNG\r\n\x1A\n";
std::atomic<bool> noFile{false}; // not keeping any more: a save still being written leaves nothing behind
std::atomic<bool> asideDue{false}; // the saved shelf couldn't be read nor moved away: nothing is written over it
constexpr int64_t kUnixDiff = 11644473600LL; // seconds from 1601 to 1970

DATA_BLOB Salt() { return {(DWORD)(sizeof(kSalt) - 1), (BYTE*)kSalt}; }

std::wstring Escape(const std::wstring& s) { // one field per tab, one record per line
    std::wstring o;
    o.reserve(s.size());
    for (wchar_t c : s) {
        if (c == L'\\') o += L"\\\\";
        else if (c == L'\n') o += L"\\n";
        else if (c == L'\r') o += L"\\r";
        else if (c == L'\t') o += L"\\t";
        else o += c;
    }
    return o;
}

std::wstring Unescape(const std::wstring& s) {
    std::wstring o;
    o.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != L'\\' || i + 1 == s.size()) {
            o += s[i];
            continue;
        }
        wchar_t e = s[++i];
        o += e == L'n' ? L'\n' : e == L'r' ? L'\r' : e == L't' ? L'\t' : e;
    }
    return o;
}

std::vector<std::wstring> Fields(const std::wstring& line) {
    std::vector<std::wstring> f;
    for (size_t at = 0;;) {
        size_t end = line.find(L'\t', at);
        f.push_back(line.substr(at, end == std::wstring::npos ? std::wstring::npos : end - at));
        if (end == std::wstring::npos) return f;
        at = end + 1;
    }
}

template <class Fn>
void Lines(const std::wstring& all, Fn fn) {
    for (size_t at = 0; at < all.size();) {
        size_t end = all.find(L'\n', at);
        if (end == std::wstring::npos) end = all.size();
        fn(all.substr(at, end - at));
        at = end + 1;
    }
}

ComPtr<IWICImagingFactory> Wic() { // per call: the worker and the ui thread each make their own
    ComPtr<IWICImagingFactory> f;
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f));
    return f;
}

ComPtr<IWICBitmapFrameDecode> Frame(IWICImagingFactory* wic, const std::string& bytes, ComPtr<IWICStream>& keep) {
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> fr;
    if (bytes.empty() || FAILED(wic->CreateStream(&keep)) || FAILED(keep->InitializeFromMemory((BYTE*)bytes.data(), (DWORD)bytes.size())) ||
        FAILED(wic->CreateDecoderFromStream(keep.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec)) || FAILED(dec->GetFrame(0, &fr)))
        return nullptr;
    return fr;
}

ComPtr<IWICBitmapSource> Fit(IWICImagingFactory* wic, IWICBitmapSource* src, UINT maxPx, const GUID& fmt, UINT& w, UINT& h) { // no side over maxPx, 32 bits a pixel; nothing is decoded yet
    UINT sw = 0, sh = 0;
    if (FAILED(src->GetSize(&sw, &sh)) || !sw || !sh) return nullptr;
    double k = (std::min)(1.0, (double)maxPx / (std::max)(sw, sh)); // never upscaled
    w = (std::max)(1u, (UINT)(sw * k));
    h = (std::max)(1u, (UINT)(sh * k));
    ComPtr<IWICBitmapSource> cur = src;
    if (w != sw || h != sh) {
        ComPtr<IWICBitmapScaler> sc;
        if (FAILED(wic->CreateBitmapScaler(&sc)) || FAILED(sc->Initialize(src, w, h, WICBitmapInterpolationModeFant))) return nullptr;
        cur = sc;
    }
    ComPtr<IWICFormatConverter> cv;
    if (FAILED(wic->CreateFormatConverter(&cv)) || FAILED(cv->Initialize(cur.Get(), fmt, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))) return nullptr;
    return cv;
}

bool Pixels32(IWICImagingFactory* wic, IWICBitmapSource* src, UINT maxPx, const GUID& fmt, UINT& w, UINT& h, std::vector<uint32_t>& px) {
    ComPtr<IWICBitmapSource> fit = Fit(wic, src, maxPx, fmt, w, h);
    if (!fit) return false;
    px.assign((size_t)w * h, 0);
    return SUCCEEDED(fit->CopyPixels(nullptr, w * 4, (UINT)(px.size() * 4), (BYTE*)px.data()));
}

ComPtr<IStream> EncodePng(IWICImagingFactory* wic, IWICBitmapSource* src) { // into memory
    ComPtr<IStream> out;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> fe;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &out)) || FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) ||
        FAILED(enc->Initialize(out.Get(), WICBitmapEncoderNoCache)) || FAILED(enc->CreateNewFrame(&fe, nullptr)) || FAILED(fe->Initialize(nullptr)) ||
        FAILED(fe->WriteSource(src, nullptr)) || FAILED(fe->Commit()) || FAILED(enc->Commit()))
        return nullptr;
    return out;
}

bool Streamed(IStream* from, std::string& out) { // what was written to it
    HGLOBAL mem = nullptr;
    STATSTG st{};
    if (FAILED(GetHGlobalFromStream(from, &mem)) || FAILED(from->Stat(&st, STATFLAG_NONAME))) return false;
    if (const void* p = GlobalLock(mem)) {
        out.assign((const char*)p, (size_t)st.cbSize.QuadPart);
        GlobalUnlock(mem);
    }
    return !out.empty();
}

HGLOBAL Block(const void* data, size_t n) {
    HGLOBAL mem = n ? GlobalAlloc(GMEM_MOVEABLE, n) : nullptr;
    if (!mem) return nullptr;
    if (void* p = GlobalLock(mem)) {
        memcpy(p, data, n);
        GlobalUnlock(mem);
        return mem;
    }
    GlobalFree(mem);
    return nullptr;
}

bool ReadOpen(HANDLE f, std::string& out, size_t max) { // the whole of an open file
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(f, &size) || size.QuadPart <= 0 || (uint64_t)size.QuadPart > max || !SetFilePointerEx(f, {}, nullptr, FILE_BEGIN)) return false;
    out.resize((size_t)size.QuadPart);
    DWORD got = 0;
    return ReadFile(f, out.data(), (DWORD)out.size(), &got, nullptr) && got == out.size();
}

struct Opened { // a picture's first frame, from an open file or the shelf's own encrypted copy
    std::string bytes; // the decrypted one's: has to outlive the decoder, so it's first
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapFrameDecode> frame;

    Opened(HANDLE file, bool owned) {
        wic = Wic();
        if (!wic || file == INVALID_HANDLE_VALUE) return;
        if (owned) {
            if (shelfio::ReadImage(file, bytes)) frame = Frame(wic.Get(), bytes, stream);
            return;
        }
        ComPtr<IWICBitmapDecoder> dec;
        if (!SetFilePointerEx(file, {}, nullptr, FILE_BEGIN) || FAILED(wic->CreateDecoderFromFileHandle((ULONG_PTR)file, nullptr, WICDecodeMetadataCacheOnDemand, &dec))) return;
        if (FAILED(dec->GetFrame(0, &frame))) frame.Reset();
    }
    ~Opened() {
        frame.Reset();
        stream.Reset();
        SecureZeroMemory(bytes.data(), bytes.size());
    }
    Opened(const Opened&) = delete;
    Opened& operator=(const Opened&) = delete;
};

bool DibToPng(const std::string& dib, std::string& png) { // a clipboard bitmap made into a png
    if (dib.size() < sizeof(BITMAPINFOHEADER)) return false;
    const auto* bi = reinterpret_cast<const BITMAPINFOHEADER*>(dib.data());
    if (bi->biSize < sizeof(BITMAPINFOHEADER) || bi->biSize > dib.size()) return false;
    DWORD colors = bi->biClrUsed ? bi->biClrUsed : bi->biBitCount <= 8 ? 1u << bi->biBitCount : 0;
    DWORD masks = bi->biCompression == BI_BITFIELDS && bi->biSize == sizeof(BITMAPINFOHEADER) ? 12 : 0;
    BITMAPFILEHEADER fh{};
    fh.bfType = 0x4D42; // "BM": the bmp decoder reads every header kind and row order for us
    fh.bfSize = (DWORD)(sizeof(fh) + dib.size());
    fh.bfOffBits = (DWORD)(sizeof(fh) + bi->biSize + masks + colors * 4);
    std::string bmp((const char*)&fh, sizeof(fh));
    bmp += dib;
    ComPtr<IWICImagingFactory> wic = Wic();
    ComPtr<IWICStream> in;
    ComPtr<IWICBitmapFrameDecode> fr = wic ? Frame(wic.Get(), bmp, in) : nullptr;
    ComPtr<IStream> out = fr ? EncodePng(wic.Get(), fr.Get()) : nullptr;
    return out && Streamed(out.Get(), png);
}

bool ShellThumb(const std::wstring& path, UINT px, Shelf::Pixels& out) { // explorer's thumbnail, or the type's icon
    ComPtr<IShellItemImageFactory> f;
    if (FAILED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&f)))) return false; // moved or deleted since
    HBITMAP bmp = nullptr;
    DWORD attr = GetFileAttributesW(path.c_str());
    bool remote = shelfio::Remote(path) || (attr != INVALID_FILE_ATTRIBUTES && (attr & (FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS)));
    SIIGBF flags = (SIIGBF)(SIIGBF_RESIZETOFIT | (remote ? SIIGBF_INCACHEONLY : 0)); // a share or a cloud placeholder: only what's cached, never a download
    if (FAILED(f->GetImage({(LONG)px, (LONG)px}, flags, &bmp)) || !bmp) return false;
    BITMAP bm{};
    GetObjectW(bmp, sizeof(bm), &bm);
    bool ok = bm.bmWidth > 0 && bm.bmHeight > 0;
    if (ok) {
        out.w = (UINT)bm.bmWidth;
        out.h = (UINT)bm.bmHeight;
        out.px.assign((size_t)out.w * out.h, 0);
        BITMAPINFO bi{};
        bi.bmiHeader = {sizeof(BITMAPINFOHEADER), bm.bmWidth, -bm.bmHeight, 1, 32, BI_RGB}; // top-down
        HDC dc = GetDC(nullptr);
        ok = GetDIBits(dc, bmp, 0, out.h, out.px.data(), &bi, DIB_RGB_COLORS) == (int)out.h;
        ReleaseDC(nullptr, dc);
    }
    DeleteObject(bmp);
    if (!ok) return false;
    bool alpha = std::any_of(out.px.begin(), out.px.end(), [](uint32_t p) { return (p >> 24) != 0; });
    for (uint32_t& p : out.px) {
        if (!alpha) { // photos come back with no alpha at all: opaque
            p |= 0xFF000000u;
            continue;
        }
        uint32_t a = p >> 24, r = (std::min)((p >> 16) & 0xFF, a), g = (std::min)((p >> 8) & 0xFF, a), b = (std::min)(p & 0xFF, a); // a valid premultiplied pixel
        p = a << 24 | r << 16 | g << 8 | b;
    }
    out.icon = alpha && !shelfkind::IsImageName(path); // a document's or a folder's icon: it sits on frosted glass
    return true;
}

constexpr wchar_t kAsideExt[] = L".unreadable-", kAsides[] = L"shelf.dat.unreadable-*";

bool SetAside(const std::wstring& file) { // unreadable: kept for whoever wants it, never overwritten; false: still in its place
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t stamp[48];
    swprintf_s(stamp, L"%s%04u%02u%02u-%02u%02u%02u", kAsideExt, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    bool ok = MoveFileExW(file.c_str(), (file + stamp).c_str(), MOVEFILE_WRITE_THROUGH) || GetLastError() == ERROR_FILE_NOT_FOUND;
    OutputDebugStringW(ok ? L"[shelf] saved shelf unreadable, set aside\n" : L"[shelf] saved shelf unreadable and in use\n");
    return ok;
}

bool HasAside(const std::wstring& dir) { // one is waiting: what's in the shelf's folders may be its
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((dir + L"\\" + kAsides).c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE) return false;
    FindClose(f);
    return true;
}

bool Newer(const std::wstring& a, const std::wstring& b) { // a was written after b; false when either isn't there
    WIN32_FILE_ATTRIBUTE_DATA x{}, y{};
    return GetFileAttributesExW(a.c_str(), GetFileExInfoStandard, &x) && GetFileAttributesExW(b.c_str(), GetFileExInfoStandard, &y) && CompareFileTime(&x.ftLastWriteTime, &y.ftLastWriteTime) > 0;
}

void DeleteAll(const std::wstring& dir, const wchar_t* pattern, const std::unordered_set<std::wstring>* keepSet = nullptr) {
    if (dir.empty()) return;
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((dir + L"\\" + pattern).c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::wstring p = dir + L"\\" + fd.cFileName;
        if (!keepSet || !keepSet->count(p)) DeleteFileW(p.c_str());
    } while (FindNextFileW(f, &fd));
    FindClose(f);
}

std::unordered_set<std::wstring> Names(const std::wstring& dir) { // the files in a folder
    std::unordered_set<std::wstring> out;
    WIN32_FIND_DATAW fd{};
    HANDLE f = dir.empty() ? INVALID_HANDLE_VALUE : FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (f == INVALID_HANDLE_VALUE) return out;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) out.insert(fd.cFileName);
    } while (FindNextFileW(f, &fd));
    FindClose(f);
    return out;
}

void WipeDirs(const std::wstring& t, const std::unordered_set<std::wstring>* keepSet = nullptr) { // the folders in t with their files
    if (t.empty()) return;
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((t + L"\\*").c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
        std::wstring sub = t + L"\\" + fd.cFileName;
        if (keepSet && keepSet->count(sub)) continue;
        DeleteAll(sub, L"*");
        RemoveDirectoryW(sub.c_str());
    } while (FindNextFileW(f, &fd));
    FindClose(f);
}

void WipeTemp() { WipeDirs(shelfio::TempDir()); } // owned images made real for a drag or a paste, from the last run

struct TextFile { // what a long text's file name says
    unsigned long long head = 0, hash = 0, bytes = 0;
    unsigned cut = 0, when = 0;
};

bool ReadName(const std::wstring& leaf, TextFile& t) {
    if (leaf.find_first_of(L"\\/:") != std::wstring::npos) return false; // a name in the shelf's own folder and nothing else
    return swscanf_s(leaf.c_str(), kTextScan, &t.head, &t.hash, &t.bytes, &t.cut, &t.when) == 5;
}

void Attach(ShelfItem& it, const std::wstring& leaf) {
    TextFile t;
    if (!ReadName(leaf, t)) return;
    it.textBlob = shelfio::ImageDir() + L"\\" + leaf;
    it.textBytes = t.bytes;
    it.textHash = t.hash;
    it.textCut = t.cut != 0;
}

size_t HeadLen(const std::wstring& s) { // never half a surrogate pair
    size_t n = (std::min)(s.size(), shelfio::kTextHead);
    return n && n < s.size() && IS_HIGH_SURROGATE(s[n - 1]) ? n - 1 : n;
}

void Reunite(std::vector<ShelfItem>& items) { // an older version keeps only a long text's start: its file is still here, by that start's hash
    auto lone = [](const ShelfItem& it) { return !it.HasFiles() && !it.Long() && (it.text.size() == shelfio::kTextHead || it.text.size() + 1 == shelfio::kTextHead); };
    if (std::none_of(items.begin(), items.end(), lone)) return;
    std::unordered_set<std::wstring> taken;
    for (const auto& it : items)
        if (it.Long()) taken.insert(it.textBlob);
    std::wstring dir = shelfio::ImageDir();
    struct Loose {
        unsigned long long head;
        std::wstring leaf;
        FILETIME at;
    };
    std::vector<Loose> loose; // two texts may start the same: a file for each
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((dir + L"\\*.txt").c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE) return;
    do {
        TextFile t;
        if (ReadName(fd.cFileName, t) && !taken.count(dir + L"\\" + fd.cFileName)) loose.push_back({t.head, fd.cFileName, fd.ftLastWriteTime});
    } while (FindNextFileW(f, &fd));
    FindClose(f);
    std::sort(loose.begin(), loose.end(), [](const Loose& a, const Loose& b) { return CompareFileTime(&a.at, &b.at) > 0; }); // newest first, as the cards are
    for (auto& it : items) {
        if (!lone(it)) continue;
        const unsigned long long head = shelfio::Hash(it.text.data(), it.text.size() * sizeof(wchar_t));
        auto at = std::find_if(loose.begin(), loose.end(), [head](const Loose& l) { return l.head == head; });
        if (at == loose.end()) continue;
        Attach(it, at->leaf);
        loose.erase(at); // a file belongs to one card
    }
}

}

namespace shelfio {

std::wstring Dir() {
    PWSTR base = nullptr;
    std::wstring path;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &base))) path = std::wstring(base) + L"\\Astraeus";
    CoTaskMemFree(base);
    return path;
}

std::wstring ImageDir() {
    std::wstring d = Dir();
    return d.empty() ? d : d + L"\\shelf";
}

std::wstring FilesDir() {
    static const std::wstring dir = ImageDir().empty() ? L"" : ImageDir() + kFilesDir; // asked for every file of a card: found once
    return dir;
}

bool Held(const std::wstring& path) {
    std::wstring d = FilesDir();
    return !d.empty() && path.size() > d.size() && path[d.size()] == L'\\' && _wcsnicmp(path.c_str(), d.c_str(), d.size()) == 0;
}

std::wstring TempDir() {
    wchar_t buf[MAX_PATH + 1];
    DWORD n = GetTempPathW(MAX_PATH + 1, buf);
    return n ? std::wstring(buf, n) + L"Astraeus Shelf" : L"";
}

std::string Utf8(const std::wstring& s) {
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string out(n > 0 ? n : 0, '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring Wide(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring out(n > 0 ? n : 0, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), n);
    return out;
}

bool Protect(const std::string& plain, std::string& blob) {
    DATA_BLOB in = {(DWORD)plain.size(), (BYTE*)plain.data()}, salt = Salt(), out{};
    if (!CryptProtectData(&in, L"Astraeus shelf", &salt, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return false; // only this windows user can read it back
    blob.assign((const char*)out.pbData, out.cbData);
    LocalFree(out.pbData);
    return true;
}

bool Unprotect(const std::string& blob, std::string& plain) {
    DATA_BLOB in = {(DWORD)blob.size(), (BYTE*)blob.data()}, salt = Salt(), out{};
    if (blob.empty() || !CryptUnprotectData(&in, nullptr, &salt, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return false; // another user's, or damaged
    plain.assign((const char*)out.pbData, out.cbData);
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return true;
}

bool ReadAll(const std::wstring& path, std::string& out, size_t max) {
    HANDLE f = OpenShared(path);
    if (f == INVALID_HANDLE_VALUE) return false;
    bool ok = ReadOpen(f, out, max);
    CloseHandle(f);
    return ok;
}

HANDLE OpenShared(const std::wstring& path) {
    return CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
}

bool WriteAtomic(const std::wstring& path, const std::string& bytes) {
    SHCreateDirectoryExW(nullptr, path.substr(0, path.find_last_of(L'\\')).c_str(), nullptr);
    std::wstring tmp = path + L".tmp";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    bool ok = WriteFile(f, bytes.data(), (DWORD)bytes.size(), &written, nullptr) && written == bytes.size();
    CloseHandle(f);
    if (ok && MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
    DeleteFileW(tmp.c_str()); // a torn write never replaces the last good one
    return false;
}

int64_t Now() {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    return (int64_t)(((uint64_t)ft.dwHighDateTime << 32 | ft.dwLowDateTime) / 10000000ULL) - kUnixDiff;
}

uint64_t Hash(const void* data, size_t n) { // fnv-1a 64
    uint64_t h = 1469598103934665603ULL;
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 1099511628211ULL;
    return h;
}

bool StoreImage(Shelf::Work::Img& img, ShelfFile& out) {
    std::string png;
    if (img.dib) {
        if (!DibToPng(img.bytes, png)) return false;
        img.bytes.swap(png);
    }
    if (img.bytes.empty() || img.bytes.size() > kImageMax) return false;
    std::string blob;
    if (!Protect(img.bytes, blob)) return false;
    out.hash = Hash(img.bytes.data(), img.bytes.size());
    wchar_t leaf[48];
    swprintf_s(leaf, L"\\%016llx%08x%s", (unsigned long long)out.hash, (unsigned)GetTickCount(), kImgExt);
    out.path = ImageDir() + leaf;
    out.name = img.name;
    out.owned = true;
    SecureZeroMemory(img.bytes.data(), img.bytes.size());
    return WriteAtomic(out.path, blob);
}

bool LoadImage(const std::wstring& path, std::string& bytes) {
    std::string blob;
    return ReadAll(path, blob, kImageMax * 2) && Unprotect(blob, bytes);
}

bool ReadImage(HANDLE file, std::string& bytes) {
    std::string blob;
    return ReadOpen(file, blob, kImageMax * 2) && Unprotect(blob, bytes);
}

bool StoreText(const std::wstring& text, ShelfItem& out) {
    size_t head = HeadLen(text), bytes = text.size() * sizeof(wchar_t); // as it is, utf-16: what's pasted is what was copied, to the byte
    std::string plain((const char*)text.data(), bytes), blob;
    bool ok = Protect(plain, blob);
    SecureZeroMemory(plain.data(), plain.size());
    std::wstring dir = ImageDir();
    if (!ok || dir.empty()) return false;
    uint64_t hash = Hash(text.data(), bytes);
    wchar_t leaf[96];
    swprintf_s(leaf, kTextName, (unsigned long long)Hash(text.data(), head * sizeof(wchar_t)), (unsigned long long)hash, (unsigned long long)bytes, out.textCut ? 1u : 0u,
               (unsigned)GetTickCount());
    std::wstring path = dir + L"\\" + leaf;
    if (!WriteAtomic(path, blob)) return false;
    out.text = text.substr(0, head);
    out.textBlob = path;
    out.textBytes = bytes;
    out.textHash = hash;
    return true;
}

bool LoadText(const std::wstring& path, std::wstring& text) {
    std::string blob, plain;
    if (!ReadAll(path, blob, kTextFileMax) || !Unprotect(blob, plain)) return false;
    text.resize(plain.size() / sizeof(wchar_t));
    memcpy(text.data(), plain.data(), text.size() * sizeof(wchar_t));
    SecureZeroMemory(plain.data(), plain.size());
    return !text.empty();
}

bool Preview(const std::wstring& path, bool owned, UINT px, Shelf::Pixels& out) {
    if (!owned) return ShellThumb(path, px, out);
    std::string bytes;
    ComPtr<IWICImagingFactory> wic = Wic();
    ComPtr<IWICStream> keepStream;
    if (!wic || !LoadImage(path, bytes)) return false;
    ComPtr<IWICBitmapFrameDecode> fr = Frame(wic.Get(), bytes, keepStream);
    bool ok = fr && Pixels32(wic.Get(), fr.Get(), px, GUID_WICPixelFormat32bppPBGRA, out.w, out.h, out.px);
    SecureZeroMemory(bytes.data(), bytes.size());
    return ok;
}

uint64_t PicSize(HANDLE file, bool owned) {
    Opened o(file, owned);
    UINT w = 0, h = 0;
    return o.frame && SUCCEEDED(o.frame->GetSize(&w, &h)) ? (uint64_t)w * h : 0;
}

HGLOBAL PicDib(HANDLE file, bool owned, UINT maxPx) {
    Opened o(file, owned);
    UINT w = 0, h = 0;
    ComPtr<IWICBitmapSource> src = o.frame ? Fit(o.wic.Get(), o.frame.Get(), maxPx, GUID_WICPixelFormat32bppBGRA, w, h) : nullptr;
    if (!src) return nullptr;
    const size_t stride = (size_t)w * 4;
    std::vector<BYTE> strip(stride * (std::min)(h, kStripRows));
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + stride * h); // the one copy of the pixels there is: filled in place
    BYTE* p = mem ? (BYTE*)GlobalLock(mem) : nullptr;
    bool ok = p != nullptr;
    if (ok) {
        BITMAPINFOHEADER bi = {sizeof(BITMAPINFOHEADER), (LONG)w, (LONG)h, 1, 32, BI_RGB}; // bottom-up: what most apps expect from a paste
        bi.biSizeImage = (DWORD)(stride * h);
        memcpy(p, &bi, sizeof(bi));
        p += sizeof(bi);
        for (UINT y = 0; ok && y < h; y += kStripRows) {
            UINT rows = (std::min)(kStripRows, h - y);
            WICRect part = {0, (INT)y, (INT)w, (INT)rows};
            ok = SUCCEEDED(src->CopyPixels(&part, (UINT)stride, (UINT)(stride * rows), strip.data()));
            for (UINT i = 0; ok && i < rows; ++i) memcpy(p + stride * (h - 1 - y - i), strip.data() + stride * i, stride);
        }
        GlobalUnlock(mem);
    }
    if (ok) return mem;
    if (mem) GlobalFree(mem);
    return nullptr;
}

HGLOBAL PicPng(HANDLE file, bool owned, UINT maxPx) {
    char head[sizeof(kPngSign) - 1] = {}; // read first: the decoder has the file's place after that
    DWORD got = 0;
    bool png = !owned && SetFilePointerEx(file, {}, nullptr, FILE_BEGIN) && ReadFile(file, head, sizeof(head), &got, nullptr) && got == sizeof(head) && memcmp(head, kPngSign, sizeof(head)) == 0;
    Opened o(file, owned);
    UINT w = 0, h = 0;
    if (!o.frame || FAILED(o.frame->GetSize(&w, &h))) return nullptr;
    std::string raw;
    if ((std::max)(w, h) <= maxPx) { // a png that's small enough goes as it is: nothing to decode
        const std::string& bytes = owned ? o.bytes : raw;
        if (png && !ReadOpen(file, raw, kImageMax)) raw.clear(); // too long to be handed over whole: made smaller below
        if (bytes.size() > sizeof(kPngSign) && memcmp(bytes.data(), kPngSign, sizeof(kPngSign) - 1) == 0) return Block(bytes.data(), bytes.size());
    }
    ComPtr<IWICBitmapSource> src = Fit(o.wic.Get(), o.frame.Get(), maxPx, GUID_WICPixelFormat32bppBGRA, w, h);
    ComPtr<IStream> out = src ? EncodePng(o.wic.Get(), src.Get()) : nullptr;
    return out && Streamed(out.Get(), raw) ? Block(raw.data(), raw.size()) : nullptr;
}

std::wstring Serialize(const std::vector<ShelfItem>& items) {
    std::wstring body = std::wstring(kHeader) + L"\n";
    wchar_t num[64];
    for (const auto& it : items) {
        swprintf_s(num, L"%d\t%s\t%d\t%lld\t%06X\t", (int)it.kind, it.pinned ? L"p" : L"-", it.count, (long long)it.at, it.rgb & 0xFFFFFF);
        const std::wstring lead = L"I\t" + std::wstring(num) + Escape(it.note) + L"\t";
        body += lead + Escape(it.text);
        if (it.Long()) body += L"\t" + it.textBlob.substr(it.textBlob.find_last_of(L'\\') + 1); // only its start is in text
        body += L"\n";
        for (size_t i = 0; i < it.files.size(); ++i) {
            const ShelfFile& f = it.files[i];
            if (i && i % kLineFiles == 0) body += lead + L"\t\t" + kOnward + L"\n"; // no text, no text's file, the same card
            swprintf_s(num, L"%s%s\t%016llX\t", f.dir ? L"d" : L"", f.owned ? L"o" : f.dir ? L"" : L"-", (unsigned long long)f.hash);
            body += L"F\t" + std::wstring(num) + Escape(f.name) + L"\t" + Escape(f.path) + L"\n";
        }
    }
    return body;
}

bool Parse(const std::wstring& body, std::vector<ShelfItem>& out) {
    if (body.compare(0, wcslen(kHeader), kHeader) != 0) return false;
    bool first = true;
    Lines(body, [&](const std::wstring& line) {
        if (first) {
            first = false;
            return;
        }
        std::vector<std::wstring> f = Fields(line);
        if (f[0] == L"I" && f.size() >= 10 && f[9] == kOnward && !out.empty() && out.back().HasFiles()) return; // its files go on
        if (f[0] == L"I" && f.size() >= 8) {
            ShelfItem it;
            int kind = _wtoi(f[1].c_str());
            it.kind = kind >= 0 && kind < (int)ShelfKind::kCount ? (ShelfKind)kind : ShelfKind::Text;
            it.pinned = f[2] == L"p";
            it.count = (std::max)(1, _wtoi(f[3].c_str()));
            it.at = _wtoi64(f[4].c_str());
            it.rgb = (uint32_t)wcstoul(f[5].c_str(), nullptr, 16) & 0xFFFFFF;
            it.note = Unescape(f[6]).substr(0, Shelf::kNoteMax);
            it.text = Unescape(f[7]);
            if (f.size() >= 9 && !f[8].empty()) Attach(it, f[8]);
            out.push_back(std::move(it));
        } else if (f[0] == L"F" && f.size() >= 5 && !out.empty() && out.back().files.size() < Shelf::kStackMax) {
            ShelfFile sf;
            sf.dir = f[1].find(L'd') != std::wstring::npos;
            sf.owned = f[1].find(L'o') != std::wstring::npos;
            sf.hash = wcstoull(f[2].c_str(), nullptr, 16);
            sf.name = Unescape(f[3]);
            sf.path = Unescape(f[4]);
            if (!sf.path.empty()) out.back().files.push_back(std::move(sf));
        }
    });
    return true;
}

void ParseOld(const std::wstring& body, std::vector<ShelfItem>& out) {
    Lines(body, [&](const std::wstring& line) {
        if (line.size() < 3 || line[1] != L'\t') return;
        ShelfItem it;
        if (line[0] == L'F') {
            ShelfFile sf;
            sf.path = line.substr(2);
            sf.name = PathFindFileNameW(sf.path.c_str());
            it.files.push_back(std::move(sf));
        } else if (line[0] == L'T') {
            it.text = Unescape(line.substr(2));
        } else {
            return;
        }
        out.push_back(std::move(it)); // the file is newest first already
    });
}

}

void shelfio::Write(Shelf::Work& w) {
    static bool oldDue = false, told = false; // one writer at a time: the plain file still to go, and that a save failed
    for (;;) {
        std::unique_ptr<Shelf::Work::Draft> d;
        {
            std::lock_guard<std::mutex> g(w.lock);
            d = std::move(w.draft);
            if (!d) { // nothing newer came meanwhile: the thread is gone
                w.writing = false;
                w.wrote.notify_all();
                return;
            }
        }
        std::wstring dir = Dir(), text = Serialize(d->items);
        oldDue = oldDue || d->dropOld; // until a save succeeds
        d.reset();
        std::string body = Utf8(text), blob;
        SecureZeroMemory(text.data(), text.size() * sizeof(wchar_t));
        std::wstring().swap(text);
        bool ok = !dir.empty() && !body.empty() && body.size() < kFileMax && Protect(body, blob) && blob.size() <= kFileMax;
        SecureZeroMemory(body.data(), body.size());
        std::string().swap(body);
        if (asideDue && !noFile && SetAside(dir + kDatName)) asideDue = false;
        ok = ok && !noFile && !asideDue && WriteAtomic(dir + kDatName, blob);
        if (noFile) {
            if (!dir.empty()) DeleteFileW((dir + kDatName).c_str()); // switched off while this was on its way
        } else if (!ok) {
            OutputDebugStringW(L"[shelf] save failed\n");
            std::lock_guard<std::mutex> g(w.lock);
            if (!told) { // said once; it also makes the shelf try once more
                Shelf::Work::Stored s;
                s.news = L"The shelf couldn't be saved";
                w.stored.push_back(std::move(s));
                if (w.notify) PostMessageW(w.notify, w.msg, 0, 0);
            }
            told = true;
        } else {
            told = false;
            if (oldDue) oldDue = !DeleteFileW((dir + kOldName).c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND; // its plain text is now only in the encrypted file
        }
    }
}

void Shelf::Save(bool dropOld) {
    saveDue = false;
    if (!keep) return; // off: nothing of the shelf reaches the disk but the images it holds, encrypted, wiped at the next launch
    auto d = std::make_unique<Work::Draft>();
    d->items = items; // short strings, a long text's start only: a copy costs the ui thread next to nothing
    d->dropOld = dropOld;
    std::shared_ptr<Work> w = work;
    {
        std::lock_guard<std::mutex> g(w->lock);
        if (w->draft) d->dropOld = d->dropOld || w->draft->dropOld;
        w->draft.swap(d); // an older one still waiting isn't worth writing any more
        if (w->writing) return;
        w->writing = true;
    }
    try {
        std::thread([w] { shelfio::Write(*w); }).detach();
    } catch (...) {
        shelfio::Write(*w); // no thread to be had: late, but saved
    }
}

void Shelf::Load() {
    std::wstring dir = shelfio::Dir();
    if (dir.empty()) return;
    std::string blob, plain;
    std::vector<ShelfItem> got;
    bool migrated = false;
    const std::wstring dat = dir + kDatName;
    const bool exists = GetFileAttributesW(dat.c_str()) != INVALID_FILE_ATTRIBUTES;
    bool whole = shelfio::ReadAll(dat, blob, kFileMax);
    for (int i = 0; exists && !whole && i < kReadTries; ++i) {
        Sleep(kReadWaitMs);
        whole = shelfio::ReadAll(dat, blob, kFileMax);
    }
    if (exists && (!whole || !shelfio::Unprotect(blob, plain) || !shelfio::Parse(shelfio::Wide(plain), got))) { // its images stay too: they may be what someone wants back
        asideDue = !SetAside(dat);
        news = L"The saved shelf couldn't be read. It was set aside, not deleted";
        return;
    }
    if (whole) {
        SecureZeroMemory(plain.data(), plain.size());
        if (Newer(dat, dir + kOldName)) DeleteFileW((dir + kOldName).c_str()); // moved over, but the app ended before its plain text went
    } else if (shelfio::ReadAll(dir + kOldName, blob, kOldMax)) {
        shelfio::ParseOld(shelfio::Wide(blob), got); // the plain shelf of before, moved over once
        migrated = true;
    }
    Reunite(got);
    const std::wstring images = shelfio::ImageDir() + L"\\";
    const std::unordered_set<std::wstring> held = Names(shelfio::ImageDir()); // one look at the folder, not one for every card
    auto there = [&](const std::wstring& path) { // the shelf's own files only: they're on this disk
        return (path.compare(0, images.size(), images) == 0 && held.count(path.substr(images.size()))) || GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
    };
    std::unordered_set<std::wstring> owned, drops; // kept files and texts, and the folders of files that came as data
    int64_t now = shelfio::Now();
    for (auto& it : got) {
        std::vector<ShelfFile> files;
        for (auto& f : it.files) {
            if ((f.owned || shelfio::Held(f.path)) && !there(f.path)) continue; // the shelf's own, and gone: dropped quietly. anyone else's stays, the page finds out where it is
            f.dir = f.dir && !f.owned;
            if (f.name.empty()) f.name = PathFindFileNameW(f.path.c_str());
            files.push_back(std::move(f));
        }
        bool hadFiles = !it.files.empty();
        it.files = std::move(files);
        if (hadFiles && it.files.empty()) continue;
        if (migrated) { // the old file knew no kinds or times
            it.at = now;
            if (it.HasFiles()) it.kind = !it.files[0].dir && shelfkind::IsImageName(it.files[0].path) ? ShelfKind::Image : ShelfKind::File;
            else it.kind = shelfkind::Classify(it.text, it.rgb);
        }
        if (opts.clearStart && !it.Kept()) continue; // its owned images go with the sweep below
        it.id = nextId++;
        for (const auto& f : it.files) {
            if (f.owned) owned.insert(f.path);
            else if (shelfio::Held(f.path)) drops.insert(f.path.substr(0, f.path.find_last_of(L'\\')));
        }
        if (it.Long()) owned.insert(it.textBlob); // also when its file is gone: the card still says it was longer, and doesn't hand out the start as all of it
        items.push_back(std::move(it));
        if (migrated) LookAll(items.back()); // nor which of them were folders
    }
    if (!HasAside(dir)) {
        DeleteAll(shelfio::ImageDir(), L"*.img", &owned); // images no card holds any more
        DeleteAll(shelfio::ImageDir(), L"*.txt", &owned);
        WipeDirs(shelfio::FilesDir(), &drops);
    }
    if (migrated || opts.clearStart) Save(migrated);
}

void Shelf::SetKeep(bool on) {
    keep = on;
    noFile = !on; // before anything is deleted: a save under way sees it and cleans up after itself
    SaveNum(kKeepVal, on ? 1 : 0);
    if (on) {
        Save();
        return;
    }
    Purge();
    std::wstring dir = shelfio::Dir();
    if (dir.empty()) return;
    DeleteFileW((dir + kDatName).c_str()); // nothing of the shelf stays on disk
    DeleteAll(dir, kAsides);
    DeleteFileW((dir + kOldName).c_str());
}

void ShelfWipe() {
    std::wstring dir = shelfio::Dir();
    noFile = true; // a save may be on its way
    if (dir.empty()) return;
    DeleteFileW((dir + kDatName).c_str());
    DeleteFileW((dir + kDatName + std::wstring(L".tmp")).c_str());
    DeleteAll(dir, kAsides);
    DeleteFileW((dir + kOldName).c_str());
    WipeDirs(shelfio::FilesDir());
    RemoveDirectoryW(shelfio::FilesDir().c_str());
    DeleteAll(shelfio::ImageDir(), L"*");
    RemoveDirectoryW(shelfio::ImageDir().c_str());
    WipeTemp();
}

namespace shelfio {
void Sweep(bool images) { // at launch: last run's temp copies, and while not keeping, every image, long text and file it held
    WipeTemp();
    DeleteAll(ImageDir(), L"*.tmp"); // cut off while being written
    if (!images) return;
    DeleteAll(ImageDir(), L"*.img");
    DeleteAll(ImageDir(), L"*.txt");
    WipeDirs(FilesDir());
}
bool Kept() { return ReadNum(kKeepVal, 0) != 0; }
}

}
