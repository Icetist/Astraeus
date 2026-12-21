// Clips on the graphics card, from the decoder's texture to the encoder's. A picture that stays put is cropped, scaled and
// given its bars by the video engine in one step; one that turns, moves or has its colours changed is drawn by GpuPic, at
// parts of a pixel, and the video engine only turns the result into nv12. A handful of nv12 surfaces go round: the encoder
// reads some while the next is drawn, and a surface is used again only once the encoder has let go of it.
#include "gpu_render.h"

#include <codecapi.h>
#include <mferror.h>
#include <mftransform.h>
#include <objbase.h>
#include <oleauto.h>
#include <strmif.h>
#include <wrl/implements.h>

#include <algorithm>
#include <cmath>
#include <iterator>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")

using Microsoft::WRL::ComPtr;

namespace sys::render {
namespace {

constexpr size_t kSlots = 6, kSlotsMost = 12; // nv12 surfaces: to start with, and for an encoder that holds on to more
constexpr size_t kProofOver = 2; // pictures made past the number of surfaces, so some have been used twice
constexpr ULONGLONG kGrowMs = 500; // the encoder has kept them all this long: one more
constexpr ULONGLONG kProofMs = 3000, kLostMs = 15000; // and this long: it isn't giving them back. more patience once a clip is half made, as a game can fill the card
constexpr DWORD kLookMs = 50; // between looks at whether it was stopped
constexpr INT kGpuPriority = -7; // the lowest: the studio's own picture and a game go first
constexpr double kBufferSecs = 2, kKeySecs = 2; // as the processor's way has them, in sys_clips.cpp
constexpr ULONG kBestLook = 80, kLightLook = 33; // the encoder's quality against its speed, 0..100
constexpr DWORD kMostTransforms = 4;
constexpr float kLeastPx = 2; // less of the picture than this in the frame can't be placed by the video engine

std::atomic<bool> gaveUp{false};

struct Alone { // no thread of windows' touches the device meanwhile: what one pass sets has to stay set until it has drawn
    ID3D10Multithread* mt;
    explicit Alone(ID3D10Multithread* m) : mt(m) { mt->Enter(); }
    ~Alone() { mt->Leave(); }
    Alone(const Alone&) = delete;
    Alone& operator=(const Alone&) = delete;
};

struct Rung { // one way of asking for an encoder
    UINT32 profile;
    bool extras, labels;
};
constexpr Rung kRungs[] = {{eAVEncH264VProfile_High, true, true}, {eAVEncH264VProfile_High, false, true}, {eAVEncH264VProfile_Main, false, false}};

void Label(IMFMediaType* t, IMFMediaType* source) { // which colours the numbers mean: the clip's own, or hd video's
    const struct {
        const GUID* key;
        UINT32 hd;
    } marks[] = {{&MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709}, {&MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709}, {&MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709}, {&MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235}};
    for (const auto& m : marks) {
        const UINT32 own = source ? MFGetAttributeUINT32(source, *m.key, 0) : 0; // 0 is "unknown" for all four
        t->SetUINT32(*m.key, own ? own : m.hd);
    }
}

struct Ask { // one of the encoder's controls
    const GUID* key;
    ULONG v;
};
std::vector<Ask> AsksOf(const sys::clips::Encode& how) {
    return {{&CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_PeakConstrainedVBR},
            {&CODECAPI_AVEncCommonMeanBitRate, how.bits},
            {&CODECAPI_AVEncCommonMaxBitRate, (ULONG)(how.bits * how.peak)},
            {&CODECAPI_AVEncCommonBufferSize, (ULONG)(how.bits * kBufferSecs / 8)}, // in bytes
            {&CODECAPI_AVEncMPVGOPSize, (ULONG)(std::max)(1.0, (double)how.fn / how.fd * kKeySecs)},
            {&CODECAPI_AVEncCommonQualityVsSpeed, how.gentle ? kLightLook : kBestLook}};
}

bool Tuned(IMFSinkWriter* w, DWORD stream, const std::vector<Ask>& asks) { // the controls once more, for an encoder that didn't take them with its type. false: no encoder on a card here, only the processor's
    ComPtr<IMFSinkWriterEx> ex;
    if (FAILED(w->QueryInterface(IID_PPV_ARGS(&ex)))) return false;
    for (DWORD i = 0; i < kMostTransforms; ++i) { // a converter can sit in front of it
        GUID cat{};
        ComPtr<IMFTransform> mft;
        ComPtr<IMFAttributes> about;
        ComPtr<ICodecAPI> api;
        if (FAILED(ex->GetTransformForStream(stream, i, &cat, &mft))) return false;
        if (cat != MFT_CATEGORY_VIDEO_ENCODER) continue;
        if (FAILED(mft->GetAttributes(&about)) || !about || !MFGetAttributeUINT32(about.Get(), MF_TRANSFORM_ASYNC, 0)) return false; // every card's is asynchronous, the processor's isn't
        if (FAILED(mft.As(&api))) return true;
        for (const Ask& a : asks) {
            VARIANT v;
            VariantInit(&v);
            v.vt = VT_UI4, v.ulVal = a.v;
            api->SetValue(a.key, &v); // what it refuses, it refuses
        }
        VARIANT on;
        VariantInit(&on);
        on.vt = VT_BOOL, on.boolVal = VARIANT_TRUE;
        api->SetValue(&CODECAPI_AVEncH264CABACEnable, &on);
        return true;
    }
    return false;
}

}

struct Card::Returns { // which surfaces the encoder still holds. shared, as the last may come back after the card is let go
    std::atomic<bool> out[kSlotsMost]{};
    const HANDLE ready = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    Returns() = default;
    Returns(const Returns&) = delete;
    Returns& operator=(const Returns&) = delete;
    ~Returns() {
        if (ready) CloseHandle(ready);
    }
};

class Card::SlotBack : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IMFAsyncCallback> { // called when the encoder lets go of a surface's sample
public:
    SlotBack(std::shared_ptr<Returns> to, size_t which) : returns(std::move(to)), slot(which) {}
    STDMETHODIMP GetParameters(DWORD*, DWORD*) override { return E_NOTIMPL; }
    STDMETHODIMP Invoke(IMFAsyncResult*) override {
        returns->out[slot] = false;
        SetEvent(returns->ready);
        return S_OK;
    }

private:
    const std::shared_ptr<Returns> returns;
    const size_t slot;
};

bool Card::Usable() { return !gaveUp; }
void Card::GiveUp() { gaveUp = true; }

bool Card::Open() {
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    UINT token = 0;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, (UINT)std::size(levels), D3D11_SDK_VERSION,
                                 &dev, nullptr, &ctx)) ||
        FAILED(dev.As(&mt)) || FAILED(dev.As(&vdev)) || FAILED(ctx.As(&vctx)) || FAILED(MFCreateDXGIDeviceManager(&token, &manager))) {
        GiveUp(); // it won't have one the next time either
        return false;
    }
    mt->SetMultithreadProtected(TRUE); // the decoder and the encoder reach it from their own threads: so before they're handed it
    if (FAILED(manager->ResetDevice(dev.Get(), token))) return GiveUp(), false;
    ComPtr<IDXGIDevice> dxgi;
    if (SUCCEEDED(dev.As(&dxgi))) dxgi->SetGPUThreadPriority(kGpuPriority);
    returns = std::make_shared<Returns>();
    return returns->ready != nullptr;
}

bool Card::TextureOf(IMFSample* from, Com<ID3D11Texture2D>& tex, UINT& slice) const {
    ComPtr<IMFMediaBuffer> b;
    ComPtr<IMFDXGIBuffer> on;
    if (!from || FAILED(from->GetBufferByIndex(0, &b)) || FAILED(b.As(&on)) || FAILED(on->GetResource(IID_PPV_ARGS(&tex))) || FAILED(on->GetSubresourceIndex(&slice))) return false; // decoded in memory
    D3D11_TEXTURE2D_DESC d{};
    tex->GetDesc(&d);
    return d.Format == DXGI_FORMAT_NV12 && d.MipLevels == 1 && d.Width >= (UINT)job.w && d.Height >= (UINT)job.h && (!inW || (d.Width == inW && d.Height == inH));
}

bool Card::Rects(const float m[6], RECT& from, RECT& to) const { // square on only: the part of the frame the picture covers, and the part of the picture that is
    if (m[0] <= 0 || m[4] <= 0) return false;
    const auto held = [](float v, int most) { return (std::clamp)(v, 0.0f, (float)most); };
    const auto even = [](float v) { return std::lround(v / 2) * 2; }; // the colour is half the size: an edge between two of its pixels would smear
    to = {even(held(-m[2] / m[0], job.ow)), even(held(-m[5] / m[4], job.oh)), even(held((job.w - m[2]) / m[0], job.ow)), even(held((job.h - m[5]) / m[4], job.oh))};
    if (to.right - to.left < kLeastPx || to.bottom - to.top < kLeastPx) return false;
    from = {std::lround(held(m[0] * to.left + m[2], job.w)), std::lround(held(m[4] * to.top + m[5], job.h)), std::lround(held(m[0] * to.right + m[2], job.w)), std::lround(held(m[4] * to.bottom + m[5], job.h))};
    return from.right - from.left >= kLeastPx && from.bottom - from.top >= kLeastPx;
}

bool Card::MakeProcessor(UINT fromW, UINT fromH, bool rgb, const sys::clips::Encode& how) {
    const UINT ow = (UINT)job.ow, oh = (UINT)job.oh;
    const D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE, {how.fn, how.fd}, fromW, fromH, {how.fn, how.fd}, ow, oh, how.gentle ? D3D11_VIDEO_USAGE_OPTIMAL_SPEED : D3D11_VIDEO_USAGE_OPTIMAL_QUALITY};
    UINT in = 0, out = 0;
    if (FAILED(vdev->CreateVideoProcessorEnumerator(&cd, &vpEnum)) || FAILED(vpEnum->CheckVideoProcessorFormat(rgb ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_NV12, &in)) ||
        FAILED(vpEnum->CheckVideoProcessorFormat(DXGI_FORMAT_NV12, &out)) || !(in & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT) || !(out & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT) ||
        FAILED(vdev->CreateVideoProcessor(vpEnum.Get(), 0, &vp)))
        return false;
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE video{};
    video.YCbCr_Matrix = 1, video.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235; // bt.709. said on both sides, so a clip's own numbers go through unchanged
    const D3D11_VIDEO_PROCESSOR_COLOR_SPACE full{}; // rgb, 0..255
    vctx->VideoProcessorSetStreamColorSpace(vp.Get(), 0, rgb ? &full : &video);
    vctx->VideoProcessorSetOutputColorSpace(vp.Get(), &video);
    D3D11_VIDEO_COLOR black{};
    black.YCbCr = {16 / 255.0f, 128 / 255.0f, 128 / 255.0f, 1};
    vctx->VideoProcessorSetOutputBackgroundColor(vp.Get(), TRUE, &black);
    vctx->VideoProcessorSetStreamFrameFormat(vp.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    vctx->VideoProcessorSetStreamAutoProcessingMode(vp.Get(), 0, FALSE); // no driver's idea of nicer colours
    return true;
}

bool Card::MakeCanvas() {
    const UINT w = (UINT)job.w, h = (UINT)job.h, ow = (UINT)job.ow, oh = (UINT)job.oh;
    const D3D11_TEXTURE2D_DESC pd{w, h, 1, 1, DXGI_FORMAT_NV12, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
    const D3D11_TEXTURE2D_DESC cd{ow, oh, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
    const CD3D11_SHADER_RESOURCE_VIEW_DESC y(D3D11_SRV_DIMENSION_TEXTURE2D, DXGI_FORMAT_R8_UNORM), uv(D3D11_SRV_DIMENSION_TEXTURE2D, DXGI_FORMAT_R8G8_UNORM); // the format picks the plane
    const D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC vd{0, D3D11_VPIV_DIMENSION_TEXTURE2D, {0, 0}};
    return pass.Make(dev.Get()) && SUCCEEDED(dev->CreateTexture2D(&pd, nullptr, &pic)) && SUCCEEDED(dev->CreateShaderResourceView(pic.Get(), &y, &luma)) &&
           SUCCEEDED(dev->CreateShaderResourceView(pic.Get(), &uv, &chroma)) && SUCCEEDED(dev->CreateTexture2D(&cd, nullptr, &canvas)) &&
           SUCCEEDED(dev->CreateRenderTargetView(canvas.Get(), nullptr, &canvasTo)) && SUCCEEDED(vdev->CreateVideoProcessorInputView(canvas.Get(), vpEnum.Get(), &vd, &canvasFrom));
}

bool Card::MakeSlot() {
    Slot s;
    D3D11_TEXTURE2D_DESC d{(UINT)job.ow, (UINT)job.oh, 1, 1, DXGI_FORMAT_NV12, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER, 0, 0};
    if (FAILED(dev->CreateTexture2D(&d, nullptr, &s.tex))) {
        d.BindFlags = D3D11_BIND_RENDER_TARGET; // not every driver lets the encoder flag through
        if (FAILED(dev->CreateTexture2D(&d, nullptr, &s.tex))) return false;
    }
    const D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC vd{D3D11_VPOV_DIMENSION_TEXTURE2D, {0}};
    if (FAILED(vdev->CreateVideoProcessorOutputView(s.tex.Get(), vpEnum.Get(), &vd, &s.view))) return false;
    s.back = Microsoft::WRL::Make<SlotBack>(returns, slots.size());
    if (!s.back) return false;
    slots.push_back(std::move(s));
    return true;
}

bool Card::Fit(IMFSample* first, const Job& j, const sys::clips::Encode& how) {
    job = j;
    inW = inH = 0;
    Com<ID3D11Texture2D> tex;
    UINT slice = 0;
    if (!TextureOf(first, tex, slice)) return false;
    D3D11_TEXTURE2D_DESC d{};
    tex->GetDesc(&d);
    inW = d.Width, inH = d.Height;
    graded = job.look && !grade::Plain(*job.look);
    if (graded) look = *job.look, table = grade::Bake(look, grade::kTableFine, grade::TopOf(grade::Kind::Nv12));
    RECT from{}, to{};
    job.drawn = job.drawn || graded || !Rects(job.place, from, to);
    if (!(job.drawn ? MakeProcessor((UINT)job.ow, (UINT)job.oh, true, how) && MakeCanvas() : MakeProcessor(inW, inH, false, how))) return false;
    if (job.drawn) from = to = {0, 0, job.ow, job.oh};
    vctx->VideoProcessorSetStreamSourceRect(vp.Get(), 0, TRUE, &from);
    vctx->VideoProcessorSetStreamDestRect(vp.Get(), 0, TRUE, &to);
    slots.clear();
    slots.reserve(kSlotsMost);
    while (slots.size() < kSlots)
        if (!MakeSlot()) return false;
    return true;
}

int Card::FreeSlot(const std::atomic<bool>* cancel) {
    const ULONGLONG since = GetTickCount64();
    for (bool sent = false;;) {
        for (size_t i = 0; i < slots.size(); ++i) { // the one let go of longest ago first
            const size_t at = (nextSlot + i) % slots.size();
            if (returns->out[at]) continue;
            nextSlot = (at + 1) % slots.size();
            return (int)at;
        }
        if ((cancel && *cancel) || FAILED(dev->GetDeviceRemovedReason())) return -1; // a card that's gone gives none back
        if (!sent) ctx->Flush(), sent = true; // what's drawn goes off now, not when the next thing is
        const ULONGLONG waited = GetTickCount64() - since;
        if (waited >= kGrowMs && slots.size() < kSlotsMost && MakeSlot()) {
            nextSlot = 0;
            return (int)slots.size() - 1;
        }
        if (waited >= patience) return -1;
        WaitForSingleObject(returns->ready, kLookMs);
    }
}

bool Card::Paint(ID3D11Texture2D* tex, UINT slice, const float m[6], LONGLONG stamp) {
    if (copied != stamp) { // the same picture again, in a slowed part: it's here already
        const D3D11_BOX box{0, 0, 0, (UINT)job.w, (UINT)job.h, 1};
        ctx->CopySubresourceRegion(pic.Get(), 0, 0, 0, 0, tex, slice, &box); // a decoder's texture can't be read by a shader
        copied = stamp, ++copies;
    }
    GpuPic::Source s;
    s.w = (uint32_t)job.w, s.h = (uint32_t)job.h, s.kind = grade::Kind::Nv12;
    s.pic = luma.Get(), s.chroma = chroma.Get(), s.stamp = copies;
    grade::View v;
    std::copy(m, m + 6, v.m);
    v.bars = true, v.seed = drawn++;
    return pass.Draw(s, graded ? &look : nullptr, graded ? &table : nullptr, v, canvasTo.Get());
}

bool Card::Draw(IMFSample* from, const float m[6], LONGLONG at, LONGLONG dur, const std::atomic<bool>* cancel, IMFSample** out) {
    const int slot = FreeSlot(cancel);
    Com<ID3D11Texture2D> tex;
    UINT slice = 0;
    LONGLONG stamp = 0;
    if (slot < 0 || !TextureOf(from, tex, slice) || FAILED(from->GetSampleTime(&stamp))) return false;
    Slot& s = slots[(size_t)slot];
    {
        const Alone alone(mt.Get());
        Com<ID3D11VideoProcessorInputView> view = canvasFrom;
        if (job.drawn) {
            if (!Paint(tex.Get(), slice, m, stamp)) return false;
        } else {
            const D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC vd{0, D3D11_VPIV_DIMENSION_TEXTURE2D, {0, slice}};
            if (FAILED(vdev->CreateVideoProcessorInputView(tex.Get(), vpEnum.Get(), &vd, &view))) return false;
        }
        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE, stream.pInputSurface = view.Get();
        if (FAILED(vctx->VideoProcessorBlt(vp.Get(), s.view.Get(), 0, 1, &stream))) return false;
    }
    if (FAILED(dev->GetDeviceRemovedReason())) return false; // gone, it takes every call and draws nothing
    ComPtr<IMFMediaBuffer> buf; // anew for every picture: given the same one twice, intel's encoder now and then never lets go of any
    ComPtr<IMF2DBuffer> flat;
    DWORD len = 0;
    if (FAILED(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), s.tex.Get(), 0, FALSE, &buf)) || FAILED(buf.As(&flat)) || FAILED(flat->GetContiguousLength(&len)) || FAILED(buf->SetCurrentLength(len))) return false;
    ComPtr<IMFTrackedSample> tracked;
    ComPtr<IMFSample> made;
    if (FAILED(MFCreateTrackedSample(&tracked)) || FAILED(tracked.As(&made)) || FAILED(made->AddBuffer(buf.Get())) || FAILED(made->SetSampleTime(at)) || FAILED(made->SetSampleDuration(dur)) ||
        FAILED(tracked->SetAllocator(s.back.Get(), nullptr)))
        return false;
    returns->out[(size_t)slot] = true; // until the last hand lets go of it, ours included
    *out = made.Detach();
    return true;
}

bool Card::Writer(const wchar_t* file, const sys::clips::Encode& how, IMFMediaType* source, IMFSinkWriter** writer, DWORD& stream) const {
    for (const Rung& rung : kRungs) { // a new writer each time: a stream can't be taken out of one
        ComPtr<IMFAttributes> wa, extras;
        ComPtr<IMFByteStream> bytes; // no file: one that windows removes by itself, as it makes no mp4 in memory. its own for each try, as a writer let go of may close what it wrote to
        ComPtr<IMFSinkWriter> w;
        if (!file && FAILED(MFCreateTempFile(MF_ACCESSMODE_READWRITE, MF_OPENMODE_DELETE_IF_EXIST, MF_FILEFLAGS_NONE, &bytes))) return false;
        MFCreateAttributes(&wa, 4);
        wa->SetUnknown(MF_SINK_WRITER_D3D_MANAGER, manager.Get()); // the encoder reads our textures
        wa->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
        wa->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE); // the surfaces are the throttle: there are only so many. the writer never holds one stream back for the other
        wa->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4); // an mp4 whatever it's called: written as .part, then renamed
        if (FAILED(MFCreateSinkWriterFromURL(file, bytes.Get(), wa.Get(), &w))) return false;
        ComPtr<IMFMediaType> h264, fed;
        MFCreateMediaType(&h264);
        MFCreateMediaType(&fed);
        for (IMFMediaType* t : {h264.Get(), fed.Get()}) { // the same either side: nothing in between converts it
            t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            t->SetGUID(MF_MT_SUBTYPE, t == fed.Get() ? MFVideoFormat_NV12 : MFVideoFormat_H264);
            t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            MFSetAttributeSize(t, MF_MT_FRAME_SIZE, how.w, how.h);
            MFSetAttributeRatio(t, MF_MT_FRAME_RATE, how.fn, how.fd);
            MFSetAttributeRatio(t, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
            if (rung.labels) Label(t, source);
        }
        h264->SetUINT32(MF_MT_AVG_BITRATE, how.bits);
        h264->SetUINT32(MF_MT_MPEG2_PROFILE, rung.profile);
        const std::vector<Ask> asks = AsksOf(how);
        if (rung.extras && SUCCEEDED(MFCreateAttributes(&extras, (UINT32)asks.size()))) // given with the type, as some encoders take them no later
            for (const Ask& a : asks) extras->SetUINT32(*a.key, a.v);
        if (FAILED(w->AddStream(h264.Get(), &stream)) || FAILED(w->SetInputMediaType(stream, fed.Get(), extras.Get())) || !Tuned(w.Get(), stream, asks)) continue;
        *writer = w.Detach();
        return true;
    }
    return false;
}

bool Card::OpenWriter(const std::wstring& out, const sys::clips::Encode& how, IMFMediaType* source, IMFSinkWriter** writer, DWORD& stream) const {
    return Writer(out.c_str(), how, source, writer, stream);
}

bool Card::Proves(IMFSample* first, const sys::clips::Encode& how, IMFMediaType* source, const std::atomic<bool>* cancel) { // an encoder refuses a second clip at once, or only with its first picture: so one is made
    ComPtr<IMFSinkWriter> w;
    DWORD stream = 0;
    if (!Writer(nullptr, how, source, &w, stream) || FAILED(w->BeginWriting())) return false;
    patience = kProofMs;
    const LONGLONG dur = 10000000LL * how.fd / how.fn;
    for (size_t k = 0; k < slots.size() + kProofOver; ++k) { // counted anew each time: surfaces added meanwhile don't pass for ones that came back
        ComPtr<IMFSample> made;
        if (!Draw(first, job.place, (LONGLONG)k * dur, dur, cancel, &made) || FAILED(w->WriteSample(stream, made.Get()))) return false;
    }
    patience = kLostMs;
    return SUCCEEDED(w->Finalize()) && SUCCEEDED(dev->GetDeviceRemovedReason());
}

}
