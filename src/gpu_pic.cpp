#include "gpu_pic.h"

#include <algorithm>
#include <cmath>

// made from the .hlsl files beside them; without all four the card goes unused and grade::Paint does the work
#if __has_include("fx_full.h") && __has_include("fx_grade.h") && __has_include("fx_sharpen.h") && __has_include("fx_base.h")
#define FX_BUILT 1
namespace {
#include "fx_full.h"
#include "fx_grade.h"
#include "fx_sharpen.h"
#include "fx_base.h"
}
#else
#define FX_BUILT 0
#endif

namespace {

constexpr size_t kBandBytes = 4u << 20; // sharpening goes down the picture in bands of this, not through a second whole picture
constexpr UINT kBandRows = 16; // at least, however wide
constexpr UINT kHalfPixel = 8; // bytes of four half floats
constexpr DXGI_FORMAT kHalf4 = DXGI_FORMAT_R16G16B16A16_FLOAT, kHalf2 = DXGI_FORMAT_R16G16_FLOAT;

bool EightBit(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_TYPELESS || f == DXGI_FORMAT_B8G8R8X8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM ||
           f == DXGI_FORMAT_R8G8B8A8_TYPELESS;
}

bool IsWhole(const grade::Pic& s) { return !s.left && !s.top && (!s.wholeW || s.wholeW == s.w) && (!s.wholeH || s.wholeH == s.h); }

D3D11_RECT All(UINT w, UINT h) { return {0, 0, (LONG)w, (LONG)h}; }

}

bool GpuPic::Built() { return FX_BUILT != 0; }

bool GpuPic::Make(ID3D11Device* device) {
    Drop();
#if FX_BUILT
    if (!device || device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) return false;
    dev = device;
    dev->GetImmediateContext(&ctx);
    ready = SUCCEEDED(dev->CreateVertexShader(kFxFull, sizeof kFxFull, nullptr, &full)) && SUCCEEDED(dev->CreatePixelShader(kFxGrade, sizeof kFxGrade, nullptr, &grading)) &&
            SUCCEEDED(dev->CreatePixelShader(kFxSharpen, sizeof kFxSharpen, nullptr, &sharpening)) && SUCCEEDED(dev->CreatePixelShader(kFxBase, sizeof kFxBase, nullptr, &basing));
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(fx::Params), bd.Usage = D3D11_USAGE_DEFAULT, bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxAnisotropy = 1, sd.ComparisonFunc = D3D11_COMPARISON_NEVER, sd.MaxLOD = D3D11_FLOAT32_MAX;
    D3D11_SAMPLER_DESC pd = sd;
    pd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID, rd.CullMode = D3D11_CULL_NONE, rd.DepthClipEnable = TRUE, rd.ScissorEnable = TRUE;
    ready = ready && SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &params)) && SUCCEEDED(dev->CreateSamplerState(&sd, &linear)) && SUCCEEDED(dev->CreateSamplerState(&pd, &point)) &&
            SUCCEEDED(dev->CreateRasterizerState(&rd, &raster));
    if (!ready) Drop();
#else
    (void)device;
#endif
    return ready;
}

void GpuPic::Drop() {
    ready = false;
    full.Reset(), grading.Reset(), sharpening.Reset(), basing.Reset();
    params.Reset(), linear.Reset(), point.Reset(), raster.Reset();
    copies.clear(), copied = 0, copiesOf = {};
    base = {}, spare = {}, band = {};
    baseOf = 0, baseW = baseH = 0, based = false;
    for (Cube& c : cubes) c = {};
    for (Clock& c : clocks) c = {};
    clockNext = clockRead = 0;
    ctx.Reset(), dev.Reset();
}

bool GpuPic::Fit(Tex& t, UINT w, UINT h, DXGI_FORMAT format) { // t made this size, unless it already is
    if (t.tex && t.w == w && t.h == h && t.format == format) return true;
    t = {};
    D3D11_TEXTURE2D_DESC d{w, h, 1, 1, format, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
    if (FAILED(dev->CreateTexture2D(&d, nullptr, &t.tex)) || FAILED(dev->CreateShaderResourceView(t.tex.Get(), nullptr, &t.view)) ||
        FAILED(dev->CreateRenderTargetView(t.tex.Get(), nullptr, &t.target))) {
        t = {};
        return false;
    }
    t.w = w, t.h = h, t.format = format;
    return true;
}

void GpuPic::Run(const Job& j, const fx::Params& p) { // sets all it needs, since d2d shares the device, and leaves nothing bound
    ctx->UpdateSubresource(params.Get(), 0, nullptr, &p, 0, 0);
    const D3D11_VIEWPORT port{0, 0, (float)j.w, (float)j.h, 0, 1};
    ID3D11SamplerState* samplers[2] = {j.crisp ? point.Get() : linear.Get(), linear.Get()};
    ctx->OMSetRenderTargets(1, &j.to, nullptr); // before the sources: a texture just drawn to has to let go first
    ctx->OMSetBlendState(nullptr, nullptr, D3D11_DEFAULT_SAMPLE_MASK);
    ctx->OMSetDepthStencilState(nullptr, 0);
    ctx->RSSetState(raster.Get());
    ctx->RSSetViewports(1, &port);
    ctx->RSSetScissorRects(1, &j.part);
    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(full.Get(), nullptr, 0);
    ctx->HSSetShader(nullptr, nullptr, 0);
    ctx->DSSetShader(nullptr, nullptr, 0);
    ctx->GSSetShader(nullptr, nullptr, 0);
    ctx->PSSetShader(j.shader, nullptr, 0);
    ctx->PSSetConstantBuffers(0, 1, params.GetAddressOf());
    ctx->PSSetSamplers(0, 2, samplers);
    ctx->PSSetShaderResources(0, kSources, j.from);
    ctx->Draw(3, 0);
    ID3D11ShaderResourceView* none[kSources] = {};
    ID3D11RenderTargetView* nowhere = nullptr;
    ctx->PSSetShaderResources(0, kSources, none);
    ctx->OMSetRenderTargets(1, &nowhere, nullptr);
}

bool GpuPic::Shrink(const Source& s, int levels, Source& out) {
    out = s;
    if (levels <= 0) return true;
    const Key key{s.stamp, s.left, s.top, s.w, s.h};
    if (!s.stamp || !(key == copiesOf)) copied = 0, copiesOf = key;
    if (copies.size() < (size_t)levels) copies.resize((size_t)levels);
    for (int i = 0; i < levels; ++i) {
        const grade::Pic next = grade::SmallOf(out);
        Tex& t = copies[(size_t)i];
        if ((size_t)i >= copied) {
            if (!Fit(t, next.w, next.h, next.kind == grade::Kind::Bgra8 ? DXGI_FORMAT_B8G8R8A8_UNORM : kHalf4)) {
                copied = 0;
                return false;
            }
            fx::Params p;
            grade::FillSmall(p, out, next.w, next.h, fx::kJobSmall);
            Run({basing.Get(), t.target.Get(), t.w, t.h, All(t.w, t.h), {out.pic, out.chroma, nullptr, nullptr}, false}, p);
            copied = (size_t)i + 1;
        }
        static_cast<grade::Pic&>(out) = next;
        out.pic = t.view.Get(), out.chroma = nullptr;
    }
    return true;
}

bool GpuPic::MakeBase(const Source& s) {
    if (!ready || !s.pic || !s.w || !s.h || (s.kind == grade::Kind::Nv12 && !s.chroma) || !IsWhole(s)) return false;
    if (based && s.stamp && baseOf == s.stamp && baseW == s.w && baseH == s.h) return true;
    based = false;
    uint32_t w = 0, h = 0;
    grade::BaseSize(s.w, s.h, w, h);
    int levels = 0;
    for (grade::Pic c = s; (float)c.w > (float)w * grade::kShrinkMost || (float)c.h > (float)h * grade::kShrinkMost; c = grade::SmallOf(c)) ++levels;
    Source from;
    if (!Shrink(s, levels, from) || !Fit(base, w, h, kHalf2) || !Fit(spare, w, h, kHalf2)) return false;
    fx::Params p;
    grade::FillSmall(p, from, w, h, fx::kJobLight);
    Run({basing.Get(), base.target.Get(), w, h, All(w, h), {from.pic, from.chroma, nullptr, nullptr}, false}, p);
    const auto mean = [&](const Tex& in, const Tex& to, bool down, uint32_t job) {
        p.texel = fx::float2(1 / (float)w, 1 / (float)h);
        p.hop = down ? fx::float2(0, p.texel.y) : fx::float2(p.texel.x, 0);
        p.job = job;
        Run({basing.Get(), to.target.Get(), w, h, All(w, h), {nullptr, nullptr, nullptr, in.view.Get()}, false}, p);
    };
    mean(base, spare, false, fx::kJobMean);
    mean(spare, base, true, fx::kJobFit);
    mean(base, spare, false, fx::kJobMean);
    mean(spare, base, true, fx::kJobMean);
    based = true, baseOf = s.stamp, baseW = s.w, baseH = s.h;
    return true;
}

bool GpuPic::UseBase(const grade::Base& b, uint64_t stamp) {
    if (!ready || !stamp || !b.w || !b.h || b.fit.size() != (size_t)b.w * b.h * 2) return false;
    based = false;
    if (!Fit(base, b.w, b.h, kHalf2)) return false;
    ctx->UpdateSubresource(base.tex.Get(), 0, nullptr, b.fit.data(), b.w * 2 * (UINT)sizeof(uint16_t), 0);
    based = true, baseOf = stamp, baseW = baseH = 0;
    return true;
}

GpuPic::Cube* GpuPic::Upload(const grade::Table& t) {
    const size_t n = (size_t)t.n;
    if (t.n < 2 || t.half.size() != n * n * n * 4) return nullptr;
    Cube& c = cubes[t.n <= grade::kTableDrag ? 0 : 1];
    if (c.tex && c.n == t.n && c.id == t.id) return &c;
    if (!c.tex || c.n != t.n) {
        c = {};
        D3D11_TEXTURE3D_DESC d{(UINT)n, (UINT)n, (UINT)n, 1, kHalf4, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
        if (FAILED(dev->CreateTexture3D(&d, nullptr, &c.tex)) || FAILED(dev->CreateShaderResourceView(c.tex.Get(), nullptr, &c.view))) {
            c = {};
            return nullptr;
        }
        c.n = t.n;
    }
    ctx->UpdateSubresource(c.tex.Get(), 0, nullptr, t.half.data(), (UINT)(n * kHalfPixel), (UINT)(n * n * kHalfPixel));
    c.id = t.id;
    return &c;
}

bool GpuPic::Draw(const Source& s, const grade::Grade* g, const grade::Table* t, const grade::View& v, ID3D11RenderTargetView* out) {
    if (!ready || !out || !s.pic || !s.w || !s.h || (s.kind == grade::Kind::Nv12 && !s.chroma) || !g != !t) return false;
    if (t ? t->top != grade::TopOf(s.kind) : s.kind == grade::Kind::Half) return false; // another kind of source's table, or a bright picture with nothing to bring it into range
    if (FAILED(dev->GetDeviceRemovedReason())) return Drop(), false; // the card is gone: it would take every call and draw nothing
    Clock* clock = Begin();
    const bool ok = Passes(s, g, t, v, out);
    if (clock) ctx->End(clock->to.Get()), ctx->End(clock->sure.Get());
    return ok;
}

bool GpuPic::Passes(const Source& s, const grade::Grade* g, const grade::Table* t, const grade::View& v, ID3D11RenderTargetView* out) {
    Com<ID3D11Resource> res;
    Com<ID3D11Texture2D> tex;
    out->GetResource(&res);
    D3D11_RENDER_TARGET_VIEW_DESC rd{};
    out->GetDesc(&rd);
    if (FAILED(res.As(&tex))) return false;
    D3D11_TEXTURE2D_DESC td{};
    tex->GetDesc(&td);
    const UINT mip = rd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D ? rd.Texture2D.MipSlice : 0;
    const UINT w = (std::max)(1u, td.Width >> mip), h = (std::max)(1u, td.Height >> mip);

    Cube* cube = nullptr;
    if (t) {
        cube = Upload(*t);
        if (!cube) return false;
        const bool held = based && s.stamp && baseOf == s.stamp && (!baseW || (baseW == (s.wholeW ? s.wholeW : s.w) && baseH == (s.wholeH ? s.wholeH : s.h)));
        if (grade::NeedsBase(*g) && !held && !MakeBase(s)) return false;
    }
    Source from;
    if (!Shrink(s, grade::Levels(s, v), from)) return false;
    grade::View to = v;
    if (v.to.r <= v.to.l || v.to.b <= v.to.t) to.to = {0, 0, (float)w, (float)h};
    fx::Params p;
    grade::Fill(p, g, t, s, from, to);
    p.dither = EightBit(rd.Format != DXGI_FORMAT_UNKNOWN ? rd.Format : td.Format) ? 1 / 255.0f : 0.0f;
    const auto held = [](float e, UINT most) { return (LONG)(std::clamp)(std::round(e), 0.0f, (float)most); };
    const D3D11_RECT part{held(to.to.l, w), held(to.to.t, h), held(to.to.r, w), held(to.to.b, h)};
    if (part.left >= part.right || part.top >= part.bottom) return true;
    from.crisp = s.crisp && !p.tapped;
    if (p.sharp > 0 && cube) return Sharpened(from, p, *cube, out, w, h, part);
    Run({grading.Get(), out, w, h, part, {from.pic, from.chroma, cube ? cube->view.Get() : nullptr, p.local ? base.view.Get() : nullptr}, from.crisp}, p);
    return true;
}

bool GpuPic::Sharpened(const Source& from, const fx::Params& p, const Cube& cube, ID3D11RenderTargetView* out, UINT w, UINT h, const D3D11_RECT& part) {
    const int pad = (int)std::ceil(p.reach) + 1; // the neighbours past a band's edges are drawn too, so no seam shows
    const UINT bw = (UINT)(part.right - part.left + 2 * pad), tall = (UINT)(part.bottom - part.top + 2 * pad);
    const UINT bh = (std::min)(tall, (std::max)((UINT)(kBandBytes / ((size_t)bw * kHalfPixel)), kBandRows + 2 * (UINT)pad));
    if ((band.w < bw || band.h < bh) && !Fit(band, bw, bh, kHalf4)) return false; // never the old width with the new height: a wide band and then a tall one would be many times kBandBytes
    const LONG step = (LONG)(int)bh - 2 * pad;
    for (LONG y = part.top; y < part.bottom; y += step) {
        const LONG end = (std::min)(part.bottom, y + step);
        const UINT rows = (UINT)(end - y + 2 * pad);
        const fx::float2 corner((float)(part.left - pad), (float)(y - pad)); // the band's, on the target
        fx::Params q = p;
        q.from = p.from + p.dx * corner.x + p.dy * corner.y;
        q.frameFrom = p.frameFrom + corner;
        q.straight = 1, q.dither = 0;
        Run({grading.Get(), band.target.Get(), bw, rows, All(bw, rows), {from.pic, from.chroma, cube.view.Get(), p.local ? base.view.Get() : nullptr}, from.crisp}, q);
        q = p;
        q.from = fx::float2(-corner.x, -corner.y);
        q.texel = fx::float2(1 / (float)band.w, 1 / (float)band.h);
        Run({sharpening.Get(), out, w, h, {part.left, y, part.right, end}, {band.view.Get(), nullptr, nullptr, nullptr}, false}, q);
    }
    return true;
}

GpuPic::Clock* GpuPic::Begin() {
    Clock& c = clocks[clockNext];
    if (!timing || c.out) return nullptr;
    if (!c.to) {
        const D3D11_QUERY_DESC sure{D3D11_QUERY_TIMESTAMP_DISJOINT, 0}, stamp{D3D11_QUERY_TIMESTAMP, 0};
        if (FAILED(dev->CreateQuery(&sure, &c.sure)) || FAILED(dev->CreateQuery(&stamp, &c.from)) || FAILED(dev->CreateQuery(&stamp, &c.to))) {
            c = {};
            timing = false; // this card won't say
            return nullptr;
        }
    }
    ctx->Begin(c.sure.Get());
    ctx->End(c.from.Get());
    c.out = true, c.tag = tag;
    clockNext = (clockNext + 1) % kClocks;
    return &c;
}

bool GpuPic::Took(float& ms, float& with) {
    while (ready && clocks[clockRead].out) {
        Clock& c = clocks[clockRead];
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT sure{};
        UINT64 from = 0, to = 0;
        const UINT look = D3D11_ASYNC_GETDATA_DONOTFLUSH;
        if (ctx->GetData(c.sure.Get(), &sure, sizeof sure, look) == S_FALSE || ctx->GetData(c.from.Get(), &from, sizeof from, look) == S_FALSE ||
            ctx->GetData(c.to.Get(), &to, sizeof to, look) == S_FALSE)
            return false;
        c.out = false;
        clockRead = (clockRead + 1) % kClocks;
        if (sure.Disjoint || !sure.Frequency || to < from) continue; // the card changed speed meanwhile, or is gone
        ms = (float)((double)(to - from) * 1000 / (double)sure.Frequency), with = c.tag;
        return true;
    }
    return false;
}
