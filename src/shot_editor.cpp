// The screenshot editor. A window over one screen made like the clip studio's: its own device, swapchain and composition
// visual, torn down on leaving. The picture lives on the device at 96 dpi so a dip is a pixel; marks are kept in picture
// pixels and drawn through one transform, so the screen and the saved file draw them the same way. Blur and pixelate are
// direct2d effects run on the picture itself, on the gpu, both live and when it's saved.
#include "shot_editor.h"

#include <d2d1_1helper.h>
#include <d2d1effects.h>
#include <shellscalingapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <algorithm>
#include <cmath>

#include "glyphs.h"
#include "page_sheet.h"

namespace {

constexpr wchar_t kClass[] = L"AstraeusShotEditor";
constexpr float kSide = 36, kTop = 92, kBottom = 96; // the room's margins round the picture
constexpr float kToolBtn = 40, kToolPad = 6, kToolBarH = 52, kToolBarTop = 16, kToolR = 26; // the tools across the top
constexpr float kHintH = 24;
constexpr float kStyleH = 52, kStyleBottom = 22, kSwatch = 22, kSwatchGap = 10, kSizeDot = 26;
constexpr float kActW = 92, kActH = 36, kActGap = 8, kIconBtn = 36;
constexpr float kShadow = 18; // the picture floats a little over the room
constexpr float kStroke = 1.8f;
constexpr float kWheelZoom = 1.15f, kZoomMin = 0.05f, kZoomMax = 32, kFitMax = 2; // a tiny shot is shown at most twice its size
constexpr float kMinShape = 2; // a press without a drag draws nothing
constexpr float kPenStep = 1.5f; // pen points closer than this are one point
constexpr float kHit = 8; // picture pixels round a mark that still pick it
constexpr ULONGLONG kSaidMs = 2600;
constexpr float kMarkerAlpha = 0.38f, kMarkerWide = 3.2f;
constexpr float kSpotDim = 0.58f;
constexpr float kArrowHead = 4.2f, kArrowMinHead = 14, kArrowSpread = 0.62f;
constexpr float kTextLine = 1.3f;
constexpr float kPi = 3.14159265f;
enum Pend { kPendNone, kPendSave, kPendSaveAs, kPendCopy };
constexpr float kInfoSlack = 8;
const uint32_t kPalette[] = {0xFF453A, 0xFF9F0A, 0xFFD60A, 0x32D74B, 0x0A84FF, 0xBF5AF2, 0xFFFFFF, 0x1C1C1E};
constexpr int kColours = (int)(sizeof kPalette / sizeof kPalette[0]);
const float kWidths[] = {3, 6, 11}; // pen, line and shape strokes, in picture pixels
const float kTextSizes[] = {20, 32, 52};
const float kNumberR[] = {13, 18, 26};
const float kBlurSigma[] = {5, 11, 20};
const float kPixelBlock[] = {8, 14, 24};
constexpr int kSizes = 3;
const wchar_t* const kToolNames[ShotEditor::kTools] = {L"Select and move", L"Crop", L"Pen", L"Highlighter", L"Arrow", L"Line", L"Rectangle", L"Ellipse",
                                                       L"Text", L"Blur", L"Pixelate", L"Numbered steps", L"Spotlight"};
const wchar_t* const kToolHints[ShotEditor::kTools] = {L"Click a mark to pick it, drag to move it, Delete removes it",
                                                       L"Drag the part to keep  ·  Enter or another tool shows only that part",
                                                       L"Draw freely",
                                                       L"Paint over what matters",
                                                       L"Drag from where it starts to what it points at  ·  Shift keeps it straight",
                                                       L"Drag a line  ·  Shift keeps it straight",
                                                       L"Drag a box  ·  Shift makes it square",
                                                       L"Drag an ellipse  ·  Shift makes it round",
                                                       L"Click where the words go, then type  ·  Enter finishes, Shift+Enter starts a new line",
                                                       L"Drag over what should be unreadable",
                                                       L"Drag over what should be hidden in blocks",
                                                       L"Click to place 1, 2, 3 in order",
                                                       L"Drag the part to keep bright: the rest dims"}; // every tool: I takes a colour off the picture, G puts a backdrop round it
const wchar_t kToolKeys[ShotEditor::kTools] = {L'V', L'C', L'P', L'H', L'A', L'L', L'R', L'O', L'T', L'B', L'X', L'N', L'S'};
const uint32_t kBackdrops[][2] = {{0x7F5AF0, 0x2CB1BC}, {0xFF8A00, 0xE52E71}, {0x00C6FF, 0x0072FF}, {0x232526, 0x5A5F66}, {0xF5F7FA, 0xC3CFE2}}; // corner to corner
constexpr int kBackdropN = (int)std::size(kBackdrops);
constexpr float kBackdropPad = 0.07f, kBackdropMinPad = 32, kBackdropRound = 0.22f; // padding as a share of the longer side; the corners' round as a share of the padding
constexpr int kShadowLayers = 6;
constexpr float kShadowAlpha = 0.06f, kShadowGrow = 0.08f, kShadowDrop = 0.04f; // each layer a little wider and lower: a soft shadow without a blur
constexpr float kBackSwatch = 26;

float BackPad(float w, float h) { return (std::max)(kBackdropMinPad, std::round((std::max)(w, h) * kBackdropPad)); }

D2D1_COLOR_F Rgb(uint32_t c, float a) { return D2D1::ColorF(((c >> 16) & 255) / 255.0f, ((c >> 8) & 255) / 255.0f, (c & 255) / 255.0f, a); }

void Backdrop(ID2D1DeviceContext* ctx, const D2D1_RECT_F& in, float pad, int which) { // the gradient round the picture and a shadow under it, in whatever space ctx draws
    D2D1_RECT_F out = {in.left - pad, in.top - pad, in.right + pad, in.bottom + pad};
    const uint32_t* g = kBackdrops[(which - 1) % kBackdropN];
    D2D1_GRADIENT_STOP stops[2] = {{0, Rgb(g[0], 1)}, {1, Rgb(g[1], 1)}};
    ComPtr<ID2D1GradientStopCollection> sc;
    ComPtr<ID2D1LinearGradientBrush> lb;
    if (SUCCEEDED(ctx->CreateGradientStopCollection(stops, 2, &sc)) && SUCCEEDED(ctx->CreateLinearGradientBrush({{out.left, out.top}, {out.right, out.bottom}}, sc.Get(), &lb)))
        ctx->FillRectangle(out, lb.Get());
    ComPtr<ID2D1SolidColorBrush> sh;
    if (FAILED(ctx->CreateSolidColorBrush(Rgb(0, kShadowAlpha), &sh))) return;
    float r = pad * kBackdropRound;
    for (int i = kShadowLayers; i >= 1; --i) {
        float s = pad * kShadowGrow * i, drop = pad * kShadowDrop * i;
        ctx->FillRoundedRectangle({{in.left - s * 0.6f, in.top - s * 0.2f + drop, in.right + s * 0.6f, in.bottom + s + drop}, r + s, r + s}, sh.Get());
    }
}

double Seconds() {
    static LARGE_INTEGER freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / freq.QuadPart;
}

D2D1_RECT_F Box(D2D1_POINT_2F a, D2D1_POINT_2F b) { return {(std::min)(a.x, b.x), (std::min)(a.y, b.y), (std::max)(a.x, b.x), (std::max)(a.y, b.y)}; }

bool Effect(int kind) { return kind == ShotEditor::kBlur || kind == ShotEditor::kPixel || kind == ShotEditor::kSpot; }

float Luma(Color c) { return 0.2126f * c.r + 0.7152f * c.g + 0.0722f * c.b; }

void ToolIcon(Canvas& c, int tool, D2D1_POINT_2F o, float s, Color ink) { // drawn: the font's subset has none of these
    float h = s / 2;
    switch (tool) {
    case ShotEditor::kSelect: // a pointer
        c.Line({o.x - h * 0.5f, o.y - h}, {o.x - h * 0.5f, o.y + h * 0.7f}, ink, kStroke);
        c.Line({o.x - h * 0.5f, o.y - h}, {o.x + h * 0.7f, o.y + h * 0.25f}, ink, kStroke);
        c.Line({o.x - h * 0.5f, o.y + h * 0.7f}, {o.x - h * 0.05f, o.y + h * 0.25f}, ink, kStroke);
        c.Line({o.x - h * 0.05f, o.y + h * 0.25f}, {o.x + h * 0.7f, o.y + h * 0.25f}, ink, kStroke);
        c.Line({o.x - h * 0.05f, o.y + h * 0.25f}, {o.x + h * 0.4f, o.y + h}, ink, kStroke);
        break;
    case ShotEditor::kCrop:
        c.Line({o.x - h * 0.55f, o.y - h}, {o.x - h * 0.55f, o.y + h * 0.55f}, ink, kStroke);
        c.Line({o.x - h * 0.55f, o.y + h * 0.55f}, {o.x + h, o.y + h * 0.55f}, ink, kStroke);
        c.Line({o.x - h, o.y - h * 0.55f}, {o.x + h * 0.55f, o.y - h * 0.55f}, ink, kStroke);
        c.Line({o.x + h * 0.55f, o.y - h * 0.55f}, {o.x + h * 0.55f, o.y + h}, ink, kStroke);
        break;
    case ShotEditor::kPen:
        c.Line({o.x - h * 0.8f, o.y + h * 0.8f}, {o.x + h * 0.6f, o.y - h * 0.6f}, ink, kStroke * 1.2f);
        c.Line({o.x + h * 0.35f, o.y - h * 0.85f}, {o.x + h * 0.85f, o.y - h * 0.35f}, ink, kStroke * 1.2f);
        c.Dot({o.x - h * 0.85f, o.y + h * 0.85f}, 1.6f, ink);
        break;
    case ShotEditor::kMarker:
        c.Line({o.x - h * 0.7f, o.y + h * 0.3f}, {o.x + h * 0.7f, o.y - h * 0.3f}, ink.Alpha(0.55f), s * 0.36f);
        c.Line({o.x - h * 0.9f, o.y + h * 0.95f}, {o.x + h * 0.9f, o.y + h * 0.95f}, ink, kStroke);
        break;
    case ShotEditor::kArrow:
        c.Line({o.x - h * 0.8f, o.y + h * 0.8f}, {o.x + h * 0.75f, o.y - h * 0.75f}, ink, kStroke);
        c.Line({o.x + h * 0.8f, o.y - h * 0.8f}, {o.x + h * 0.8f, o.y - h * 0.05f}, ink, kStroke);
        c.Line({o.x + h * 0.8f, o.y - h * 0.8f}, {o.x + h * 0.05f, o.y - h * 0.8f}, ink, kStroke);
        break;
    case ShotEditor::kLine: c.Line({o.x - h * 0.8f, o.y + h * 0.8f}, {o.x + h * 0.8f, o.y - h * 0.8f}, ink, kStroke); break;
    case ShotEditor::kRect: c.Stroke({o.x - h * 0.85f, o.y - h * 0.65f, o.x + h * 0.85f, o.y + h * 0.65f}, 2, ink, kStroke); break;
    case ShotEditor::kEllipse: c.Ring(o, h * 0.82f, ink, kStroke); break;
    case ShotEditor::kText: c.Text(L"T", {o.x - h, o.y - h - 1, o.x + h, o.y + h}, Weight::Semi, s * 1.05f, ink, Align::Center); break;
    case ShotEditor::kBlur:
        for (int i = 0; i < 3; ++i) c.Dot({o.x - h * 0.6f + i * h * 0.6f, o.y}, 1.6f + i * 0.9f, ink.Alpha(0.45f + i * 0.25f));
        c.Ring(o, h * 0.95f, ink.Alpha(0.5f), 1.2f);
        break;
    case ShotEditor::kPixel: {
        float k = s * 0.3f;
        for (int y = 0; y < 3; ++y)
            for (int x = 0; x < 3; ++x)
                if ((x + y) % 2 == 0) c.Fill({o.x - 1.5f * k + x * k, o.y - 1.5f * k + y * k, o.x - 0.5f * k + x * k, o.y - 0.5f * k + y * k}, 0.5f, ink);
        c.Stroke({o.x - 1.5f * k, o.y - 1.5f * k, o.x + 1.5f * k, o.y + 1.5f * k}, 1, ink.Alpha(0.6f), 1);
        break;
    }
    case ShotEditor::kNumber:
        c.Ring(o, h * 0.9f, ink, kStroke);
        c.Text(L"1", {o.x - h, o.y - h, o.x + h, o.y + h}, Weight::Semi, s * 0.7f, ink, Align::Center);
        break;
    case ShotEditor::kSpot:
        c.Ring(o, h * 0.6f, ink, kStroke);
        for (int i = 0; i < 8; ++i) {
            float a = (float)i * kPi / 4;
            c.Line({o.x + std::cos(a) * h * 0.82f, o.y + std::sin(a) * h * 0.82f}, {o.x + std::cos(a) * h, o.y + std::sin(a) * h}, ink, 1.3f);
        }
        break;
    }
}

}

ShotEditor::ShotEditor(HMONITOR mon, sys::grab::Picture p, const std::wstring& file, int fmt, int q) : pic(std::move(p)), path(file), format(fmt), quality(q) {
    static bool registered = [] {
        WNDCLASSEXW wc = {sizeof(wc)};
        wc.lpfnWndProc = Proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = kClass;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        return RegisterClassExW(&wc) != 0;
    }();
    if (!registered || pic.Empty()) return;
    MONITORINFO mi = {sizeof(mi)};
    if (!mon) mon = MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
    GetMonitorInfoW(mon, &mi);
    UINT dx = 96, dy = 96;
    scale = SUCCEEDED(GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dx, &dy)) ? dx / 96.0f : 1.0f;
    const RECT& r = mi.rcMonitor;
    UINT pw = (UINT)(r.right - r.left), ph = (UINT)(r.bottom - r.top);
    W = pw / scale, H = ph / scale;
    hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOREDIRECTIONBITMAP, kClass, L"Astraeus screenshot editor", WS_POPUP, r.left, r.top, (int)pw, (int)ph, nullptr, nullptr,
                           GetModuleHandleW(nullptr), this);
    if (!hwnd || !MakeDev(pw, ph)) {
        ctx.Reset();
        return;
    }
    steps.push_back(now);
    ShowWindow(hwnd, SW_SHOW);
    SetForegroundWindow(hwnd);
    lastFrame = Seconds();
}

ShotEditor::~ShotEditor() {
    blur.Reset(), shrink.Reset(), grow.Reset(), image.Reset();
    canvas.reset();
    visual.Reset(), target.Reset(), dcomp.Reset(), backBuf.Reset(), swap.Reset(), ctx.Reset();
    if (d3d) gfx::Settle(d3d.Get());
    if (frameWait) CloseHandle(frameWait);
    if (hwnd) DestroyWindow(hwnd);
}

bool ShotEditor::MakeDev(UINT pxW, UINT pxH) {
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<ID2D1Device> device;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    ComPtr<IDXGISwapChain1> sc;
    ComPtr<IDXGISurface> surface;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &d3d, nullptr, nullptr)) ||
        FAILED(d3d.As(&dxgi)) || FAILED(gfx::D2D()->CreateDevice(dxgi.Get(), &device)) || FAILED(device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &ctx)) ||
        FAILED(dxgi->GetAdapter(&adapter)) || FAILED(adapter->GetParent(IID_PPV_ARGS(&factory))))
        return false;
    DXGI_SWAP_CHAIN_DESC1 d = {};
    d.Width = pxW, d.Height = pxH;
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.BufferCount = 2;
    d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    d.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    d.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    if (FAILED(factory->CreateSwapChainForComposition(d3d.Get(), &d, nullptr, &sc)) || FAILED(sc.As(&swap))) return false;
    swap->SetMaximumFrameLatency(1);
    frameWait = swap->GetFrameLatencyWaitableObject();
    D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                                                         96 * scale, 96 * scale);
    if (FAILED(swap->GetBuffer(0, IID_PPV_ARGS(&surface))) || FAILED(ctx->CreateBitmapFromDxgiSurface(surface.Get(), &bp, &backBuf))) return false;
    if (FAILED(DCompositionCreateDevice(dxgi.Get(), IID_PPV_ARGS(&dcomp))) || FAILED(dcomp->CreateTargetForHwnd(hwnd, TRUE, &target)) || FAILED(dcomp->CreateVisual(&visual)) ||
        FAILED(visual->SetContent(swap.Get())) || FAILED(target->SetRoot(visual.Get())) || FAILED(dcomp->Commit()))
        return false;
    ctx->SetTarget(backBuf.Get());
    ctx->SetDpi(96 * scale, 96 * scale);
    ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    canvas = std::make_unique<Canvas>(ctx.Get());
    D2D1_BITMAP_PROPERTIES ip = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96); // a dip is a picture pixel
    if (FAILED(ctx->CreateBitmap({pic.w, pic.h}, pic.px.data(), pic.w * 4, ip, &image))) return false;
    if (FAILED(ctx->CreateEffect(CLSID_D2D1GaussianBlur, &blur)) || FAILED(ctx->CreateEffect(CLSID_D2D1Scale, &shrink)) || FAILED(ctx->CreateEffect(CLSID_D2D1Scale, &grow))) return false;
    blur->SetInput(0, image.Get());
    blur->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD); // the picture's edge doesn't fade in from black
    blur->SetValue(D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION, D2D1_GAUSSIANBLUR_OPTIMIZATION_QUALITY);
    shrink->SetInput(0, image.Get());
    shrink->SetValue(D2D1_SCALE_PROP_INTERPOLATION_MODE, D2D1_SCALE_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC); // each block the average of what it hides
    grow->SetInputEffect(0, shrink.Get());
    grow->SetValue(D2D1_SCALE_PROP_INTERPOLATION_MODE, D2D1_SCALE_INTERPOLATION_MODE_NEAREST_NEIGHBOR); // then hard-edged blocks
    return true;
}

D2D1_RECT_F ShotEditor::Crop() const {
    const D2D1_RECT_F& c = now.crop;
    if (c.right - c.left >= 1 && c.bottom - c.top >= 1) return c;
    return {0, 0, (float)pic.w, (float)pic.h};
}

D2D1::Matrix3x2F ShotEditor::View() const {
    D2D1_RECT_F v = tool == kCrop ? D2D1_RECT_F{0, 0, (float)pic.w, (float)pic.h} : Crop(); // cropping shows all of it, to crop from
    D2D1_POINT_2F mid = {(v.left + v.right) / 2, (v.top + v.bottom) / 2}, at = {(stage.left + stage.right) / 2 + pan.x, (stage.top + stage.bottom) / 2 + pan.y};
    return D2D1::Matrix3x2F::Translation(-mid.x, -mid.y) * D2D1::Matrix3x2F::Scale(zoom, zoom) * D2D1::Matrix3x2F::Translation(at.x, at.y);
}

D2D1_POINT_2F ShotEditor::ToPic(D2D1_POINT_2F s) const {
    D2D1::Matrix3x2F m = View();
    m.Invert();
    return m.TransformPoint(s);
}

D2D1_POINT_2F ShotEditor::ToScreen(D2D1_POINT_2F p) const { return View().TransformPoint(p); }

int ShotEditor::HitMark(D2D1_POINT_2F p) const { // the topmost mark under the point
    for (int i = (int)now.marks.size() - 1; i >= 0; --i) {
        const Mark& m = now.marks[(size_t)i];
        float pad = kHit + m.width;
        D2D1_RECT_F b = {1e9f, 1e9f, -1e9f, -1e9f};
        for (auto& q : m.pts) b.left = (std::min)(b.left, q.x), b.top = (std::min)(b.top, q.y), b.right = (std::max)(b.right, q.x), b.bottom = (std::max)(b.bottom, q.y);
        if (m.kind == kText) b.right = b.left + (float)m.text.size() * m.width * 0.6f + pad, b.bottom = b.top + m.width * kTextLine * (1 + (float)std::count(m.text.begin(), m.text.end(), L'\n'));
        if (p.x >= b.left - pad && p.x <= b.right + pad && p.y >= b.top - pad && p.y <= b.bottom + pad) return i;
    }
    return -1;
}

void ShotEditor::Commit() {
    steps.resize(stepAt + 1);
    steps.push_back(now);
    stepAt = steps.size() - 1;
    leaveAsked = false;
    dirty = true;
}

void ShotEditor::Undo() {
    if (typing) return EndText(false);
    if (stepAt == 0) return;
    now = steps[--stepAt];
    selected = -1;
    dirty = true;
}

void ShotEditor::Redo() {
    if (stepAt + 1 >= steps.size()) return;
    now = steps[++stepAt];
    selected = -1;
    dirty = true;
}

void ShotEditor::EndText(bool keep) {
    if (!typing) return;
    typing = false;
    if (keep && !draft.text.empty()) now.marks.push_back(draft), Commit();
    draft = {};
    dirty = true;
}

void ShotEditor::Say(const std::wstring& s) {
    said = s;
    saidAt = GetTickCount64();
    dirty = true;
}

void ShotEditor::DrawMark(const Mark& m) {
    Canvas& c = *canvas;
    if (m.pts.empty()) return;
    D2D1_POINT_2F a = m.pts.front(), b = m.pts.back();
    switch (m.kind) {
    case kPen:
    case kMarker: {
        Color col = m.kind == kMarker ? m.col.Alpha(kMarkerAlpha) : m.col;
        float w = m.kind == kMarker ? m.width * kMarkerWide : m.width;
        if (m.pts.size() == 1) {
            c.Dot(a, w / 2, col);
            break;
        }
        ComPtr<ID2D1PathGeometry> g;
        ComPtr<ID2D1GeometrySink> s;
        if (FAILED(gfx::D2D()->CreatePathGeometry(&g)) || FAILED(g->Open(&s))) break;
        s->BeginFigure(m.pts[0], D2D1_FIGURE_BEGIN_HOLLOW);
        for (size_t i = 1; i + 1 < m.pts.size(); ++i) { // through the midpoints: a hand-drawn line comes out smooth, not jagged
            D2D1_POINT_2F mid = {(m.pts[i].x + m.pts[i + 1].x) / 2, (m.pts[i].y + m.pts[i + 1].y) / 2};
            s->AddQuadraticBezier({m.pts[i], mid});
        }
        s->AddLine(m.pts.back());
        s->EndFigure(D2D1_FIGURE_END_OPEN);
        s->Close();
        ComPtr<ID2D1SolidColorBrush> ink;
        if (SUCCEEDED(ctx->CreateSolidColorBrush(D2D1::ColorF(col.r, col.g, col.b, col.a), &ink))) c.StrokeGeo(g.Get(), ink.Get(), w, c.RoundCaps());
        break;
    }
    case kLine: c.Line(a, b, m.col, m.width); break;
    case kArrow: {
        float len = std::hypot(b.x - a.x, b.y - a.y);
        if (len < 1) break;
        float head = (std::min)((std::max)(m.width * kArrowHead, kArrowMinHead), len * 0.6f);
        D2D1_POINT_2F dir = {(b.x - a.x) / len, (b.y - a.y) / len}, nrm = {-dir.y, dir.x};
        D2D1_POINT_2F base = {b.x - dir.x * head, b.y - dir.y * head};
        c.Line(a, {base.x + dir.x * head * 0.3f, base.y + dir.y * head * 0.3f}, m.col, m.width);
        ComPtr<ID2D1PathGeometry> g;
        ComPtr<ID2D1GeometrySink> s;
        if (FAILED(gfx::D2D()->CreatePathGeometry(&g)) || FAILED(g->Open(&s))) break;
        float spread = head * kArrowSpread;
        s->BeginFigure(b, D2D1_FIGURE_BEGIN_FILLED);
        s->AddLine({base.x + nrm.x * spread, base.y + nrm.y * spread});
        s->AddLine({base.x + dir.x * head * 0.18f, base.y + dir.y * head * 0.18f}); // a notch at the back: it reads as an arrow, not a triangle
        s->AddLine({base.x - nrm.x * spread, base.y - nrm.y * spread});
        s->EndFigure(D2D1_FIGURE_END_CLOSED);
        s->Close();
        c.FillGeometry(g.Get(), m.col);
        break;
    }
    case kRect: c.Stroke(Box(a, b), m.width * 0.6f, m.col, m.width); break;
    case kEllipse: {
        D2D1_RECT_F r = Box(a, b);
        ComPtr<ID2D1SolidColorBrush> ink;
        if (SUCCEEDED(ctx->CreateSolidColorBrush(D2D1::ColorF(m.col.r, m.col.g, m.col.b, m.col.a), &ink)))
            ctx->DrawEllipse(D2D1::Ellipse({(r.left + r.right) / 2, (r.top + r.bottom) / 2}, (r.right - r.left) / 2, (r.bottom - r.top) / 2), ink.Get(), m.width);
        break;
    }
    case kText: {
        size_t from = 0;
        float y = a.y, line = m.width * kTextLine;
        Color shade = Luma(m.col) > 0.5f ? Color{0, 0, 0, 0.45f} : Color{1, 1, 1, 0.45f}; // a faint outline: legible on any picture
        for (;;) {
            size_t end = m.text.find(L'\n', from);
            std::wstring row = m.text.substr(from, end == std::wstring::npos ? std::wstring::npos : end - from);
            float w = c.Measure(row, Weight::Semi, m.width) + m.width;
            D2D1_RECT_F r = {a.x, y, a.x + w, y + line};
            for (int dx = -1; dx <= 1; dx += 2)
                for (int dy = -1; dy <= 1; dy += 2) c.Text(row, {r.left + dx, r.top + dy, r.right + dx, r.bottom + dy}, Weight::Semi, m.width, shade);
            c.Text(row, r, Weight::Semi, m.width, m.col);
            y += line;
            if (end == std::wstring::npos) break;
            from = end + 1;
        }
        break;
    }
    case kNumber: {
        float r = m.width;
        c.Dot({a.x, a.y + r * 0.08f}, r + 1.5f, Color{0, 0, 0, 0.25f});
        c.Dot(a, r, m.col);
        c.Ring(a, r, Color{1, 1, 1, 0.9f}, (std::max)(1.5f, r * 0.12f));
        c.Text(std::to_wstring(m.number), {a.x - r, a.y - r, a.x + r, a.y + r}, Weight::Semi, r * 1.05f, Luma(m.col) > 0.6f ? Color{0.1f, 0.1f, 0.1f, 1} : Color{1, 1, 1, 1}, Align::Center);
        break;
    }
    default: break;
    }
}

void ShotEditor::DrawEffects(const std::vector<Mark>& marks) {
    for (const Mark& m : marks) {
        if (!Effect(m.kind) || m.pts.size() < 2) continue;
        D2D1_RECT_F r = Box(m.pts.front(), m.pts.back());
        if (m.kind == kSpot) { // the rest of the picture dims, the box stays bright
            Color dim = {0, 0, 0, kSpotDim};
            float w = (float)pic.w, h = (float)pic.h;
            canvas->Fill({0, 0, w, r.top}, 0, dim), canvas->Fill({0, r.bottom, w, h}, 0, dim);
            canvas->Fill({0, r.top, r.left, r.bottom}, 0, dim), canvas->Fill({r.right, r.top, w, r.bottom}, 0, dim);
            continue;
        }
        ctx->PushAxisAlignedClip(r, D2D1_ANTIALIAS_MODE_ALIASED);
        if (m.kind == kBlur) {
            blur->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, m.width);
            ctx->DrawImage(blur.Get());
        } else {
            float k = m.width;
            shrink->SetValue(D2D1_SCALE_PROP_SCALE, D2D1::Vector2F(1 / k, 1 / k));
            grow->SetValue(D2D1_SCALE_PROP_SCALE, D2D1::Vector2F(k, k));
            ctx->DrawImage(grow.Get(), D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
        }
        ctx->PopAxisAlignedClip();
    }
}

void ShotEditor::DrawMarks(const std::vector<Mark>& marks) {
    for (const Mark& m : marks)
        if (!Effect(m.kind)) DrawMark(m);
}

void ShotEditor::Stage(const Theme& t) {
    Canvas& c = *canvas;
    D2D1_RECT_F view = tool == kCrop ? D2D1_RECT_F{0, 0, (float)pic.w, (float)pic.h} : Crop();
    float bp = now.backdrop && tool != kCrop ? BackPad(view.right - view.left, view.bottom - view.top) : 0; // the backdrop's room, picture pixels
    float fit = (std::min)({(stage.right - stage.left) / (view.right - view.left + 2 * bp), (stage.bottom - stage.top) / (view.bottom - view.top + 2 * bp), kFitMax});
    if (fitted) zoom = fit, pan = {};
    D2D1::Matrix3x2F m = View();
    D2D1_POINT_2F a = m.TransformPoint({view.left, view.top}), b = m.TransformPoint({view.right, view.bottom});
    D2D1_RECT_F onScreen = {a.x, a.y, b.x, b.y};
    c.PushClip({0, kToolBarTop + kToolBarH, W, H - kStyleBottom - kStyleH}); // the picture can pan under the bars, never over them
    if (bp > 0) {
        Backdrop(ctx.Get(), onScreen, bp * zoom, now.backdrop); // as the file will have it
    } else {
        c.Fill(Inset(onScreen, -kShadow * 0.35f, -kShadow * 0.35f), 6, Color{0, 0, 0, 0.18f}); // a soft lift under the picture
        c.Fill(Inset(onScreen, -2, -2), 3, Color{0, 0, 0, 0.25f});
    }
    ctx->SetTransform(m);
    ComPtr<ID2D1RoundedRectangleGeometry> round;
    bool rounded = bp > 0 && SUCCEEDED(gfx::D2D()->CreateRoundedRectangleGeometry({view, bp * kBackdropRound, bp * kBackdropRound}, &round));
    if (rounded) ctx->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), round.Get()), nullptr); // its corners rounded, as saved
    else ctx->PushAxisAlignedClip(view, D2D1_ANTIALIAS_MODE_ALIASED);
    ctx->DrawBitmap(image.Get(), D2D1::RectF(0, 0, (float)pic.w, (float)pic.h), 1, zoom >= 2 ? D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC); // zoomed in, pixels stay square
    std::vector<Mark> effects = now.marks;
    if (drawing && Effect(draft.kind)) effects.push_back(draft);
    DrawEffects(effects);
    DrawMarks(now.marks);
    if ((drawing || typing) && !Effect(draft.kind) && draft.kind != kCrop) DrawMark(draft);
    if (typing && std::fmod(Seconds(), 1.0) < 0.55) { // the caret after the last letter
        size_t nl = draft.text.find_last_of(L'\n');
        std::wstring last = nl == std::wstring::npos ? draft.text : draft.text.substr(nl + 1);
        float rows = (float)std::count(draft.text.begin(), draft.text.end(), L'\n');
        float x = draft.pts[0].x + c.Measure(last, Weight::Semi, draft.width) + 2, y = draft.pts[0].y + rows * draft.width * kTextLine;
        c.Line({x, y + draft.width * 0.15f}, {x, y + draft.width * 1.2f}, t.accentHi, (std::max)(1.5f, 2 / zoom));
    }
    if (rounded) ctx->PopLayer();
    else ctx->PopAxisAlignedClip();
    float px = 1 / zoom; // one screen dip, in picture pixels
    if (drawing && Effect(draft.kind) && draft.pts.size() >= 2) c.Stroke(Box(draft.pts.front(), draft.pts.back()), 0, Color{1, 1, 1, 0.8f}, 1.5f * px);
    if (selected >= 0 && selected < (int)now.marks.size()) { // the picked mark's bounds
        const Mark& s = now.marks[(size_t)selected];
        D2D1_RECT_F bb = {1e9f, 1e9f, -1e9f, -1e9f};
        for (auto& q : s.pts) bb.left = (std::min)(bb.left, q.x), bb.top = (std::min)(bb.top, q.y), bb.right = (std::max)(bb.right, q.x), bb.bottom = (std::max)(bb.bottom, q.y);
        if (s.kind == kText)
            bb.right = bb.left + c.Measure(s.text.substr(0, s.text.find(L'\n')), Weight::Semi, s.width) + s.width,
            bb.bottom = bb.top + s.width * kTextLine * (1 + (float)std::count(s.text.begin(), s.text.end(), L'\n'));
        float pad = s.kind == kText ? 4 : s.width + 4;
        bb = Inset(bb, -pad, -pad);
        c.Stroke(bb, 2 * px, Color{0, 0, 0, 0.5f}, 3 * px);
        c.Stroke(bb, 2 * px, t.accentHi, 1.5f * px);
    }
    if (tool == kCrop) { // the kept part bright, the rest dim, its edges marked
        D2D1_RECT_F k = drawing && draft.pts.size() >= 2 ? Box(draft.pts.front(), draft.pts.back()) : Crop();
        Color dim = {0, 0, 0, 0.55f};
        float w = (float)pic.w, h = (float)pic.h;
        c.Fill({0, 0, w, k.top}, 0, dim), c.Fill({0, k.bottom, w, h}, 0, dim), c.Fill({0, k.top, k.left, k.bottom}, 0, dim), c.Fill({k.right, k.top, w, k.bottom}, 0, dim);
        c.Stroke(k, 0, Color{1, 1, 1, 0.9f}, 1.5f * px);
        for (int i = 1; i < 3; ++i) { // thirds, as a camera's guide has them
            float gx = k.left + (k.right - k.left) * (float)i / 3, gy = k.top + (k.bottom - k.top) * (float)i / 3;
            c.Line({gx, k.top}, {gx, k.bottom}, Color{1, 1, 1, 0.3f}, px, false);
            c.Line({k.left, gy}, {k.right, gy}, Color{1, 1, 1, 0.3f}, px, false);
        }
    }
    ctx->SetTransform(D2D1::Matrix3x2F::Identity());
    c.PopClip();
}

void ShotEditor::DrawTools(const Theme& t) {
    Canvas& c = *canvas;
    float bw = (float)kTools * kToolBtn + 2 * kToolPad;
    D2D1_RECT_F bar = {(W - bw) / 2, kToolBarTop, (W + bw) / 2, kToolBarTop + kToolBarH};
    c.Fill({bar.left, bar.top + 3, bar.right, bar.bottom + 5}, kToolR, Color{0, 0, 0, 0.22f});
    c.Fill(bar, kToolR, t.cardHi.Mix(t.bg, 0.35f).Alpha(1));
    c.StrokeV(bar, kToolR, t.hairTop, t.hairBot, 1);
    int hovered = -1;
    for (int i = 0; i < kTools; ++i) {
        D2D1_RECT_F r = {bar.left + kToolPad + (float)i * kToolBtn, bar.top + kToolPad, bar.left + kToolPad + (float)(i + 1) * kToolBtn, bar.bottom - kToolPad};
        uint32_t id = Ui::Id("se.tool", i);
        Ui::Hit h = ui.Button(id, Inset(r, 2, 0));
        ui.Name(kToolNames[i]);
        bool on = tool == i;
        float hv = ui.Smooth(id + 1, h.hover ? 1.0f : 0, 18);
        if (on) c.Fill(Inset(r, 2, 0), kToolR - kToolPad, t.accent);
        else if (hv > 0.01f) c.Fill(Inset(r, 2, 0), kToolR - kToolPad, t.track.Alpha(hv));
        ToolIcon(c, i, {(r.left + r.right) / 2, (r.top + r.bottom) / 2}, 18, on ? t.onAccent : t.text);
        if (h.hover) hovered = i;
        if (h.clicked) {
            EndText(true);
            tool = i, selected = -1;
        }
    }
    int shown = hovered >= 0 ? hovered : tool;
    std::wstring hint = std::wstring(kToolNames[shown]) + L" (" + kToolKeys[shown] + L")  ·  " + kToolHints[shown];
    float hw = c.Measure(hint, Weight::Regular, 11.5f) + 28;
    D2D1_RECT_F hr = {(W - hw) / 2, bar.bottom + 8, (W + hw) / 2, bar.bottom + 8 + kHintH};
    c.Fill(hr, kHintH / 2, t.track.Alpha(0.6f));
    c.Text(hint, hr, Weight::Regular, 11.5f, t.textDim, Align::Center);
}

void ShotEditor::DrawSide(const Theme& t) { // the bar along the bottom: colours and sizes on the left, what to do with it on the right
    Canvas& c = *canvas;
    D2D1_RECT_F bar = {kSide, H - kStyleBottom - kStyleH, W - kSide, H - kStyleBottom};
    c.Fill({bar.left, bar.top + 3, bar.right, bar.bottom + 5}, kStyleH / 2, Color{0, 0, 0, 0.2f});
    c.Fill(bar, kStyleH / 2, t.cardHi.Mix(t.bg, 0.35f).Alpha(1));
    c.StrokeV(bar, kStyleH / 2, t.hairTop, t.hairBot, 1);
    float mid = (bar.top + bar.bottom) / 2, x = bar.left + 22;
    for (int i = 0; i < kColours + (hasPicked ? 1 : 0); ++i) { // the palette, then the colour taken off the picture
        if (i == kColours) x += 4; // the picked one stands a little apart
        D2D1_POINT_2F o = {x + kSwatch / 2, mid};
        uint32_t id = Ui::Id("se.col", i);
        Ui::Hit h = ui.Button(id, {o.x - kSwatch / 2 - 3, mid - kSwatch / 2 - 3, o.x + kSwatch / 2 + 3, mid + kSwatch / 2 + 3});
        bool on = colour == i;
        if (on) c.Ring(o, kSwatch / 2 + 3.5f, t.accentHi, 2);
        Color ink = i < kColours ? Color::Rgb(kPalette[i]) : picked;
        c.Dot(o, kSwatch / 2 * (h.hover ? 1.1f : 1.0f), ink);
        c.Ring(o, kSwatch / 2, Color{1, 1, 1, 0.18f}, 1);
        if (h.clicked) {
            colour = i;
            if (selected >= 0 && selected < (int)now.marks.size() && !Effect(now.marks[(size_t)selected].kind)) now.marks[(size_t)selected].col = ink, Commit(); // a picked mark takes the colour too
            if (typing) draft.col = ink;
        }
        x += kSwatch + kSwatchGap;
    }
    x += 10;
    c.Line({x, mid - 14}, {x, mid + 14}, t.line, 1, false);
    x += 16;
    { // the backdrop: off, then each gradient in turn
        D2D1_RECT_F r = {x, mid - kBackSwatch / 2, x + kBackSwatch, mid + kBackSwatch / 2};
        Ui::Hit h = ui.Button(Ui::Id("se.back"), Inset(r, -3, -3));
        ui.Name(L"Backdrop");
        if (now.backdrop) {
            const uint32_t* g = kBackdrops[(now.backdrop - 1) % kBackdropN];
            c.Fill(r, 7, Color::Rgb(g[0]));
            c.Fill({(r.left + r.right) / 2, r.top, r.right, r.bottom}, 7, Color::Rgb(g[1]));
            c.Fill(Inset(r, 7, 7), 2, Color{1, 1, 1, 0.9f}); // the picture on it
        } else {
            c.Stroke(r, 7, h.hover ? t.text : t.textDim, 1.5f);
            c.Line({r.left + 6, r.bottom - 6}, {r.right - 6, r.top + 6}, h.hover ? t.text : t.textDim, 1.5f);
        }
        if (h.hover) c.Ring({(r.left + r.right) / 2, mid}, kBackSwatch / 2 + 6, t.accentHi.Alpha(0.6f), 1.5f);
        if (h.clicked) now.backdrop = (now.backdrop + 1) % (kBackdropN + 1), fitted = true, Commit();
        x += kBackSwatch + 10;
    }
    x += 6;
    c.Line({x, mid - 14}, {x, mid + 14}, t.line, 1, false);
    x += 16;
    for (int i = 0; i < kSizes; ++i) {
        D2D1_RECT_F r = {x, mid - kSizeDot / 2, x + kSizeDot, mid + kSizeDot / 2};
        Ui::Hit h = ui.Button(Ui::Id("se.size", i), r);
        if (size == i) c.Fill(Inset(r, -3, -3), kSizeDot / 2 + 3, t.accent.Alpha(0.25f));
        else if (h.hover) c.Fill(Inset(r, -3, -3), kSizeDot / 2 + 3, t.track);
        c.Dot({(r.left + r.right) / 2, mid}, 2.5f + (float)i * 2.5f, t.text);
        if (h.clicked) size = i;
        x += kSizeDot + 10;
    }
    float rx = bar.right - 14;
    auto act = [&](const char* id, const wchar_t* label, bool primary) {
        rx -= kActW;
        bool hit = sheet::Act(ui, t, Ui::Id(id), {rx, mid - kActH / 2, rx + kActW, mid + kActH / 2}, label, primary, false, true);
        rx -= kActGap;
        return hit;
    };
    if (act("se.save", L"Save", true)) pending = kPendSave; // after the frame: saving draws the picture again on this same context
    if (act("se.saveas", L"Save as…", false)) pending = kPendSaveAs;
    if (act("se.copy", L"Copy", false)) pending = kPendCopy;
    rx -= 8;
    auto icon = [&](const char* id, const wchar_t* label, bool live) {
        rx -= kIconBtn;
        D2D1_RECT_F r = {rx, mid - kIconBtn / 2, rx + kIconBtn, mid + kIconBtn / 2};
        Ui::Hit h = live ? ui.Button(Ui::Id(id), r) : Ui::Hit{};
        if (h.hover) c.Fill(r, kIconBtn / 2, t.track);
        c.Text(label, r, Weight::Medium, 17, live ? t.text : t.textLow, Align::Center);
        rx -= 4;
        return h.clicked;
    };
    if (icon("se.redo", L"↷", stepAt + 1 < steps.size())) Redo();
    if (icon("se.undo", L"↶", stepAt > 0)) Undo();
    wchar_t info[64];
    D2D1_RECT_F k = Crop();
    swprintf_s(info, L"%d × %d  ·  %d%%", (int)(k.right - k.left), (int)(k.bottom - k.top), (int)std::lround(zoom * 100));
    float iw = c.Measure(info, Weight::Regular, 11.5f);
    if (x + 20 < rx - iw) c.Text(info, {rx - iw - 12 - kInfoSlack, bar.top, rx - 12, bar.bottom}, Weight::Regular, 11.5f, t.textDim, Align::Right); // slack: a box exactly the measured width trims its end
}

void ShotEditor::Frame(const Theme& t) {
    if (done || !ctx) return;
    double nowS = Seconds();
    float dt = (float)(std::min)(nowS - lastFrame, 0.1);
    lastFrame = nowS;
    stage = {kSide, kTop, W - kSide, H - kBottom};
    D2D1_POINT_2F p = ToPic(input.mouse);
    bool onStage = input.mouse.y > kToolBarTop + kToolBarH + kHintH + 8 && input.mouse.y < H - kStyleBottom - kStyleH; // not on a bar
    if (input.pressed && onStage) {
        if (spaceDown) {
            panning = true, panFrom = input.mouse, panGrab = pan;
        } else if (tool == kSelect) {
            selected = HitMark(p);
            if (selected >= 0) moving = true, grabAt = p, grabPts = now.marks[(size_t)selected].pts;
        } else if (tool == kText) {
            if (typing) EndText(true);
            else draft = {kText, {p}, Ink(), kTextSizes[size]}, typing = true;
        } else if (tool == kNumber) {
            now.marks.push_back({kNumber, {p}, Ink(), kNumberR[size], L"", nextNumber++});
            Commit();
        } else {
            float w = tool == kBlur ? kBlurSigma[size] : tool == kPixel ? kPixelBlock[size] : kWidths[size];
            draft = {tool, {p, p}, Ink(), w};
            if (tool == kPen || tool == kMarker) draft.pts.pop_back();
            drawing = true;
        }
    }
    if (input.down) {
        if (panning) {
            pan = {panGrab.x + input.mouse.x - panFrom.x, panGrab.y + input.mouse.y - panFrom.y}, fitted = false;
        } else if (moving && selected >= 0) {
            Mark& m = now.marks[(size_t)selected];
            for (size_t i = 0; i < m.pts.size() && i < grabPts.size(); ++i) m.pts[i] = {grabPts[i].x + p.x - grabAt.x, grabPts[i].y + p.y - grabAt.y};
        } else if (drawing) {
            D2D1_POINT_2F q = {(std::clamp)(p.x, 0.0f, (float)pic.w), (std::clamp)(p.y, 0.0f, (float)pic.h)};
            if (draft.kind == kPen || draft.kind == kMarker) {
                if (draft.pts.empty() || std::hypot(q.x - draft.pts.back().x, q.y - draft.pts.back().y) * zoom >= kPenStep) draft.pts.push_back(q);
            } else {
                if (GetKeyState(VK_SHIFT) < 0) { // straight lines snap to 45 degrees, boxes and ellipses go square
                    D2D1_POINT_2F a = draft.pts[0];
                    float dx = q.x - a.x, dy = q.y - a.y;
                    if (draft.kind == kLine || draft.kind == kArrow) {
                        float ang = std::round(std::atan2(dy, dx) / (kPi / 4)) * (kPi / 4), len = std::hypot(dx, dy);
                        q = {a.x + std::cos(ang) * len, a.y + std::sin(ang) * len};
                    } else {
                        float s = (std::max)(std::fabs(dx), std::fabs(dy));
                        q = {a.x + (dx < 0 ? -s : s), a.y + (dy < 0 ? -s : s)};
                    }
                }
                draft.pts[1] = q;
            }
        }
    }
    if (input.released) {
        if (moving) {
            moving = false;
            if (selected >= 0) {
                const auto& pts = now.marks[(size_t)selected].pts;
                bool moved = pts.size() != grabPts.size();
                for (size_t i = 0; i < pts.size() && !moved; ++i) moved = pts[i].x != grabPts[i].x || pts[i].y != grabPts[i].y;
                if (moved) Commit();
            }
        }
        if (drawing) {
            drawing = false;
            D2D1_RECT_F b = draft.pts.size() >= 2 ? Box(draft.pts.front(), draft.pts.back()) : D2D1_RECT_F{};
            bool big = draft.kind == kPen || draft.kind == kMarker ? !draft.pts.empty() : (b.right - b.left) * zoom >= kMinShape || (b.bottom - b.top) * zoom >= kMinShape;
            if (draft.kind == kCrop) { // inside the picture and on whole pixels: the saved file is exactly what's shown
                b = {std::floor((std::max)(b.left, 0.0f)), std::floor((std::max)(b.top, 0.0f)), std::ceil((std::min)(b.right, (float)pic.w)), std::ceil((std::min)(b.bottom, (float)pic.h))};
                if ((b.right - b.left) >= 2 && (b.bottom - b.top) >= 2) now.crop = b, Commit();
            } else if (big) {
                now.marks.push_back(draft);
                Commit();
            }
            draft = {};
        }
        panning = false;
    }
    if (input.wheel != 0 && onStage) { // zoom about the mouse: the pixel under it stays under it
        D2D1_POINT_2F before = ToPic(input.mouse);
        zoom = (std::clamp)(zoom * std::pow(kWheelZoom, input.wheel), kZoomMin, kZoomMax);
        fitted = false;
        D2D1_POINT_2F after = ToScreen(before);
        pan = {pan.x + input.mouse.x - after.x, pan.y + input.mouse.y - after.y};
        input.wheel = 0;
    }
    canvas->NewFrame();
    ctx->BeginDraw();
    ctx->SetTransform(D2D1::Matrix3x2F::Identity());
    ui.Begin(*canvas, input, dt, nowS);
    canvas->Fill({0, 0, W, H}, 0, t.bg);
    canvas->Fill({0, 0, W, H * 0.55f}, 0, t.accent.Alpha(0.03f));
    Stage(t);
    DrawTools(t);
    DrawSide(t);
    if (!said.empty() && GetTickCount64() - saidAt < kSaidMs) {
        float w = canvas->Measure(said, Weight::Medium, 12.5f) + 36;
        D2D1_RECT_F r = {(W - w) / 2, H - kStyleBottom - kStyleH - 48, (W + w) / 2, H - kStyleBottom - kStyleH - 14};
        canvas->Fill(r, 17, t.accent);
        canvas->Text(said, r, Weight::Medium, 12.5f, t.onAccent, Align::Center);
    }
    ui.End();
    HRESULT hr = ctx->EndDraw();
    input.pressed = input.released = input.rclick = false;
    input.wheel = 0;
    dirty = ui.Busy() || ui.Captured() || drawing || moving || panning || typing || (!said.empty() && GetTickCount64() - saidAt < kSaidMs);
    if (FAILED(hr) || FAILED(swap->Present(1, 0))) done = true;
    if (int act = pending; act && !done) { // what a button asked for, now the frame is finished
        pending = 0;
        if (act == kPendCopy) CopyOut();
        else Save(act == kPendSaveAs);
        dirty = true;
    }
}

Color ShotEditor::Ink() const { return colour < kColours ? Color::Rgb(kPalette[colour]) : picked; }

void ShotEditor::PickColour(D2D1_POINT_2F p) {
    LONG x = (LONG)std::floor(p.x), y = (LONG)std::floor(p.y);
    if (x < 0 || y < 0 || (UINT)x >= pic.w || (UINT)y >= pic.h) return;
    const uint8_t* s = pic.px.data() + ((size_t)y * pic.w + (size_t)x) * 4;
    picked = {s[2] / 255.0f, s[1] / 255.0f, s[0] / 255.0f, 1};
    hasPicked = true, colour = kColours;
    if (selected >= 0 && selected < (int)now.marks.size() && !Effect(now.marks[(size_t)selected].kind)) now.marks[(size_t)selected].col = picked, Commit(); // as a swatch would
    if (typing) draft.col = picked;
    wchar_t hex[40];
    swprintf_s(hex, L"Picked #%02X%02X%02X", s[2], s[1], s[0]);
    Say(hex);
}

bool ShotEditor::Render(sys::grab::Picture& out) {
    D2D1_RECT_F k = Crop();
    UINT w = (UINT)std::lround(k.right - k.left), h = (UINT)std::lround(k.bottom - k.top);
    if (!w || !h) return false;
    float bp = now.backdrop ? BackPad((float)w, (float)h) : 0;
    UINT fw = w + 2 * (UINT)bp, fh = h + 2 * (UINT)bp; // the file's size, the backdrop round it included
    ComPtr<ID2D1Bitmap1> into, framed, read;
    D2D1_BITMAP_PROPERTIES1 tp = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
    D2D1_BITMAP_PROPERTIES1 rp = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
    if (FAILED(ctx->CreateBitmap({w, h}, nullptr, 0, tp, &into)) || FAILED(ctx->CreateBitmap({fw, fh}, nullptr, 0, rp, &read))) return false;
    if (bp > 0 && FAILED(ctx->CreateBitmap({fw, fh}, nullptr, 0, tp, &framed))) return false;
    ctx->SetTarget(into.Get());
    ctx->SetDpi(96, 96); // a dip is a pixel: marks land exactly where they were put
    ctx->BeginDraw();
    ctx->Clear(D2D1::ColorF(0, 0, 0, 0));
    ctx->SetTransform(D2D1::Matrix3x2F::Translation(-k.left, -k.top));
    ctx->DrawBitmap(image.Get(), D2D1::RectF(0, 0, (float)pic.w, (float)pic.h), 1, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
    DrawEffects(now.marks);
    DrawMarks(now.marks);
    ctx->SetTransform(D2D1::Matrix3x2F::Identity());
    HRESULT hr = ctx->EndDraw();
    if (SUCCEEDED(hr) && framed) { // the backdrop, then the marked picture laid on it with its corners rounded
        ctx->SetTarget(framed.Get());
        ctx->BeginDraw();
        ctx->Clear(D2D1::ColorF(0, 0, 0, 0));
        D2D1_RECT_F in = {bp, bp, bp + (float)w, bp + (float)h};
        Backdrop(ctx.Get(), in, bp, now.backdrop);
        ComPtr<ID2D1BitmapBrush> brush;
        if (SUCCEEDED(ctx->CreateBitmapBrush(into.Get(), &brush))) {
            brush->SetTransform(D2D1::Matrix3x2F::Translation(bp, bp));
            ctx->FillRoundedRectangle({in, bp * kBackdropRound, bp * kBackdropRound}, brush.Get());
        }
        hr = ctx->EndDraw();
    }
    ctx->SetTarget(backBuf.Get());
    ctx->SetDpi(96 * scale, 96 * scale);
    if (FAILED(hr)) return false;
    D2D1_POINT_2U at = {0, 0};
    D2D1_RECT_U all = {0, 0, fw, fh};
    D2D1_MAPPED_RECT m;
    if (FAILED(read->CopyFromBitmap(&at, framed ? framed.Get() : into.Get(), &all)) || FAILED(read->Map(D2D1_MAP_OPTIONS_READ, &m))) return false;
    out = {};
    out.w = fw, out.h = fh, out.white = pic.white;
    out.px.resize((size_t)fw * fh * 4);
    for (UINT y = 0; y < fh; ++y) memcpy(out.px.data() + (size_t)y * fw * 4, m.bits + (size_t)y * m.pitch, (size_t)fw * 4);
    read->Unmap();
    if (now.marks.empty() && !framed && pic.hdr.size() == (size_t)pic.w * pic.h * 4) out.hdr = sys::grab::Crop(pic, {(LONG)k.left, (LONG)k.top, (LONG)k.right, (LONG)k.bottom}).hdr; // unmarked: the hdr still holds
    return true;
}

void ShotEditor::Save(bool as) {
    EndText(true);
    sys::grab::Picture out;
    if (!Render(out)) return Say(L"It couldn't be drawn");
    std::wstring to = path;
    int fmt = format;
    if (as || to.empty()) {
        ComPtr<IFileSaveDialog> dlg;
        if (FAILED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return;
        COMDLG_FILTERSPEC types[] = {{L"PNG picture", L"*.png"}, {L"JPEG picture", L"*.jpg"}};
        dlg->SetFileTypes(2, types);
        dlg->SetFileTypeIndex(format == sys::grab::kJpg ? 2 : 1);
        dlg->SetDefaultExtension(L"png");
        if (!path.empty()) {
            size_t slash = path.find_last_of(L'\\'), dot = path.find_last_of(L'.');
            ComPtr<IShellItem> folder;
            if (slash != std::wstring::npos && SUCCEEDED(SHCreateItemFromParsingName(path.substr(0, slash).c_str(), nullptr, IID_PPV_ARGS(&folder)))) dlg->SetFolder(folder.Get());
            if (slash != std::wstring::npos && dot != std::wstring::npos && dot > slash) dlg->SetFileName((path.substr(slash + 1, dot - slash - 1) + L" edited").c_str());
        }
        ComPtr<IShellItem> item;
        PWSTR chosen = nullptr;
        if (FAILED(dlg->Show(hwnd)) || FAILED(dlg->GetResult(&item)) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &chosen))) return;
        to = chosen;
        CoTaskMemFree(chosen);
        UINT pick = 1;
        dlg->GetFileTypeIndex(&pick);
        fmt = pick == 2 ? sys::grab::kJpg : sys::grab::kPng;
    }
    if (!sys::grab::Save(out, to, fmt, quality)) return Say(L"It couldn't be saved there");
    path = to, format = fmt, savedAt = stepAt;
    Say(L"Saved");
}

void ShotEditor::CopyOut() {
    EndText(true);
    sys::grab::Picture out;
    Say(Render(out) && sys::grab::Copy(hwnd, out) ? L"Copied" : L"It couldn't be copied");
}

LRESULT CALLBACK ShotEditor::Proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
    auto* self = reinterpret_cast<ShotEditor*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (self && !self->hwnd) self->hwnd = h;
    return self ? self->Handle(msg, wp, lp) : DefWindowProcW(h, msg, wp, lp);
}

LRESULT ShotEditor::Handle(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_MOUSEMOVE:
        input.mouse = {(short)LOWORD(lp) / scale, (short)HIWORD(lp) / scale};
        dirty = true;
        return 0;
    case WM_MOUSEWHEEL:
        input.wheel += GET_WHEEL_DELTA_WPARAM(wp) / (float)WHEEL_DELTA;
        dirty = true;
        return 0;
    case WM_LBUTTONDOWN:
    case WM_MBUTTONDOWN:
        SetCapture(hwnd);
        input.pressPos = input.mouse;
        input.pressed = input.down = true;
        if (msg == WM_MBUTTONDOWN) spaceDown = true; // the middle button pans, whatever the tool
        dirty = true;
        return 0;
    case WM_LBUTTONUP:
    case WM_MBUTTONUP:
        ReleaseCapture();
        input.released = true;
        input.down = false;
        if (msg == WM_MBUTTONUP) spaceDown = GetKeyState(VK_SPACE) < 0;
        dirty = true;
        return 0;
    case WM_CAPTURECHANGED: // the mouse taken away mid-drag counts as letting go: nothing is left half-drawn
        if (input.down) input.released = true;
        input.down = false;
        dirty = true;
        return 0;
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            bool onStage = input.mouse.y > kToolBarTop + kToolBarH + kHintH + 8 && input.mouse.y < H - kStyleBottom - kStyleH;
            LPCWSTR cur = panning || spaceDown ? IDC_SIZEALL : !onStage ? (ui.Hand() ? IDC_HAND : IDC_ARROW) : tool == kText ? IDC_IBEAM : tool == kSelect ? IDC_ARROW : IDC_CROSS;
            SetCursor(LoadCursorW(nullptr, cur));
            return TRUE;
        }
        break;
    case WM_CHAR:
        if (!typing) return 0;
        if (wp == 8) {
            if (!draft.text.empty()) draft.text.pop_back();
        } else if (wp == 13) {
            if (GetKeyState(VK_SHIFT) < 0) draft.text += L'\n';
            else EndText(true);
        } else if (wp >= 32 && wp != 127) {
            draft.text += (wchar_t)wp;
        }
        dirty = true;
        return 0;
    case WM_KEYUP:
        if (wp == VK_SPACE) spaceDown = false;
        return 0;
    case WM_SYSKEYDOWN:
    case WM_KEYDOWN: {
        dirty = true;
        bool ctrl = GetKeyState(VK_CONTROL) < 0, shift = GetKeyState(VK_SHIFT) < 0;
        if (typing) {
            if (wp == VK_ESCAPE) EndText(false);
            return 0; // the letters come as characters
        }
        if (ctrl && wp == 'Z') shift ? Redo() : Undo();
        else if (ctrl && wp == 'Y') Redo();
        else if (ctrl && wp == 'C') CopyOut();
        else if (ctrl && wp == 'S') Save(shift);
        else if (ctrl && wp == '0') fitted = true;
        else if (ctrl && wp == '1') zoom = 1, fitted = false, pan = {};
        else if (wp == VK_SPACE) spaceDown = true;
        else if (wp == VK_DELETE || wp == VK_BACK) {
            if (selected >= 0 && selected < (int)now.marks.size()) now.marks.erase(now.marks.begin() + selected), selected = -1, Commit();
        } else if (wp == VK_RETURN && tool == kCrop) {
            tool = kSelect;
        } else if (!ctrl && wp == 'I') { // the colour under the mouse becomes the ink
            PickColour(ToPic(input.mouse));
        } else if (!ctrl && wp == 'G') { // the next backdrop, or none
            now.backdrop = (now.backdrop + 1) % (kBackdropN + 1), fitted = true, Commit();
        } else if (wp == VK_ESCAPE) {
            if (drawing) drawing = false, draft = {};
            else if (selected >= 0) selected = -1;
            else if (tool == kCrop) tool = kSelect;
            else if (stepAt != savedAt && !leaveAsked) leaveAsked = true, Say(L"Your marks aren't saved. Esc again to leave without them");
            else done = true;
        } else if (!ctrl) {
            for (int i = 0; i < kTools; ++i)
                if ((WPARAM)kToolKeys[i] == wp) tool = i, selected = -1;
        }
        return 0;
    }
    case WM_CLOSE:
        done = true;
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
