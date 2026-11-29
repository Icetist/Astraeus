// The capture page's keys. A low-level hook sees a key before windows acts on it, so printscreen reaches us before the
// snipping tool and win + shift + r before the shell. A matched press is swallowed whole (its repeats and its release too),
// and when the windows key was part of it a harmless key is sent so letting go of win doesn't open start. The hook lives on a
// thread of its own that does nothing else: windows drops a hook that's slow to answer, and the ui thread is sometimes busy.
#include "sys_keys.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>

namespace sys::keys {

namespace {

constexpr WORD kQuietKey = 0xE8; // unassigned: windows sees "another key" between win down and up, and start stays shut
constexpr DWORD kStopWaitMs = 2000;

std::mutex mu; // guards what the hook reads
HWND notify = nullptr;
UINT msg = 0;
std::vector<int> combos;
std::atomic<bool> picking{false};
DWORD swallowed = 0; // the key whose press was taken: its repeats and release are taken too; the hook thread's alone
std::atomic<DWORD> workerId{0}; // the hook's thread while it runs
HANDLE workerReady = CreateEventW(nullptr, FALSE, FALSE, nullptr), workerGone = CreateEventW(nullptr, FALSE, FALSE, nullptr);

bool Modifier(DWORD vk) {
    return vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL || vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU || vk == VK_SHIFT || vk == VK_LSHIFT ||
           vk == VK_RSHIFT || vk == VK_LWIN || vk == VK_RWIN;
}

int Held() {
    return (GetAsyncKeyState(VK_CONTROL) < 0 ? kCtrl : 0) | (GetAsyncKeyState(VK_MENU) < 0 ? kAlt : 0) | (GetAsyncKeyState(VK_SHIFT) < 0 ? kShift : 0) |
           (GetAsyncKeyState(VK_LWIN) < 0 || GetAsyncKeyState(VK_RWIN) < 0 ? kWin : 0);
}

void Quiet() {
    INPUT in[2] = {};
    in[0].type = in[1].type = INPUT_KEYBOARD;
    in[0].ki.wVk = in[1].ki.wVk = kQuietKey;
    in[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(2, in, sizeof(INPUT));
}

LRESULT CALLBACK Proc(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION) {
        const auto* k = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lp);
        bool down = wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN, up = wp == WM_KEYUP || wp == WM_SYSKEYUP;
        if (k->vkCode != kQuietKey && !Modifier(k->vkCode)) { // keys sent by macro tools count too; only our own quiet key is passed by
            if (swallowed == k->vkCode) { // a taken key held down repeats: still taken, and acted on only once
                if (up) swallowed = 0;
                return 1;
            }
            if (down) {
                int combo = Held() | (int)(k->vkCode & 0xFF);
                HWND to;
                UINT m;
                int at = -1;
                {
                    std::lock_guard<std::mutex> g(mu);
                    to = notify, m = msg;
                    auto it = std::find(combos.begin(), combos.end(), combo);
                    if (it != combos.end()) at = (int)(it - combos.begin());
                }
                if (picking.exchange(false)) {
                    swallowed = k->vkCode;
                    if (combo & kWin) Quiet();
                    PostMessageW(to, m, kPicked, combo);
                    return 1;
                }
                if (at >= 0 && (combo & 0xFF)) {
                    swallowed = k->vkCode;
                    if (combo & kWin) Quiet();
                    PostMessageW(to, m, (WPARAM)at, 0);
                    return 1;
                }
            }
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

void Loop() { // the hook's own thread: it answers windows at once, whatever the ui thread is doing
    MSG m;
    PeekMessageW(&m, nullptr, WM_USER, WM_USER, PM_NOREMOVE); // a queue first, so the quit can't arrive before there's somewhere to land
    HHOOK hook = SetWindowsHookExW(WH_KEYBOARD_LL, Proc, GetModuleHandleW(nullptr), 0);
    workerId = GetCurrentThreadId();
    SetEvent(workerReady);
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    if (hook) UnhookWindowsHookEx(hook);
    SetEvent(workerGone);
}

void Sync() {
    bool want;
    {
        std::lock_guard<std::mutex> g(mu);
        want = notify && (picking || std::any_of(combos.begin(), combos.end(), [](int c) { return (c & 0xFF) != 0; }));
    }
    if (want && !workerId) {
        std::thread(Loop).detach(); // never joined: at exit windows ends it with the process
        WaitForSingleObject(workerReady, kStopWaitMs);
    } else if (!want && workerId) {
        PostThreadMessageW(workerId, WM_QUIT, 0, 0);
        WaitForSingleObject(workerGone, kStopWaitMs);
        workerId = 0;
    }
}

}

void Watch(HWND n, UINT m, const std::vector<int>& c) {
    {
        std::lock_guard<std::mutex> g(mu);
        notify = n, msg = m, combos = c;
    }
    Sync();
}

void Pick(bool on) {
    picking = on;
    Sync();
}

bool Picking() { return picking; }

std::wstring Name(int combo) {
    if (!(combo & 0xFF)) return L"None";
    std::wstring s;
    if (combo & kWin) s += L"Win + ";
    if (combo & kCtrl) s += L"Ctrl + ";
    if (combo & kAlt) s += L"Alt + ";
    if (combo & kShift) s += L"Shift + ";
    UINT vk = combo & 0xFF;
    switch (vk) {
    case VK_SNAPSHOT: return s + L"PrtScn";
    case VK_PAUSE: return s + L"Pause";
    case VK_SCROLL: return s + L"Scroll Lock";
    case VK_INSERT: return s + L"Insert";
    case VK_DELETE: return s + L"Delete";
    case VK_HOME: return s + L"Home";
    case VK_END: return s + L"End";
    case VK_PRIOR: return s + L"Page Up";
    case VK_NEXT: return s + L"Page Down";
    case VK_SPACE: return s + L"Space";
    default: break;
    }
    if (vk >= VK_F1 && vk <= VK_F24) return s + L"F" + std::to_wstring(vk - VK_F1 + 1);
    wchar_t name[32] = {};
    UINT scan = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    if (scan && GetKeyNameTextW((LONG)(scan << 16), name, (int)std::size(name))) return s + name;
    return s + L"Key " + std::to_wstring(vk);
}

}
