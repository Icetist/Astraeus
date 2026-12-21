// Saving and copying. The window hands a worker a snapshot and goes on; the worker draws the finished picture a strip at a
// time, on a device and a factory of its own, and each strip goes straight into the encoder: however big the picture, only a
// strip of it is ever held twice. A copy is a png; the bitmap that goes with it is made only when some app asks for one.
#include "shot_editor.h"

#include <d2d1_1helper.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <algorithm>
#include <cmath>
#include <exception>
#include <utility>

using namespace shot;

namespace shot {

namespace {

constexpr UINT kStripRows = 512, kStripPixels = 1u << 20; // rows drawn at once; fewer when they're very wide
constexpr uint64_t kStamp = 1; // the one picture there is, to the light's passes
constexpr UINT kAcross = 4096; // a wider picture is drawn in pieces side by side: no card's limit is in the way

bool Opaque(const sys::grab::Picture& p, const D2D1_RECT_F& part) {
    for (UINT y = (UINT)part.top; y < (UINT)part.bottom; ++y) {
        const uint8_t* s = p.px.data() + ((size_t)y * p.w + (size_t)part.left) * 4 + 3;
        for (UINT x = (UINT)part.left; x < (UINT)part.right; ++x, s += 4)
            if (*s != 255) return false;
    }
    return true;
}

}

Print::~Print() {
    painter.reset();
    card.Drop();
    rawRead.Reset(), raw.Reset(), partDraw.Reset();
    part.Reset(), target.Reset(), read.Reset();
    if (ctx) ctx->SetTarget(nullptr);
    ctx.Reset();
    gfx::Settle(d3d.Get()); // its scratch memory goes back now, not some time later
}

bool Print::Open(const Snapshot& s, bool software) {
    of = s;
    failed = true; // until it's all there
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<ID2D1Device> device;
    if (FAILED(D3D11CreateDevice(nullptr, software ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &d3d, nullptr, nullptr)) ||
        FAILED(d3d.As(&dxgi)) || FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory.GetAddressOf())) || FAILED(factory->CreateDevice(dxgi.Get(), &device)) ||
        FAILED(device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &ctx)))
        return false;
    kept = Kept(of.now, *of.pic);
    kept = Meet({std::round(kept.left), std::round(kept.top), std::round(kept.right), std::round(kept.bottom)}, {0, 0, (float)of.pic->w, (float)of.pic->h}); // whole pixels, and only ones there are
    if (Empty(kept)) return false;
    const float w = kept.right - kept.left, h = kept.bottom - kept.top;
    pad = of.now.backdrop ? BackPad(w, h) : 0;
    fileW = (UINT)(w + 2 * pad), fileH = (UINT)(h + 2 * pad);
    across = (std::min)({fileW, kAcross, ctx->GetMaximumBitmapSize()});
    step = (std::clamp)(kStripPixels / fileW, 1u, kStripRows);
    const D2D1_PIXEL_FORMAT pf = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
    const D2D1_SIZE_U piece = {across, step};
    if (FAILED(ctx->CreateBitmap(piece, nullptr, 0, D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, pf, 96, 96), &target)) ||
        FAILED(ctx->CreateBitmap(piece, nullptr, 0, D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, pf, 96, 96), &read)))
        return false;
    lit = !grade::Plain(of.now.light);
    if (!(lit && Lights(pf, piece, software)) && FAILED(ctx->CreateBitmap(piece, nullptr, 0, D2D1::BitmapProperties(pf, 96, 96), part.ReleaseAndGetAddressOf()))) return false;
    bool fresh = false;
    below = &toned.Of(of.pic, of.now.marks, lit ? &of.now.light : nullptr, table, of.base.get(), kept, false, fresh);
    ctx->SetTarget(target.Get());
    ctx->SetDpi(96, 96); // a dip is a pixel: marks land exactly where they were put
    painter = std::make_unique<Painter>(ctx.Get(), factory.Get(), of.type);
    failed = false;
    return true;
}

bool Print::Lights(const D2D1_PIXEL_FORMAT& pf, const D2D1_SIZE_U& piece, bool software) {
    table = grade::Bake(of.now.light, grade::kTableFine);
    if (grade::NeedsBase(of.now.light) && !of.base) of.base = std::make_shared<const grade::Base>(grade::MakeBase(Whole(*of.pic)));
    if (software || of.now.light.sharpen > 0 || !card.Make(d3d.Get())) return false; // sharpening looks at pixels past a stretch, which only the processor has
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<IDXGISurface> surface;
    ComPtr<ID2D1Bitmap1> made;
    D3D11_TEXTURE2D_DESC d{piece.width, piece.height, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
    bool ok = SUCCEEDED(d3d->CreateTexture2D(&d, nullptr, &raw)) && SUCCEEDED(d3d->CreateShaderResourceView(raw.Get(), nullptr, &rawRead));
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ok = ok && SUCCEEDED(d3d->CreateTexture2D(&d, nullptr, &tex)) && SUCCEEDED(d3d->CreateRenderTargetView(tex.Get(), nullptr, &partDraw)) && SUCCEEDED(tex.As(&surface)) &&
         SUCCEEDED(ctx->CreateBitmapFromDxgiSurface(surface.Get(), D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, pf, 96, 96), &made)) &&
         (!grade::NeedsBase(of.now.light) || card.UseBase(*of.base, kStamp));
    if (ok) part = made;
    else card.Drop();
    return ok;
}

bool Print::Shine(const D2D1_RECT_F& seen) { // one for one: what the window shows at 100%
    const UINT w = (UINT)(seen.right - seen.left), h = (UINT)(seen.bottom - seen.top);
    grade::View v;
    v.m[2] = seen.left, v.m[5] = seen.top;
    v.to = {0, 0, (float)w, (float)h};
    v.frame = {kept.left - seen.left, kept.top - seen.top, kept.right - seen.left, kept.bottom - seen.top};
    if (card.Ready()) {
        const D3D11_BOX box = {0, 0, 0, w, h, 1};
        ComPtr<ID3D11DeviceContext> now;
        d3d->GetImmediateContext(&now);
        now->UpdateSubresource(raw.Get(), 0, &box, of.pic->px.data() + ((size_t)seen.top * of.pic->w + (size_t)seen.left) * 4, of.pic->w * 4, 0);
        GpuPic::Source from;
        D3D11_TEXTURE2D_DESC d{};
        raw->GetDesc(&d);
        from.w = d.Width, from.h = d.Height, from.crisp = true;
        from.left = (uint32_t)seen.left, from.top = (uint32_t)seen.top, from.wholeW = of.pic->w, from.wholeH = of.pic->h;
        from.pic = rawRead.Get(), from.stamp = kStamp;
        if (card.Draw(from, &of.now.light, &table, v, partDraw.Get())) return true;
    }
    slow.resize((size_t)w * h * 4);
    const D2D1_RECT_U at = {0, 0, w, h};
    return grade::Paint(Whole(*of.pic), &of.now.light, &table, of.base.get(), v, {slow.data(), (size_t)w * 4, w, h}) && SUCCEEDED(part->CopyFromMemory(&at, slow.data(), w * 4));
}

sys::grab::Source Print::Rows() {
    sys::grab::Source s;
    s.w = fileW, s.h = fileH, s.step = step;
    s.alpha = !of.now.backdrop && !Opaque(*of.pic, kept);
    s.rows = [this](UINT y, UINT rows, uint8_t* out) { return Draw(y, rows, out); };
    return s;
}

bool Print::Draw(UINT y, UINT rows, uint8_t* out) {
    for (UINT x = 0; x < fileW; x += across) {
        const UINT w = (std::min)(across, fileW - x);
        const D2D1_POINT_2U to = {0, 0};
        const D2D1_RECT_U all = {0, 0, w, rows};
        D2D1_MAPPED_RECT m{};
        if (!Piece(x, y, w, rows) || FAILED(read->CopyFromBitmap(&to, target.Get(), &all)) || FAILED(read->Map(D2D1_MAP_OPTIONS_READ, &m))) {
            failed = true;
            return false;
        }
        for (UINT i = 0; i < rows; ++i) memcpy(out + ((size_t)i * fileW + x) * 4, m.bits + (size_t)i * m.pitch, (size_t)w * 4);
        read->Unmap();
    }
    return true;
}

bool Print::Piece(UINT x, UINT y, UINT w, UINT h) { // that part of the file, at the target's corner
    const D2D1_POINT_2F shift = {pad - kept.left - (float)x, pad - kept.top - (float)y}; // the picture's corner on the target: whole pixels, so a strip comes out as it would in one go
    const D2D1_RECT_F seen = Meet(kept, {-shift.x, -shift.y, (float)w - shift.x, (float)h - shift.y});
    if (!Empty(seen)) { // before the drawing starts: what's on the card can't change half way through
        const D2D1_RECT_U at = {0, 0, (UINT32)(seen.right - seen.left), (UINT32)(seen.bottom - seen.top)};
        if (lit ? !Shine(seen) : FAILED(part->CopyFromMemory(&at, of.pic->px.data() + ((size_t)seen.top * of.pic->w + (size_t)seen.left) * 4, of.pic->w * 4))) return false;
    }
    ctx->BeginDraw();
    ctx->SetTransform(D2D1::Matrix3x2F::Identity());
    ctx->Clear(D2D1::ColorF(0, 0, 0, 0));
    ctx->SetTransform(D2D1::Matrix3x2F::Translation(shift.x, shift.y)); // picture pixels from here on
    if (of.now.backdrop) painter->Backdrop(kept, pad, of.now.backdrop);
    bool ok = true;
    if (!Empty(seen)) {
        ComPtr<ID2D1RoundedRectangleGeometry> round;
        const float r = pad * kBackdropRound;
        if (of.now.backdrop) ok = SUCCEEDED(factory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(kept, r, r), &round));
        if (round) ctx->PushLayer(D2D1::LayerParameters(seen, round.Get()), nullptr);
        else ctx->PushAxisAlignedClip(kept, D2D1_ANTIALIAS_MODE_ALIASED);
        const D2D1_RECT_F from = {0, 0, seen.right - seen.left, seen.bottom - seen.top};
        ctx->DrawBitmap(part.Get(), seen, 1, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, &from);
        ok = painter->Paint(*below, of.now.marks, 0, of.now.marks.size(), seen) && ok; // a part that couldn't be hidden as asked: no file, not a wrong one
        if (round) ctx->PopLayer();
        else ctx->PopAxisAlignedClip();
    }
    return SUCCEEDED(ctx->EndDraw()) && ok;
}

}

// ---- the worker

struct ShotEditor::Job {
    Snapshot of;
    HWND tell = nullptr;
    bool copy = false; // else a file
    std::wstring path;
    int format = 0, quality = 92;
    std::shared_ptr<const std::vector<uint8_t>> png; // what a copy made; given to a save, it's the very file
    Kept file; // what a save wrote; given to a copy, it's the very png
    bool ok = false;
};

namespace {

bool Stamp(const std::wstring& path, FILETIME& at, uint64_t& size) { // when it was last written, and how long it is
    WIN32_FILE_ATTRIBUTE_DATA d{};
    if (path.empty() || !GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d)) return false;
    at = d.ftLastWriteTime;
    size = (uint64_t)d.nFileSizeHigh << 32 | d.nFileSizeLow;
    return true;
}

bool ReadAll(const std::wstring& path, uint64_t size, std::vector<uint8_t>& out) {
    if (!size || size > MAXDWORD) return false;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    out.resize((size_t)size);
    DWORD got = 0;
    const bool ok = ReadFile(f, out.data(), (DWORD)size, &got, nullptr) && got == size;
    CloseHandle(f);
    return ok;
}

template <class F>
bool Printed(const Snapshot& of, F&& use) { // the graphics card first; without it when it's what failed
    for (const bool software : {false, true}) {
        Print p;
        if (p.Open(of, software) && use(p.Rows())) return true;
        if (!p.Failed()) return false; // the disk or the encoder: no better the second time
    }
    return false;
}

}

void ShotEditor::Work(Job& j) {
    if (j.copy) {
        auto made = std::make_shared<std::vector<uint8_t>>();
        FILETIME at{};
        uint64_t bytes = 0;
        const bool there = Stamp(j.file.path, at, bytes) && bytes == j.file.size && CompareFileTime(&at, &j.file.at) == 0 && ReadAll(j.file.path, bytes, *made); // just saved: the same png, not made again
        j.ok = there || Printed(j.of, [&](const sys::grab::Source& s) { return sys::grab::Png(s, *made); });
        j.png = std::move(made);
        return;
    }
    j.ok = j.png ? sys::grab::SaveFile(*j.png, j.path) : Printed(j.of, [&](const sys::grab::Source& s) { return sys::grab::Save(s, j.path, j.format, j.quality); });
    j.file = {};
    if (j.ok && j.format == sys::grab::kPng && Stamp(j.path, j.file.at, j.file.size)) j.file.path = j.path, j.file.rev = j.of.now.rev;
}

void ShotEditor::Start(std::shared_ptr<Job> j) {
    j->of = {pic, now, UiType(), easel && grade::NeedsBase(now.light) ? easel->Surroundings() : nullptr}; // only made when the light asks for it: nothing to wait for here else
    if (!grade::Plain(now.light)) LightPanel::Remember(kLightLast, now.light); // what the next picture is offered
    j->tell = hwnd;
    if (worker.joinable()) worker.join(); // the last one has said it's done
    try {
        worker = std::thread([j] {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL); // drawing on comes first
            const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
            try {
                Work(*j);
            } catch (const std::exception&) { // no memory for it: said like any other failure
                j->ok = false;
            }
            if (com) CoUninitialize();
            PostMessageW(j->tell, kMsgJob, 0, 0); // the window outlives this thread
        });
    } catch (const std::exception&) {
        return Say(j->copy ? L"It couldn't be copied" : L"It couldn't be saved there");
    }
    job = std::move(j);
    Say(job->copy ? L"Copying…" : L"Saving…", true);
}

void ShotEditor::JobDone() {
    if (!job) return;
    if (worker.joinable()) worker.join();
    const std::shared_ptr<Job> j = std::move(job);
    job.reset();
    bool ok = j->ok;
    if (j->copy) {
        ok = ok && sys::grab::Offer(hwnd, *j->png);
        if (ok) png = j->png, pngRev = j->of.now.rev; // after the offer: emptying our own clipboard let go of the last one
        Say(ok ? L"Copied" : L"It couldn't be copied");
    } else {
        if (ok) path = j->path, format = j->format, file = j->file, steps.Wrote(j->of.now.rev); // what's in the file, whatever was drawn since
        Say(ok ? L"Saved" : L"It couldn't be saved there");
    }
    Touch(); // whatever was asked for meanwhile gets its turn
    if (!std::exchange(leaving, false) || !ok) return; // after a failure they're told, and stay
    if (pending) leaving = true; // a copy or a save asked for before they left comes first
    else Leave();
}

void ShotEditor::Run(int what) {
    if (what == kPendDone) return Leave();
    if (job) { // one at a time: this one follows it
        pending = what;
        return;
    }
    if (what == kPendCopy) CopyOut();
    else Save(what == kPendSaveAs);
}

bool ShotEditor::Ask(std::wstring& to, int& fmt) {
    ComPtr<IFileSaveDialog> dlg;
    if (FAILED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return false;
    COMDLG_FILTERSPEC types[] = {{L"PNG picture", L"*.png"}, {L"JPEG picture", L"*.jpg"}};
    dlg->SetFileTypes(2, types);
    dlg->SetFileTypeIndex(format == sys::grab::kJpg ? 2 : 1);
    dlg->SetDefaultExtension(format == sys::grab::kJpg ? L"jpg" : L"png"); // it only follows the type once that's changed
    if (!path.empty()) {
        size_t slash = path.find_last_of(L'\\'), dot = path.find_last_of(L'.');
        ComPtr<IShellItem> folder;
        if (slash != std::wstring::npos && SUCCEEDED(SHCreateItemFromParsingName(path.substr(0, slash).c_str(), nullptr, IID_PPV_ARGS(&folder)))) dlg->SetFolder(folder.Get());
        if (slash != std::wstring::npos && dot != std::wstring::npos && dot > slash) dlg->SetFileName((path.substr(slash + 1, dot - slash - 1) + L" edited").c_str());
    }
    ComPtr<IShellItem> item;
    PWSTR chosen = nullptr;
    if (FAILED(dlg->Show(hwnd)) || FAILED(dlg->GetResult(&item)) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &chosen))) return false;
    to = chosen;
    CoTaskMemFree(chosen);
    UINT pick = 1;
    dlg->GetFileTypeIndex(&pick);
    fmt = pick == 2 ? sys::grab::kJpg : sys::grab::kPng;
    return true;
}

void ShotEditor::Save(bool as) {
    EndText(true);
    auto j = std::make_shared<Job>();
    j->path = path, j->format = format, j->quality = quality;
    if ((as || path.empty()) && !Ask(j->path, j->format)) return;
    if (j->format == sys::grab::kPng && png && pngRev == now.rev) j->png = png; // copied just before: the same bytes
    Start(std::move(j));
}

void ShotEditor::CopyOut() {
    EndText(true);
    if (png && pngRev == now.rev) return Say(L"Copied"); // it's there already, still ours
    auto j = std::make_shared<Job>();
    j->copy = true;
    if (file.rev == now.rev) j->file = file;
    Start(std::move(j));
}
