// Sound and video from one format to another through windows' own codecs, the graphics card encoding where it can: mp4,
// wmv, mp3, m4a, wav, flac and wma, a video's sound on its own, and a video as a short looping gif.
#include "filejob_impl.h"

#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <mutex>

#pragma comment(lib, "mf.lib") // the encoders' offered formats
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")

using Microsoft::WRL::ComPtr;

namespace sys::filejob {

namespace {

constexpr UINT32 kAudioBits = 192000; // a second of lossy sound: indistinguishable for most, a third of a cd's size
constexpr double kBitsPerPixel = 0.12; // h.264 per pixel per frame: clean for camera and screen footage alike
constexpr UINT32 kVideoBitsMin = 1000000, kVideoBitsMax = 40000000;
constexpr UINT32 kRateHigh = 48000, kRateCd = 44100, kPcmBits = 16;
constexpr UINT32 kFpsDefault = 30;
constexpr UINT kGifSide = 480, kGifFps = 12; // a gif is for a glance: small and smooth enough
constexpr LONGLONG kGifMaxSec = 60; // longer would be tens of megabytes of gif
constexpr LONGLONG kTicks = 10000000; // media foundation's time, 100 ns a tick
constexpr DWORD kNone = 0xFFFFFFFF;
const UCHAR kLoopApp[] = {'N', 'E', 'T', 'S', 'C', 'A', 'P', 'E', '2', '.', '0'}; // the block every browser reads as "loop"
const UCHAR kLoopData[] = {3, 1, 0, 0, 0}; // forever

void Start() {
    static std::once_flag once;
    std::call_once(once, [] { MFStartup(MF_VERSION, MFSTARTUP_LITE); });
}

struct Codec {
    GUID sub, container;
    bool video;
};

Codec CodecOf(int f) {
    switch (f) {
    case FileJob::kMp4: return {MFVideoFormat_H264, MFTranscodeContainerType_MPEG4, true};
    case FileJob::kWmv: return {MFVideoFormat_WMV3, MFTranscodeContainerType_ASF, true};
    case FileJob::kMp3: return {MFAudioFormat_MP3, MFTranscodeContainerType_MP3, false};
    case FileJob::kM4a: return {MFAudioFormat_AAC, MFTranscodeContainerType_MPEG4, false};
    case FileJob::kFlac: return {MFAudioFormat_FLAC, MFTranscodeContainerType_FLAC, false};
    case FileJob::kWma: return {MFAudioFormat_WMAudioV8, MFTranscodeContainerType_ASF, false};
    default: return {MFAudioFormat_PCM, MFTranscodeContainerType_WAVE, false};
    }
}

bool Encoder(bool video, const GUID& sub) {
    MFT_REGISTER_TYPE_INFO out = {video ? MFMediaType_Video : MFMediaType_Audio, sub};
    IMFActivate** list = nullptr;
    UINT32 n = 0;
    if (FAILED(MFTEnumEx(video ? MFT_CATEGORY_VIDEO_ENCODER : MFT_CATEGORY_AUDIO_ENCODER, MFT_ENUM_FLAG_ALL, nullptr, &out, &list, &n))) return false;
    for (UINT32 i = 0; i < n; ++i) list[i]->Release();
    CoTaskMemFree(list);
    return n > 0;
}

LONGLONG Duration(IMFSourceReader* rd) {
    PROPVARIANT v;
    PropVariantInit(&v);
    LONGLONG d = 0;
    if (SUCCEEDED(rd->GetPresentationAttribute((DWORD)MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &v)) && v.vt == VT_UI8) d = (LONGLONG)v.uhVal.QuadPart;
    PropVariantClear(&v);
    return d;
}

HRESULT Reader(const std::wstring& path, ComPtr<IMFSourceReader>& rd, DWORD& video, DWORD& audio) {
    Start();
    ComPtr<IMFAttributes> a;
    MFCreateAttributes(&a, 2);
    a->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE); // decoded, resized and converted on the way out
    a->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    HRESULT hr = MFCreateSourceReaderFromURL(Plain(path).c_str(), a.Get(), &rd);
    if (FAILED(hr)) return hr;
    video = audio = kNone;
    for (DWORD i = 0;; ++i) {
        ComPtr<IMFMediaType> t;
        if (FAILED(rd->GetNativeMediaType(i, 0, &t))) break;
        GUID major = {};
        t->GetMajorType(&major);
        if (major == MFMediaType_Video && video == kNone) video = i;
        else if (major == MFMediaType_Audio && audio == kNone) audio = i;
    }
    return rd->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
}

void Fit(UINT32 w, UINT32 h, UINT side, UINT32& ow, UINT32& oh) { // within side on the longer edge, even sizes for the encoders
    ow = w, oh = h;
    if (side && (std::max)(w, h) > side) {
        double k = (double)side / (std::max)(w, h);
        ow = (UINT32)(w * k + 0.5), oh = (UINT32)(h * k + 0.5);
    }
    ow = (std::max)(2u, ow & ~1u), oh = (std::max)(2u, oh & ~1u);
}

ComPtr<IMFMediaType> Pcm(UINT32 rate, UINT32 ch) {
    ComPtr<IMFMediaType> t;
    MFCreateMediaType(&t);
    t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    t->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    t->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, rate);
    t->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, ch);
    t->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    t->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, ch * 2);
    t->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, rate * ch * 2);
    t->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
    return t;
}

ComPtr<IMFMediaType> SoundOut(const GUID& sub, UINT32 rate, UINT32 ch) { // the encoder's own offer nearest to what's wanted
    ComPtr<IMFCollection> offers;
    ComPtr<IMFMediaType> best;
    if (SUCCEEDED(MFTranscodeGetAudioOutputAvailableTypes(sub, MFT_ENUM_FLAG_ALL, nullptr, &offers))) {
        DWORD n = 0;
        offers->GetElementCount(&n);
        long long bestScore = LLONG_MAX;
        for (DWORD i = 0; i < n; ++i) {
            ComPtr<IUnknown> u;
            ComPtr<IMFMediaType> t;
            if (FAILED(offers->GetElement(i, &u)) || FAILED(u.As(&t))) continue;
            UINT32 r = MFGetAttributeUINT32(t.Get(), MF_MT_AUDIO_SAMPLES_PER_SECOND, 0), c = MFGetAttributeUINT32(t.Get(), MF_MT_AUDIO_NUM_CHANNELS, 0);
            UINT32 bytes = MFGetAttributeUINT32(t.Get(), MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 0), bits = MFGetAttributeUINT32(t.Get(), MF_MT_AUDIO_BITS_PER_SAMPLE, kPcmBits);
            long long score = (r == rate ? 0 : 1000000000LL) + (c == ch ? 0 : 100000000LL) + (bits == kPcmBits ? 0 : 10000000LL) + // flac offers 8 and 24 bit too: the 16 it's fed
                              std::llabs((long long)bytes * 8 - kAudioBits);
            if (score < bestScore) bestScore = score, best = t;
        }
    }
    if (best) return best;
    ComPtr<IMFMediaType> t; // no list from this encoder: asked for plainly
    MFCreateMediaType(&t);
    t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    t->SetGUID(MF_MT_SUBTYPE, sub);
    t->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, rate);
    t->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, ch);
    t->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    if (sub != MFAudioFormat_FLAC) t->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, kAudioBits / 8);
    return t;
}

HRESULT Video(IMFSourceReader* rd, IMFSinkWriter* w, DWORD vi, const Codec& c, UINT side, DWORD& out) {
    ComPtr<IMFMediaType> native, nv12, enc;
    HRESULT hr = rd->GetNativeMediaType(vi, 0, &native);
    if (FAILED(hr)) return hr;
    UINT32 sw = 0, sh = 0, fn = 0, fd = 0, ow, oh;
    MFGetAttributeSize(native.Get(), MF_MT_FRAME_SIZE, &sw, &sh);
    MFGetAttributeRatio(native.Get(), MF_MT_FRAME_RATE, &fn, &fd);
    if (!fn || !fd) fn = kFpsDefault, fd = 1;
    if (!sw || !sh) return MF_E_INVALIDMEDIATYPE;
    Fit(sw, sh, side, ow, oh);
    rd->SetStreamSelection(vi, TRUE);
    for (int tries = 0; tries < 2; ++tries) { // the size asked for, or the size it is
        MFCreateMediaType(&nv12);
        nv12->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        nv12->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        nv12->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(nv12.Get(), MF_MT_FRAME_SIZE, ow, oh);
        MFSetAttributeRatio(nv12.Get(), MF_MT_FRAME_RATE, fn, fd);
        MFSetAttributeRatio(nv12.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        if (SUCCEEDED(hr = rd->SetCurrentMediaType(vi, nullptr, nv12.Get()))) break;
        Fit(sw, sh, 0, ow, oh);
    }
    if (FAILED(hr)) return hr;
    double fps = (double)fn / fd;
    MFCreateMediaType(&enc);
    enc->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    enc->SetGUID(MF_MT_SUBTYPE, c.sub);
    enc->SetUINT32(MF_MT_AVG_BITRATE, (UINT32)(std::clamp)((double)ow * oh * fps * kBitsPerPixel, (double)kVideoBitsMin, (double)kVideoBitsMax));
    enc->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(enc.Get(), MF_MT_FRAME_SIZE, ow, oh);
    MFSetAttributeRatio(enc.Get(), MF_MT_FRAME_RATE, fn, fd);
    MFSetAttributeRatio(enc.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    if (FAILED(hr = w->AddStream(enc.Get(), &out))) return hr;
    return w->SetInputMediaType(out, nv12.Get(), nullptr);
}

HRESULT Sound(IMFSourceReader* rd, IMFSinkWriter* w, DWORD ai, const GUID& sub, DWORD& out) {
    ComPtr<IMFMediaType> native;
    HRESULT hr = rd->GetNativeMediaType(ai, 0, &native);
    if (FAILED(hr)) return hr;
    UINT32 rate = MFGetAttributeUINT32(native.Get(), MF_MT_AUDIO_SAMPLES_PER_SECOND, kRateHigh), ch = MFGetAttributeUINT32(native.Get(), MF_MT_AUDIO_NUM_CHANNELS, 2);
    bool exact = sub == MFAudioFormat_PCM; // a wav keeps the rate it had; every encoder here takes 44.1 or 48 khz only
    UINT32 orate = exact ? rate : rate >= kRateHigh ? kRateHigh : kRateCd, och = ch >= 2 ? 2 : 1; // surround folds to stereo: every encoder takes that
    ComPtr<IMFMediaType> pcm = Pcm(orate, och);
    rd->SetStreamSelection(ai, TRUE);
    if (FAILED(hr = rd->SetCurrentMediaType(ai, nullptr, pcm.Get()))) return hr;
    ComPtr<IMFMediaType> enc = sub == MFAudioFormat_PCM ? pcm : SoundOut(sub, orate, och);
    if (FAILED(hr = w->AddStream(enc.Get(), &out))) return hr;
    return w->SetInputMediaType(out, pcm.Get(), nullptr);
}

}

bool MediaCanMake(int f) {
    Start();
    if (f == FileJob::kWav) return true;
    Codec c = CodecOf(f);
    if (!Encoder(c.video, c.sub)) return false;
    if (c.video) return Encoder(false, f == FileJob::kMp4 ? MFAudioFormat_AAC : MFAudioFormat_WMAudioV8); // its sound too
    return true;
}

HRESULT Transcode(FileJob::Run& r, const std::wstring& src, const std::wstring& dst, int format, UINT maxSide, uint64_t size) {
    ComPtr<IMFSourceReader> rd;
    DWORD vi, ai;
    HRESULT hr = Reader(src, rd, vi, ai);
    if (FAILED(hr)) return hr;
    Codec c = CodecOf(format);
    if (!c.video) vi = kNone; // the sound alone
    if (c.video && vi == kNone) return kNoPicture;
    if (!c.video && ai == kNone) return kNoSound;
    ComPtr<IMFAttributes> wa;
    MFCreateAttributes(&wa, 2);
    wa->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE); // the graphics card encodes
    wa->SetGUID(MF_TRANSCODE_CONTAINERTYPE, c.container);
    ComPtr<IMFSinkWriter> w;
    if (FAILED(hr = MFCreateSinkWriterFromURL(Plain(dst).c_str(), nullptr, wa.Get(), &w))) return hr;
    DWORD wv = kNone, ws = kNone;
    if (vi != kNone && FAILED(hr = Video(rd.Get(), w.Get(), vi, c, maxSide, wv))) return hr;
    if (ai != kNone) {
        GUID sub = !c.video ? c.sub : format == FileJob::kMp4 ? MFAudioFormat_AAC : MFAudioFormat_WMAudioV8;
        if (FAILED(hr = Sound(rd.Get(), w.Get(), ai, sub, ws))) {
            if (!c.video) return hr;
            rd->SetStreamSelection(ai, FALSE);
            ai = kNone; // a video whose sound won't go: the picture still does
        }
    }
    if (FAILED(hr = w->BeginWriting())) return hr;
    LONGLONG dur = Duration(rd.Get());
    uint64_t base = r.bytes;
    bool vDone = vi == kNone, aDone = ai == kNone;
    while (!(vDone && aDone)) {
        if (r.Stop()) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
        DWORD idx = 0, flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> s;
        if (FAILED(hr = rd->ReadSample((DWORD)MF_SOURCE_READER_ANY_STREAM, 0, &idx, &flags, &ts, &s))) return hr;
        if (flags & MF_SOURCE_READERF_ERROR) return E_FAIL;
        DWORD to = idx == vi ? wv : idx == ai ? ws : kNone;
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
            if (idx == vi) vDone = true;
            if (idx == ai) aDone = true;
            continue;
        }
        if (to == kNone) continue;
        if (flags & MF_SOURCE_READERF_STREAMTICK) w->SendStreamTick(to, ts); // a gap: the other stream doesn't wait for it
        if (s && FAILED(hr = w->WriteSample(to, s.Get()))) return hr;
        if (dur > 0) {
            r.bytes = base + (uint64_t)((double)size * (double)(std::clamp)(ts, 0LL, dur) / (double)dur);
            r.Tell();
        }
    }
    return w->Finalize();
}

HRESULT VideoGif(FileJob::Run& r, const std::wstring& src, const std::wstring& dst, UINT maxSide, uint64_t size) {
    ComPtr<IMFSourceReader> rd;
    DWORD vi, ai;
    HRESULT hr = Reader(src, rd, vi, ai);
    if (FAILED(hr)) return hr;
    if (vi == kNone) return kNoPicture;
    ComPtr<IMFMediaType> native, rgb, got;
    rd->GetNativeMediaType(vi, 0, &native);
    UINT32 sw = 0, sh = 0, ow, oh;
    MFGetAttributeSize(native.Get(), MF_MT_FRAME_SIZE, &sw, &sh);
    if (!sw || !sh) return MF_E_INVALIDMEDIATYPE;
    Fit(sw, sh, maxSide ? maxSide : kGifSide, ow, oh);
    rd->SetStreamSelection(vi, TRUE);
    MFCreateMediaType(&rgb);
    rgb->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    rgb->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    rgb->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(rgb.Get(), MF_MT_FRAME_SIZE, ow, oh);
    MFSetAttributeRatio(rgb.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    if (FAILED(hr = rd->SetCurrentMediaType(vi, nullptr, rgb.Get())) || FAILED(hr = rd->GetCurrentMediaType(vi, &got))) return hr;
    LONG stride = (LONG)MFGetAttributeUINT32(got.Get(), MF_MT_DEFAULT_STRIDE, ow * 4);

    ComPtr<IWICImagingFactory> f;
    ComPtr<IWICStream> file;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICMetadataQueryWriter> loop;
    if (FAILED(hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) || FAILED(hr = f->CreateStream(&file)) ||
        FAILED(hr = file->InitializeFromFilename(Plain(dst).c_str(), GENERIC_WRITE)) || FAILED(hr = f->CreateEncoder(GUID_ContainerFormatGif, nullptr, &enc)) ||
        FAILED(hr = enc->Initialize(file.Get(), WICBitmapEncoderNoCache)))
        return hr;
    if (SUCCEEDED(enc->GetMetadataQueryWriter(&loop))) {
        PROPVARIANT v;
        PropVariantInit(&v);
        v.vt = VT_UI1 | VT_VECTOR;
        v.caub.cElems = sizeof kLoopApp;
        v.caub.pElems = (UCHAR*)kLoopApp;
        loop->SetMetadataByName(L"/appext/Application", &v);
        v.caub.cElems = sizeof kLoopData;
        v.caub.pElems = (UCHAR*)kLoopData;
        loop->SetMetadataByName(L"/appext/Data", &v); // static bytes: never cleared
    }
    LONGLONG dur = (std::min)(Duration(rd.Get()), kGifMaxSec * kTicks), next = 0, step = kTicks / kGifFps;
    std::vector<BYTE> px((size_t)ow * oh * 4);
    uint64_t base = r.bytes;
    int frames = 0;
    for (;;) {
        if (r.Stop()) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
        DWORD idx = 0, flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> s;
        if (FAILED(hr = rd->ReadSample(vi, 0, &idx, &flags, &ts, &s))) return hr;
        if ((flags & MF_SOURCE_READERF_ENDOFSTREAM) || ts >= kGifMaxSec * kTicks) break;
        if (!s || ts < next) continue; // between the gif's frames: skipped
        next = ts + step;
        ComPtr<IMFMediaBuffer> buf;
        BYTE* data = nullptr;
        DWORD len = 0;
        if (FAILED(hr = s->ConvertToContiguousBuffer(&buf)) || FAILED(hr = buf->Lock(&data, nullptr, &len))) return hr;
        LONG pitch = stride < 0 ? -stride : stride;
        for (UINT32 y = 0; y < oh && (size_t)(y + 1) * pitch <= len; ++y) { // bottom-up when the stride says so
            const BYTE* row = data + (size_t)(stride < 0 ? oh - 1 - y : y) * pitch;
            memcpy(px.data() + (size_t)y * ow * 4, row, (size_t)ow * 4);
        }
        buf->Unlock();
        ComPtr<IWICBitmap> bmp;
        ComPtr<IWICPalette> pal;
        ComPtr<IWICFormatConverter> conv;
        ComPtr<IWICBitmapFrameEncode> frame;
        ComPtr<IWICMetadataQueryWriter> meta;
        WICPixelFormatGUID pf = GUID_WICPixelFormat8bppIndexed;
        if (FAILED(hr = f->CreateBitmapFromMemory(ow, oh, GUID_WICPixelFormat32bppBGR, ow * 4, (UINT)px.size(), px.data(), &bmp)) || FAILED(hr = f->CreatePalette(&pal)) ||
            FAILED(hr = pal->InitializeFromBitmap(bmp.Get(), 256, FALSE)) || FAILED(hr = f->CreateFormatConverter(&conv)) ||
            FAILED(hr = conv->Initialize(bmp.Get(), pf, WICBitmapDitherTypeErrorDiffusion, pal.Get(), 0, WICBitmapPaletteTypeCustom)) ||
            FAILED(hr = enc->CreateNewFrame(&frame, nullptr)) || FAILED(hr = frame->Initialize(nullptr)) || FAILED(hr = frame->SetSize(ow, oh)) ||
            FAILED(hr = frame->SetPixelFormat(&pf)) || FAILED(hr = frame->SetPalette(pal.Get())))
            return hr;
        if (SUCCEEDED(frame->GetMetadataQueryWriter(&meta))) {
            PROPVARIANT v;
            PropVariantInit(&v);
            v.vt = VT_UI2;
            v.uiVal = (USHORT)(100 / kGifFps); // hundredths of a second
            meta->SetMetadataByName(L"/grctlext/Delay", &v);
        }
        if (FAILED(hr = frame->WriteSource(conv.Get(), nullptr)) || FAILED(hr = frame->Commit())) return hr;
        ++frames;
        if (dur > 0) {
            r.bytes = base + (uint64_t)((double)size * (double)(std::min)(ts, dur) / (double)dur);
            r.Tell();
        }
    }
    if (!frames) return kNoPicture;
    return enc->Commit();
}

}
