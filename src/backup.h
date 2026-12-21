#pragma once
#include <windows.h>
#include <string>

// astraeus' settings as one .ini file: the panel's choices, lists and widgets from the registry plus astraeus.ini itself; no keys, passwords or addresses
namespace backup {

bool Export(HWND owner, const std::wstring& iniPath); // asks where with a save dialog; false if cancelled or not written, which it says itself
bool Import(HWND owner, const std::wstring& iniPath); // asks which file, shows what's in it and saves the settings there are; true once it's applied and astraeus should restart
bool Reset(HWND owner = nullptr); // offers to save a copy, then every panel setting goes back to its default and the caller restarts; false if cancelled
bool ExportTo(const std::wstring& file, const std::wstring& iniPath, const wchar_t* regKey); // the work behind the dialogs, on any key
bool ImportFrom(const std::wstring& file, const std::wstring& iniPath, const wchar_t* regKey);
void ResetKey(const wchar_t* regKey);

}
