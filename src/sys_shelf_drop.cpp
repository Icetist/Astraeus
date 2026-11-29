// The last step of a drag out of the shelf: where it lands, windows copies it as always, or space picks one of the shelf's
// own (a faster copy, a move, a zip, a conversion) and the job runs into the folder under the mouse. A small hint follows the
// mouse saying which; tab picks the format, esc calls the drag off.
#include "shelf_impl.h"

#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <string>

#include "filejob.h"

using Microsoft::WRL::ComPtr;

namespace sys {

namespace {

constexpr float kPadX = 14, kPadY = 9, kTitle = 13.5f, kSub = 11, kGap = 3, kRadius = 12, kDot = 4, kLine = 1.35f;
constexpr int kOffX = 20, kOffY = 24; // beside the drag picture, not on it
constexpr UINT kPollMs = 30; // keys are read this often while the mouse stays still
constexpr UINT_PTR kPollTimer = 1;
constexpr float kBackAlpha = 0.96f, kDim = 0.6f;
constexpr wchar_t kClass[] = L"AstraeusDropHint";

D2D1_COLOR_F Col(uint32_t rgb, float a = 1) { return {((rgb >> 16) & 255) / 255.0f, ((rgb >> 8) & 255) / 255.0f, (rgb & 255) / 255.0f, a}; }

std::wstring Title(const DropChoice& c) {
    switch (c.mode) {
    case DropChoice::kFast: return L"Fast copy here";
    case DropChoice::kMove: return L"Move here";
    case DropChoice::kZip: return L"Zip here";
    case DropChoice::kConvert: return std::wstring(L"Convert here to ") + FileJob::FormatName(c.formats[(size_t)c.format]);
    default: return L"Copy, as windows does";
    }
}

std::wstring Sub(const DropChoice& c) {
    if (c.mode == DropChoice::kWindows) return L"Space for the shelf's own: faster, move, zip";
    return c.mode == DropChoice::kConvert ? L"Space: next  ·  Tab: format  ·  Esc: stop" : L"Space: next  ·  Esc: stop";
}

class Hint { // a layered window drawn with direct2d once per change, only moved in between
public:
    explicit Hint(DropChoice& c) : choice(c) {
        D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d.GetAddressOf());
        DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown**)dw.GetAddressOf());
        scale = GetDpiForSystem() / 96.0f;
        WNDCLASSW wc = {};
        wc.lpfnWndProc = Proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = kClass;
        RegisterClassW(&wc); // a second time just fails: the class is already there
        hwnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE, kClass, L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr,
                               wc.hInstance, nullptr);
        if (!hwnd) return;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)this);
        SetTimer(hwnd, kPollTimer, kPollMs, nullptr); // ole's drag loop still hands out timer messages: space works with the mouse still
    }
    ~Hint() {
        if (hwnd) DestroyWindow(hwnd);
    }
    Hint(const Hint&) = delete;
    Hint& operator=(const Hint&) = delete;

    void Poll() { // the keys, and the hint where the mouse is
        bool space = GetAsyncKeyState(VK_SPACE) & 0x8000, tab = GetAsyncKeyState(VK_TAB) & 0x8000;
        if (space && !spaceWas) Next();
        if (tab && !tabWas && choice.mode == DropChoice::kConvert && !choice.formats.empty()) choice.format = (choice.format + 1) % (int)choice.formats.size();
        spaceWas = space, tabWas = tab;
        POINT pt;
        GetCursorPos(&pt);
        Show(pt);
    }
    void Hide() {
        if (hwnd) ShowWindow(hwnd, SW_HIDE);
    }

private:
    void Next() {
        do choice.mode = (choice.mode + 1) % DropChoice::kModes;
        while ((choice.mode == DropChoice::kMove && !choice.canMove) || (choice.mode == DropChoice::kConvert && choice.formats.empty()));
    }
    void Show(POINT pt) {
        if (!hwnd) return;
        std::wstring t = Title(choice), s = Sub(choice);
        if (t != shownTitle || s != shownSub) Render(t, s);
        SetWindowPos(hwnd, HWND_TOPMOST, pt.x + (int)(kOffX * scale), pt.y + (int)(kOffY * scale), 0, 0, SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
    float Measure(const std::wstring& s, IDWriteTextFormat* f) {
        ComPtr<IDWriteTextLayout> l;
        DWRITE_TEXT_METRICS m = {};
        if (SUCCEEDED(dw->CreateTextLayout(s.c_str(), (UINT32)s.size(), f, 2000, 100, &l))) l->GetMetrics(&m);
        return m.widthIncludingTrailingWhitespace;
    }
    void Render(const std::wstring& title, const std::wstring& sub) {
        shownTitle = title, shownSub = sub;
        if (!d2d || !dw) return;
        ComPtr<IDWriteTextFormat> big, fine;
        dw->CreateTextFormat(L"Segoe UI Variable Text", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, kTitle * scale, L"", &big);
        dw->CreateTextFormat(L"Segoe UI Variable Text", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, kSub * scale, L"", &fine);
        if (!big || !fine) return;
        float dotW = (kDot * 2 + 8) * scale;
        float w = (std::max)(Measure(title, big.Get()) + dotW, Measure(sub, fine.Get())) + 2 * kPadX * scale;
        float h = (kTitle + kSub) * kLine * scale + (2 * kPadY + kGap) * scale;
        int W = (int)std::ceil(w), H = (int)std::ceil(h);
        BITMAPINFO bi = {};
        bi.bmiHeader = {sizeof(BITMAPINFOHEADER), W, -H, 1, 32, BI_RGB};
        void* bits = nullptr;
        HDC screen = GetDC(nullptr), mem = CreateCompatibleDC(screen);
        HBITMAP dib = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        HGDIOBJ old = dib ? SelectObject(mem, dib) : nullptr;
        D2D1_RENDER_TARGET_PROPERTIES p = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        ComPtr<ID2D1DCRenderTarget> rt;
        RECT all = {0, 0, W, H};
        if (dib && SUCCEEDED(d2d->CreateDCRenderTarget(&p, &rt)) && SUCCEEDED(rt->BindDC(mem, &all))) {
            ComPtr<ID2D1SolidColorBrush> back, text, dim, accent;
            rt->CreateSolidColorBrush(Col(choice.back, kBackAlpha), &back);
            rt->CreateSolidColorBrush(Col(choice.text), &text);
            rt->CreateSolidColorBrush(Col(choice.text, kDim), &dim);
            rt->CreateSolidColorBrush(Col(choice.accent), &accent);
            rt->BeginDraw();
            rt->Clear(D2D1::ColorF(0, 0, 0, 0));
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, w - 0.5f, h - 0.5f), kRadius * scale, kRadius * scale), back.Get());
            float x = kPadX * scale, y = kPadY * scale, line = kTitle * kLine * scale;
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x + kDot * scale, y + line / 2), kDot * scale, kDot * scale), choice.mode == DropChoice::kWindows ? dim.Get() : accent.Get());
            rt->DrawText(title.c_str(), (UINT32)title.size(), big.Get(), D2D1::RectF(x + dotW, y, w, y + line), text.Get());
            rt->DrawText(sub.c_str(), (UINT32)sub.size(), fine.Get(), D2D1::RectF(x, y + line + kGap * scale, w, h), dim.Get());
            rt->EndDraw();
            POINT zero = {0, 0};
            SIZE size = {W, H};
            BLENDFUNCTION blend = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
            UpdateLayeredWindow(hwnd, screen, nullptr, &size, mem, &zero, 0, &blend, ULW_ALPHA);
        }
        if (old) SelectObject(mem, old);
        if (dib) DeleteObject(dib);
        DeleteDC(mem);
        ReleaseDC(nullptr, screen);
    }
    static LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
        if (m == WM_TIMER && wp == kPollTimer)
            if (Hint* self = (Hint*)GetWindowLongPtrW(h, GWLP_USERDATA)) self->Poll();
        return DefWindowProcW(h, m, wp, lp);
    }

    DropChoice& choice;
    HWND hwnd = nullptr;
    ComPtr<ID2D1Factory> d2d;
    ComPtr<IDWriteFactory> dw;
    float scale = 1;
    bool spaceWas = true, tabWas = true; // a key already down when the drag began isn't a press
    std::wstring shownTitle, shownSub;
};

struct Source final : IDropSource {
    explicit Source(DropChoice& c) : choice(c), hint(c) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (!out) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IDropSource) {
            *out = static_cast<IDropSource*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&refs); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG n = InterlockedDecrement(&refs);
        if (n == 0) delete this;
        return (ULONG)n;
    }
    HRESULT STDMETHODCALLTYPE QueryContinueDrag(BOOL esc, DWORD keys) override {
        if (esc) {
            choice.mode = DropChoice::kWindows;
            hint.Hide();
            return DRAGDROP_S_CANCEL;
        }
        hint.Poll();
        if (keys & (MK_LBUTTON | MK_RBUTTON)) return S_OK;
        hint.Hide();
        if (choice.mode == DropChoice::kWindows) return DRAGDROP_S_DROP; // windows' own, as ever
        choice.landed = true; // the shelf's own: windows lets go of it, the job takes over where the mouse is
        GetCursorPos(&choice.at);
        return DRAGDROP_S_CANCEL;
    }
    HRESULT STDMETHODCALLTYPE GiveFeedback(DWORD) override { return DRAGDROP_S_USEDEFAULTCURSORS; }

    DropChoice& choice;
    Hint hint;
    LONG refs = 1;
};

}

namespace shelfio {
ComPtr<IDropSource> Chooser(DropChoice& c) {
    ComPtr<IDropSource> s;
    s.Attach(new Source(c));
    return s;
}
}

}
