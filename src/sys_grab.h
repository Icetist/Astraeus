#pragma once
// What's on screen, caught at full quality: every monitor at its own resolution in one go, an hdr screen brought down to
// what the eye saw rather than washed out or blown out, and a window on its own with whatever covers it left out.
#include <windows.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace sys::grab {

struct Picture {
    UINT w = 0, h = 0;
    std::vector<uint8_t> px; // bgra, premultiplied; opaque, except a window's clear corners
    std::vector<uint16_t> hdr; // rgba half floats in scrgb when it came off an hdr screen and was asked for: a .jxr keeps all of it
    float white = 1; // that screen's sdr white in scrgb (1 = 80 nits)
    bool Empty() const { return px.empty(); }
};

struct Source { // a picture handed over some rows at a time: a big one is never held a second time just to be written
    UINT w = 0, h = 0;
    UINT step = 0; // the most rows asked for at once
    bool alpha = false; // some of it is clear
    std::function<bool(UINT y, UINT rows, uint8_t* out)> rows; // bgra, premultiplied, w * 4 bytes a row; asked from top to bottom, each row once
};

struct Screen {
    HMONITOR mon = nullptr;
    RECT rc{}; // where it sits, in screen pixels
    Picture pic;
};

std::vector<Screen> Screens(bool cursor, bool keepHdr); // every monitor as it is this instant; cursor: the pointer drawn in where it is; keepHdr: Picture::hdr filled too, 8 bytes a pixel only a .jxr has a use for
bool Window(HWND w, bool cursor, Picture& out); // the window alone, at its own size
Picture Crop(const Picture& p, const RECT& r); // r in the picture's own pixels, clamped to it
enum Format { kPng, kJpg, kJxr };
Source Rows(const Picture& p); // all of it, while p stays where it is
// fresh, in all three: for a name nothing had when it was chosen. a file there by now is newer, the editor's: it stays, and that counts as saved
bool Save(const Picture& p, const std::wstring& path, int format, int quality, bool fresh = false); // quality 1..100 for jpg; jxr keeps the hdr when there's any
bool Save(const Source& s, const std::wstring& path, int format, int quality, bool fresh = false); // png or jpg
bool SaveFile(const std::vector<uint8_t>& file, const std::wstring& path, bool fresh = false); // a whole file already made, put there as safely
bool Png(const Source& s, std::vector<uint8_t>& out); // a png file in memory
bool Offer(HWND owner, const std::vector<uint8_t>& png); // onto the clipboard: the png now, the bitmap only when an app asks. the owner answers WM_RENDERFORMAT with Render, and keeps the png until WM_DESTROYCLIPBOARD
void Render(UINT format, const std::vector<uint8_t>& png); // what WM_RENDERFORMAT asked for
bool Text(const Picture& p, std::wstring& out); // the words in it, line by line, read by windows on this pc; blocks: call it off the ui thread
bool CopyText(HWND owner, const std::wstring& s);

}
