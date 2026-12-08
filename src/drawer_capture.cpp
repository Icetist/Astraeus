// Screenshots and screen recording from the drawer's side: the capture keys, the overlay, the editor and the recorder. While
// a recording runs a small chip sits in a corner of the screen with its time, pause and stop; windows keeps it out of
// every capture, so it never shows up in the recording itself.
#include "drawer.h"

#include <d2d1.h>
#include <dwrite.h>
#include <shellapi.h>
#include <wincodec.h>

#include <algorithm>
#include <cmath>
#include <ctime>
#include <thread>

#include "glyphs.h"
#include "pages.h"
#include "sys_grab.h"
#include "sys_keys.h"

namespace {

constexpr UINT kCapSettleMs = 220; // the panel has left the screen before it's caught
constexpr UINT kSecMs = 1000;
constexpr int kNameTries = 999;
constexpr wchar_t kChipClass[] = L"AstraeusRecChip";
constexpr float kChipH = 40, kChipPad = 14, kChipBtn = 30, kChipMargin = 18, kChipR = 20, kChipDot = 5;
const wchar_t* const kShotExt[] = {L".png", L".jpg", L".jxr"};
bool fromKey = false; // the capture being asked for came from a key, not the panel's buttons

std::wstring Stamp() { // "2026-11-28 231205": sorts by time, as windows' own screenshots do
    std::time_t t = std::time(nullptr);
    std::tm local{};
    localtime_s(&local, &t);
    wchar_t s[32];
    wcsftime(s, std::size(s), L"%Y-%m-%d %H%M%S", &local);
    return s;
}

std::wstring FreeName(const std::wstring& dir, const std::wstring& base, const std::wstring& ext) {
    std::wstring p = dir + L"\\" + base + ext;
    for (int i = 2; GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES && i <= kNameTries; ++i) p = dir + L"\\" + base + L" (" + std::to_wstring(i) + L")" + ext;
    return p;
}

sys::rec::Scene Chosen(const Model& m) { // what the page has picked: one app's window, or the whole screen under the mouse
    sys::rec::Source s;
    if (m.recWindow && IsWindow(m.recWindow)) {
        if (IsIconic(m.recWindow)) ShowWindow(m.recWindow, SW_RESTORE); // a minimised window gives windows' capture nothing to hand over
        s.kind = sys::rec::Source::kWindow, s.window = m.recWindow, s.what = m.recWindowName;
    } else {
        POINT pt{};
        GetCursorPos(&pt);
        MONITORINFOEXW mi = {};
        mi.cbSize = sizeof mi;
        GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY), &mi);
        s.kind = sys::rec::Source::kScreen, s.what = mi.szDevice;
    }
    sys::rec::Scene scene;
    scene.sources.push_back(s);
    return scene;
}

sys::rec::Scene Picked(const ShotOverlay::Pick& r, Model& m) { // what the overlay picked, as the one thing recorded; the page names it while it runs
    sys::rec::Source s;
    m.recWindow = nullptr;
    if (r.mode == ShotOverlay::kWindow && r.window) {
        wchar_t title[256] = {};
        GetWindowTextW(r.window, title, (int)std::size(title));
        s.kind = sys::rec::Source::kWindow, s.window = r.window, s.what = title;
        m.recWindow = r.window, m.recWindowName = title;
    } else if (r.mode == ShotOverlay::kScreen) {
        MONITORINFOEXW mi = {};
        mi.cbSize = sizeof mi;
        GetMonitorInfoW(r.mon, &mi);
        s.kind = sys::rec::Source::kScreen, s.what = mi.szDevice;
        m.recWindowName = L"Whole screen";
    } else {
        s.kind = sys::rec::Source::kArea, s.area = r.rc;
        m.recWindowName = L"An area of the screen";
    }
    sys::rec::Scene scene;
    scene.sources.push_back(s);
    return scene;
}

std::wstring Clock(double s) {
    int t = (int)(std::max)(s, 0.0);
    wchar_t b[16];
    if (t >= 3600) swprintf_s(b, L"%d:%02d:%02d", t / 3600, t / 60 % 60, t % 60);
    else swprintf_s(b, L"%d:%02d", t / 60, t % 60);
    return b;
}

class Chip { // the recording's corner chip: a layered window drawn with direct2d once a second
public:
    enum Hit { kNone, kPause, kStop };
    void Show(HWND notify, UINT msg, const Theme& t) {
        owner = notify, ownerMsg = msg, theme = t;
        static bool registered = [] {
            WNDCLASSW wc = {};
            wc.lpfnWndProc = Proc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = kChipClass;
            wc.hCursor = LoadCursorW(nullptr, IDC_HAND);
            return RegisterClassW(&wc) != 0;
        }();
        if (!registered || hwnd) return;
        hwnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE, kChipClass, L"Recording", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, GetModuleHandleW(nullptr), this);
        if (!hwnd) return;
        SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE); // never in the recording, nor in a screenshot
        D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d.GetAddressOf());
        DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown**)dw.GetAddressOf());
    }
    void Hide() {
        if (hwnd) DestroyWindow(hwnd), hwnd = nullptr;
    }
    void Update(double secs, bool paused) {
        if (!hwnd || !d2d || !dw) return;
        float s = GetDpiForWindow(hwnd) / 96.0f;
        ComPtr<IDWriteTextFormat> f;
        dw->CreateTextFormat(L"Segoe UI Variable Text", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 13 * s, L"", &f);
        if (!f) return;
        std::wstring text = (paused ? L"Paused  " : L"") + Clock(secs);
        float textW = 78 * s, w = (kChipPad * 2 + kChipDot * 2 + 10 + kChipBtn * 2 + 8) * s + textW, h = kChipH * s;
        int W = (int)std::ceil(w), H = (int)std::ceil(h);
        MONITORINFO mi = {sizeof mi};
        GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);
        x = mi.rcWork.right - W - (int)(kChipMargin * s), y = mi.rcWork.top + (int)(kChipMargin * s);
        BITMAPINFO bi = {};
        bi.bmiHeader = {sizeof(BITMAPINFOHEADER), W, -H, 1, 32, BI_RGB};
        void* bits = nullptr;
        HDC screen = GetDC(nullptr), mem = CreateCompatibleDC(screen);
        HBITMAP dib = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        HGDIOBJ old = dib ? SelectObject(mem, dib) : nullptr;
        ComPtr<ID2D1DCRenderTarget> rt;
        D2D1_RENDER_TARGET_PROPERTIES p = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        RECT all = {0, 0, W, H};
        if (dib && SUCCEEDED(d2d->CreateDCRenderTarget(&p, &rt)) && SUCCEEDED(rt->BindDC(mem, &all))) {
            auto brush = [&](Color c) {
                ComPtr<ID2D1SolidColorBrush> b;
                rt->CreateSolidColorBrush(D2D1::ColorF(c.r, c.g, c.b, c.a), &b);
                return b;
            };
            rt->BeginDraw();
            rt->Clear(D2D1::ColorF(0, 0, 0, 0));
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, w - 0.5f, h - 0.5f), kChipR * s, kChipR * s), brush(theme.bg.Mix(theme.cardHi, 0.4f).Alpha(0.97f)).Get());
            float cx = kChipPad * s + kChipDot * s, cy = h / 2;
            Color red = {0.95f, 0.25f, 0.28f, 1};
            rt->FillEllipse(D2D1::Ellipse({cx, cy}, kChipDot * s, kChipDot * s), brush(paused ? theme.textDim : red).Get());
            float tx = cx + kChipDot * s + 10 * s;
            rt->DrawText(text.c_str(), (UINT32)text.size(), f.Get(), D2D1::RectF(tx, cy - 9 * s, tx + textW, cy + 10 * s), brush(theme.text).Get());
            pauseAt = {tx + textW, (h - kChipBtn * s) / 2, tx + textW + kChipBtn * s, (h + kChipBtn * s) / 2};
            stopAt = {pauseAt.right + 4 * s, pauseAt.top, pauseAt.right + 4 * s + kChipBtn * s, pauseAt.bottom};
            auto bt = brush(theme.track);
            rt->FillEllipse(D2D1::Ellipse({(pauseAt.left + pauseAt.right) / 2, cy}, kChipBtn * s / 2, kChipBtn * s / 2), bt.Get());
            rt->FillEllipse(D2D1::Ellipse({(stopAt.left + stopAt.right) / 2, cy}, kChipBtn * s / 2, kChipBtn * s / 2), bt.Get());
            auto ink = brush(theme.text);
            float px = (pauseAt.left + pauseAt.right) / 2;
            if (paused) { // a play triangle: tap to go on
                ComPtr<ID2D1PathGeometry> g;
                ComPtr<ID2D1GeometrySink> sk;
                if (SUCCEEDED(d2d->CreatePathGeometry(&g)) && SUCCEEDED(g->Open(&sk))) {
                    sk->BeginFigure({px - 3.5f * s, cy - 6 * s}, D2D1_FIGURE_BEGIN_FILLED);
                    sk->AddLine({px + 6 * s, cy});
                    sk->AddLine({px - 3.5f * s, cy + 6 * s});
                    sk->EndFigure(D2D1_FIGURE_END_CLOSED);
                    sk->Close();
                    rt->FillGeometry(g.Get(), ink.Get());
                }
            } else {
                rt->FillRectangle(D2D1::RectF(px - 5 * s, cy - 6 * s, px - 1.5f * s, cy + 6 * s), ink.Get());
                rt->FillRectangle(D2D1::RectF(px + 1.5f * s, cy - 6 * s, px + 5 * s, cy + 6 * s), ink.Get());
            }
            float sx = (stopAt.left + stopAt.right) / 2;
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(sx - 5.5f * s, cy - 5.5f * s, sx + 5.5f * s, cy + 5.5f * s), 2 * s, 2 * s), brush(red).Get());
            rt->EndDraw();
            POINT at = {x, y}, zero = {0, 0};
            SIZE size = {W, H};
            BLENDFUNCTION blend = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
            UpdateLayeredWindow(hwnd, screen, &at, &size, mem, &zero, 0, &blend, ULW_ALPHA);
            ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        }
        if (old) SelectObject(mem, old);
        if (dib) DeleteObject(dib);
        DeleteDC(mem);
        ReleaseDC(nullptr, screen);
    }

private:
    static LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
        if (m == WM_NCCREATE) SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        auto* self = reinterpret_cast<Chip*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (self && m == WM_LBUTTONUP) {
            D2D1_POINT_2F p = {(float)(short)LOWORD(lp), (float)(short)HIWORD(lp)};
            auto in = [&](const D2D1_RECT_F& r) { return p.x >= r.left && p.x < r.right && p.y >= r.top && p.y < r.bottom; };
            int hit = in(self->stopAt) ? kStop : in(self->pauseAt) ? kPause : kNone;
            if (hit) PostMessageW(self->owner, self->ownerMsg, hit == kStop ? 2 : 3, 0); // the drawer acts on it, on its own thread
            return 0;
        }
        if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE; // a click never takes focus from what's being recorded
        return DefWindowProcW(h, m, wp, lp);
    }
    HWND hwnd = nullptr, owner = nullptr;
    UINT ownerMsg = 0;
    Theme theme;
    ComPtr<ID2D1Factory> d2d;
    ComPtr<IDWriteFactory> dw;
    D2D1_RECT_F pauseAt{}, stopAt{};
    int x = 0, y = 0;
};

Chip chip;

}

void Drawer::CapSync() {
    bool want = model.capOn && model.HasPage(Model::kPgCapture);
    static int was = -1;
    int sig = want ? (model.capKeyShot | model.capKeyRec << 12) : 0;
    if (sig != was) { // the keys taken while the page has them, given back the moment it doesn't
        was = sig;
        std::vector<int> combos;
        if (want) combos = {model.capKeyShot, model.capKeyRec};
        sys::keys::Watch(hwnd, WM_APP_CAPKEY, combos);
    }
    static bool picking = false;
    bool pick = model.capKeyWhich != 0;
    if (pick != picking) {
        picking = pick;
        if (!want) sys::keys::Watch(hwnd, WM_APP_CAPKEY, {}); // picking needs the hook running, even before the page has its keys
        sys::keys::Pick(pick);
    }
}

void Drawer::CapKey(WPARAM which, LPARAM combo) {
    if (which == sys::keys::kPicked) { // a key picked on the page
        if (model.capKeyWhich == 1) model.SetPref(model.capKeyShot, L"CapKeyShot", (int)combo);
        else if (model.capKeyWhich == 2) model.SetPref(model.capKeyRec, L"CapKeyRec", (int)combo);
        model.capKeyWhich = 0;
        Redraw();
        return;
    }
    fromKey = which <= 1; // a key leaves the panel where it is: it may be what they want caught
    if (which == 0) CapAsk(Model::kCapShot);
    else if (which == 1) CapAsk(model.recorder ? Model::kCapStop : Model::kCapRecord); // the same key starts and stops
    else if (which == 2) CapAsk(Model::kCapStop); // the chip's stop
    else if (which == 3 && model.recorder) model.recorder->Pause(!model.recorder->Paused()), RecTick();
    fromKey = false;
}

void Drawer::CapAsk(int what) {
    if (what == Model::kCapStop) return RecStop();
    if (shotPick || shotEdit) return; // one at a time
    if (what == Model::kCapRecord && model.recorder) return;
    capPending = what;
    UINT wait = what == Model::kCapShot && model.capDelay > 0 ? (UINT)model.capDelay * kSecMs : 0;
    if (opened && !fromKey) Close(), wait = (std::max)(wait, kCapSettleMs); // asked from the panel: it never lands in its own screenshot
    if (wait) SetTimer(hwnd, kCapTimer, wait, nullptr);
    else CapGrab();
}

void Drawer::CapGrab() {
    int what = capPending;
    capPending = 0;
    if (!what || shotPick || shotEdit) return;
    shotUse = what == Model::kCapShot ? ShotOverlay::kShot : ShotOverlay::kRecord; // a recording's window, screen or area is picked on the overlay too
    bool cursor = what == Model::kCapShot && model.capCursor;
    auto screens = sys::grab::Screens(cursor); // every screen, in the same instant
    if (screens.empty()) {
        Peek(L"Nothing could be caught", L"Windows wouldn't hand the screen over", glyph::Close, Model::kPgCapture);
        return;
    }
    shotPick = std::make_unique<ShotOverlay>(std::move(screens), shotUse, ShotOverlay::kRegion, cursor);
    if (!shotPick->Ok()) {
        shotPick.reset();
        Peek(L"The screen couldn't be held", L"The graphics card said no", glyph::Close, Model::kPgCapture);
        return;
    }
    Retract(); // the island and the long pill step aside: the overlay is the whole screen
    SyncDesk();
}

bool Drawer::CapNeeds() const { return (shotPick && shotPick->Needs()) || (shotEdit && shotEdit->Needs()); }

HANDLE Drawer::CapWait() const { return shotPick ? shotPick->Wait() : shotEdit ? shotEdit->Wait() : nullptr; }

void Drawer::CapFrame() {
    if (shotPick) {
        shotPick->Frame(Shell());
        if (shotPick->Done()) CapPicked();
        return;
    }
    if (shotEdit) {
        shotEdit->Frame(Shell());
        if (shotEdit->Done()) {
            peekShot = shotEdit->Saved();
            shotEdit.reset();
            gfx::GiveBack();
            SyncDesk(); // the long pill comes back; the island does by itself
            ++model.capEpoch;
            if (opened) Redraw();
        }
    }
}

void Drawer::CapPicked() {
    ShotOverlay::Pick r = std::move(shotPick->Result());
    int use = shotUse;
    shotPick.reset();
    gfx::GiveBack();
    if (!r.ok) return;
    if (use == ShotOverlay::kRecord) return RecStart(Picked(r, model));
    if (r.act == ShotOverlay::kActScroll) return ScrollStart(r);
    if (r.pic.Empty()) return;
    if (r.act == ShotOverlay::kActText) return ReadText(std::move(r.pic));
    ShotDone(std::move(r.pic), r.mon, r.act);
}

void Drawer::ShotDone(sys::grab::Picture pic, HMONITOR mon, int act, bool longShot) {
    int fmt = (std::clamp)(model.capFormat, 0, 2);
    bool keep = act == ShotOverlay::kActKeep;
    bool save = model.capSave || act == ShotOverlay::kActSave || keep; // asked for by name: done whatever the settings say
    bool copy = model.capCopy || act == ShotOverlay::kActCopy || keep; // enter and the copy button always copy
    std::wstring path;
    if (save) {
        std::wstring dir = Model::ShotFolder();
        if (!dir.empty()) {
            path = FreeName(dir, (longShot ? L"Long screenshot " : L"Screenshot ") + Stamp(), kShotExt[fmt]);
            if (!sys::grab::Save(pic, path, fmt, model.capQuality)) path.clear();
        }
    }
    bool copied = copy && sys::grab::Copy(hwnd, pic);
    ++model.capEpoch;
    if (act == ShotOverlay::kActEdit || (model.capEdit && !keep)) {
        shotEdit = std::make_unique<ShotEditor>(mon, std::move(pic), fmt == sys::grab::kJxr ? std::wstring() : path, fmt == sys::grab::kJpg ? fmt : sys::grab::kPng,
                                                model.capQuality); // a jxr keeps its hdr: the edit is saved as a new png
        if (!shotEdit->Ok()) shotEdit.reset();
        SyncDesk(); // the editor has the screen, or the pill comes back
        return;
    }
    std::wstring what = longShot ? L"Long screenshot" : L"Screenshot";
    std::wstring title = what + (copied ? L" copied" : path.empty() ? L" not saved" : L" saved");
    std::wstring detail = path.empty() ? (copied ? L"Paste it anywhere" : L"Turn on saving or copying on the Capture page") : copied ? L"Saved too  ·  tap to edit" : L"Tap to edit";
    if (Peek(title, detail, glyph::Image, Model::kPgCapture, path)) peekShot = path;
}

void Drawer::ScrollStart(const ShotOverlay::Pick& r) {
    if (scrollShot) return;
    Dodge(0); // out of the picture while the page moves
    scrollMon = r.mon;
    scrollShot = sys::scroll::Capture::Start(r.mon, r.rc, r.point, hwnd, WM_APP_SCROLLSHOT);
    if (scrollShot) return;
    if (!pillAway) EndDodge();
    Peek(L"Scrolling capture couldn't start", L"This screen couldn't be read", glyph::Close, Model::kPgCapture);
}

void Drawer::ScrollDone(int why) {
    sys::grab::Picture pic;
    bool got = scrollShot && scrollShot->Take(pic);
    scrollShot.reset();
    if (!pillAway) EndDodge();
    if (!got) {
        const wchar_t* detail = why == sys::scroll::kNoScreen ? L"This screen couldn't be read"
                              : why == sys::scroll::kLost     ? L"The page changed too much between views to join them. Try again once it's loaded"
                                                              : L"That part didn't scroll. Click right on the page or list, then try again";
        return void(Peek(why == sys::scroll::kLost ? L"Scrolling capture stopped" : L"Nothing scrolled", detail, glyph::Close, Model::kPgCapture));
    }
    ShotDone(std::move(pic), scrollMon, ShotOverlay::kActCopy, true);
}

void Drawer::ReadText(sys::grab::Picture pic) {
    HWND to = hwnd;
    try {
        std::thread([to, p = std::move(pic)] {
            auto* text = new std::wstring;
            sys::grab::Text(p, *text);
            if (!PostMessageW(to, WM_APP_SHOTTEXT, 0, reinterpret_cast<LPARAM>(text))) delete text;
        }).detach(); // reading takes a moment: the panel never waits on it
    } catch (...) {
    }
}

void Drawer::TextDone(std::wstring* raw) {
    std::unique_ptr<std::wstring> text(raw); // ours to free
    constexpr size_t kFirstMax = 60; // the notice shows the first line, cut to this
    bool copied = text && !text->empty() && sys::grab::CopyText(hwnd, *text);
    std::wstring first = copied ? text->substr(0, text->find(L'\r')) : std::wstring();
    if (first.size() > kFirstMax) first = first.substr(0, kFirstMax - 1) + L"…";
    Peek(copied ? L"Text copied" : L"No text found", copied ? first : L"Nothing in it could be read as words", glyph::Copy, Model::kPgCapture);
}

void Drawer::OpenShot(const std::wstring& path) {
    if (shotPick || shotEdit) return;
    sys::grab::Picture pic;
    ComPtr<IWICImagingFactory> f;
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> fr;
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) ||
        FAILED(f->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) || FAILED(dec->GetFrame(0, &fr)) ||
        FAILED(f->CreateFormatConverter(&conv)) || FAILED(conv->Initialize(fr.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
        return;
    conv->GetSize(&pic.w, &pic.h);
    pic.px.resize((size_t)pic.w * pic.h * 4);
    if (FAILED(conv->CopyPixels(nullptr, pic.w * 4, (UINT)pic.px.size(), pic.px.data()))) return;
    size_t dot = path.find_last_of(L'.');
    std::wstring ext = dot == std::wstring::npos ? L"" : path.substr(dot);
    int fmt = _wcsicmp(ext.c_str(), L".jpg") == 0 || _wcsicmp(ext.c_str(), L".jpeg") == 0 ? sys::grab::kJpg : sys::grab::kPng;
    bool keep = fmt == sys::grab::kJpg || _wcsicmp(ext.c_str(), L".png") == 0; // a jxr is edited into a png beside it: its own file keeps the hdr
    if (opened) Close();
    shotEdit = std::make_unique<ShotEditor>(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), std::move(pic), keep ? path : L"", fmt, model.capQuality);
    if (!shotEdit->Ok()) return void(shotEdit.reset());
    Retract(); // the island and the long pill step aside while it's being edited
    SyncDesk();
}

void Drawer::RecStart(const sys::rec::Scene& scene) {
    if (model.recorder) return;
    std::wstring dir = sys::rec::Folder();
    if (dir.empty()) return void(Peek(L"Recording couldn't start", L"There's no Videos folder to keep it in", glyph::Close, Model::kPgCapture));
    sys::rec::Options o;
    o.codec = model.recCodec, o.rate = model.recRate, o.mbps = model.recMbps, o.quality = model.recQuality, o.fps = model.recFps, o.height = model.recHeight;
    o.keySecs = model.recKeySecs, o.fragmented = model.recFrag != 0, o.sound = model.recSound != 0, o.mic = model.recMic != 0, o.cursor = model.recCursor != 0, o.clicks = model.recClicks != 0;
    if (!scene.sources.empty() && scene.sources[0].kind == sys::rec::Source::kWindow) GetWindowThreadProcessId(scene.sources[0].window, &o.soundOf); // one app: its sound alone
    model.recPath = FreeName(dir, L"Recording " + Stamp(), L".mp4");
    model.recWhy.clear();
    model.recorder = sys::rec::Recorder::Start(scene, o, model.recPath, model.recWhy);
    if (!model.recorder) {
        Peek(L"Recording couldn't start", model.recWhy, glyph::Close, Model::kPgCapture);
        return;
    }
    chip.Show(hwnd, WM_APP_CAPKEY, Shell());
    RecTick();
    if (opened) Redraw();
}

void Drawer::RecStop() {
    if (!model.recorder) return;
    double secs = model.recorder->Seconds();
    std::wstring why;
    bool failed = model.recorder->Failed(why);
    model.recorder.reset(); // the file finished here
    chip.Hide();
    ++model.capEpoch;
    if (failed) Peek(L"Recording stopped", why, glyph::Close, Model::kPgCapture);
    else if (Peek(L"Recording saved", Clock(secs) + L"  ·  tap to trim and edit", glyph::Movie, Model::kPgCapture)) peekRec = model.recPath;
    if (opened) Redraw();
}

void Drawer::RecTick() {
    if (!model.recorder) return;
    std::wstring why;
    if (model.recorder->Failed(why)) return RecStop();
    chip.Update(model.recorder->Seconds(), model.recorder->Paused());
    if (opened && page == Model::kPgCapture) Redraw();
}
