#pragma once
// Keys taken from windows itself: printscreen and win-key combinations, which ordinary hotkeys can't hold, caught by a
// low-level keyboard hook ahead of the snipping tool. Only while the capture page has them; quitting gives them back.
#include <windows.h>

#include <string>
#include <vector>

namespace sys::keys {

// a combo: the low byte a virtual key, then these
constexpr int kCtrl = 0x100, kAlt = 0x200, kShift = 0x400, kWin = 0x800;
constexpr WPARAM kPicked = 0xFFFF; // wparam when a key was picked; lparam the combo

void Watch(HWND notify, UINT msg, const std::vector<int>& combos); // a press of combos[i] posts msg with wparam i and never reaches other apps; empty stops the hook
void Pick(bool on); // the next combination pressed is posted as kPicked, and swallowed
bool Picking();
std::wstring Name(int combo); // "Win + Shift + R", "PrtScn"

}
