// The shelf's zips, written here rather than by windows: names in any language survive, small files are compressed on every
// core at once while one thread writes them out in order, big ones stream through, and what's already packed (photos, video,
// other archives) is stored as it is instead of being squeezed for nothing. Zip64 past 4 GB or 65535 entries.
#include "filejob_impl.h"

#include <algorithm>
#include <condition_variable>
#include <cstring>
#include <thread>

#include "deflate.h"
#include "mem.h"

namespace sys::filejob {

namespace {

constexpr uint64_t kInMemory[] = {16ull << 20, 8ull << 20, 4ull << 20}; // by mem::Level: a file up to this is compressed whole, beside others; a bigger one streams
constexpr uint64_t kAhead[] = {128ull << 20, 48ull << 20, 16ull << 20}; // by mem::Level: read and compressed but not yet written, at most
constexpr size_t kRead = 1u << 20;
constexpr size_t kOutBuf = 4u << 20;
constexpr size_t kProbe = 256 * 1024; // a big file's start, compressed as a test
constexpr double kWorthIt = 0.97; // smaller than this or it's stored
constexpr uint32_t k32 = 0xFFFFFFFFu;
constexpr uint64_t kZip64At = 0xFFFF0000ull; // sizes from here get zip64 fields: deflate can grow a file a little
constexpr uint16_t kVersion = 20, kVersion64 = 45, kUtf8 = 0x0800, kStored = 0, kDeflated = 8;
constexpr uint16_t kDosEpoch = 0x21; // 1980-01-01, for anything older
constexpr DWORD kDosDir = 0x10, kDosFile = 0x20;
const wchar_t* const kPacked[] = {L"jpg", L"jpeg", L"png", L"gif", L"webp", L"heic", L"heif", L"avif", L"jxl", L"mp4", L"m4v", L"mov", L"mkv", L"webm",
                                  L"avi", L"wmv", L"mp3", L"m4a", L"aac", L"ogg", L"opus", L"flac", L"wma", L"zip", L"7z", L"rar", L"gz", L"tgz",
                                  L"bz2", L"xz", L"zst", L"cab", L"docx", L"xlsx", L"pptx", L"odt", L"ods", L"odp", L"epub", L"jar", L"apk", L"appx",
                                  L"msix", L"nupkg", L"woff", L"woff2"};

bool Packed(const std::wstring& name) {
    size_t dot = name.find_last_of(L'.');
    if (dot == std::wstring::npos) return false;
    std::wstring ext = name.substr(dot + 1);
    return std::any_of(std::begin(kPacked), std::end(kPacked), [&](const wchar_t* e) { return _wcsicmp(ext.c_str(), e) == 0; });
}

void Le(std::string& s, uint64_t v, int bytes) {
    for (int i = 0; i < bytes; ++i) s.push_back((char)(uint8_t)(v >> (8 * i)));
}

std::string Utf8(const std::wstring& w) {
    std::string s;
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    s.resize((size_t)(std::max)(n, 0));
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

struct Entry {
    std::string name; // utf-8, forward slashes, a folder's ending in one
    uint16_t time = 0, date = kDosEpoch, method = kStored;
    uint32_t crc = 0, attrs = kDosFile;
    uint64_t packed = 0, size = 0, offset = 0;
    bool wide = false; // zip64 fields in its local header
};

void Dos(const FILETIME& ft, Entry& e) {
    FILETIME local;
    WORD d = 0, t = 0;
    if (FileTimeToLocalFileTime(&ft, &local) && FileTimeToDosDateTime(&local, &d, &t) && d >= kDosEpoch) e.date = d, e.time = t;
}

struct Out { // buffered writes, and a header written already patched in place
    HANDLE h = INVALID_HANDLE_VALUE;
    std::string buf;
    uint64_t at = 0; // where buf starts in the file
    DWORD err = 0;
    uint64_t Pos() const { return at + buf.size(); }
    void Raw(const char* p, size_t n) {
        while (n && !err) {
            DWORD w = 0, k = (DWORD)(std::min)(n, (size_t)1 << 30);
            if (!WriteFile(h, p, k, &w, nullptr)) err = GetLastError();
            p += w;
            n -= w;
        }
    }
    void Flush() {
        Raw(buf.data(), buf.size());
        at += buf.size();
        buf.clear();
    }
    void Put(const void* p, size_t n) {
        buf.append((const char*)p, n);
        if (buf.size() >= kOutBuf) Flush();
    }
    void Put(const std::string& s) { Put(s.data(), s.size()); }
    void Patch(uint64_t pos, const std::string& s) {
        if (pos >= at) {
            memcpy(buf.data() + (pos - at), s.data(), s.size());
            return;
        }
        Flush();
        LARGE_INTEGER to = {}, back = {};
        to.QuadPart = (LONGLONG)pos;
        back.QuadPart = (LONGLONG)at;
        SetFilePointerEx(h, to, nullptr, FILE_BEGIN);
        Raw(s.data(), s.size());
        SetFilePointerEx(h, back, nullptr, FILE_BEGIN);
    }
};

std::string Sizes(const Entry& e) { // crc and both sizes, as the local header has them
    std::string s;
    Le(s, e.crc, 4);
    Le(s, e.wide ? k32 : e.packed, 4);
    Le(s, e.wide ? k32 : e.size, 4);
    return s;
}

std::string Local(const Entry& e) {
    std::string s;
    Le(s, 0x04034b50, 4);
    Le(s, e.wide ? kVersion64 : kVersion, 2);
    Le(s, kUtf8, 2);
    Le(s, e.method, 2);
    Le(s, e.time, 2);
    Le(s, e.date, 2);
    s += Sizes(e);
    Le(s, e.name.size(), 2);
    Le(s, e.wide ? 20 : 0, 2);
    s += e.name;
    if (e.wide) {
        Le(s, 0x0001, 2);
        Le(s, 16, 2);
        Le(s, e.size, 8);
        Le(s, e.packed, 8);
    }
    return s;
}

std::string Central(const Entry& e) {
    bool wide = e.wide || e.packed >= k32 || e.size >= k32 || e.offset >= k32;
    std::string s;
    Le(s, 0x02014b50, 4);
    Le(s, kVersion64, 2);
    Le(s, wide ? kVersion64 : kVersion, 2);
    Le(s, kUtf8, 2);
    Le(s, e.method, 2);
    Le(s, e.time, 2);
    Le(s, e.date, 2);
    Le(s, e.crc, 4);
    Le(s, wide ? k32 : e.packed, 4);
    Le(s, wide ? k32 : e.size, 4);
    Le(s, e.name.size(), 2);
    Le(s, wide ? 28 : 0, 2);
    Le(s, 0, 2); // comment
    Le(s, 0, 2); // disk
    Le(s, 0, 2); // internal attributes
    Le(s, e.attrs, 4);
    Le(s, wide ? k32 : e.offset, 4);
    s += e.name;
    if (wide) {
        Le(s, 0x0001, 2);
        Le(s, 24, 2);
        Le(s, e.size, 8);
        Le(s, e.packed, 8);
        Le(s, e.offset, 8);
    }
    return s;
}

HANDLE OpenRead(const std::wstring& path) {
    return CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
}

DWORD ReadWhole(const std::wstring& path, uint64_t size, std::string& out) {
    HANDLE h = OpenRead(path);
    if (h == INVALID_HANDLE_VALUE) return GetLastError();
    out.resize((size_t)size);
    size_t got = 0;
    DWORD err = 0;
    while (got < out.size()) {
        DWORD n = 0;
        if (!ReadFile(h, out.data() + got, (DWORD)(std::min)(out.size() - got, kRead * 8), &n, nullptr)) {
            err = GetLastError();
            break;
        }
        if (!n) break;
        got += n;
    }
    CloseHandle(h);
    out.resize(got); // shrank since it was listed: what's there is what goes in
    return err;
}

struct Packet { // a small file, read and compressed off the writing thread
    std::string data;
    uint32_t crc = 0;
    uint16_t method = kStored;
    uint64_t size = 0;
    DWORD err = 0;
    bool ready = false;
};

void Squeeze(const Item& it, Packet& p) {
    std::string raw;
    p.err = ReadWhole(it.src, it.size, raw);
    if (p.err) return;
    p.size = raw.size();
    p.crc = deflate::Crc(0, raw.data(), raw.size());
    if (!Packed(it.rel) && !raw.empty()) {
        deflate::Encoder enc;
        enc.Put((const uint8_t*)raw.data(), raw.size(), true, p.data);
        if (p.data.size() < raw.size()) {
            p.method = kDeflated;
            return;
        }
    }
    p.data = std::move(raw);
    p.method = kStored;
}

DWORD Stream(const Item& it, Entry& e, Out& out, FileJob::Run& r) { // a big file through the writer itself
    HANDLE h = OpenRead(it.src);
    if (h == INVALID_HANDLE_VALUE) return GetLastError();
    std::string chunk(kRead, '\0'), packed;
    DWORD n = 0, err = 0;
    bool squeeze = !Packed(it.rel);
    if (squeeze && ReadFile(h, chunk.data(), (DWORD)kProbe, &n, nullptr) && n) { // a sample first: random-looking data is stored at full speed
        deflate::Encoder probe;
        probe.Put((const uint8_t*)chunk.data(), n, true, packed);
        squeeze = packed.size() < n * kWorthIt;
        packed.clear();
        LARGE_INTEGER zero = {};
        SetFilePointerEx(h, zero, nullptr, FILE_BEGIN);
    }
    e.method = squeeze ? kDeflated : kStored;
    e.wide = it.size >= kZip64At;
    e.offset = out.Pos();
    out.Put(Local(e));
    deflate::Encoder enc;
    uint64_t size = 0, written = 0;
    uint32_t crc = 0;
    for (;;) {
        if (r.Stop()) {
            err = ERROR_CANCELLED;
            break;
        }
        if (!ReadFile(h, chunk.data(), (DWORD)kRead, &n, nullptr)) {
            err = GetLastError();
            break;
        }
        bool last = n < kRead;
        crc = deflate::Crc(crc, chunk.data(), n);
        size += n;
        if (squeeze) {
            enc.Put((const uint8_t*)chunk.data(), n, last, packed);
            out.Put(packed);
            written += packed.size();
            packed.clear();
        } else {
            out.Put(chunk.data(), n);
            written += n;
        }
        r.bytes += n;
        r.Tell();
        if (last) break;
    }
    CloseHandle(h);
    if (err) return err;
    if (!e.wide && (size >= k32 || written >= k32)) return ERROR_FILE_TOO_LARGE; // grew past 4 GB since it was listed
    e.crc = crc;
    e.size = size;
    e.packed = written;
    out.Patch(e.offset + 14, Sizes(e));
    if (e.wide) {
        std::string w;
        Le(w, e.size, 8);
        Le(w, e.packed, 8);
        out.Patch(e.offset + 30 + e.name.size() + 4, w);
    }
    return out.err;
}

}

void Zip(FileJob::Run& r, const FileJob::Spec& s) {
    std::vector<Item> items = List(s.from, r);
    if (items.empty() || r.Stop()) return;
    std::wstring stem = Leaf(s.from[0]);
    size_t dot = stem.find_last_of(L'.');
    if (dot != std::wstring::npos && dot > 0 && !(items[0].dir)) stem.resize(dot);
    std::wstring path = Free(s.to, stem + L".zip");
    Out out;
    out.h = path.empty() ? INVALID_HANDLE_VALUE : CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (out.h == INVALID_HANDLE_VALUE) {
        r.Fail(stem + L".zip: " + (path.empty() ? std::wstring(L"no free name for it there") : Why(GetLastError())));
        return;
    }
    r.Doing(Leaf(path));
    const mem::Level level = mem::Now(); // once: the whole job keeps to it
    const uint64_t inMemory = kInMemory[level], mostAhead = kAhead[level];
    std::vector<Entry> done;
    std::vector<const Item*> small, big;
    for (const auto& it : items) {
        Entry e;
        e.name = Utf8(it.rel);
        std::replace(e.name.begin(), e.name.end(), '\\', '/');
        Dos(it.written, e);
        if (!it.dir) {
            (it.size <= inMemory ? small : big).push_back(&it);
            continue;
        }
        e.name += '/';
        e.attrs = kDosDir;
        e.offset = out.Pos();
        out.Put(Local(e));
        done.push_back(std::move(e));
    }

    std::vector<Packet> packets(small.size());
    std::mutex m;
    std::condition_variable cv;
    size_t next = 0, writing = 0;
    uint64_t ahead = 0;
    bool quit = false;
    auto work = [&] {
        for (;;) {
            size_t i;
            {
                std::unique_lock<std::mutex> g(m);
                cv.wait(g, [&] { return quit || next >= small.size() || ahead < mostAhead || next == writing; }); // never so far ahead that memory runs away
                if (quit || next >= small.size()) return;
                i = next++;
                ahead += small[i]->size;
            }
            Squeeze(*small[i], packets[i]);
            std::lock_guard<std::mutex> g(m);
            packets[i].ready = true;
            cv.notify_all();
        }
    };
    unsigned workers = Workers(Spinning(s.from[0]));
    std::vector<std::thread> pool;
    for (unsigned k = 0; k < workers && k < small.size(); ++k) pool.emplace_back(work);
    for (; writing < small.size(); ++writing) {
        Packet& p = packets[writing];
        {
            std::unique_lock<std::mutex> g(m);
            cv.wait(g, [&] { return p.ready || r.Stop(); });
        }
        if (r.Stop()) break;
        const Item& it = *small[writing];
        r.Doing(Leaf(it.rel));
        if (p.err) {
            r.Fail(Leaf(it.rel) + L": " + Why(p.err));
        } else {
            Entry e;
            e.name = Utf8(it.rel);
            std::replace(e.name.begin(), e.name.end(), '\\', '/');
            Dos(it.written, e);
            e.method = p.method;
            e.crc = p.crc;
            e.size = p.size;
            e.packed = p.data.size();
            e.offset = out.Pos();
            out.Put(Local(e));
            out.Put(p.data);
            done.push_back(std::move(e));
        }
        std::string().swap(p.data);
        {
            std::lock_guard<std::mutex> g(m);
            ahead -= it.size;
            cv.notify_all();
        }
        r.bytes += it.size;
        ++r.files;
        r.Tell();
        if (out.err) break;
    }
    {
        std::lock_guard<std::mutex> g(m);
        quit = true;
        cv.notify_all();
    }
    for (auto& t : pool) t.join();

    for (const Item* it : big) {
        if (r.Stop() || out.err) break;
        r.Doing(Leaf(it->rel));
        Entry e;
        e.name = Utf8(it->rel);
        std::replace(e.name.begin(), e.name.end(), '\\', '/');
        Dos(it->written, e);
        uint64_t before = out.Pos();
        if (DWORD err = Stream(*it, e, out, r)) {
            if (err == ERROR_CANCELLED) break;
            r.Fail(Leaf(it->rel) + L": " + Why(err));
            if (out.Pos() != before) break; // half an entry is in the file: it can't be taken back
        } else {
            done.push_back(std::move(e));
        }
        ++r.files;
    }

    uint64_t dir = out.Pos();
    for (const Entry& e : done) out.Put(Central(e));
    uint64_t dirSize = out.Pos() - dir;
    bool wide = done.size() >= 0xFFFF || dir >= k32 || dirSize >= k32;
    std::string end;
    if (wide) {
        uint64_t at = out.Pos();
        Le(end, 0x06064b50, 4);
        Le(end, 44, 8);
        Le(end, kVersion64, 2);
        Le(end, kVersion64, 2);
        Le(end, 0, 4);
        Le(end, 0, 4);
        Le(end, done.size(), 8);
        Le(end, done.size(), 8);
        Le(end, dirSize, 8);
        Le(end, dir, 8);
        Le(end, 0x07064b50, 4);
        Le(end, 0, 4);
        Le(end, at, 8);
        Le(end, 1, 4);
    }
    Le(end, 0x06054b50, 4);
    Le(end, 0, 4);
    Le(end, wide ? 0xFFFF : done.size(), 2);
    Le(end, wide ? 0xFFFF : done.size(), 2);
    Le(end, wide ? k32 : dirSize, 4);
    Le(end, wide ? k32 : dir, 4);
    Le(end, 0, 2);
    out.Put(end);
    out.Flush();
    DWORD err = out.err;
    CloseHandle(out.h);
    if (r.Stop() || err) {
        DeleteFileW(path.c_str()); // half a zip is worse than none
        if (err) r.Fail(Leaf(path) + L": " + Why(err));
        return;
    }
    r.Made(path);
}

}
