// Games are found the way their launchers left them: steam's library folders and app manifests, epic's install manifests, gog's
// registry entries, the folders the xbox app and riot install into, and windows' own record of programs it took for games.
// A running program is a game when it lives under one of those install folders, so a windowed game counts as much as a fullscreen one.
#include "games.h"

#include <algorithm>
#include <cstdio>
#include <cwchar>
#include <cwctype>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#pragma comment(lib, "version.lib")

namespace sys::games {
namespace {

constexpr size_t kMaxFile = 4u << 20; // a manifest is a few kilobytes; anything huge isn't one
constexpr int kCoverDepth = 3; // steam keeps a game's art a folder or two down
constexpr const wchar_t* kSourceNames[kSourceCount] = {L"Steam", L"Epic Games", L"GOG", L"Ubisoft Connect", L"Microsoft Store", L"Riot Games", L"Windows", L"Recognised", L"Added by you"};
constexpr const wchar_t* kHelperEnds[] = {L"setup", L"installer", L"updater", L"reporter", L"overlay"}; // only as the name's last word: inside one it may be a game's title
constexpr wchar_t kCrash[] = L"crash";
constexpr const wchar_t* kCrashTools[] = {L"handler", L"report", L"pad", L"sender", L"dump"}; // crash alone is in many a game's name: one of these after it makes it a tool
constexpr const wchar_t* kHelpers[] = {L"unins", L"redist", L"anticheat", L"battleye", L"beservice", L"cefprocess", L"webhelper", L"gameoverlayui"}; // programs that ship beside a game and aren't it. a launcher isn't here: a game may be called one, and its own launcher just opens the session early
constexpr const wchar_t* kEngineFiles[] = {L"UnityPlayer.dll", L"GameAssembly.dll", L"steam_api64.dll", L"steam_api.dll", L"EOSSDK-Win64-Shipping.dll", L"Galaxy64.dll", L"Galaxy.dll"}; // beside a program: an engine's runtime or a store's game add-in, which only games ship
constexpr const wchar_t* kUnrealTail = L"-shipping.exe"; // how unreal names a finished game's program
constexpr const wchar_t* kJavaFiles[] = {L"javaw.exe", L"java.exe"};
constexpr const wchar_t* kGameWindows[] = {L"GLFW30", L"LWJGL"}; // the window a java game opens: minecraft and all that's built on it
constexpr const wchar_t* kNotGames[] = {L"\\windows\\", L"\\microsoft\\edge", L"\\google\\chrome", L"\\mozilla firefox\\"}; // never sniffed, whatever sits beside them
constexpr const wchar_t* kNotGameDirs[] = {L"client", L"gamesave"}; // riot's launcher, the xbox app's saves
constexpr const wchar_t* kSteamTools[] = {L"steamworks common", L"steam linux runtime", L"proton ", L"steamvr"}; // in the library, never played
constexpr const wchar_t* kNotGameFiles[] = { // lowercase file names of programs that fill a screen and are never played: browsers, players, painting and slides
    L"chrome.exe", L"msedge.exe", L"firefox.exe", L"opera.exe", L"brave.exe", L"vivaldi.exe", L"iexplore.exe", L"librewolf.exe", L"waterfox.exe", L"arc.exe",
    L"vlc.exe", L"mpc-hc.exe", L"mpc-hc64.exe", L"mpc-be.exe", L"mpc-be64.exe", L"potplayer.exe", L"potplayer64.exe", L"potplayermini.exe", L"potplayermini64.exe", L"mpv.exe",
    L"wmplayer.exe", L"spotify.exe", L"kodi.exe", L"plex.exe", L"video.ui.exe", L"microsoft.media.player.exe",
    L"mspaint.exe", L"krita.exe", L"photoshop.exe", L"clipstudiopaint.exe", L"paintdotnet.exe", L"blender.exe", L"inkscape.exe", L"powerpnt.exe"};
constexpr const wchar_t* kRecorderWords[] = {L"screen record", L"screen capture", L"recorder", L"broadcast"}; // in what a program calls itself: a recorder, whatever its file is named
constexpr const wchar_t* kSteamGameTypes[] = {L"game", L"demo", L"beta"}; // steam's own word for an app that's played; any other it names is a tool, a soundtrack or a video
constexpr uint32_t kSteamNotGames[] = {228980, 1007, 1070560, 1391110, 1628350, 250820, 1493710, 2180100, 431960, 365670, 993090, 388080}; // redistributables, runtimes, proton, vr, wallpapers, a 3d suite and two window tools: when steam's own record can't be read
constexpr uint32_t kAppInfo27 = 0x07564427, kAppInfo28 = 0x07564428, kAppInfo29 = 0x07564429; // appinfo.vdf's versions: 28 adds a hash, 29 a table of key names
constexpr uint32_t kMaxAppEntry = 16u << 20; // one app's record is kilobytes: more is a broken file
constexpr uint32_t kMaxKeyNames = 1u << 20;
constexpr size_t kMaxKeyTable = 32u << 20;
constexpr size_t kEntryHead = 40, kEntryHash = 20; // state, time, token, text hash and change number before an app's keys; a binary hash too from 28 on
constexpr int kMaxKvDepth = 32;
constexpr unsigned char kKvSection = 0x00, kKvString = 0x01, kKvInt = 0x02, kKvFloat = 0x03, kKvPtr = 0x04, kKvColor = 0x06, kKvU64 = 0x07, kKvEnd = 0x08, kKvI64 = 0x0A;
constexpr size_t kMaxGamingRoot = 64u << 10; // the xbox app's note of its folder on a drive: a few dozen bytes
constexpr char kGamingRootMagic[] = "RGBX";
constexpr size_t kGamingRootHead = 8; // the magic and a count, then the folders as utf-16
constexpr size_t kMaxWatched = 60; // one wait takes 64 handles, the scan's thread needs a few of its own

void Say(const wchar_t* step, HRESULT hr) { // a step that failed and was passed over: left in the debug output, never silent
    wchar_t line[200];
    swprintf_s(line, L"[games] %s failed (0x%08lX)\n", step, (unsigned long)hr);
    OutputDebugStringW(line);
}

std::wstring Wide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

std::wstring ReadFile(const std::wstring& path) { // utf-8 text, whole; empty if missing or absurd
    std::ifstream f(path.c_str(), std::ios::binary);
    if (!f) return {};
    std::string s((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return s.size() > kMaxFile ? std::wstring() : Wide(s);
}

std::wstring Quoted(const std::wstring& text, const wchar_t* key, size_t from = 0, size_t* next = nullptr) { // the quoted value after "key", in valve's files and json alike; \\ and \" undone
    std::wstring want = std::wstring(L"\"") + key + L"\"";
    size_t at = text.find(want, from);
    if (at == std::wstring::npos) return {};
    size_t q = text.find(L'"', at + want.size());
    if (q == std::wstring::npos) return {};
    std::wstring out;
    size_t i = q + 1;
    for (; i < text.size() && text[i] != L'"'; ++i) {
        if (text[i] == L'\\' && i + 1 < text.size()) ++i; // the next one as it is
        out += text[i];
    }
    if (next) *next = i;
    return out;
}

std::wstring Dir(std::wstring path) { // lowercase, backslashes, one at the end
    std::replace(path.begin(), path.end(), L'/', L'\\');
    while (!path.empty() && path.back() == L'\\') path.pop_back();
    return path.empty() ? path : Lower(path) + L"\\";
}

bool Exists(const std::wstring& path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

std::wstring FindUnder(const std::wstring& dir, const wchar_t* file, int depth) { // the first file of that name in dir or below
    if (Exists(dir + L"\\" + file)) return dir + L"\\" + file;
    if (depth <= 0) return {};
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return {};
    std::wstring found;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
        found = FindUnder(dir + L"\\" + fd.cFileName, file, depth - 1);
    } while (found.empty() && FindNextFileW(h, &fd));
    FindClose(h);
    return found;
}

std::wstring SteamCover(const std::wstring& steam, const std::wstring& appid) { // the tall library picture steam already downloaded, the wide one failing that
    std::wstring cache = steam + L"\\appcache\\librarycache";
    for (const wchar_t* flat : {L"_library_600x900.jpg", L"_header.jpg"})
        if (Exists(cache + L"\\" + appid + flat)) return cache + L"\\" + appid + flat;
    if (!Exists(cache + L"\\" + appid)) return {};
    for (const wchar_t* name : {L"library_600x900.jpg", L"library_capsule.jpg", L"header.jpg", L"library_header.jpg"})
        if (std::wstring hit = FindUnder(cache + L"\\" + appid, name, kCoverDepth); !hit.empty()) return hit;
    return {};
}

std::wstring RegText(HKEY root, const wchar_t* key, const wchar_t* value, REGSAM view = 0) {
    wchar_t buf[1024];
    DWORD size = sizeof(buf);
    HKEY k = nullptr;
    if (RegOpenKeyExW(root, key, 0, KEY_QUERY_VALUE | view, &k) != ERROR_SUCCESS) return {};
    DWORD type = 0;
    LSTATUS st = RegQueryValueExW(k, value, nullptr, &type, reinterpret_cast<BYTE*>(buf), &size);
    RegCloseKey(k);
    if (st != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) return {};
    return std::wstring(buf, wcsnlen(buf, size / sizeof(wchar_t)));
}

template <class F> void EachSubkey(HKEY root, const wchar_t* key, REGSAM view, F&& f) {
    HKEY k = nullptr;
    if (RegOpenKeyExW(root, key, 0, KEY_ENUMERATE_SUB_KEYS | view, &k) != ERROR_SUCCESS) return;
    for (DWORD i = 0;; ++i) {
        wchar_t name[256];
        DWORD len = 256;
        if (RegEnumKeyExW(k, i, name, &len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
        f(std::wstring(key) + L"\\" + name, std::wstring(name));
    }
    RegCloseKey(k);
}

std::vector<std::wstring> FixedDrives() { // "c:\", one per fixed drive: removable ones come and go, and a game run off one is still sniffed
    std::vector<std::wstring> out;
    wchar_t drives[256];
    DWORD len = GetLogicalDriveStringsW(256, drives);
    if (len == 0 || len > 256) return out;
    for (const wchar_t* d = drives; d < drives + len && *d; d += wcslen(d) + 1)
        if (GetDriveTypeW(d) == DRIVE_FIXED) out.emplace_back(d);
    return out;
}

bool OnFixed(const std::wstring& path) {
    if (path.size() < 3 || path[1] != L':') return false; // a share: never watched
    return GetDriveTypeW(path.substr(0, 3).c_str()) == DRIVE_FIXED;
}

std::wstring SteamRoot() {
    std::wstring steam = RegText(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath");
    std::replace(steam.begin(), steam.end(), L'/', L'\\');
    return steam;
}

std::vector<std::wstring> SteamLibs(const std::wstring& steam) {
    std::vector<std::wstring> libs{steam};
    std::wstring folders = ReadFile(steam + L"\\steamapps\\libraryfolders.vdf");
    for (size_t at = 0;;) { // every "path" in it is a library
        size_t next = 0;
        std::wstring path = Quoted(folders, L"path", at, &next);
        if (path.empty()) break;
        at = next;
        std::replace(path.begin(), path.end(), L'/', L'\\');
        if (std::none_of(libs.begin(), libs.end(), [&](const std::wstring& l) { return Dir(l) == Dir(path); })) libs.push_back(path);
    }
    return libs;
}

std::wstring EpicDir() {
    wchar_t data[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"ProgramData", data, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return {};
    return std::wstring(data) + L"\\Epic\\EpicGamesLauncher\\Data\\Manifests";
}

bool KvType(const unsigned char* p, size_t n, bool indexed, uint32_t commonKey, uint32_t typeKey, std::string& type) { // one app's binary keys: its common section's "type". false when they don't read as expected
    size_t at = 0;
    int depth = 0, commonDepth = -1;
    auto skip = [&](size_t bytes) { if (n - at < bytes) return false; at += bytes; return true; };
    auto text = [&](std::string* out) {
        const void* end = memchr(p + at, 0, n - at);
        if (!end) return false;
        size_t len = (size_t)(static_cast<const unsigned char*>(end) - (p + at));
        if (out) out->assign(reinterpret_cast<const char*>(p + at), len);
        at += len + 1;
        return true;
    };
    while (at < n) {
        const unsigned char kind = p[at++];
        if (kind == kKvEnd) {
            if (depth == commonDepth) return true; // common is over without a type
            if (--depth <= 0) return true;
            continue;
        }
        bool isCommon = false, isType = false;
        if (indexed) {
            uint32_t k = 0;
            if (n - at < sizeof(k)) return false;
            memcpy(&k, p + at, sizeof(k));
            at += sizeof(k);
            isCommon = k == commonKey, isType = k == typeKey;
        } else {
            std::string k;
            if (!text(&k)) return false;
            isCommon = k == "common", isType = k == "type";
        }
        switch (kind) {
        case kKvSection:
            if (++depth > kMaxKvDepth) return false;
            if (isCommon && depth == 2) commonDepth = depth; // appinfo, then common
            break;
        case kKvString: {
            std::string value;
            if (!text(&value)) return false;
            if (isType && depth == commonDepth) {
                type = std::move(value);
                return true;
            }
            break;
        }
        case kKvInt: case kKvFloat: case kKvPtr: case kKvColor:
            if (!skip(4)) return false;
            break;
        case kKvU64: case kKvI64:
            if (!skip(8)) return false;
            break;
        default: return false; // a kind not known: the record isn't what it's taken for
        }
    }
    return false;
}

template <class T> bool Get(std::ifstream& f, T& v) { return (bool)f.read(reinterpret_cast<char*>(&v), sizeof(v)); }

std::unordered_map<uint32_t, std::wstring> SteamTypes(const std::wstring& steam, std::unordered_set<uint32_t> want) { // steam's own word for each app, lowercase, from its app cache; apps it doesn't have stay out
    std::unordered_map<uint32_t, std::wstring> out;
    if (want.empty()) return out;
    std::ifstream f((steam + L"\\appcache\\appinfo.vdf").c_str(), std::ios::binary);
    if (!f) return out; // steam not run on this account yet: every app counts as a game
    static bool said = false; // once a run: the scan repeats
    auto fail = [&](const wchar_t* step) {
        if (!said) said = true, Say(step, E_UNEXPECTED);
        return out;
    };
    f.seekg(0, std::ios::end);
    const std::streamoff size = f.tellg();
    f.seekg(0);
    uint32_t magic = 0, universe = 0;
    if (size <= 0 || !Get(f, magic) || !Get(f, universe)) return fail(L"reading steam's app cache header");
    if (magic != kAppInfo27 && magic != kAppInfo28 && magic != kAppInfo29) return fail(L"knowing steam's app cache version");
    const bool indexed = magic == kAppInfo29;
    uint32_t commonKey = UINT32_MAX, typeKey = UINT32_MAX;
    std::streamoff end = size;
    if (indexed) { // the key names sit in a table at the end
        int64_t table = 0;
        if (!Get(f, table) || table < 16 || table >= size) return fail(L"finding steam's key table");
        const std::streamoff entries = f.tellg();
        f.seekg(table);
        uint32_t count = 0;
        const size_t bytes = (size_t)(size - table - (std::streamoff)sizeof(count));
        if (!Get(f, count) || count > kMaxKeyNames || bytes > kMaxKeyTable) return fail(L"reading steam's key table");
        std::string names(bytes, '\0');
        if (!f.read(names.data(), (std::streamsize)bytes)) return fail(L"reading steam's key names");
        size_t at = 0;
        for (uint32_t i = 0; i < count && at < bytes && (commonKey == UINT32_MAX || typeKey == UINT32_MAX); ++i) {
            const size_t stop = names.find('\0', at);
            if (stop == std::string::npos) break;
            const std::string_view name(names.data() + at, stop - at);
            if (name == "common") commonKey = i;
            else if (name == "type") typeKey = i;
            at = stop + 1;
        }
        if (commonKey == UINT32_MAX || typeKey == UINT32_MAX) return fail(L"finding steam's type key");
        end = table;
        f.seekg(entries);
    }
    const size_t head = kEntryHead + (magic >= kAppInfo28 ? kEntryHash : 0);
    std::vector<unsigned char> buf;
    while (!want.empty()) {
        uint32_t appid = 0, len = 0;
        if (!Get(f, appid) || appid == 0) break; // the list's end
        if (!Get(f, len) || len < head || len > kMaxAppEntry || (std::streamoff)f.tellg() + (std::streamoff)len > end) return fail(L"reading steam's app cache");
        if (!want.count(appid)) {
            f.seekg(len, std::ios::cur);
            continue;
        }
        buf.resize(len);
        if (!f.read(reinterpret_cast<char*>(buf.data()), len)) return fail(L"reading an app from steam's cache");
        want.erase(appid);
        std::string type;
        if (KvType(buf.data() + head, len - head, indexed, commonKey, typeKey, type)) out[appid] = Lower(Wide(type));
    }
    return out;
}

bool SteamGame(uint32_t appid, const std::wstring& name, const std::unordered_map<uint32_t, std::wstring>& types) { // anything unexpected still counts: a missed game is worse than a listed tool, which records nothing unless it's played
    if (std::find(std::begin(kSteamNotGames), std::end(kSteamNotGames), appid) != std::end(kSteamNotGames)) return false;
    std::wstring low = Lower(name);
    if (std::any_of(std::begin(kSteamTools), std::end(kSteamTools), [&](const wchar_t* t) { return low.find(t) != std::wstring::npos; })) return false;
    auto it = types.find(appid);
    if (it == types.end() || it->second.empty()) return true;
    return std::any_of(std::begin(kSteamGameTypes), std::end(kSteamGameTypes), [&](const wchar_t* t) { return it->second == t; });
}

void Steam(std::vector<Game>& out) {
    std::wstring steam = SteamRoot();
    if (steam.empty()) return;
    std::vector<std::pair<uint32_t, Game>> found;
    for (const std::wstring& lib : SteamLibs(steam)) {
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((lib + L"\\steamapps\\appmanifest_*.acf").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            std::wstring acf = ReadFile(lib + L"\\steamapps\\" + fd.cFileName);
            std::wstring appid = Quoted(acf, L"appid"), name = Quoted(acf, L"name"), dir = Quoted(acf, L"installdir");
            if (appid.empty() || name.empty() || dir.empty()) continue;
            Game g;
            g.id = L"steam:" + appid, g.name = name, g.source = kSteam;
            g.dir = Dir(lib + L"\\steamapps\\common\\" + dir);
            g.cover = SteamCover(steam, appid);
            found.emplace_back((uint32_t)wcstoul(appid.c_str(), nullptr, 10), std::move(g));
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    std::unordered_set<uint32_t> ids;
    for (const auto& e : found) ids.insert(e.first);
    const auto types = SteamTypes(steam, std::move(ids));
    for (auto& [appid, g] : found)
        if (SteamGame(appid, g.name, types)) out.push_back(std::move(g));
}

void Epic(std::vector<Game>& out) {
    std::wstring dir = EpicDir();
    if (dir.empty()) return;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*.item").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        std::wstring item = ReadFile(dir + L"\\" + fd.cFileName);
        std::wstring name = Quoted(item, L"DisplayName"), where = Quoted(item, L"InstallLocation"), app = Quoted(item, L"AppName");
        if (name.empty() || where.empty()) continue;
        Game g;
        g.id = L"epic:" + (app.empty() ? name : app), g.name = name, g.source = kEpic, g.dir = Dir(where);
        out.push_back(std::move(g));
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

void Gog(std::vector<Game>& out) {
    EachSubkey(HKEY_LOCAL_MACHINE, L"SOFTWARE\\GOG.com\\Games", KEY_WOW64_32KEY, [&](const std::wstring& key, const std::wstring& id) {
        std::wstring name = RegText(HKEY_LOCAL_MACHINE, key.c_str(), L"gameName", KEY_WOW64_32KEY), where = RegText(HKEY_LOCAL_MACHINE, key.c_str(), L"path", KEY_WOW64_32KEY);
        if (name.empty() || where.empty()) return;
        Game g;
        g.id = L"gog:" + id, g.name = name, g.source = kGog, g.dir = Dir(where);
        out.push_back(std::move(g));
    });
}

void Ubisoft(std::vector<Game>& out) { // games ubisoft's own launcher installed: only where they are, so the folder names them
    EachSubkey(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Ubisoft\\Launcher\\Installs", KEY_WOW64_32KEY, [&](const std::wstring& key, const std::wstring& id) {
        std::wstring where = RegText(HKEY_LOCAL_MACHINE, key.c_str(), L"InstallDir", KEY_WOW64_32KEY);
        std::wstring dir = Dir(where);
        if (dir.empty()) return;
        std::replace(where.begin(), where.end(), L'/', L'\\');
        while (!where.empty() && where.back() == L'\\') where.pop_back();
        size_t slash = where.find_last_of(L'\\');
        Game g;
        g.id = L"ubi:" + id, g.name = slash == std::wstring::npos ? where : where.substr(slash + 1), g.source = kUbisoft, g.dir = dir;
        out.push_back(std::move(g));
    });
}

std::string ReadBytes(const std::wstring& path, size_t most) { // the whole file, or nothing when missing or over most
    std::ifstream f(path.c_str(), std::ios::binary);
    if (!f) return {};
    std::string s((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return s.size() > most ? std::string() : s;
}

std::vector<std::wstring> XboxRoots() { // where the xbox app installs on each drive: its own note at the drive's root, the default folder without one
    constexpr wchar_t kDefault[] = L"XboxGames";
    static bool said = false; // once a run: the scan repeats
    std::vector<std::wstring> out;
    for (const std::wstring& d : FixedDrives()) {
        const std::wstring note = d + L".GamingRoot";
        if (!Exists(note)) {
            out.push_back(d + kDefault);
            continue;
        }
        std::string bytes = ReadBytes(note, kMaxGamingRoot);
        if (bytes.size() < kGamingRootHead || bytes.compare(0, 4, kGamingRootMagic) != 0) {
            if (!said) said = true, Say(L"reading the xbox app's .GamingRoot", HRESULT_FROM_WIN32(ERROR_INVALID_DATA));
            out.push_back(d + kDefault);
            continue;
        }
        std::wstring text((bytes.size() - kGamingRootHead) / sizeof(wchar_t), L'\0');
        memcpy(text.data(), bytes.data() + kGamingRootHead, text.size() * sizeof(wchar_t));
        size_t before = out.size();
        for (size_t at = 0; at < text.size();) { // folders one after another, each ended by a nul, from the drive's root
            size_t stop = text.find(L'\0', at);
            if (stop == std::wstring::npos) stop = text.size();
            std::wstring folder = text.substr(at, stop - at);
            at = stop + 1;
            while (!folder.empty() && (folder.front() == L'\\' || folder.front() == L'/')) folder.erase(folder.begin());
            if (folder.empty() || folder.size() >= MAX_PATH || folder.find(L':') != std::wstring::npos) continue; // only below this drive's root
            out.push_back(d + folder);
        }
        if (out.size() == before) out.push_back(d + kDefault);
    }
    return out;
}

std::vector<std::wstring> RiotRoots() {
    std::vector<std::wstring> out;
    for (const std::wstring& d : FixedDrives()) out.push_back(d + L"Riot Games");
    return out;
}

void Folders(std::vector<Game>& out, const std::vector<std::wstring>& roots, int source, const wchar_t* tag) { // a launcher that gives each game a folder of its own under one parent
    for (const std::wstring& root : roots) {
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((root + L"\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
            std::wstring low = Lower(fd.cFileName);
            if (std::any_of(std::begin(kNotGameDirs), std::end(kNotGameDirs), [&](const wchar_t* n) { return low.find(n) != std::wstring::npos; })) continue; // the launcher's own folders sit among its games
            Game g;
            g.id = std::wstring(tag) + L":" + Lower(fd.cFileName), g.name = fd.cFileName, g.source = source, g.dir = Dir(root + L"\\" + fd.cFileName);
            out.push_back(std::move(g));
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
}

void Windows(std::vector<Game>& out) { // programs windows itself took for games, for game mode and the game bar
    EachSubkey(HKEY_CURRENT_USER, L"System\\GameConfigStore\\Children", 0, [&](const std::wstring& key, const std::wstring& id) {
        std::wstring exe = RegText(HKEY_CURRENT_USER, key.c_str(), L"MatchedExeFullPath");
        if (exe.empty() || !Exists(exe)) return;
        Game g = Marked(exe);
        if (NotGame(g.exe)) return; // windows takes a browser or a painting program for a game too
        g.id = L"win:" + id, g.source = kWindows;
        out.push_back(std::move(g));
    });
}

}

const wchar_t* SourceName(int source) { return kSourceNames[(std::clamp)(source, 0, kSourceCount - 1)]; }

std::wstring Lower(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return (wchar_t)std::towlower(c); });
    return s;
}

std::wstring ExeOf(DWORD pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return {};
    wchar_t path[1024];
    DWORD len = 1024;
    bool ok = QueryFullProcessImageNameW(h, 0, path, &len) != 0;
    CloseHandle(h);
    return ok ? std::wstring(path, len) : std::wstring();
}

std::wstring ProductName(const std::wstring& exe) {
    std::wstring name;
    DWORD ignored = 0, size = GetFileVersionInfoSizeW(exe.c_str(), &ignored);
    if (size) {
        std::vector<BYTE> info(size);
        struct Lang { WORD lang, page; }* langs = nullptr;
        UINT n = 0;
        if (GetFileVersionInfoW(exe.c_str(), 0, size, info.data()) && VerQueryValueW(info.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&langs), &n) && n >= sizeof(Lang)) {
            for (const wchar_t* field : {L"ProductName", L"FileDescription"}) {
                wchar_t query[80];
                swprintf_s(query, L"\\StringFileInfo\\%04x%04x\\%s", langs[0].lang, langs[0].page, field);
                wchar_t* text = nullptr;
                UINT chars = 0;
                if (name.empty() && VerQueryValueW(info.data(), query, reinterpret_cast<void**>(&text), &chars) && chars > 1) name.assign(text, wcsnlen(text, chars));
            }
        }
    }
    if (!name.empty()) return name;
    size_t slash = exe.find_last_of(L"\\/"), dot = exe.rfind(L'.');
    size_t from = slash == std::wstring::npos ? 0 : slash + 1;
    return exe.substr(from, dot != std::wstring::npos && dot > from ? dot - from : std::wstring::npos);
}

Game Marked(const std::wstring& exe) {
    Game g;
    g.exe = Lower(exe);
    std::replace(g.exe.begin(), g.exe.end(), L'/', L'\\');
    g.id = L"exe:" + g.exe, g.name = ProductName(exe), g.source = kMarked;
    return g;
}

std::vector<std::wstring> Watched() {
    std::vector<std::wstring> out;
    auto add = [&](const std::wstring& dir) {
        if (out.size() < kMaxWatched && !dir.empty() && OnFixed(dir) && Exists(dir) && std::find(out.begin(), out.end(), dir) == out.end()) out.push_back(dir);
    };
    if (std::wstring steam = SteamRoot(); !steam.empty())
        for (const std::wstring& lib : SteamLibs(steam)) add(lib + L"\\steamapps"); // a manifest per game; the first one's also lists the libraries
    add(EpicDir());
    for (const std::wstring& root : XboxRoots()) add(root);
    for (const std::wstring& root : RiotRoots()) add(root);
    return out;
}

bool NotGame(const std::wstring& exeLower) {
    for (const wchar_t* no : kNotGames)
        if (exeLower.find(no) != std::wstring::npos) return true;
    size_t slash = exeLower.find_last_of(L'\\');
    std::wstring file = slash == std::wstring::npos ? exeLower : exeLower.substr(slash + 1);
    if (std::any_of(std::begin(kNotGameFiles), std::end(kNotGameFiles), [&](const wchar_t* f) { return file == f; })) return true;
    std::wstring name = Lower(ProductName(exeLower));
    return std::any_of(std::begin(kRecorderWords), std::end(kRecorderWords), [&](const wchar_t* w) { return name.find(w) != std::wstring::npos; });
}

DWORD WindowPid(HWND w) {
    DWORD pid = 0;
    if (!w) return 0;
    GetWindowThreadProcessId(w, &pid);
    wchar_t cls[32] = {};
    if (GetClassNameW(w, cls, (int)std::size(cls)) > 0 && wcscmp(cls, L"ApplicationFrameWindow") == 0)
        if (HWND core = FindWindowExW(w, nullptr, L"Windows.UI.Core.CoreWindow", nullptr)) { // there only while it isn't minimised
            DWORD inner = 0;
            GetWindowThreadProcessId(core, &inner);
            if (inner) pid = inner;
        }
    return pid;
}

static bool Versioned(const std::wstring& folder) { // "app-1.2.3", "2024.1": a number with a dot in it
    for (size_t i = 1; i + 1 < folder.size(); ++i)
        if (folder[i] == L'.' && iswdigit(folder[i - 1]) && iswdigit(folder[i + 1])) return true;
    return false;
}

static std::wstring Shape(std::wstring folder) { // the folder's name without its version: the same for every version of one program
    folder.erase(std::remove_if(folder.begin(), folder.end(), [](wchar_t c) { return iswdigit(c) || c == L'.'; }), folder.end());
    return folder;
}

static bool Parts(const std::wstring& exe, std::wstring& grand, std::wstring& parent, std::wstring& file) {
    size_t a = exe.find_last_of(L'\\');
    if (a == std::wstring::npos || a == 0) return false;
    size_t b = exe.find_last_of(L'\\', a - 1);
    if (b == std::wstring::npos || b == 0) return false;
    grand = exe.substr(0, b), parent = exe.substr(b + 1, a - b - 1), file = exe.substr(a + 1);
    return !parent.empty() && !file.empty();
}

static bool SameProgram(const std::wstring& a, const std::wstring& b) { // two lowercase paths of one program in its folders per version
    std::wstring ga, pa, fa, gb, pb, fb;
    if (!Parts(a, ga, pa, fa) || !Parts(b, gb, pb, fb)) return false;
    return fa == fb && ga == gb && pa != pb && Versioned(pa) && Versioned(pb) && Shape(pa) == Shape(pb);
}

std::wstring NewVersion(const std::wstring& exeLower) {
    std::wstring grand, parent, file;
    if (!Parts(exeLower, grand, parent, file) || !Versioned(parent)) return {};
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((grand + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return {};
    std::wstring best;
    FILETIME bestAt{};
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
        std::wstring name = Lower(fd.cFileName);
        if (name == parent || !Versioned(name) || Shape(name) != Shape(parent)) continue;
        std::wstring at = grand + L"\\" + name + L"\\" + file;
        if (!Exists(at) || (!best.empty() && CompareFileTime(&fd.ftLastWriteTime, &bestAt) <= 0)) continue;
        best = at, bestAt = fd.ftLastWriteTime; // the newest of them
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return best;
}

std::vector<Game> Scan() {
    std::vector<Game> out;
    Steam(out);
    Epic(out);
    Gog(out);
    Ubisoft(out);
    Folders(out, XboxRoots(), kXbox, L"xbox");
    Folders(out, RiotRoots(), kRiot, L"riot");
    size_t launchers = out.size();
    Windows(out);
    out.erase(std::remove_if(out.begin() + launchers, out.end(), [&](const Game& g) { // windows lists played launcher games too, under the file name: the launcher's entry has the real title
        return std::any_of(out.begin(), out.begin() + launchers, [&](const Game& l) { return !l.dir.empty() && g.exe.compare(0, l.dir.size(), l.dir) == 0; });
    }), out.end());
    out.erase(std::remove_if(out.begin(), out.end(), [](const Game& g) { return g.dir.empty() ? g.exe.empty() : !Exists(g.dir); }), out.end()); // listed but since uninstalled
    return out;
}

static bool Helper(const std::wstring& file) { // a lowercase file name: a program that comes with a game and isn't it
    for (const wchar_t* helper : kHelpers)
        if (file.find(helper) != std::wstring::npos) return true;
    if (size_t at = file.find(kCrash); at != std::wstring::npos)
        for (const wchar_t* tool : kCrashTools)
            if (file.find(tool, at + std::size(kCrash) - 1) != std::wstring::npos) return true;
    std::wstring name = file.substr(0, file.rfind(L'.'));
    auto trim = [&] { name.resize(name.find_last_not_of(L"0123456789_-. ()") + 1); }; // nothing left of it: npos + 1 is 0
    size_t whole = name.size();
    trim();
    if (name.size() < whole) // "setup_x64", "updater-win32": the last word is before the build
        for (const wchar_t* build : {L"win", L"x"})
            if (name.ends_with(build)) {
                name.resize(name.size() - wcslen(build)), trim();
                break;
            }
    return std::any_of(std::begin(kHelperEnds), std::end(kHelperEnds), [&](const wchar_t* end) { return name.ends_with(end); });
}

int Match(const std::vector<Game>& games, const std::wstring& exeLower) {
    if (exeLower.empty()) return -1;
    for (size_t i = 0; i < games.size(); ++i)
        if (!games[i].exe.empty() && games[i].exe == exeLower) return (int)i; // named outright, by a launcher or by hand: whatever it's called
    for (size_t i = 0; i < games.size(); ++i)
        if (!games[i].exe.empty() && SameProgram(games[i].exe, exeLower)) return (int)i; // the same program updated into a new version's folder
    size_t slash = exeLower.find_last_of(L'\\');
    std::wstring file = slash == std::wstring::npos ? exeLower : exeLower.substr(slash + 1);
    if (Helper(file)) return -1;
    int best = -1;
    size_t depth = 0; // the deepest folder wins: a game inside a launcher's own folder is the game
    for (size_t i = 0; i < games.size(); ++i) {
        const Game& g = games[i];
        if (!g.dir.empty() && g.dir.size() > depth && exeLower.compare(0, g.dir.size(), g.dir) == 0) best = (int)i, depth = g.dir.size();
    }
    return best;
}

HWND Alive(const std::vector<Game>& games, int game) {
    if (game < 0 || game >= (int)games.size()) return nullptr;
    struct Ask { const std::vector<Game>* games; int game; HWND found; DWORD lastPid; bool lastHit; } ask{&games, game, nullptr, 0, false};
    EnumWindows([](HWND w, LPARAM lp) -> BOOL {
        Ask& a = *reinterpret_cast<Ask*>(lp);
        if (!IsWindowVisible(w) || GetWindow(w, GW_OWNER) || (GetWindowLongW(w, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)) return TRUE; // a window of its own on the taskbar, minimized or not
        DWORD pid = WindowPid(w); // a store game's frame stands for the game inside it
        if (pid != a.lastPid) a.lastPid = pid, a.lastHit = Match(*a.games, Lower(ExeOf(pid))) == a.game; // a program's windows come together: asked once
        if (a.lastHit) a.found = w;
        return !a.found;
    }, reinterpret_cast<LPARAM>(&ask));
    return ask.found;
}

bool Sniff(const std::wstring& exe, HWND win, Game& out) {
    std::wstring low = Lower(exe);
    std::replace(low.begin(), low.end(), L'/', L'\\');
    size_t slash = low.find_last_of(L'\\');
    if (slash == std::wstring::npos) return false;
    if (NotGame(low)) return false;
    std::wstring file = low.substr(slash + 1), dir = exe.substr(0, slash);
    if (Helper(file)) return false;
    if (std::any_of(std::begin(kJavaFiles), std::end(kJavaFiles), [&](const wchar_t* j) { return file == j; })) { // java runs anything: only its game windows count
        wchar_t cls[64] = {}, title[160] = {};
        GetClassNameW(win, cls, 64);
        if (std::none_of(std::begin(kGameWindows), std::end(kGameWindows), [&](const wchar_t* g) { return wcscmp(cls, g) == 0; })) return false;
        GetWindowTextW(win, title, 160);
        std::wstring name = title;
        size_t cut = name.find_first_of(L"0123456789*-("); // "Minecraft 1.21.4 - Singleplayer": the name ends where the version begins
        if (cut != std::wstring::npos && cut > 2) name.resize(cut);
        while (!name.empty() && name.back() == L' ') name.pop_back();
        if (name.empty()) name = L"Java game";
        out = Game{};
        out.id = L"java:" + Lower(name), out.name = name, out.exe = low, out.source = kSniffed;
        return true;
    }
    bool engine = file.size() > wcslen(kUnrealTail) && file.compare(file.size() - wcslen(kUnrealTail), std::wstring::npos, kUnrealTail) == 0;
    for (size_t i = 0; i < std::size(kEngineFiles) && !engine; ++i) engine = Exists(dir + L"\\" + kEngineFiles[i]);
    if (!engine) return false;
    out = Marked(exe);
    out.source = kSniffed;
    return true;
}

}
