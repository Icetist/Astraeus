#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <propkey.h>
#include <propvarutil.h>
#include <wrl/client.h>

#include <algorithm>
#include <memory>
#include <string>

#include "backup.h"
#include "config.h"
#include "drawer.h"
#include "faces_state.h"
#include "gfx.h"
#include "model.h"
#include "glyphs.h"
#include "sys_clips.h"
#include "sys_sound.h"
#include "sys_toast.h"
#include "tray.h"
#include "version.h"

#pragma comment(lib, "propsys.lib")

namespace {

constexpr UINT kTrayId = 1;
constexpr int kAlarmRingTicks = 120, kAlarmBellEvery = 3; // a ringing alarm's bell: every 3 s for two minutes, then it waits quietly
constexpr int kDrinkRetrySec = 60; // a water reminder with nowhere to show: tried again this much later
constexpr int kHotId = 1; // the open-the-panel shortcut
constexpr UINT_PTR kSecTimer = 1;
constexpr const wchar_t* kRunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run"; // per-user autostart
constexpr const wchar_t* kBootArg = L"--boot"; // on the startup entry: a launch at sign-in, which greets with the home page
constexpr const wchar_t* kLogonArg = L"--logon"; // on the logon task too: it obeys the startup entry's switch
constexpr const wchar_t* kApprovedKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";
constexpr int kBootTries = 20; // at sign-in the gpu, the shell and the screens can lag behind us: ~a minute of tries before giving up
constexpr DWORD kBootWaitMs = 3000;
constexpr DWORD kTaskGoneMs = 2000; // long enough for the scheduler to take the task away before this short-lived launch ends
constexpr unsigned kShellFastTicks = 120; // tray icon and fullscreen notices: retried every second for two minutes, then every half minute
constexpr unsigned kShellSlowTicks = 30;
constexpr LONGLONG kLogMax = 256 << 10; // astraeus.log starts over past this
constexpr DWORD kSavesWaitMs = 5000; // clips still being written as we go: waited for this long at most
constexpr unsigned kTidyTick = 60; // seconds after the start: what earlier runs left of unfinished clips goes
constexpr UINT_PTR kMixTimer = 3; // the mixer's meters and ducking, only while they need it
constexpr UINT kMixMs = 100;
constexpr int kMixIcon = 0xE429; // the banner's mark: tune
constexpr int kMixKeyId = 0x4D00; // the mixer's shortcuts, Model::kMixKeys ids from here
constexpr UINT_PTR kIniTimer = 2; // astraeus.ini changed: read it once the editor is done writing
constexpr UINT kIniSettleMs = 300;
constexpr int kIniTries = 20; // ~6 s of a file that can't be opened, then it waits for the next change
using namespace tray; // menu command ids
}
namespace sys {
void LogonTask(const std::wstring& name, const std::wstring& exe, const std::wstring& args, bool on); // sys_logon.cpp
}
namespace {

struct App {
    std::wstring dir, cfgPath, exePath;
    Config cfg;
    std::unique_ptr<Model> model;
    std::unique_ptr<Drawer> drawer;
    HWND host = nullptr; // hidden window owning tray + timer
    UINT tbMsg = 0; // TaskbarCreated, explorer restarted
    HICON trayIcon = nullptr; // ours to free when the taskbar's theme swaps it
    bool trayOn = false; // the shell took the icon; early at sign-in it may not be there yet
    bool appbar = false; // registered for fullscreen notices
    HANDLE mutex = nullptr; // single instance guard
    sys::Updater updater;
    unsigned ticks = 0; // seconds since launch, schedules update checks
    bool restartPending = false; // new exe swapped in, restart once idle
    HANDLE iniWatch = INVALID_HANDLE_VALUE; // the exe's folder, told when a file in it is written
    FILETIME iniTime{}; // astraeus.ini as last read
    int iniTries = 0; // reads put off because the file couldn't be opened
};

App* app = nullptr; // global so window procs can reach it

void Log(const std::wstring& s) {
    std::wstring line = s + L"\r\n", path = app->dir + L"\\astraeus.log";
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa) && (((LONGLONG)fa.nFileSizeHigh << 32) | fa.nFileSizeLow) > kLogMax)
        MoveFileExW(path.c_str(), (path + L".old").c_str(), MOVEFILE_REPLACE_EXISTING); // one generation kept, never grows without end
    HANDLE f = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, 0, nullptr); // append, create if missing
    if (f == INVALID_HANDLE_VALUE) return;
    int n = WideCharToMultiByte(CP_UTF8, 0, line.c_str(), (int)line.size(), nullptr, 0, nullptr, nullptr); // size pass, then convert
    std::string utf8(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, line.c_str(), (int)line.size(), utf8.data(), n, nullptr, nullptr);
    DWORD written;
    WriteFile(f, utf8.data(), (DWORD)utf8.size(), &written, nullptr);
    CloseHandle(f);
}

std::wstring InstallDir() { // %LOCALAPPDATA%\Programs\Astraeus, per-user, no admin needed
    wchar_t* base = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_UserProgramFiles, 0, nullptr, &base))) dir = std::wstring(base) + L"\\Astraeus";
    CoTaskMemFree(base);
    return dir;
}

bool CopyIfChanged(const std::wstring& from, const std::wstring& to) {
    WIN32_FILE_ATTRIBUTE_DATA a, b;
    if (!GetFileAttributesExW(from.c_str(), GetFileExInfoStandard, &a)) return false;
    if (GetFileAttributesExW(to.c_str(), GetFileExInfoStandard, &b) && CompareFileTime(&a.ftLastWriteTime, &b.ftLastWriteTime) <= 0)
        return true; // target same or newer (e.g. auto-updated), keep it
    return CopyFileW(from.c_str(), to.c_str(), FALSE) != FALSE;
}

bool Install(const std::wstring& dst) { // copy the exe (fonts are inside it) so boot never depends on the build folder
    if (dst.empty()) return false;
    int r = SHCreateDirectoryExW(nullptr, dst.c_str(), nullptr); // creates parents too
    if (r != ERROR_SUCCESS && r != ERROR_ALREADY_EXISTS && r != ERROR_FILE_EXISTS) return false;
    if (!CopyIfChanged(app->exePath, dst + L"\\Astraeus.exe")) return false;
    DeleteFileW((dst + L"\\Astraeus.exe:Zone.Identifier").c_str()); // the download's internet mark came along with the copy: at sign-in windows may hold it for a security prompt nobody sees
    std::wstring ini = dst + L"\\astraeus.ini";
    if (GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES) CopyFileW(app->cfgPath.c_str(), ini.c_str(), TRUE); // carry settings over once, never clobber
    return true;
}

void UndoRename() { // 1.2.11 called itself astraeus island for a day: its startup entry, its switch and its shortcut go back to plain astraeus
    constexpr const wchar_t* kRenamed = L"Astraeus Island";
    wchar_t value[MAX_PATH * 2];
    DWORD size = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, kRunKey, kRenamed, RRF_RT_REG_SZ, nullptr, value, &size) == ERROR_SUCCESS) {
        RegSetKeyValueW(HKEY_CURRENT_USER, kRunKey, L"Astraeus", REG_SZ, value, size);
        BYTE flags[12] = {};
        DWORD fsize = sizeof(flags);
        if (RegGetValueW(HKEY_CURRENT_USER, kApprovedKey, kRenamed, RRF_RT_REG_BINARY, nullptr, flags, &fsize) == ERROR_SUCCESS)
            RegSetKeyValueW(HKEY_CURRENT_USER, kApprovedKey, L"Astraeus", REG_BINARY, flags, fsize); // on or off, as the user left it
        RegDeleteKeyValueW(HKEY_CURRENT_USER, kRunKey, kRenamed);
        RegDeleteKeyValueW(HKEY_CURRENT_USER, kApprovedKey, kRenamed);
    }
    PWSTR programs = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Programs, 0, nullptr, &programs))) {
        DeleteFileW((std::wstring(programs) + L"\\Astraeus Island.lnk").c_str()); // StartShortcut writes the plain one
        CoTaskMemFree(programs);
    }
}

std::wstring BootExe() { // exe the run key launches at sign-in, unquoted, empty if none
    wchar_t value[MAX_PATH * 2];
    DWORD size = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, kRunKey, L"Astraeus", RRF_RT_REG_SZ, nullptr, value, &size) != ERROR_SUCCESS) return L"";
    std::wstring v = value;
    if (v.size() >= 2 && v.front() == L'"') v = v.substr(1, v.find(L'"', 1) - 1); // strip quotes
    return v;
}

bool StartupOn() { // any existing copy counts, wherever it lives
    std::wstring exe = BootExe();
    if (exe.empty() || GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) return false; // no entry, or exe deleted
    BYTE flags[12] = {};
    DWORD size = sizeof(flags);
    if (RegGetValueW(HKEY_CURRENT_USER, kApprovedKey, L"Astraeus", RRF_RT_REG_BINARY, nullptr, flags, &size) == ERROR_SUCCESS)
        return (flags[0] & 1) == 0; // settings > startup toggle: odd first byte = disabled
    return true;
}

void SetBoot(const std::wstring& exe) { // point the run key at exe and clear any settings disable
    std::wstring cmd = L"\"" + exe + L"\" " + kBootArg; // quoted for paths with spaces
    RegSetKeyValueW(HKEY_CURRENT_USER, kRunKey, L"Astraeus", REG_SZ, cmd.c_str(), (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
    BYTE flags[12] = {2}; // 2 = enabled
    RegSetKeyValueW(HKEY_CURRENT_USER, kApprovedKey, L"Astraeus", REG_BINARY, flags, sizeof(flags));
}

void SyncLogon() { sys::LogonTask(L"Astraeus", BootExe(), std::wstring(kBootArg) + L" " + kLogonArg, StartupOn()); } // follows the startup entry, task manager's switch included

void Restart(const std::wstring& exe);
void SetStartup(bool on) {
    std::wstring dst = InstallDir();
    if (!on) {
        RegDeleteKeyValueW(HKEY_CURRENT_USER, kRunKey, L"Astraeus");
        SyncLogon();
        return;
    }
    if (!Install(dst)) { // nothing safe to point at
        Log(L"Could not copy Astraeus to " + dst);
        return;
    }
    SetBoot(dst + L"\\Astraeus.exe");
    SyncLogon();
    if (_wcsicmp(app->dir.c_str(), dst.c_str()) != 0) Restart(dst + L"\\Astraeus.exe"); // switch over to the installed copy
}

void StartShortcut() { // a shortcut in the start menu, so astraeus can be found again after it's closed; rewritten only when it points somewhere else
    PWSTR programs = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_Programs, 0, nullptr, &programs))) return;
    std::wstring lnk = std::wstring(programs) + L"\\Astraeus.lnk";
    CoTaskMemFree(programs);
    std::wstring target = app->exePath, inst = InstallDir() + L"\\Astraeus.exe";
    if (_wcsicmp(BootExe().c_str(), inst.c_str()) == 0 && GetFileAttributesW(inst.c_str()) != INVALID_FILE_ATTRIBUTES) target = inst; // the copy that starts with windows and gets updated
    toast::Register(target); // a notification's buttons open this same copy
    Microsoft::WRL::ComPtr<IShellLinkW> link;
    Microsoft::WRL::ComPtr<IPersistFile> file;
    Microsoft::WRL::ComPtr<IPropertyStore> props;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link))) || FAILED(link.As(&file))) return;
    wchar_t now[MAX_PATH] = {};
    bool same = SUCCEEDED(file->Load(lnk.c_str(), STGM_READWRITE)) && SUCCEEDED(link->GetPath(now, MAX_PATH, nullptr, SLGP_RAWPATH)) && _wcsicmp(now, target.c_str()) == 0; // read and write: loaded read only, its properties can't be set
    if (FAILED(link.As(&props))) return; // only after the load: the store is the loaded shortcut's own
    PROPVARIANT had;
    PropVariantInit(&had);
    bool tagged = same && SUCCEEDED(props->GetValue(PKEY_AppUserModel_ID, &had)) && had.vt == VT_LPWSTR && had.pwszVal && !wcscmp(had.pwszVal, toast::kAppId); // windows finds our notifications' name and icon through this
    PropVariantClear(&had);
    if (same && tagged) return; // already right: nothing written
    std::wstring dir = target.substr(0, target.find_last_of(L'\\'));
    link->SetPath(target.c_str());
    link->SetWorkingDirectory(dir.c_str());
    link->SetDescription(L"Astraeus");
    link->SetIconLocation(target.c_str(), 0);
    PROPVARIANT id;
    if (SUCCEEDED(InitPropVariantFromString(toast::kAppId, &id))) {
        props->SetValue(PKEY_AppUserModel_ID, id);
        props->Commit();
        PropVariantClear(&id);
    }
    file->Save(lnk.c_str(), TRUE);
}

void MarkBoot() { // entries written before the greeting existed get the flag once
    wchar_t value[MAX_PATH * 2];
    DWORD size = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, kRunKey, L"Astraeus", RRF_RT_REG_SZ, nullptr, value, &size) != ERROR_SUCCESS) return;
    std::wstring v = value;
    if (v.empty() || v.front() != L'"' || v.find(kBootArg) != std::wstring::npos) return; // unquoted: a path with words after it wouldn't parse
    v = v + L" " + kBootArg;
    RegSetKeyValueW(HKEY_CURRENT_USER, kRunKey, L"Astraeus", REG_SZ, v.c_str(), (DWORD)((v.size() + 1) * sizeof(wchar_t))); // startup approval untouched: on or off as the user left it
}

void SyncBoot() { // launch-time housekeeping once startup is known to be on
    std::wstring dst = InstallDir(), inst = dst + L"\\Astraeus.exe", boot = BootExe();
    if (_wcsicmp(app->dir.c_str(), dst.c_str()) == 0) { // we are the installed copy
        DeleteFileW((app->exePath + L":Zone.Identifier").c_str()); // copies installed before this kept the download's mark
        return;
    }
    if (_wcsicmp(boot.c_str(), app->exePath.c_str()) == 0) { // entry points at this build folder: move it somewhere safe
        if (Install(dst)) SetBoot(inst);
    } else if (_wcsicmp(boot.c_str(), inst.c_str()) == 0) {
        Install(dst); // newer build run: refresh the boot copy
    } // else a copy the user placed elsewhere, leave it alone
}

bool LightTaskbar() { // the taskbar's own light/dark setting, not the panel's look or the apps' mode
    DWORD v = 0, size = sizeof(v);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"SystemUsesLightTheme", RRF_RT_REG_DWORD,
                 nullptr, &v, &size);
    return v != 0;
}

HICON TrayIcon() { // the white mark, or the same mark in near-black on a light taskbar
    UINT dpi = GetDpiForWindow(app->host);
    HICON white = (HICON)LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(101), IMAGE_ICON, GetSystemMetricsForDpi(SM_CXSMICON, dpi),
                                    GetSystemMetricsForDpi(SM_CYSMICON, dpi), 0);
    if (!white || !LightTaskbar()) return white;
    ICONINFO ii{};
    if (!GetIconInfo(white, &ii)) return white;
    if (!ii.hbmColor) {
        if (ii.hbmMask) DeleteObject(ii.hbmMask);
        return white;
    }
    BITMAP bm{};
    GetObjectW(ii.hbmColor, sizeof(bm), &bm);
    BITMAPINFO bi{};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), bm.bmWidth, -bm.bmHeight, 1, 32, BI_RGB};
    HICON dark = nullptr;
    void* bits = nullptr;
    HDC dc = GetDC(nullptr);
    HBITMAP color = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (color && GetDIBits(dc, ii.hbmColor, 0, bm.bmHeight, bits, &bi, DIB_RGB_COLORS)) {
        auto* px = static_cast<BYTE*>(bits);
        for (int i = 0; i < bm.bmWidth * bm.bmHeight; ++i) px[i * 4] = px[i * 4 + 1] = px[i * 4 + 2] = 0x1C; // keep the alpha, darken the ink
        ICONINFO di = ii;
        di.hbmColor = color;
        dark = CreateIconIndirect(&di);
    }
    ReleaseDC(nullptr, dc);
    if (color) DeleteObject(color);
    DeleteObject(ii.hbmColor);
    if (ii.hbmMask) DeleteObject(ii.hbmMask);
    if (!dark) return white;
    DestroyIcon(white);
    return dark;
}

void SetTrayIcon(NOTIFYICONDATAW& nid) {
    HICON old = app->trayIcon;
    app->trayIcon = TrayIcon();
    nid.hIcon = app->trayIcon;
    nid.uFlags |= NIF_ICON;
    if (old) DestroyIcon(old); // the shell copied it
}

void AddTray() {
    NOTIFYICONDATAW nid = {sizeof(nid)};
    nid.hWnd = app->host;
    nid.uID = kTrayId;
    nid.uFlags = NIF_MESSAGE | NIF_TIP;
    nid.uCallbackMessage = WM_APP_TRAY; // clicks come back to HostProc
    SetTrayIcon(nid);
    wcscpy_s(nid.szTip, L"Astraeus");
    app->trayOn = Shell_NotifyIconW(NIM_ADD, &nid) || Shell_NotifyIconW(NIM_MODIFY, &nid); // already there (a tray host's re-add call): kept as it is
}

void AddAppbar() { // only for the shell's fullscreen notices; a restarted explorer forgets it, so it's made again
    APPBARDATA abd = {sizeof(abd)};
    abd.hWnd = app->host;
    abd.uCallbackMessage = WM_APP_APPBAR;
    if (app->appbar) SHAppBarMessage(ABM_REMOVE, &abd); // the old registration, if the shell still has it
    app->appbar = SHAppBarMessage(ABM_NEW, &abd) != FALSE;
}

void SyncMix() { // the mixer's fast timer and shortcuts, only while something needs them
    static bool fast = false, keys = false;
    Model& m = *app->model;
    if (m.DeskFast() != fast) {
        fast = !fast;
        if (fast) SetTimer(app->host, kMixTimer, kMixMs, nullptr);
        else KillTimer(app->host, kMixTimer);
    }
    bool want = m.desk.keys && m.deskEngine.Owner(); // one app takes the keys: the one applying the mix
    if (want == keys) return;
    keys = want;
    static constexpr UINT kVk[Model::kMixKeys] = {'M', 'P', VK_OEM_4, VK_OEM_6, '1', '2', '3', '4', '5', '6', '7', '8'}; // ctrl+alt+: mic, profile, [ chat, ] game, groups
    for (int k = 0; k < Model::kMixKeys; ++k)
        if (want) RegisterHotKey(app->host, kMixKeyId + k, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, kVk[k]); // a key another app holds is skipped
        else UnregisterHotKey(app->host, kMixKeyId + k);
}

void RetryShell() { // early at sign-in explorer may not take the icon or the appbar yet: asked again until it does
    if (app->trayOn && app->appbar) return;
    if (app->ticks > kShellFastTicks && app->ticks % kShellSlowTicks) return; // a shell that never comes: a calm retry
    if (!app->trayOn) AddTray();
    if (!app->appbar) AddAppbar();
    if (app->trayOn && app->appbar) Log(L"Shell ready after " + std::to_wstring(app->ticks) + L" s");
}

void RemoveTray() {
    NOTIFYICONDATAW nid = {sizeof(nid)};
    nid.hWnd = app->host;
    nid.uID = kTrayId;
    Shell_NotifyIconW(NIM_DELETE, &nid);
}

void Notify(const wchar_t* title, const wchar_t* text, const std::vector<toast::Button>& buttons = {}, bool stay = false) {
    if (toast::Show(title, text, buttons, stay)) return; // windows' own notification: our name and icon, and buttons that act
    NOTIFYICONDATAW nid = {sizeof(nid)}; // notifications off for us, or no shortcut yet: the tray's notice still says it
    nid.hWnd = app->host;
    nid.uID = kTrayId;
    nid.uFlags = NIF_INFO;
    nid.dwInfoFlags = NIIF_INFO | NIIF_NOSOUND; // silent, our own sound plays
    wcscpy_s(nid.szInfoTitle, title);
    wcscpy_s(nid.szInfo, text);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void SyncTrayAccess() {
    constexpr float kMenuMax = 1.5f; // a menu has a screen edge to stay inside
    tray::SetAccess((std::min)(app->model->TextPct() / 100.0f, kMenuMax), app->model->a11yReader != 0);
}

void ShowMenu() {
    SyncTrayAccess();
    tray::Show(app->host, app->drawer->Shell(), StartupOn()); // themed popup, picks arrive as WM_COMMAND
}

FILETIME IniTime() {
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    GetFileAttributesExW(app->cfgPath.c_str(), GetFileExInfoStandard, &fa);
    return fa.ftLastWriteTime;
}

void ReloadIni() { // astraeus.ini was saved: read it again, no restart needed
    FILETIME now = IniTime();
    if (CompareFileTime(&now, &app->iniTime) == 0) return; // the log or another file in the folder, not the config
    HANDLE probe = CreateFileW(app->cfgPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (probe == INVALID_HANDLE_VALUE) { // mid-save (renamed away) or held by the editor: looked at again shortly, never read as missing and reset to defaults
        if (++app->iniTries < kIniTries) SetTimer(app->host, kIniTimer, kIniSettleMs, nullptr);
        return;
    }
    CloseHandle(probe);
    app->iniTries = 0;
    app->iniTime = now;
    UINT mods = app->cfg.hotMods, key = app->cfg.hotKey;
    app->cfg = Config::Load(app->cfgPath); // the drawer and model hold a reference to this same object
    for (const auto& w : app->cfg.warns) Log(w);
    if (mods != app->cfg.hotMods || key != app->cfg.hotKey) { // a new shortcut
        UnregisterHotKey(app->host, kHotId);
        if (app->cfg.hotKey && !RegisterHotKey(app->host, kHotId, app->cfg.hotMods | MOD_NOREPEAT, app->cfg.hotKey)) Log(L"The shortcut is taken by another app");
    }
    if (app->drawer) app->drawer->Reconfig();
    Log(L"Reloaded astraeus.ini");
}

void Restart(const std::wstring& exe) {
    if (app->mutex) {
        ReleaseMutex(app->mutex); // free guard so new instance can start
        CloseHandle(app->mutex);
        app->mutex = nullptr;
    }
    ShellExecuteW(nullptr, L"open", exe.c_str(), nullptr, nullptr, SW_SHOWNORMAL); // relaunch self, then quit
    PostQuitMessage(0);
}

void Relaunch() { // an update staged: the new copy starts, waits for us to go, then takes our place
    if (app->restartPending && sys::StartUpdate()) {
        if (app->mutex) ReleaseMutex(app->mutex), CloseHandle(app->mutex), app->mutex = nullptr;
        PostQuitMessage(0);
        return;
    }
    Restart(app->exePath);
}

LRESULT CALLBACK HostProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (app && msg == WM_SETTINGCHANGE && wp == 0 && lp && !wcsncmp(reinterpret_cast<const wchar_t*>(lp), L"ImmersiveColorSet", 18)) { // taskbar went light or dark
        NOTIFYICONDATAW nid = {sizeof(nid)};
        nid.hWnd = app->host;
        nid.uID = kTrayId;
        SetTrayIcon(nid);
        Shell_NotifyIconW(NIM_MODIFY, &nid);
        return 0;
    }
    if (app && app->tbMsg != 0 && msg == app->tbMsg) { // explorer restarted, icon and appbar lost
        AddTray();
        AddAppbar();
        if (app->drawer) app->drawer->SetFull(false); // its "fullscreen is over" died with it
        return 0;
    }
    switch (msg) {
    case WM_TIMER:
        if (wp == kIniTimer) {
            KillTimer(hwnd, kIniTimer);
            ReloadIni();
            return 0;
        }
        if (wp == kMixTimer && app->model) {
            app->model->DeskTick(kMixMs / 1000.0f, true);
            if (app->model->mixerOpen) app->drawer->Repaint(); // the meters move
            return 0;
        }
        if (wp == kSecTimer && app->model) {
            app->model->Tick(); // refresh stats, clock, timer
            ++app->ticks;
            RetryShell();
            if (app->ticks == 3) app->model->Prefetch(); // weather is ready before the panel first opens
            if (app->ticks == kTidyTick) sys::clips::Tidy();
            if (app->cfg.autoUpdate && app->model->autoUpdate && (app->ticks == 30 || app->ticks % 10800 == 0)) // 30s after launch, then every 3h
                app->updater.Check(app->host, WM_APP_UPDATE);
            if (app->restartPending && !app->drawer->Busy() && !app->drawer->UnderFullscreen()) Relaunch(); // never yank the panel away mid-use, nor a game or a video out of fullscreen: a starting copy can take the focus
            app->drawer->OnSecond();
            if (faces::state::WaterDue() && !app->drawer->AskDrink()) faces::state::WaterLater(kDrinkRetrySec); // the panel's open or a game has the screen: soon, not a whole wait later
            SyncMix();
            if (int ev = app->model->focusEvent) { // a focus block or a break just ended
                app->model->focusEvent = 0;
                const wchar_t* title = ev == 1 ? L"Focus done" : L"Break's over";
                std::wstring detail = ev == 1 ? std::to_wstring(app->model->breakMin) + L" min break, then round " + std::to_wstring(app->model->focusRound + 1)
                                              : L"Round " + std::to_wstring(app->model->focusRound) + L", " + std::to_wstring(app->model->focusMin) + L" min";
                sound::Play(ev == 1 ? sound::Cue::FocusDone : sound::Cue::BreakDone); // falling to ease off, rising to begin again
                app->drawer->Peek(title, detail);
                Notify(title, detail.c_str());
            }
            if (app->model->TimerDone()) { // countdown just hit zero
                std::wstring detail = app->model->TimerName() + L" timer is up";
                sound::Play(sound::Cue::Timer);
                app->drawer->Peek(L"Timer finished", detail); // in-app drop banner
                Notify(L"Timer finished", detail.c_str(), {{L"Start again", L"again"}}); // plus windows' own, with the same timer one press away
            }
            if (app->model->TickAlarms()) {
                app->model->alarmBellTick = 0;
                sound::Play(sound::Cue::Alarm);
                if (const Alarm* a = app->model->alarms.Ringing()) {
                    std::wstring alarmText = AlarmStore::FormatTime(a->hour, a->minute);
                    if (!a->label.empty()) alarmText += L" - " + a->label;
                    Notify(L"Alarm", alarmText.c_str(), {{L"Snooze 5 min", L"snooze"}, {L"Dismiss", L"dismiss"}}, true); // stays until it's answered, as an alarm should
                }
                app->drawer->RingAlarm();
            } else if (app->model->alarms.Ringing()) {
                ++app->model->alarmBellTick;
                if (app->model->alarmBellTick < kAlarmRingTicks && app->model->alarmBellTick % kAlarmBellEvery == 0) sound::Play(sound::Cue::Alarm);
            }
        }
        return 0;
    case WM_APP_UPDATE:
        switch (wp) {
        case sys::Updater::kInstalled:
            tray::SetUpdate(tray::Upd::Installed, app->updater.Applied());
            app->restartPending = true;
            break;
        case sys::Updater::kDownloading: tray::SetUpdate(tray::Upd::Downloading, app->updater.Applied()); break;
        case sys::Updater::kCurrent: tray::SetUpdate(tray::Upd::Current); break;
        case sys::Updater::kOffline: tray::SetUpdate(tray::Upd::Offline); break;
        case sys::Updater::kUnverified: tray::SetUpdate(tray::Upd::Unverified); break;
        default: tray::SetUpdate(tray::Upd::Failed); break;
        }
        return 0;
    case WM_HOTKEY:
        if (wp == kHotId && app->drawer) app->drawer->KeyOpen(); // the shortcut
        if (wp >= kMixKeyId && wp < kMixKeyId + Model::kMixKeys && app->model) { // a mixer shortcut
            app->model->DeskKey((int)wp - kMixKeyId);
            if (!app->model->deskSay.empty()) app->drawer->Peek(L"Mixer", app->model->deskSay, kMixIcon), app->model->deskSay.clear();
        }
        return 0;
    case WM_APP_TRAY:
        if (LOWORD(lp) == WM_LBUTTONUP) app->drawer->Toggle(); // left click opens/closes
        else if (LOWORD(lp) == WM_RBUTTONUP || LOWORD(lp) == WM_CONTEXTMENU) ShowMenu(); // right click or keyboard menu
        return 0;
    case WM_APP_APPBAR:
        if (wp == ABN_FULLSCREENAPP && app->cfg.hideFull) app->drawer->SetFull(lp != 0); // hide while game/video fullscreen
        return 0;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case kOpen: app->drawer->Toggle(); break;
        case kSettings: app->drawer->ShowSettings(); break;
        case kConfig: ShellExecuteW(nullptr, L"open", L"notepad.exe", (L"\"" + app->cfgPath + L"\"").c_str(), nullptr, SW_SHOWNORMAL); break; // edit ini in notepad
        case kStartup: SetStartup(!StartupOn()); break;
        case kRestart: Relaunch(); break;
        case kUpdate: app->updater.Check(app->host, WM_APP_UPDATE, true); break; // the tray row shows the outcome
        case kExit: PostQuitMessage(0); break;
        case kWake: // started again by hand: show up, whatever sign-in left behind
            app->drawer->Wake();
            if (!app->trayOn) AddTray();
            break;
        case kPlayFull: app->drawer->PlayFull(); break; // halobar's album cover
        case kSnooze: app->model->SnoozeAlarm(); break; // a notification's buttons, through an astraeus: link; the banner follows on the next second
        case kDismiss: app->model->DismissAlarm(); break;
        case kAgain:
            if (int s = app->model->TimerSeconds(); s > 0) app->model->StartTimer(s);
            break;
        case kOpenPanel: app->drawer->KeyOpen(); break;
        case kExport: // from settings: windows' own dialogs, owned by the host so the panel can go
            SetForegroundWindow(hwnd); // we were just clicked: the dialog may come to the front
            if (backup::Export(hwnd, app->cfgPath)) Notify(L"Settings exported", L"Accounts are left out: connect them again after an import");
            break;
        case kImport:
            SetForegroundWindow(hwnd);
            if (backup::Import(hwnd, app->cfgPath)) Restart(app->exePath); // a clean start on the imported settings
            break;
        case kReset:
            SetForegroundWindow(hwnd); // it asks first: the question may come to the front
            if (backup::Reset(hwnd)) Restart(app->exePath);
            break;
        }
        return 0;
    case WM_ENDSESSION:
        if (wp) {
            if (app && app->model) app->model->clip.Off(); // a clip still waiting for its last seconds takes what there is
            sys::clip::WaitUnderway(kSavesWaitMs); // here: windows may end us as soon as this returns
            PostQuitMessage(0); // logoff/shutdown, exit cleanly
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

bool CreateHost(HINSTANCE instance) {
    WNDCLASSEXW wc = {sizeof(wc)};
    wc.lpfnWndProc = HostProc;
    wc.hInstance = instance;
    wc.lpszClassName = L"AstraeusHost";
    RegisterClassExW(&wc);
    app->host = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"Astraeus", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, instance, nullptr); // invisible, no taskbar button
    if (!app->host) return false;
    app->tbMsg = RegisterWindowMessageW(L"TaskbarCreated"); // broadcast when explorer restarts
    ChangeWindowMessageFilterEx(app->host, WM_COMMAND, MSGFLT_ALLOW, nullptr); // halobar's cover and a second launch reach us even across integrity levels
    ChangeWindowMessageFilterEx(app->host, app->tbMsg, MSGFLT_ALLOW, nullptr);
    AddTray();
    AddAppbar();
    if (!app->trayOn || !app->appbar) Log(L"Shell not ready at start, retrying");
    SetCoalescableTimer(app->host, kSecTimer, 1000, nullptr, 250); // 1s tick drives model
    PostMessageW(app->host, WM_TIMER, kSecTimer, 0); // the first tick now, not a second from now: the pill shows the moment the loop runs
    if (app->cfg.hotKey && !RegisterHotKey(app->host, kHotId, app->cfg.hotMods | MOD_NOREPEAT, app->cfg.hotKey)) // windows tells us when it's pressed, nothing polls
        Log(L"The shortcut is taken by another app");
    return true;
}

void DestroyHost() {
    if (!app->host) return;
    if (app->appbar) {
        APPBARDATA abd = {sizeof(abd)};
        abd.hWnd = app->host;
        SHAppBarMessage(ABM_REMOVE, &abd); // unregister or shell keeps stale entry
    }
    RemoveTray();
    DestroyWindow(app->host);
}

wchar_t crashLog[MAX_PATH] = {}; // filled at start: the crash handler mustn't build strings

LONG WINAPI Crashed(EXCEPTION_POINTERS* ep) { // the reason goes to astraeus.log, so a start that died at sign-in can be told apart from one that never ran
    HANDLE f = crashLog[0] ? CreateFileW(crashLog, FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, 0, nullptr) : INVALID_HANDLE_VALUE;
    if (f == INVALID_HANDLE_VALUE) return EXCEPTION_CONTINUE_SEARCH;
    HMODULE mod = nullptr;
    void* at = ep && ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionAddress : nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)at, &mod);
    wchar_t name[MAX_PATH] = L"?";
    if (mod) GetModuleFileNameW(mod, name, MAX_PATH);
    char line[MAX_PATH * 3 + 96];
    int n = _snprintf_s(line, _TRUNCATE, "Crashed: code %08lX at %ls+0x%llX\r\n", ep && ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionCode : 0, name,
                        (unsigned long long)((const char*)at - (const char*)mod));
    DWORD written;
    if (n > 0) WriteFile(f, line, (DWORD)n, &written, nullptr);
    CloseHandle(f);
    return EXCEPTION_CONTINUE_SEARCH; // windows' own error reporting still runs
}

template <class F> bool Boot(const wchar_t* what, F&& step) { // a start step retried with a pause instead of quitting: at sign-in it can fail only because it's early
    for (int i = 1; i <= kBootTries; ++i) {
        if (step()) {
            if (i > 1) Log(std::wstring(what) + L" worked on try " + std::to_wstring(i));
            return true;
        }
        if (i == 1) Log(std::wstring(what) + L" failed, retrying");
        Sleep(kBootWaitMs);
    }
    Log(std::wstring(what) + L" failed, giving up");
    return false;
}

void Run() {
    MSG msg;
    for (;;) {
        Drawer& d = *app->drawer;
        if (d.NeedsFrame() && !d.FrameWait()) d.Frame(); // no waitable yet, draw once to create it
        HANDLE waits[8];
        if (d.StudioNeeds() && !d.StudioWait()) d.StudioFrame();
        if (d.CapNeeds() && !d.CapWait()) d.CapFrame();
        if (d.DeskNeeds() && !d.DeskWait()) d.DeskFrame(); // no waitable yet, draw once to create it
        if (d.FloatNeeds() && !d.FloatWait()) d.FloatFrame();
        DWORD n = 0;
        HANDLE frame = d.NeedsFrame() ? d.FrameWait() : nullptr; // only wait on vsync while animating
        if (frame) waits[n++] = frame;
        HANDLE dash = d.BoardNeeds() ? d.BoardWait() : nullptr; // the dashboard paces itself on its own screen
        if (dash) waits[n++] = dash;
        HANDLE pill = d.DeskNeeds() ? d.DeskWait() : nullptr; // the desktop pill, only while it has something to draw
        if (pill) waits[n++] = pill;
        HANDLE lyr = d.FloatNeeds() ? d.FloatWait() : nullptr; // floating lyrics, only while something on them moves
        if (lyr) waits[n++] = lyr;
        HANDLE studio = d.StudioNeeds() ? d.StudioWait() : nullptr; // the clip studio, only while it has something to draw
        if (studio) waits[n++] = studio;
        HANDLE cap = d.CapNeeds() ? d.CapWait() : nullptr; // the capture overlay or the screenshot editor, while something moves
        if (cap) waits[n++] = cap;
        if (app->iniWatch != INVALID_HANDLE_VALUE) waits[n++] = app->iniWatch; // a write to astraeus.ini wakes us, nothing polls it
        constexpr DWORD kPillPatienceMs = 250; // the pill's editor covers the screen: a signal that never comes must not leave it frozen there
        DWORD r = MsgWaitForMultipleObjectsEx(n, n ? waits : nullptr, pill || lyr ? kPillPatienceMs : INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE); // sleep until vsync or input, 0 cpu idle
        if (r < WAIT_OBJECT_0 + n && waits[r - WAIT_OBJECT_0] == app->iniWatch) { // the folder changed: settle, then look at the ini
            FindNextChangeNotification(app->iniWatch);
            SetTimer(app->host, kIniTimer, kIniSettleMs, nullptr);
        }
        if (frame && r == WAIT_OBJECT_0) d.Frame(); // then fall through: glass commits its blur outline from queued messages, it must not wait a frame
        if (dash && r < WAIT_OBJECT_0 + n && waits[r - WAIT_OBJECT_0] == dash) d.BoardFrame();
        if (pill && (r == WAIT_TIMEOUT || (r < WAIT_OBJECT_0 + n && waits[r - WAIT_OBJECT_0] == pill))) d.DeskFrame();
        if (lyr && (r == WAIT_TIMEOUT || (r < WAIT_OBJECT_0 + n && waits[r - WAIT_OBJECT_0] == lyr))) d.FloatFrame();
        if (studio && r < WAIT_OBJECT_0 + n && waits[r - WAIT_OBJECT_0] == studio) d.StudioFrame();
        if (cap && r < WAIT_OBJECT_0 + n && waits[r - WAIT_OBJECT_0] == cap) d.CapFrame();
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { // drain all queued input
            if (msg.message == WM_QUIT) return;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
}

}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    HEAP_OPTIMIZE_RESOURCES_INFORMATION heap = {HEAP_OPTIMIZE_RESOURCES_CURRENT_VERSION, 0};
    HeapSetInformation(nullptr, HeapOptimizeResources, &heap, sizeof(heap)); // heaps hand freed memory back sooner
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2); // crisp on mixed dpi monitors
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL); // smoother animation under load
    const wchar_t* line = GetCommandLineW();
    if (sys::ApplyUpdate(line)) return 0; // the staged update putting itself in place: it starts the real copy and leaves
    bool boot = wcsstr(line, kBootArg) != nullptr;
    if (wcsstr(line, kLogonArg) && !StartupOn()) { // the logon task, after task manager's switch went off: nothing to start, and no task next time
        sys::LogonTask(L"Astraeus", L"", L"", false);
        Sleep(kTaskGoneMs);
        return 0;
    }
    if (std::wstring act = toast::Action(line); !act.empty()) { // a notification's button: the copy that's running does it
        UINT cmd = act == L"snooze" ? tray::kSnooze : act == L"dismiss" ? tray::kDismiss : act == L"again" ? tray::kAgain : tray::kOpenPanel;
        if (HWND running = FindWindowW(L"AstraeusHost", nullptr)) {
            AllowSetForegroundWindow(ASFW_ANY); // the panel may come forward
            PostMessageW(running, WM_COMMAND, cmd, 0);
            return 0;
        }
        if (cmd != tray::kOpenPanel) return 0; // nothing running to snooze or start again: nothing to do
    }
    SetCurrentProcessExplicitAppUserModelID(toast::kAppId); // our notifications carry the start menu shortcut's name and icon
    HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Local\\Astraeus.Native");
    if (!mutex || WaitForSingleObject(mutex, boot ? 0 : 3000) == WAIT_TIMEOUT) { // wait for old instance on restart, else bail; the second of the logon task and the startup entry just leaves, at once
        if (HWND running = boot ? nullptr : FindWindowW(L"AstraeusHost", nullptr)) PostMessageW(running, WM_COMMAND, tray::kWake, 0); // opened by hand while it runs: that one shows itself
        return 0;
    }
    if (sys::HandOffUpdate(line)) { // an update staged before the last session ended: it goes in now, then starts us again
        ReleaseMutex(mutex);
        CloseHandle(mutex);
        return 0;
    }
    if (FAILED(OleInitialize(nullptr))) return 1; // an sta for wic and the shell, plus ole for the shelf's drag and drop
    SetUnhandledExceptionFilter(Crashed);

    App state;
    app = &state;
    state.mutex = mutex;
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    state.exePath = exe;
    PathRemoveFileSpecW(exe);
    state.dir = exe;
    state.cfgPath = state.dir + L"\\astraeus.ini";
    state.cfg = Config::Load(state.cfgPath);
    for (const auto& w : state.cfg.warns) Log(w); // bad ini keys go to log
    wcscpy_s(crashLog, (state.dir + L"\\astraeus.log").c_str());
    Log(L"Start " APP_VER_W L", " + std::to_wstring(GetTickCount64() / 1000) + L" s after boot, " + state.exePath); // one line a launch: a start at sign-in that never showed still leaves this

    if (!Boot(L"Graphics initialisation", [&] { return gfx::Init(state.dir + L"\\fonts"); })) return 1; // shared d2d/dwrite factories + bundled fonts
    state.model = std::make_unique<Model>(state.cfg);
    bool made = Boot(L"Window creation", [&] {
        if (CreateHost(instance)) {
            state.drawer = std::make_unique<Drawer>(state.cfg, *state.model);
            if (state.drawer->Create(instance)) return true;
        }
        state.drawer.reset(); // half made: down again, the next try starts clean
        DestroyHost();
        app->host = nullptr;
        return false;
    });
    if (!made) return 1;
    state.model->Start(state.drawer->Hwnd()); // background pollers post to drawer
    UndoRename(); // before the startup entry is read
    SyncTrayAccess();
    if (!StartupOn()) tray::Ask(app->host, state.drawer->Shell()); // asks every launch while off
    else SyncBoot(), MarkBoot();
    SyncLogon();
    if (boot) state.drawer->Greet(); // started with windows: the home page says hello until the mouse moves
    StartShortcut(); // after the boot copy is settled, so the shortcut points at it
    bool updated = sys::FinishUpdate(line);
    state.model->LoadNews(updated); // what's new: a card in the panel until it's put away
    if (updated) { // first run after a swap
        if (!state.model->quiet) state.drawer->SayUpdated(); // do not disturb: the tray still says so
        tray::SetUpdate(tray::Upd::Updated); // the tray says so too until the next check
    }
    state.iniTime = IniTime();
    state.iniWatch = FindFirstChangeNotificationW(state.dir.c_str(), FALSE, FILE_NOTIFY_CHANGE_LAST_WRITE); // edits to astraeus.ini apply live

    Run();

    if (state.iniWatch != INVALID_HANDLE_VALUE) FindCloseChangeNotification(state.iniWatch);
    if (state.model->awake) sys::SetAwake(false); // restore normal sleep
    state.drawer.reset(); // drawer before model, it holds a ref
    state.model.reset();
    DestroyHost();
    gfx::Shutdown();
    if (state.mutex) { // before the wait: started again at once, the new copy finds its place free
        ReleaseMutex(state.mutex);
        CloseHandle(state.mutex);
    }
    sys::clip::WaitUnderway(kSavesWaitMs); // the key pressed and then quit: the clip is there. everything of ours is off the screen by now
    OleUninitialize();
    return 0;
}
