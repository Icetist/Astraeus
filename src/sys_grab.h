#pragma once
// What's on screen, caught at full quality: every monitor at its own resolution in one go, an hdr screen brought down to
// what the eye saw rather than washed out or blown out, and a window on its own with whatever covers it left out.
#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

namespace sys::grab {

struct Picture {
    UINT w = 0, h = 0;
    std::vector<uint8_t> px; // bgra, premultiplied; opaque, except a window's clear corners
    std::vector<uint16_t> hdr; // rgba half floats in scrgb when it came off an hdr screen: a .jxr keeps all of it
    float white = 1; // that screen's sdr white in scrgb (1 = 80 nits)
    bool Empty() const { return px.empty(); }
};

struct Screen {
    HMONITOR mon = nullptr;
    RECT rc{}; // where it sits, in screen pixels
    Picture pic;
};

std::vector<Screen> Screens(bool cursor); // every monitor as it is this instant; cursor: the pointer drawn in where it is
bool Window(HWND w, bool cursor, Picture& out); // the window alone, at its own size
Picture Crop(const Picture& p, const RECT& r); // r in the picture's own pixels, clamped to it
enum Format { kPng, kJpg, kJxr };
bool Save(const Picture& p, const std::wstring& path, int format, int quality); // quality 1..100 for jpg; jxr keeps the hdr when there's any
bool Copy(HWND owner, const Picture& p); // onto the clipboard as png and as a bitmap: everything pastes one of them
bool Text(const Picture& p, std::wstring& out); // the words in it, line by line, read by windows on this pc; blocks: call it off the ui thread
bool CopyText(HWND owner, const std::wstring& s);

}
