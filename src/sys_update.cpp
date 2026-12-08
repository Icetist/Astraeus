#include "sys.h"

#include <bcrypt.h>
#include <shellapi.h>

#include <algorithm>
#include <cctype>
#include <cwctype>
#include <cstring>
#include <thread>
#include <vector>

#include "version.h"

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "version.lib")

namespace sys {
namespace {

constexpr wchar_t kLatest[] = L"https://api.github.com/repos/Icetist/Astraeus/releases/latest"; // public api, no token needed; only when the page below fails
constexpr wchar_t kLatestPage[] = L"https://github.com/Icetist/Astraeus/releases/latest"; // redirects to .../releases/tag/vX.Y.Z
constexpr wchar_t kTagPath[] = L"/releases/tag/";
constexpr size_t kPageMax = 256 * 1024; // a redirect has no real body; a page served instead stays bounded
constexpr char kAsset[] = "/Astraeus.exe"; // release asset the workflow uploads
constexpr char kHashAsset[] = "/Astraeus.exe.sha256"; // sha-256 of that exe, uploaded by the same workflow
constexpr size_t kMaxHashFile = 1024; // 64 hex chars plus maybe a filename
constexpr size_t kHexLen = 64; // sha-256 as hex
constexpr char kTrusted[] = "https://github.com/Icetist/Astraeus/releases/download/"; // assets must come from this repo's releases
constexpr size_t kMaxExe = 32u << 20; // refuse anything absurdly large
constexpr size_t kMinExe = 64u << 10; // or suspiciously small
constexpr wchar_t kKey[] = L"Software\\Astraeus";
constexpr wchar_t kDoneVal[] = L"UpdatedTo"; // last tag we installed, stops retry loops
constexpr int kTries = 4; // network blips are common right after wake/boot
constexpr DWORD kRetryMs = 30000;
constexpr wchar_t kStage[] = L"\\Astraeus.update.exe"; // the new version waits here under a plain exe name: the running copy is never renamed, which security tools read as a program hiding itself
constexpr wchar_t kPart[] = L".part"; // written here first, so a cut-off write never looks ready
constexpr wchar_t kOld[] = L"\\Astraeus.old"; // what updates before this one left behind
constexpr wchar_t kApplyArg[] = L"--apply "; // the staged copy, told which process to wait out
constexpr wchar_t kUpdatedArg[] = L"--updated"; // started by the staged copy once it took the exe's place
constexpr wchar_t kKeptArg[] = L"--kept"; // ...or once it couldn't: the old exe carries on, the stage goes
constexpr wchar_t kBootArg[] = L"--boot"; // passed along, so a start at sign-in still greets
constexpr DWORD kExitWaitMs = 20000; // the old copy closing its windows and devices
constexpr int kCopyTries = 25; // an exe can stay locked a moment after its process ends
constexpr DWORD kCopyGapMs = 200;

std::string JsonStr(const std::string& s, size_t key) { // string value after "key":
    size_t colon = s.find(':', key);
    size_t q = colon == std::string::npos ? colon : s.find('"', colon + 1);
    if (q == std::string::npos) return {};
    size_t e = s.find('"', q + 1);
    return e == std::string::npos ? std::string() : s.substr(q + 1, e - q - 1);
}

bool Above(const int v[3]) { // major.minor.patch vs compiled-in version
    const int cur[3] = {APP_VER_MAJOR, APP_VER_MINOR, APP_VER_PATCH};
    for (int k = 0; k < 3; ++k)
        if (v[k] != cur[k]) return v[k] > cur[k];
    return false;
}

bool Newer(const std::string& tag) { // "v2.3.1"
    int v[3] = {};
    int i = 0;
    for (char ch : tag) {
        if (std::isdigit(static_cast<unsigned char>(ch))) v[i] = v[i] * 10 + (ch - '0');
        else if (ch == '.' && ++i == 3) break; // ignore anything past patch
    }
    return Above(v);
}

bool NewerFile(const std::wstring& path) { // an exe's version resource
    DWORD zero = 0, n = GetFileVersionInfoSizeW(path.c_str(), &zero);
    if (!n) return false;
    std::vector<BYTE> buf(n);
    VS_FIXEDFILEINFO* fi = nullptr;
    UINT len = 0;
    if (!GetFileVersionInfoW(path.c_str(), 0, n, buf.data()) || !VerQueryValueW(buf.data(), L"\\", reinterpret_cast<void**>(&fi), &len) || !fi) return false;
    const int v[3] = {HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS), HIWORD(fi->dwFileVersionLS)};
    return Above(v);
}

std::wstring Widen(const std::string& s) { return std::wstring(s.begin(), s.end()); } // tags and urls are ascii

std::string AssetUrl(const std::string& body, const char* name) { // download url of the asset whose url ends with name
    const size_t n = std::strlen(name);
    for (size_t p = body.find("\"browser_download_url\""); p != std::string::npos; p = body.find("\"browser_download_url\"", p + 1)) {
        std::string u = JsonStr(body, p);
        if (u.size() > n && u.compare(u.size() - n, n, name) == 0) return u;
    }
    return {};
}

std::string Sha256Hex(const std::string& data) { // lowercase hex, empty on failure
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE h = nullptr;
    unsigned char digest[32];
    std::string hex;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0))) return hex;
    if (BCRYPT_SUCCESS(BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0)) &&
        BCRYPT_SUCCESS(BCryptHashData(h, reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())), static_cast<ULONG>(data.size()), 0)) &&
        BCRYPT_SUCCESS(BCryptFinishHash(h, digest, sizeof(digest), 0))) {
        static const char kHex[] = "0123456789abcdef";
        for (unsigned char b : digest) {
            hex += kHex[b >> 4];
            hex += kHex[b & 15];
        }
    }
    if (h) BCryptDestroyHash(h);
    BCryptCloseAlgorithmProvider(alg, 0);
    return hex;
}

std::string ParseHash(const std::string& file) { // first run of 64 hex chars, lowercased; empty if malformed
    std::string hex;
    for (char ch : file) {
        if (std::isxdigit(static_cast<unsigned char>(ch))) {
            hex += static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            if (hex.size() > kHexLen) return {}; // too long, not a sha-256
        } else if (!hex.empty()) {
            break; // hash ended, e.g. "<hash>  Astraeus.exe"
        }
    }
    return hex.size() == kHexLen ? hex : std::string();
}

std::wstring Done() {
    wchar_t v[64] = {};
    DWORD size = sizeof(v);
    if (RegGetValueW(HKEY_CURRENT_USER, kKey, kDoneVal, RRF_RT_REG_SZ, nullptr, v, &size) != ERROR_SUCCESS) return L"";
    return v;
}

void MarkDone(const std::wstring& tag) {
    RegSetKeyValueW(HKEY_CURRENT_USER, kKey, kDoneVal, REG_SZ, tag.c_str(), (DWORD)((tag.size() + 1) * sizeof(wchar_t)));
}

std::wstring SelfDir(std::wstring* exe = nullptr) {
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring path = self;
    if (exe) *exe = path;
    return path.substr(0, path.find_last_of(L'\\'));
}

bool Stage(const std::string& data) { // the new exe goes beside us; nothing running is touched
    const std::wstring stage = SelfDir() + kStage, part = stage + kPart;
    HANDLE f = CreateFileW(part.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false; // read-only folder, e.g. program files without admin
    DWORD put = 0;
    bool ok = WriteFile(f, data.data(), (DWORD)data.size(), &put, nullptr) && put == data.size() && FlushFileBuffers(f);
    CloseHandle(f);
    if (!ok || !MoveFileExW(part.c_str(), stage.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(part.c_str());
        return false;
    }
    return true;
}

bool Launch(const std::wstring& exe, const std::wstring& args) {
    return (INT_PTR)ShellExecuteW(nullptr, L"open", exe.c_str(), args.c_str(), nullptr, SW_SHOWNORMAL) > 32; // HINSTANCE is really an error code
}

constexpr wchar_t kUninstall[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall";
constexpr wchar_t kWingetEntry[] = L"Icetist.Astraeus_"; // winget names its entry <package id>_<source>
constexpr DWORD kKeyName = 256;

std::wstring RegText(HKEY key, const wchar_t* sub, const wchar_t* name) {
    wchar_t v[MAX_PATH] = {};
    DWORD size = sizeof(v);
    return RegGetValueW(key, sub, name, RRF_RT_REG_SZ, nullptr, v, &size) == ERROR_SUCCESS ? v : L"";
}

void SetText(HKEY key, const wchar_t* sub, const wchar_t* name, const std::wstring& v) {
    RegSetKeyValueW(key, sub, name, REG_SZ, v.c_str(), (DWORD)((v.size() + 1) * sizeof(wchar_t)));
}

void SyncWinget(const std::wstring& tag, const std::string& hash) { // installed by winget: tell it the new version and file, or it thinks we're stale or tampered with
    HKEY root;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kUninstall, 0, KEY_READ | KEY_SET_VALUE, &root) != ERROR_SUCCESS) return;
    std::wstring exe, dir = SelfDir(&exe);
    const std::wstring ver = tag.size() > 1 && tag[0] == L'v' ? tag.substr(1) : tag;
    wchar_t name[kKeyName];
    for (DWORD i = 0, n = kKeyName; RegEnumKeyExW(root, i, name, &n, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS; ++i, n = kKeyName) {
        if (wcsncmp(name, kWingetEntry, wcslen(kWingetEntry)) != 0) continue;
        std::wstring loc = RegText(root, name, L"InstallLocation");
        while (!loc.empty() && loc.back() == L'\\') loc.pop_back();
        if (_wcsicmp(loc.c_str(), dir.c_str()) != 0 && _wcsicmp(RegText(root, name, L"PortableTargetFullPath").c_str(), exe.c_str()) != 0) continue; // another copy, not this one
        SetText(root, name, L"DisplayVersion", ver);
        std::wstring had = RegText(root, name, L"SHA256");
        if (had.empty()) continue;
        std::wstring sum(hash.begin(), hash.end());
        if (std::any_of(had.begin(), had.end(), [](wchar_t ch) { return ch >= L'A' && ch <= L'F'; })) // keep winget's casing
            for (auto& ch : sum) ch = (wchar_t)std::towupper(ch);
        SetText(root, name, L"SHA256", sum);
    }
    RegCloseKey(root);
}

}

struct Updater::Impl {
    std::thread th;
    std::atomic<bool> busy{false}, stop{false};
    std::atomic<bool> manual{false}; // someone pressed check: answer even if there's nothing new, and don't make them wait on retries
    std::atomic<void*> req{nullptr}; // live http handle, closed to cancel
    std::wstring tag; // installed version, read by ui after the post

    ~Impl() {
        detail::HttpCancel(stop, req);
        if (th.joinable()) th.join();
    }

    void Wait(DWORD ms) { // sleep that wakes early on shutdown
        for (DWORD t = 0; t < ms && !stop.load(); t += 100) ::Sleep(100);
    }

    bool Get(const wchar_t* url, std::string& out, size_t max, std::wstring* redirect = nullptr) { // retried get
        const bool quick = manual.load();
        for (int i = 0; i < (quick ? 2 : kTries) && !stop.load(); ++i) {
            if (i) Wait(quick ? 1500 : kRetryMs);
            if (detail::HttpGet(url, out, stop, req, max, redirect)) return true;
        }
        return false;
    }

    std::string PageTag() { // the newest tag, from where the latest-release page points: no api, so no 60-an-hour limit shared by everyone behind one address
        std::string page;
        std::wstring where;
        if (!Get(kLatestPage, page, kPageMax, &where)) return {};
        size_t p = where.find(kTagPath);
        if (p == std::wstring::npos) return {};
        std::string t;
        for (wchar_t ch : where.substr(p + wcslen(kTagPath))) {
            if (!(iswalnum(ch) || ch == L'.' || ch == L'-' || ch == L'_')) return {}; // a tag is plain; anything else isn't one to put in a url
            t += (char)ch;
        }
        return t;
    }

    Updater::Result Fetch(HWND notify, UINT msg) {
        std::string t = PageTag(), url, hashUrl, body;
        if (!t.empty()) {
            url = kTrusted + t + kAsset;
            hashUrl = kTrusted + t + kHashAsset;
        } else { // the page didn't answer: the api, as before
            if (!Get(kLatest, body, 256 * 1024)) return Online() ? Updater::kFailed : Updater::kOffline; // github out of reach, or no network at all: the next scheduled check retries
            size_t k = body.find("\"tag_name\"");
            t = k == std::string::npos ? "" : JsonStr(body, k);
            if (t.empty()) return Updater::kFailed;
            url = AssetUrl(body, kAsset), hashUrl = AssetUrl(body, kHashAsset);
        }
        if (!Newer(t)) return Updater::kCurrent;
        if (!manual.load() && Widen(t) == Done()) return Updater::kFailed; // this tag was already tried on its own; a press tries again
        if (url.empty() || hashUrl.empty()) return Updater::kCurrent; // still building, or a release without a published hash: never install unverified
        if (url.rfind(kTrusted, 0) != 0 || hashUrl.rfind(kTrusted, 0) != 0) return Updater::kFailed; // https, this repo only
        tag = Widen(t); // the menu can say what it's fetching
        if (manual.load() && IsWindow(notify)) PostMessageW(notify, msg, Updater::kDownloading, 0);
        std::string sum;
        if (!Get(Widen(hashUrl).c_str(), sum, kMaxHashFile)) return Updater::kFailed;
        const std::string want = ParseHash(sum);
        if (want.empty()) return Updater::kUnverified;
        std::string exe;
        if (!Get(Widen(url).c_str(), exe, kMaxExe)) return Online() ? Updater::kFailed : Updater::kOffline;
        if (exe.size() < kMinExe || exe[0] != 'M' || exe[1] != 'Z') return Updater::kUnverified; // must look like a windows exe
        if (Sha256Hex(exe) != want) { // corrupted or tampered download: not marked done, so the next check retries
            OutputDebugStringW(L"[sys] update rejected: sha-256 mismatch\n");
            return Updater::kUnverified;
        }
        MarkDone(Widen(t)); // once only, even if staging fails
        if (!Stage(exe)) return Updater::kFailed;
        SyncWinget(Widen(t), want);
        return Updater::kInstalled;
    }
};

Updater::Updater() = default;
Updater::~Updater() = default;

void Updater::Check(HWND notify, UINT msg, bool manual) {
    try {
        if (!impl) impl = std::make_unique<Impl>();
        if (manual) impl->manual.store(true); // a check already underway answers this press too
        if (impl->busy.exchange(true)) return; // one check at a time
        if (impl->th.joinable()) impl->th.join();
        impl->th = std::thread([p = impl.get(), notify, msg] {
            Result r = kFailed;
            try {
                r = p->Fetch(notify, msg);
            } catch (...) {
                OutputDebugStringW(L"[sys] update check failed\n");
            }
            bool asked = p->manual.exchange(false);
            p->busy.store(false);
            if ((r == kInstalled || asked) && !p->stop.load() && IsWindow(notify)) PostMessageW(notify, msg, r, 0); // ui restarts when idle
        });
    } catch (...) {
        if (impl) impl->busy.store(false);
    }
}

std::wstring Updater::Applied() const { return impl ? impl->tag : L""; }

bool StartUpdate(bool boot) { // the staged copy starts and waits for us to quit before taking our place
    std::wstring args = kApplyArg + std::to_wstring(GetCurrentProcessId());
    if (boot) args += std::wstring(L" ") + kBootArg;
    return Launch(SelfDir() + kStage, args);
}

bool ApplyUpdate(const wchar_t* line) {
    const wchar_t* at = wcsstr(line, kApplyArg);
    if (!at) return false;
    std::wstring self, dir = SelfDir(&self);
    if (_wcsicmp(self.c_str(), (dir + kStage).c_str()) != 0) return true; // only the staged copy does this; anything else asked to just leaves
    std::wstring target = dir + L"\\Astraeus.exe";
    if (HANDLE old = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, wcstoul(at + wcslen(kApplyArg), nullptr, 10))) {
        wchar_t path[MAX_PATH];
        DWORD size = MAX_PATH;
        if (QueryFullProcessImageNameW(old, 0, path, &size)) {
            std::wstring p = path;
            if (_wcsicmp(p.substr(0, p.find_last_of(L'\\')).c_str(), dir.c_str()) == 0) target = p; // whatever the old copy is called, but only ever in our own folder: the id may already be someone else's
        }
        WaitForSingleObject(old, kExitWaitMs);
        CloseHandle(old);
    }
    bool ok = false;
    for (int i = 0; i < kCopyTries && !(ok = CopyFileW(self.c_str(), target.c_str(), FALSE) != FALSE); ++i) ::Sleep(kCopyGapMs);
    std::wstring args = ok ? kUpdatedArg : kKeptArg;
    if (wcsstr(line, kBootArg)) args += std::wstring(L" ") + kBootArg;
    Launch(target, args);
    return true;
}

bool HandOffUpdate(const wchar_t* line) { // staged by a session that ended before its restart
    if (wcsstr(line, kUpdatedArg) || wcsstr(line, kKeptArg)) return false; // just came from it
    const std::wstring stage = SelfDir() + kStage;
    if (GetFileAttributesW(stage.c_str()) == INVALID_FILE_ATTRIBUTES) return false;
    if (!NewerFile(stage)) { // already this new or newer, e.g. winget got there first
        DeleteFileW(stage.c_str());
        return false;
    }
    return StartUpdate(wcsstr(line, kBootArg) != nullptr);
}

bool FinishUpdate(const wchar_t* line) { // run at launch: remove what an update left, true if we were just updated
    const std::wstring dir = SelfDir(), stage = dir + kStage, old = dir + kOld;
    bool updated = wcsstr(line, kUpdatedArg) != nullptr;
    if (updated || wcsstr(line, kKeptArg))
        for (int i = 0; i < kCopyTries && !DeleteFileW(stage.c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND; ++i) ::Sleep(kCopyGapMs); // the staged copy may still be exiting
    DeleteFileW((stage + kPart).c_str()); // a write cut off midway
    if (GetFileAttributesW(old.c_str()) != INVALID_FILE_ATTRIBUTES) { // the way updates went before
        for (int i = 0; i < 10 && !DeleteFileW(old.c_str()); ++i) ::Sleep(200); // old process may still be exiting
        updated = true;
    }
    return updated;
}

}
