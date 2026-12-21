#include "backup.h"

#include <shlobj.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <algorithm>
#include <climits>
#include <cstring>
#include <cwctype>
#include <utility>
#include <vector>

#include "feeds.h"
#include "shelf.h"

using Microsoft::WRL::ComPtr;

// The file, format 2:
//   [Settings]
//   version = 2
//   Name = 12            a number
//   Name = "text"        text, with \\ \" \n \r \= and \uXXXX for what a line can't hold; names are escaped the same way
//   [Config]             astraeus.ini's keys, as they were
//   [End]                always there, so a file cut short is noticed
// Format 1 had no version line, names of letters and digits only, and nothing escaped.
namespace backup {

namespace {

constexpr wchar_t kKey[] = L"Software\\Astraeus";
constexpr wchar_t kSettings[] = L"[Settings]", kConfig[] = L"[Config]", kEnd[] = L"[End]", kVersion[] = L"version";
constexpr wchar_t kAbout[] = L"# Astraeus settings. Import them from Settings, or keep them as a backup.\r\n"
                             L"# Not in this file: account keys and passwords, your mail address, calendar links, where you are, your server list,\r\n"
                             L"# and paths on this PC (picked games, the mixer's groups). Connect or add those again.\r\n"
                             L"# Your to-dos, notes and habits are in it, as plain text: think before you share it.\r\n\r\n";
constexpr int kFormat = 2; // what we write; a higher one is from a newer astraeus
constexpr const wchar_t* kSkip[] = {L"UpdatedTo", L"WxPlace", L"WxCityPlace", L"GamesMarked", L"GamesIgnored", L"ClipsOff"}; // the updater's own state, where you are, and paths on this pc: not settings, never exported
constexpr const wchar_t* kPrivate[] = {L"WxCity", L"Wg.sky.place", L"Wg.gmail.id", L"Servers", L"MixDesk"}; // settings, but a city, addresses and the paths of apps: never exported, and a reset clears them
constexpr const wchar_t* kShelfRules[] = {L"ShelfKeep", L"ShelfHistory", L"ShelfExpire", L"ShelfClearStart"}; // each can empty a shelf at the next launch: a file never changes them on a pc that keeps one
constexpr wchar_t kSealed[] = L"AQAAANCMnd8B"; // how anything windows encrypted for this user starts: no use elsewhere, and a key the accounts' list forgot still stays here
constexpr DWORD kTextMax = 256 << 10; // bytes of one value; a list longer than this isn't one of ours
constexpr LONGLONG kFileMax = 2 << 20;
constexpr size_t kNameMax = 128, kOldNameMax = 64;
constexpr int kShellManifest = 124; // shell32's own manifest asks for today's buttons; ours doesn't

struct Entry {
    std::wstring name, text;
    DWORD number = 0;
    bool isText = false;
};

struct Contents { // a whole file, read and checked before anything is written
    std::vector<Entry> values;
    std::wstring config;
};

struct Stored { // a value as the registry has it
    DWORD type = 0;
    std::vector<BYTE> data;
};

std::string Utf8(const std::wstring& s) {
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string o(n > 0 ? n : 0, '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), o.data(), n, nullptr, nullptr);
    return o;
}

std::wstring Wide(const std::string& s, DWORD flags) {
    int n = MultiByteToWideChar(CP_UTF8, flags, s.data(), (int)s.size(), nullptr, 0);
    std::wstring o(n > 0 ? n : 0, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, flags, s.data(), (int)s.size(), o.data(), n);
    return o;
}

bool ReadAll(const std::wstring& path, std::wstring& out, bool strict = false) { // strict: text that isn't clean utf-8 is a damaged file
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    std::string bytes;
    bool ok = GetFileSizeEx(f, &size) && size.QuadPart < kFileMax;
    if (ok) {
        bytes.resize((size_t)size.QuadPart);
        DWORD got = 0;
        ok = ReadFile(f, bytes.data(), (DWORD)bytes.size(), &got, nullptr) && got == bytes.size();
    }
    CloseHandle(f);
    if (bytes.size() >= 3 && (unsigned char)bytes[0] == 0xEF) bytes.erase(0, 3); // a bom from notepad
    out = Wide(bytes, strict ? MB_ERR_INVALID_CHARS : 0);
    return ok && (!strict || bytes.empty() || !out.empty());
}

bool WriteAll(const std::wstring& path, const std::wstring& text) {
    std::string bytes = Utf8(text);
    if ((LONGLONG)bytes.size() >= kFileMax) return false; // it couldn't be read back
    std::wstring tmp = path + L".tmp";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    bool ok = WriteFile(f, bytes.data(), (DWORD)bytes.size(), &written, nullptr) && written == bytes.size() && FlushFileBuffers(f); // on the disk before it takes the old one's place
    CloseHandle(f);
    if (ok) ok = MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE; // whole or not at all
    if (!ok) DeleteFileW(tmp.c_str());
    return ok;
}

std::wstring Trim(const std::wstring& s) {
    size_t a = s.find_first_not_of(L" \t\r\n"), b = s.find_last_not_of(L" \t\r\n");
    return a == std::wstring::npos ? L"" : s.substr(a, b - a + 1);
}

// ---- what travels ----
bool Skipped(const wchar_t* name) { // never in a file, and never taken from one
    for (const wchar_t* s : kSkip)
        if (!_wcsicmp(s, name)) return true;
    return !_wcsicmp(name, kVersion) || feeds::IsSecret(name);
}

bool Private(const wchar_t* name) {
    for (const wchar_t* s : kPrivate)
        if (!_wcsicmp(s, name)) return true;
    return false;
}

bool PlainName(const std::wstring& n) { // format 1: letters and digits only
    if (n.empty() || n.size() > kOldNameMax) return false;
    for (wchar_t c : n)
        if (!iswalnum(c)) return false;
    return true;
}

bool NameOk(const std::wstring& n) { // a letter first, so it never reads as a comment or a heading; then anything printable, as monitor ids have
    if (n.empty() || n.size() > kNameMax || !iswalpha(n[0]) || n.back() == L' ') return false;
    for (wchar_t c : n)
        if (c < L' ' || c == 0x7F) return false;
    return true;
}

bool Lone(const std::wstring& s, size_t i) { // half an emoji, left where a text was cut: utf-8 can't hold it
    if (IS_HIGH_SURROGATE(s[i])) return i + 1 >= s.size() || !IS_LOW_SURROGATE(s[i + 1]);
    return IS_LOW_SURROGATE(s[i]) && (!i || !IS_HIGH_SURROGATE(s[i - 1]));
}

std::wstring Escape(const std::wstring& s, bool name) {
    std::wstring o;
    o.reserve(s.size() + 8);
    for (size_t i = 0; i < s.size(); ++i) {
        wchar_t c = s[i];
        if (c == L'\\' || c == L'"' || (name && c == L'=')) o += L'\\', o += c;
        else if (c == L'\n') o += L"\\n";
        else if (c == L'\r') o += L"\\r";
        else if ((c < L' ' && c != L'\t') || c == 0x7F || Lone(s, i)) {
            wchar_t code[8];
            swprintf_s(code, L"\\u%04X", (unsigned)c);
            o += code;
        } else o += c;
    }
    return o;
}

bool Unescape(std::wstring& s) { // false: an escape we never write, so the line is damaged
    std::wstring o;
    o.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != L'\\') {
            if (s[i] == L'"') return false; // a quote inside is always escaped
            o += s[i];
            continue;
        }
        if (++i >= s.size()) return false;
        switch (s[i]) {
        case L'\\': case L'"': case L'=': o += s[i]; break;
        case L'n': o += L'\n'; break;
        case L'r': o += L'\r'; break;
        case L'u': {
            int code = 0;
            for (int k = 0; k < 4; ++k) {
                if (++i >= s.size() || s[i] > 0x7F || !iswxdigit(s[i])) return false;
                code = code * 16 + (s[i] <= L'9' ? s[i] - L'0' : (s[i] | 0x20) - L'a' + 10);
            }
            if (!code) return false; // a text ends there
            o += (wchar_t)code;
            break;
        }
        default: return false;
        }
    }
    s = std::move(o);
    return true;
}

// ---- reading a file ----
enum class Line { kGood, kPass, kBroken };

bool Whole(const std::wstring& s, DWORD& out) { // a whole number and nothing else
    if (s.empty() || !(iswdigit(s[0]) || s[0] == L'-')) return false;
    wchar_t* stop = nullptr;
    long long n = wcstoll(s.c_str(), &stop, 10);
    if (*stop || stop == s.c_str() || n < INT_MIN || n > UINT_MAX) return false;
    out = (DWORD)n;
    return true;
}

Line ReadLine(const std::wstring& line, int version, Entry& e) {
    const Line off = version == 1 ? Line::kPass : Line::kBroken; // an old file's odd lines were always passed over
    size_t eq = 0;
    while (eq < line.size() && line[eq] != L'=') eq += version > 1 && line[eq] == L'\\' ? 2 : 1; // an escaped one belongs to the name
    if (eq >= line.size()) return off;
    e.name = Trim(line.substr(0, eq));
    std::wstring val = Trim(line.substr(eq + 1));
    if (version == 1 ? !PlainName(e.name) : !Unescape(e.name) || !NameOk(e.name)) return off;
    e.isText = val.size() >= 2 && val.front() == L'"' && val.back() == L'"'; // quoted: it stays text, a number stays a number
    if (!e.isText) return Whole(val, e.number) ? Line::kGood : off;
    e.text = val.substr(1, val.size() - 2);
    if (version > 1 && !Unescape(e.text)) return off;
    return (e.text.size() + 1) * sizeof(wchar_t) <= kTextMax ? Line::kGood : off;
}

const wchar_t* Load(const std::wstring& file, Contents& out) { // null when all of it is good, else why not; nothing is written here
    static constexpr wchar_t kDamaged[] = L"This file is damaged or was cut short. Nothing was changed.";
    static constexpr wchar_t kNotOurs[] = L"This isn't a file of Astraeus settings. Nothing was changed.";
    std::wstring all;
    if (!ReadAll(file, all, true)) return L"This file couldn't be read. Nothing was changed.";
    enum { kNone, kInSettings, kInConfig } section = kNone;
    int version = 1;
    bool first = true, sawSettings = false, sawConfig = false, sawEnd = false;
    for (size_t at = 0; at < all.size();) {
        size_t end = all.find(L'\n', at);
        if (end == std::wstring::npos) end = all.size();
        std::wstring line = Trim(all.substr(at, end - at));
        at = end + 1;
        if (line.empty() || line[0] == L'#' || line[0] == L';') continue;
        if (line == kSettings) { section = kInSettings, sawSettings = true; continue; }
        if (line == kConfig) { section = kInConfig, sawConfig = true; continue; }
        if (line == kEnd) { section = kNone, sawEnd = true; continue; }
        if (section == kInConfig && line[0] != L'[' && line.find(L'=') != std::wstring::npos) out.config += line + L"\r\n";
        if (section != kInSettings) continue;
        Entry e;
        if (first && ReadLine(line, 1, e) == Line::kGood && !e.isText && !_wcsicmp(e.name.c_str(), kVersion)) { // only ever the first line
            version = (int)e.number, first = false;
            if (version > kFormat) return L"This file is from a newer Astraeus. Update first, then import it. Nothing was changed.";
            if (version < 1) return kDamaged;
            continue;
        }
        first = false;
        Line got = ReadLine(line, version, e);
        if (got == Line::kBroken) return kDamaged;
        if (got == Line::kGood && !Skipped(e.name.c_str())) out.values.push_back(std::move(e));
    }
    if (!sawSettings && !sawConfig) return kNotOurs;
    if (version > 1 && !sawEnd) return kDamaged; // cut short
    if (out.values.empty() && out.config.empty()) return L"There are no settings in this file. Nothing was changed.";
    return nullptr;
}

bool HasText(const wchar_t* regKey, const wchar_t* name) {
    DWORD size = 0;
    return RegGetValueW(HKEY_CURRENT_USER, regKey, name, RRF_RT_REG_SZ, nullptr, nullptr, &size) == ERROR_SUCCESS && size > sizeof(wchar_t);
}

bool KeepsShelf(const wchar_t* regKey) {
    DWORD on = 0, size = sizeof(on);
    return RegGetValueW(HKEY_CURRENT_USER, regKey, kShelfRules[0], RRF_RT_REG_DWORD, nullptr, &on, &size) == ERROR_SUCCESS && on;
}

bool ShelfRule(const wchar_t* name) {
    for (const wchar_t* s : kShelfRules)
        if (!_wcsicmp(s, name)) return true;
    return false;
}

bool Apply(const Contents& c, const std::wstring& iniPath, const wchar_t* regKey) {
    if (!c.config.empty()) { // first: if the file can't be written, nothing has changed yet
        if (!CopyFileW(iniPath.c_str(), (iniPath + L".bak").c_str(), FALSE) && GetLastError() != ERROR_FILE_NOT_FOUND) return false; // the hand-edited file, comments and all, kept beside it
        if (!WriteAll(iniPath, L"# Astraeus config, imported. Right-click the tray icon > Restart after editing.\r\n\r\n" + c.config)) return false;
    }
    bool ok = true;
    const bool shelf = KeepsShelf(regKey);
    for (const Entry& e : c.values) {
        if (shelf && ShelfRule(e.name.c_str())) continue;
        if (Private(e.name.c_str()) && HasText(regKey, e.name.c_str())) continue; // from an old file: no backup holds the one here, so it isn't replaced
        LSTATUS st = e.isText ? RegSetKeyValueW(HKEY_CURRENT_USER, regKey, e.name.c_str(), REG_SZ, e.text.c_str(), (DWORD)((e.text.size() + 1) * sizeof(wchar_t)))
                              : RegSetKeyValueW(HKEY_CURRENT_USER, regKey, e.name.c_str(), REG_DWORD, &e.number, sizeof(e.number));
        ok &= st == ERROR_SUCCESS;
    }
    return ok;
}

// ---- the registry ----
bool ReadValue(HKEY key, const wchar_t* name, Stored& out) { // however long it is, up to kTextMax
    DWORD size = 0;
    if (RegQueryValueExW(key, name, nullptr, &out.type, nullptr, &size) != ERROR_SUCCESS) return false;
    for (;;) {
        if (size > kTextMax) return false;
        out.data.resize((std::max)(size, (DWORD)sizeof(DWORD))); // never empty, so data() is always a buffer
        size = (DWORD)out.data.size();
        LSTATUS st = RegQueryValueExW(key, name, nullptr, &out.type, out.data.data(), &size);
        if (st == ERROR_MORE_DATA) continue; // it grew in between: size says how far
        out.data.resize(st == ERROR_SUCCESS ? size : 0);
        return st == ERROR_SUCCESS;
    }
}

std::wstring TextOf(const Stored& v) { // the registry doesn't promise a closing zero
    std::wstring s(v.data.size() / sizeof(wchar_t), L'\0');
    if (!s.empty()) memcpy(s.data(), v.data.data(), s.size() * sizeof(wchar_t));
    if (size_t end = s.find(L'\0'); end != std::wstring::npos) s.resize(end);
    return s;
}

std::wstring Settings(const wchar_t* regKey) { // every setting that may leave, a line each
    std::wstring text;
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, regKey, 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) return text;
    for (DWORD i = 0;; ++i) {
        wchar_t name[256];
        DWORD nameLen = 256;
        LSTATUS st = RegEnumValueW(key, i, name, &nameLen, nullptr, nullptr, nullptr, nullptr);
        if (st == ERROR_MORE_DATA) continue; // a name longer than any of ours
        if (st != ERROR_SUCCESS) break;
        Stored v;
        if (Skipped(name) || Private(name) || !NameOk(name) || !ReadValue(key, name, v)) continue;
        if (v.type == REG_DWORD && v.data.size() == sizeof(DWORD)) {
            DWORD n = 0;
            memcpy(&n, v.data.data(), sizeof(n));
            text += Escape(name, true) + L" = " + std::to_wstring((int)n) + L"\r\n";
        } else if (v.type == REG_SZ) {
            std::wstring s = TextOf(v);
            if (s.rfind(kSealed, 0) != 0) text += Escape(name, true) + L" = \"" + Escape(s, false) + L"\"\r\n";
        }
    }
    RegCloseKey(key);
    return text;
}

// ---- asking ----
class Themed { // today's buttons on a message box, while it's up
public:
    Themed() {
        wchar_t shell[MAX_PATH];
        UINT n = GetSystemDirectoryW(shell, MAX_PATH);
        if (!n || n >= MAX_PATH || wcscat_s(shell, L"\\shell32.dll")) return;
        ACTCTXW a{};
        a.cbSize = sizeof(a);
        a.dwFlags = ACTCTX_FLAG_RESOURCE_NAME_VALID;
        a.lpSource = shell;
        a.lpResourceName = MAKEINTRESOURCEW(kShellManifest);
        ctx = CreateActCtxW(&a);
        on = ctx != INVALID_HANDLE_VALUE && ActivateActCtx(ctx, &cookie);
    }
    ~Themed() {
        if (on) DeactivateActCtx(0, cookie);
        if (ctx != INVALID_HANDLE_VALUE) ReleaseActCtx(ctx);
    }
    Themed(const Themed&) = delete;
    Themed& operator=(const Themed&) = delete;

private:
    HANDLE ctx = INVALID_HANDLE_VALUE;
    ULONG_PTR cookie = 0;
    bool on = false;
};

const wchar_t* yesText = nullptr; // what the box coming up calls its buttons
const wchar_t* noText = nullptr;

LRESULT CALLBACK NameButtons(int code, WPARAM wp, LPARAM lp) {
    if (code == HCBT_ACTIVATE && GetDlgItem((HWND)wp, IDCANCEL)) {
        SetDlgItemTextW((HWND)wp, noText ? IDYES : IDOK, yesText); // named for what they do; a screen reader reads the same words
        if (noText) SetDlgItemTextW((HWND)wp, IDNO, noText);
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

int Ask(HWND owner, const std::wstring& text, const wchar_t* yes, const wchar_t* no) { // no null: yes or cancel; IDYES, IDNO or IDCANCEL
    Themed themed;
    yesText = yes, noText = no;
    HHOOK hook = SetWindowsHookExW(WH_CBT, NameButtons, nullptr, GetCurrentThreadId());
    int got = MessageBoxW(owner, text.c_str(), L"Astraeus", (no ? MB_YESNOCANCEL : MB_OKCANCEL) | MB_ICONQUESTION | MB_SETFOREGROUND | MB_TOPMOST); // the open panel is topmost too
    if (hook) UnhookWindowsHookEx(hook);
    return got == IDOK ? IDYES : got == IDYES || got == IDNO ? got : IDCANCEL;
}

void Tell(HWND owner, const wchar_t* text) {
    Themed themed;
    MessageBoxW(owner, text, L"Astraeus", MB_OK | MB_ICONWARNING | MB_SETFOREGROUND | MB_TOPMOST);
}

const Entry* Find(const Contents& c, const wchar_t* name) {
    for (const Entry& e : c.values)
        if (!_wcsicmp(e.name.c_str(), name)) return &e;
    return nullptr;
}

int Parts(const Contents& c, const wchar_t* name, wchar_t sep) { // how many things a saved list holds
    const Entry* e = Find(c, name);
    int n = 0;
    for (size_t at = 0; e && at < e->text.size();) {
        size_t end = (std::min)(e->text.find(sep, at), e->text.size());
        n += end > at;
        at = end + 1;
    }
    return n;
}

void Row(std::wstring& out, int n, const wchar_t* one, const wchar_t* many) {
    if (n > 0) out += std::to_wstring(n) + (n == 1 ? one : many) + L"\n";
}

std::wstring Inside(const Contents& c) { // what's in the file, to say yes or no to
    constexpr wchar_t kBoard[] = L"BoardTiles "; // each screen's dashboard is saved under this and its name
    int displays = 0;
    for (const Entry& e : c.values) displays += e.name.rfind(kBoard, 0) == 0;
    std::wstring out;
    if (Find(c, L"Look") || Find(c, L"Appearance") || Find(c, L"AccentMode")) out += L"Your look and colors\n";
    Row(out, Parts(c, L"PageOrder", L','), L" page", L" pages");
    Row(out, Parts(c, L"Widgets", L','), L" widget", L" widgets");
    Row(out, Parts(c, L"Todos", L'\n'), L" to-do", L" to-dos");
    Row(out, displays, L" display layout", L" display layouts");
    Row(out, (int)c.values.size(), L" setting in all", L" settings in all");
    if (!c.config.empty()) out += L"The keys of astraeus.ini\n";
    return out;
}

std::wstring Pick(HWND owner, bool save) { // windows' own file dialog, .ini only
    ComPtr<IFileDialog> dlg;
    if (FAILED(CoCreateInstance(save ? CLSID_FileSaveDialog : CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return L"";
    COMDLG_FILTERSPEC types[] = {{L"Astraeus settings", L"*.ini"}};
    dlg->SetFileTypes(1, types);
    dlg->SetDefaultExtension(L"ini");
    dlg->SetTitle(save ? L"Export Astraeus settings" : L"Import Astraeus settings");
    if (save) dlg->SetFileName(L"Astraeus settings.ini");
    DWORD opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_FORCEFILESYSTEM | (save ? FOS_OVERWRITEPROMPT : FOS_FILEMUSTEXIST));
    ComPtr<IShellItem> item;
    PWSTR path = nullptr;
    std::wstring out;
    if (SUCCEEDED(dlg->Show(owner)) && SUCCEEDED(dlg->GetResult(&item)) && SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) out = path;
    CoTaskMemFree(path);
    return out;
}

std::wstring SafetyCopy(const std::wstring& iniPath) { // beside astraeus.ini, one per import: a second try never replaces the first
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t name[64];
    swprintf_s(name, L"Settings before import %04u-%02u-%02u %02u%02u%02u.ini", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    return iniPath.substr(0, iniPath.find_last_of(L"\\/") + 1) + name;
}

std::wstring OwnIni() { // astraeus.ini, beside the exe
    wchar_t exe[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring path(exe, n);
    return path.substr(0, path.find_last_of(L'\\') + 1) + L"astraeus.ini";
}

}

bool Export(HWND owner, const std::wstring& iniPath) {
    std::wstring file = Pick(owner, true);
    if (file.empty()) return false;
    if (ExportTo(file, iniPath, kKey)) return true;
    Tell(owner, L"The settings couldn't be saved there. Try another folder.");
    return false;
}

bool Import(HWND owner, const std::wstring& iniPath) {
    std::wstring file = Pick(owner, false);
    if (file.empty()) return false;
    Contents c;
    if (const wchar_t* why = Load(file, c)) {
        Tell(owner, why);
        return false;
    }
    std::wstring ask = L"Import these settings?\n\n" + Inside(c) +
                       L"\nYour settings now are saved first, next to astraeus.ini. Accounts and calendar links are never in the file: those connected here stay, others need connecting again. A shelf kept on this PC stays as it is.";
    if (Ask(owner, ask, L"Import", nullptr) != IDYES) return false;
    if (!ExportTo(SafetyCopy(iniPath), iniPath, kKey)) {
        Tell(owner, L"Your settings now couldn't be saved first, so nothing was changed.");
        return false;
    }
    if (Apply(c, iniPath, kKey)) return true;
    Tell(owner, L"Some settings couldn't be written. The ones you had are saved next to astraeus.ini.");
    return false;
}

bool ExportTo(const std::wstring& file, const std::wstring& iniPath, const wchar_t* regKey) {
    std::wstring text = kAbout;
    text += std::wstring(kSettings) + L"\r\n" + kVersion + L" = " + std::to_wstring(kFormat) + L"\r\n";
    text += Settings(regKey);
    text += std::wstring(L"\r\n") + kConfig + L"\r\n";
    std::wstring ini;
    if (ReadAll(iniPath, ini)) { // the hand-edited config rides along, its keys only
        for (size_t at = 0; at < ini.size();) {
            size_t end = ini.find(L'\n', at);
            if (end == std::wstring::npos) end = ini.size();
            std::wstring line = Trim(ini.substr(at, end - at));
            at = end + 1;
            if (!line.empty() && line[0] != L'#' && line[0] != L';' && line[0] != L'[' && line.find(L'=') != std::wstring::npos) text += line + L"\r\n";
        }
    } else if (GetFileAttributesW(iniPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return false; // there, but not to be read now: a copy without it would pass for the whole
    }
    text += std::wstring(L"\r\n") + kEnd + L"\r\n";
    return WriteAll(file, text);
}

bool ImportFrom(const std::wstring& file, const std::wstring& iniPath, const wchar_t* regKey) {
    Contents c;
    return !Load(file, c) && Apply(c, iniPath, regKey);
}

bool Reset(HWND owner) {
    static bool asking = false;
    if (asking) return false; // held again while the question is still up
    asking = true;
    int pick = Ask(owner,
                   L"Save a copy of your settings first?\n\nResetting also clears your to-dos, notes, widgets and the shelf, and disconnects the widgets' accounts. "
                   L"A copy holds everything but the shelf, the accounts, your city, your server list and the mixer's groups.",
                   L"Save a copy", L"Reset");
    bool go = pick == IDNO || (pick == IDYES && Export(owner, OwnIni())); // the save dialog closed without a copy: nothing is reset
    asking = false;
    if (!go) return false;
    ResetKey(kKey); // every panel choice, the shelf's keep switch among them
    sys::ShelfWipe(); // a kept shelf and the images it held go too
    return true;
}

void ResetKey(const wchar_t* regKey) {
    std::vector<std::pair<const wchar_t*, Stored>> kept; // the updater's state and the place found for you aren't settings: a reset keeps them, as export leaves them out
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, regKey, 0, KEY_QUERY_VALUE, &key) == ERROR_SUCCESS) {
        for (const wchar_t* name : kSkip)
            if (Stored v; ReadValue(key, name, v)) kept.emplace_back(name, std::move(v));
        RegCloseKey(key);
    }
    RegDeleteTreeW(HKEY_CURRENT_USER, regKey);
    for (const auto& [name, v] : kept) RegSetKeyValueW(HKEY_CURRENT_USER, regKey, name, v.type, v.data.data(), (DWORD)v.data.size());
}

}
