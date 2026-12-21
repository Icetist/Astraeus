// A clip made again from an edit. The source is decoded to nv12 by windows; each frame of the finished clip asks the edit
// which moment of the source it shows (so a slowed part repeats frames, a sped one skips them, a removed one is never
// asked for), takes the frame's crop of that picture, scales it, and hands it to the hardware encoder. The finished sound,
// already mixed on the finished clip's own timeline, goes in alongside, a frame's worth at a time. An edit that leaves the
// pictures alone copies them instead, and only the sound is made. The pictures go through the graphics card from decoding to
// encoding (gpu_render.cpp); where a pc's can't, or it's busy, they go through memory and the processor, as below.
#include "sys_render.h"
#include "gpu_render.h"
#include "sys_clips.h"
#include "sys_frames.h"

#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <propvarutil.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cwchar>
#include <execution>
#include <functional>
#include <memory>
#include <mutex>
#include <numeric>
#include <thread>
#include <vector>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")

using Microsoft::WRL::ComPtr;

namespace sys::render {
namespace {

constexpr LONGLONG kSec = 10000000;
constexpr bool kUseCard = true; // false: always the processor, to compare the two
constexpr double kBaseBits = 14e6, kBasePixels = 1920.0 * 1080, kBaseFps = 60; // sharp for game footage at that size and rate
constexpr double kPixelPower = 0.75, kFpsPower = 0.6; // twice the pixels or pictures needs less than twice the bits
constexpr double kOverSource = 1.5; // encoded a second time, it takes this much more to look the same
constexpr double kMinBits = 4e6, kMaxBits = 100e6;
constexpr LONGLONG kKeyNear = kSec / 250; // a start this close after a keyframe is on it: under one picture at any rate, or two would land on time zero
constexpr UINT kAudioBytes = 24000; // aac at 192 kbit/s
constexpr size_t kAudioChunk = 1024; // frames per sound sample written
constexpr size_t kValveEvery = 64; // chunks between looks at how much sound is waiting
constexpr DWORD kMostQueued = 8u << 20, kValveMs = 250; // sound waiting to be encoded, bytes, before it's given a moment to drain
constexpr double kSeekGap = 2.5; // further ahead than this, the reader seeks instead of decoding its way there
constexpr ULONGLONG kNoRoom = 64ull << 20; // less than this left on the disk, bytes: that's why it stopped
constexpr int kBands = 8; // the picture scaled in this many strips at once
constexpr BYTE kBlackY = 16, kBlackUV = 128; // video black, as nv12 has it
constexpr int kFix = 16, kWeightBits = 8, kWeightOne = 1 << kWeightBits; // positions in 16.16 fixed point; blend weights 0..256
constexpr float kPlainEps = 1e-4f; // closer to "not scaled, not turned" than this: a plain crop

void StartMf() {
    static std::once_flag once;
    std::call_once(once, [] { MFStartup(MF_VERSION, MFSTARTUP_LITE); });
}

struct Plane {
    const BYTE* px;
    int stride, w, h;
};

void Row(const Plane& s, float fx, float fy, float dx, float dy, int comps, BYTE black, BYTE* out, int ow) { // one output row, stepped through the picture in fixed point
    constexpr int64_t kOne = 1ll << kFix, kRound = 1ll << (kFix - kWeightBits - 1);
    int64_t X = std::llround(fx * kOne), Y = std::llround(fy * kOne), DX = std::llround(dx * kOne), DY = std::llround(dy * kOne);
    const int64_t hiX = (int64_t)s.w * kOne, hiY = (int64_t)s.h * kOne, maxX = (int64_t)(s.w - 1) * kOne, maxY = (int64_t)(s.h - 1) * kOne;
    for (int x = 0; x < ow; ++x, X += DX, Y += DY) {
        BYTE* o = out + x * comps;
        if (X < -kOne || Y < -kOne || X > hiX || Y > hiY) { // outside the picture: black
            for (int c = 0; c < comps; ++c) o[c] = black;
            continue;
        }
        int64_t cx = (std::clamp)(X, (int64_t)0, maxX), cy = (std::clamp)(Y, (int64_t)0, maxY);
        int ix = (int)(cx >> kFix), iy = (int)(cy >> kFix), ix2 = (std::min)(ix + 1, s.w - 1), iy2 = (std::min)(iy + 1, s.h - 1);
        int wx = (int)(((cx & (kOne - 1)) + kRound) >> (kFix - kWeightBits)), wy = (int)(((cy & (kOne - 1)) + kRound) >> (kFix - kWeightBits)); // 0..256
        const BYTE *r0 = s.px + (size_t)iy * s.stride, *r1 = s.px + (size_t)iy2 * s.stride;
        for (int c = 0; c < comps; ++c) {
            int top = r0[ix * comps + c] * (kWeightOne - wx) + r0[ix2 * comps + c] * wx, bot = r1[ix * comps + c] * (kWeightOne - wx) + r1[ix2 * comps + c] * wx;
            o[c] = (BYTE)((top * (kWeightOne - wy) + bot * wy + kWeightOne * kWeightOne / 2) >> (2 * kWeightBits));
        }
    }
}

void Copy(const Plane& s, int ix, int iy, int comps, BYTE black, BYTE* out, int ow) { // a row of the picture as it is, from (ix, iy): a crop needs nothing worked out
    if (iy < 0 || iy >= s.h) return void(std::memset(out, black, (size_t)ow * comps));
    const BYTE* row = s.px + (size_t)iy * s.stride;
    int from = (std::clamp)(-ix, 0, ow), to = (std::clamp)(s.w - ix, from, ow); // the part of the row that lands on the picture
    std::memset(out, black, (size_t)from * comps);
    std::memcpy(out + (size_t)from * comps, row + (size_t)(ix + from) * comps, (size_t)(to - from) * comps);
    std::memset(out + (size_t)to * comps, black, (size_t)(ow - to) * comps);
}

void Affine(const Plane& s, const float m[6], int sub, BYTE* dst, int dstride, int ow, int oh, int comps, BYTE black, int strips) { // each output pixel from where m says, bilinear; sub 2: the half-size colour plane
    // the source of output pixel (x, y) is fx = m0 (x + .5) + m1 (y + .5) + m2 / sub - .5, and the same with m3 m4 m5 for fy:
    // one step along a row moves it by (m0, m3), so a row is walked, never worked out pixel by pixel
    auto at = [&](int y, float& fx, float& fy) {
        fx = m[0] * 0.5f + m[1] * (y + 0.5f) + m[2] / sub - 0.5f;
        fy = m[3] * 0.5f + m[4] * (y + 0.5f) + m[5] / sub - 0.5f;
    };
    bool plain = std::fabs(m[0] - 1) < kPlainEps && std::fabs(m[4] - 1) < kPlainEps && std::fabs(m[1]) < kPlainEps && std::fabs(m[3]) < kPlainEps; // a crop: rows copied
    std::vector<int> bands((size_t)strips); // as many at once as there are strips
    std::iota(bands.begin(), bands.end(), 0);
    std::for_each(std::execution::par, bands.begin(), bands.end(), [&](int b) {
        sys::clips::Behind behind; // a thread of the pool: below whatever the person is doing, and put back after
        for (int y = oh * b / strips, y1 = oh * (b + 1) / strips; y < y1; ++y) {
            BYTE* out = dst + (size_t)y * dstride;
            float fx = 0, fy = 0;
            at(y, fx, fy);
            if (plain) Copy(s, (int)std::lround(fx), (int)std::lround(fy), comps, black, out, ow); // a fraction of a pixel off: not worth a blur
            else Row(s, fx, fy, m[0], m[3], comps, black, out, ow);
        }
    });
}

bool Picture(IMFSample* sample, int w, int h, int stride, const float m[6], int ow, int oh, int strips, std::vector<BYTE>& out) {
    ComPtr<IMFMediaBuffer> b;
    if (FAILED(sample->ConvertToContiguousBuffer(&b))) return false;
    BYTE* data = nullptr;
    DWORD len = 0;
    ComPtr<IMF2DBuffer2> b2; // the frame's own row spacing: a decoder pads an odd width (914 becomes 928 or 960), and the type said before the first frame is out of date by then
    BYTE* start = nullptr;
    LONG pitch = 0;
    bool two = SUCCEEDED(b.As(&b2)) && SUCCEEDED(b2->Lock2DSize(MF2DBuffer_LockFlags_Read, &data, &pitch, &start, &len));
    if (two && pitch <= 0) b2->Unlock2D(), two = false; // upside down: never for nv12, but not read as if it weren't
    if (two) stride = (int)pitch;
    else if (FAILED(b->Lock(&data, nullptr, &len))) return false;
    auto unlock = [&] { two ? b2->Unlock2D() : b->Unlock(); };
    if ((size_t)len < (size_t)stride * h * 3 / 2) {
        unlock();
        return false;
    }
    int rows = (std::max)(h, (int)(len / (DWORD)stride * 2 / 3)); // a decoder may pad the height: the colour plane starts after the padding
    out.resize((size_t)ow * oh * 3 / 2);
    constexpr float kEps = 1e-4f;
    bool same = ow == w && oh == h && std::fabs(m[0] - 1) < kEps && std::fabs(m[4] - 1) < kEps && std::fabs(m[1]) < kEps && std::fabs(m[3]) < kEps && std::fabs(m[2]) < kEps && std::fabs(m[5]) < kEps;
    if (same) { // as recorded: rows copied as they are
        for (int y = 0; y < h; ++y) std::memcpy(&out[(size_t)y * ow], data + (size_t)y * stride, (size_t)w);
        for (int y = 0; y < h / 2; ++y) std::memcpy(&out[(size_t)ow * oh + (size_t)y * ow], data + (size_t)stride * rows + (size_t)y * stride, (size_t)w);
    } else { // moved, scaled, turned or framed: every pixel from where it now comes from
        Affine({data, stride, w, h}, m, 1, out.data(), ow, ow, oh, 1, kBlackY, strips);
        Affine({data + (size_t)stride * rows, stride, w / 2, h / 2}, m, 2, out.data() + (size_t)ow * oh, ow, ow / 2, oh / 2, 2, kBlackUV, strips);
    }
    unlock();
    return true;
}

bool WriteBytes(IMFSinkWriter* sw, DWORD stream, const void* bytes, size_t n, LONGLONG at, LONGLONG dur) {
    ComPtr<IMFMediaBuffer> buf;
    ComPtr<IMFSample> s;
    BYTE* dst = nullptr;
    if (FAILED(MFCreateMemoryBuffer((DWORD)n, &buf)) || FAILED(buf->Lock(&dst, nullptr, nullptr))) return false;
    std::memcpy(dst, bytes, n);
    buf->Unlock();
    buf->SetCurrentLength((DWORD)n);
    return SUCCEEDED(MFCreateSample(&s)) && SUCCEEDED(s->AddBuffer(buf.Get())) && SUCCEEDED(s->SetSampleTime(at)) && SUCCEEDED(s->SetSampleDuration(dur)) &&
           SUCCEEDED(sw->WriteSample(stream, s.Get()));
}

class Sound { // what's laid under the pictures, written alongside them
public:
    virtual ~Sound() = default;
    virtual void Open(IMFSinkWriter* w) = 0; // its stream, when there's sound and an encoder for it. again for another writer: it starts over
    virtual bool To(double secs) = 0; // everything up to that second; false: it couldn't be read or written
    virtual void EndIfSpent() = 0; // nothing more to come: the pictures don't wait for it
};

class Track : public Sound { // the finished sound, written a little at a time
public:
    Track(const audiofx::Pcm& p, UINT bytesPerSec, bool freely = false) : pcm(p), bytes(bytesPerSec), loose(freely), frames(p.size() / audiofx::kCh) {} // freely: the writer holds nothing back, so this does

    void Open(IMFSinkWriter* w) override {
        sw = nullptr, at = 0, ended = false;
        if (!frames) return;
        ComPtr<IMFMediaType> aac, raw;
        MFCreateMediaType(&aac);
        aac->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        aac->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
        aac->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, audiofx::kRate);
        aac->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, audiofx::kCh);
        aac->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        aac->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, bytes);
        MFCreateMediaType(&raw);
        raw->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        raw->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        raw->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, audiofx::kRate);
        raw->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, audiofx::kCh);
        raw->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        raw->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, audiofx::kCh * 2);
        raw->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, audiofx::kRate * audiofx::kCh * 2);
        if (SUCCEEDED(w->AddStream(aac.Get(), &stream)) && SUCCEEDED(w->SetInputMediaType(stream, raw.Get(), nullptr))) sw = w, valve = loose;
    }

    bool To(double secs) override {
        if (!sw) return true;
        size_t end = (std::min)(frames, (size_t)(secs * audiofx::kRate));
        while (at < end) {
            size_t n = (std::min)(kAudioChunk, frames - at);
            chunk.resize(n * audiofx::kCh);
            for (size_t i = 0; i < chunk.size(); ++i) chunk[i] = (int16_t)std::lround((std::clamp)(pcm[at * audiofx::kCh + i], -1.0f, 1.0f) * 32767);
            LONGLONG from = (LONGLONG)at * kSec / audiofx::kRate, dur = (LONGLONG)n * kSec / audiofx::kRate;
            if (!WriteBytes(sw, stream, chunk.data(), chunk.size() * sizeof(int16_t), from, dur)) return false;
            at += n;
            if (valve && at / kAudioChunk % kValveEvery == 0) Drain();
        }
        return true;
    }

    void EndIfSpent() override {
        if (!sw || ended || at < frames) return;
        sw->NotifyEndOfSegment(stream);
        ended = true;
    }

private:
    void Drain() { // raw sound is ten times the size of what it becomes: it doesn't pile up faster than it's encoded
        for (DWORD waited = 0;; ++waited) {
            MF_SINK_WRITER_STATISTICS st{};
            st.cb = sizeof(st);
            if (FAILED(sw->GetStatistics(stream, &st)) || st.dwByteCountQueued < kMostQueued) return;
            if (waited >= kValveMs) return void(valve = false); // it waits for something else, the pictures most likely: never in their way
            Sleep(1);
        }
    }

    const audiofx::Pcm& pcm;
    const UINT bytes;
    const bool loose;
    const size_t frames;
    size_t at = 0;
    IMFSinkWriter* sw = nullptr; // the caller's
    DWORD stream = 0;
    bool valve = false, ended = false;
    std::vector<int16_t> chunk;
};

void Seek(IMFSourceReader* r, double s) { // lands on the keyframe before: read forward from there
    PROPVARIANT pos;
    InitPropVariantFromInt64((LONGLONG)((std::max)(s, 0.0) * kSec), &pos);
    r->SetCurrentPosition(GUID_NULL, pos);
    PropVariantClear(&pos);
}

class Own : public Sound { // the clip's own sound over the edit's stretch, read and written a little at a time: never all of it in memory
public:
    Own(const std::wstring& from, const clipedit::Edit& e, UINT bytesPerSec) : src(from), bytes(bytesPerSec), start((LONGLONG)(e.from * kSec)), stop((LONGLONG)(e.to * kSec)) {}

    void Open(IMFSinkWriter* w) override { // a clip without sound: none is made
        constexpr DWORD kSound = (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM; // the first track: the game and the voice together
        sw = nullptr, upTo = 0, over = ended = false;
        r.Reset();
        ComPtr<IMFMediaType> pcm, raw, aac;
        if (FAILED(MFCreateSourceReaderFromURL(src.c_str(), nullptr, &r))) return;
        MFCreateMediaType(&pcm);
        pcm->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        pcm->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        pcm->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        r->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
        if (FAILED(r->SetStreamSelection(kSound, TRUE)) || FAILED(r->SetCurrentMediaType(kSound, nullptr, pcm.Get())) || FAILED(r->GetCurrentMediaType(kSound, &raw))) return;
        rate = MFGetAttributeUINT32(raw.Get(), MF_MT_AUDIO_SAMPLES_PER_SECOND, audiofx::kRate), ch = MFGetAttributeUINT32(raw.Get(), MF_MT_AUDIO_NUM_CHANNELS, audiofx::kCh);
        if (!rate || !ch) return;
        MFCreateMediaType(&aac);
        aac->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        aac->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
        aac->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, rate);
        aac->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, ch);
        aac->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        aac->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, bytes);
        if (FAILED(w->AddStream(aac.Get(), &stream)) || FAILED(w->SetInputMediaType(stream, raw.Get(), nullptr))) return;
        Seek(r.Get(), (double)start / kSec);
        sw = w;
    }

    bool To(double secs) override {
        while (sw && !over && upTo < (LONGLONG)(secs * kSec)) {
            DWORD flags = 0;
            LONGLONG ts = 0;
            ComPtr<IMFSample> s;
            if (FAILED(r->ReadSample((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, nullptr, &flags, &ts, &s))) return false;
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) over = true;
            else if (s && !Write(s.Get(), ts)) return false;
        }
        return true;
    }

    void EndIfSpent() override {
        if (!sw || ended || !over) return;
        sw->NotifyEndOfSegment(stream);
        ended = true;
    }

private:
    bool Write(IMFSample* s, LONGLONG ts) { // the part of it inside the stretch, cut to the sample: a packet seldom starts where the clip does
        ComPtr<IMFMediaBuffer> b;
        BYTE* data = nullptr;
        DWORD len = 0;
        if (FAILED(s->ConvertToContiguousBuffer(&b)) || FAILED(b->Lock(&data, nullptr, &len))) return false;
        const LONGLONG frame = (LONGLONG)ch * 2, frames = len / frame;
        const LONGLONG skip = ts < start ? (std::min)(((start - ts) * rate + kSec - 1) / kSec, frames) : 0;
        const LONGLONG end = (std::clamp)((stop - ts) * rate / kSec, skip, frames);
        bool ok = true;
        if (end > skip) ok = WriteBytes(sw, stream, data + skip * frame, (size_t)((end - skip) * frame), (std::max)(ts - start + skip * kSec / rate, 0ll), (end - skip) * kSec / rate);
        b->Unlock();
        over = end < frames;
        upTo = ts - start + frames * kSec / rate;
        return ok;
    }

    const std::wstring src;
    const UINT bytes;
    const LONGLONG start, stop;
    ComPtr<IMFSourceReader> r;
    IMFSinkWriter* sw = nullptr; // the caller's
    DWORD stream = 0;
    UINT32 rate = 0, ch = 0;
    LONGLONG upTo = 0; // written this far, on the finished clip's time
    bool over = false, ended = false;
};

double SourceBits(const std::wstring& src, IMFSourceReader* r) { // what the clip was recorded at, bits a second; 0 when it can't be told
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    PROPVARIANT d;
    PropVariantInit(&d);
    double secs = SUCCEEDED(r->GetPresentationAttribute((DWORD)MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &d)) ? (double)d.uhVal.QuadPart / kSec : 0;
    PropVariantClear(&d);
    if (secs <= 0 || !GetFileAttributesExW(src.c_str(), GetFileExInfoStandard, &fa)) return 0;
    return (double)(((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow) * 8 / secs;
}

UINT BitsFor(int w, int h, double fps, double source) { // source: the clip's own rate, for as many pixels as are kept
    double table = kBaseBits * std::pow((double)w * h / kBasePixels, kPixelPower) * std::pow(fps / kBaseFps, kFpsPower);
    return (UINT)(std::clamp)((std::max)(table, source * kOverSource), kMinBits, kMaxBits);
}

Made KeepPictures(const std::wstring& src, const clipedit::Edit& e, const audiofx::Pcm& sound, const std::wstring& out, std::atomic<int>* percent, std::atomic<bool>* cancel, std::wstring& why) { // the clip's own pictures copied, and only the sound made: no second encode to lose anything in, and seconds instead of minutes
    constexpr DWORD kVideo = (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM;
    ComPtr<IMFSourceReader> r;
    ComPtr<IMFMediaType> own;
    if (FAILED(MFCreateSourceReaderFromURL(src.c_str(), nullptr, &r)) || FAILED(r->GetNativeMediaType(kVideo, 0, &own))) return Made::NotThisWay;
    r->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    r->SetStreamSelection(kVideo, TRUE);
    Seek(r.Get(), e.from);
    ComPtr<IMFSample> s;
    LONGLONG ts = 0;
    bool broken = false;
    auto read = [&] { // the next picture, still encoded; false: no more
        for (;;) {
            DWORD flags = 0;
            s.Reset();
            if (FAILED(r->ReadSample(kVideo, 0, nullptr, &flags, &ts, &s))) return OutputDebugStringW(L"render: a copied picture couldn't be read\n"), broken = true, false;
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) return false;
            if (s) return true;
        }
    };
    const LONGLONG from = (LONGLONG)(e.from * kSec), to = (LONGLONG)(e.to * kSec);
    if (!read() || ts < from - kKeyNear || ts >= to || !MFGetAttributeUINT32(s.Get(), MFSampleExtension_CleanPoint, 0)) return Made::NotThisWay; // it starts between keyframes: copied, it would start early
    ComPtr<IMFAttributes> wa;
    MFCreateAttributes(&wa, 2);
    wa->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE); // nothing raw but the sound, and pictures can be seconds apart: the writer must never hold one back waiting for the other
    wa->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);
    ComPtr<IMFSinkWriter> sw;
    DWORD vs = 0;
    if (FAILED(MFCreateSinkWriterFromURL(out.c_str(), nullptr, wa.Get(), &sw)) || FAILED(sw->AddStream(own.Get(), &vs)) || FAILED(sw->SetInputMediaType(vs, own.Get(), nullptr))) return Made::NotThisWay;
    Track track(sound, kAudioBytes, true);
    track.Open(sw.Get());
    if (FAILED(sw->BeginWriting())) return Made::NotThisWay;
    const double outLen = clipedit::OutLength(e);
    bool first = true;
    do {
        if (cancel && *cancel) return why = sys::clips::kStopped, Made::No;
        if (ts >= to) break;
        LONGLONG at = first ? 0 : (std::max)(ts - from, 0ll); // the first shows from the very start, as it does when the clip is encoded
        first = false;
        if (!track.To((double)at / kSec)) return why = L"The clip's sound couldn't be written", Made::No;
        sys::clips::MoveSample(s.Get(), at);
        if (FAILED(sw->WriteSample(vs, s.Get()))) return why = L"The disk is full or the clip couldn't be written", Made::No;
        if (percent) *percent = (int)(std::clamp)(100.0 * at / kSec / (std::max)(outLen, 1.0), 0.0, 100.0);
    } while (read());
    if (broken) return why = L"The clip couldn't be read", Made::No;
    sw->NotifyEndOfSegment(vs);
    if (!track.To(outLen)) return why = L"The clip's sound couldn't be written", Made::No; // it plays on over the last picture
    if (FAILED(sw->Finalize())) return why = L"The new clip couldn't be finished", Made::No;
    return Made::Yes;
}

struct Job { // a clip to make, and how it's going
    const std::wstring& src;
    const clipedit::Edit& e;
    const std::wstring& out;
    const SmallCopy* copy; // null: as good as the clip itself
    Sound& sound;
    std::atomic<int>* percent;
    std::atomic<bool>* cancel;
    bool gentle;
    bool Stopped() const { return cancel && *cancel; }
};

struct Opened { // the clip, ready to give its pictures
    ComPtr<IMFSourceReader> r;
    ComPtr<IMFMediaType> native;
    UINT32 w = 0, h = 0, fn = 60, fd = 1;
    int stride = 0; // until a picture says better
};

bool Open(const std::wstring& src, IMFDXGIDeviceManager* card, Opened& o, std::wstring& why) { // card: the pictures come as its textures, straight from the decoder. null: in memory
    constexpr DWORD kVideo = (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM;
    ComPtr<IMFAttributes> ra;
    MFCreateAttributes(&ra, 1);
    if (card) ra->SetUnknown(MF_SOURCE_READER_D3D_MANAGER, card);
    else ra->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE); // decoded and handed over as nv12
    if (FAILED(MFCreateSourceReaderFromURL(src.c_str(), ra.Get(), &o.r))) return why = L"The clip couldn't be opened", false;
    if (FAILED(o.r->GetNativeMediaType(kVideo, 0, &o.native)) || FAILED(MFGetAttributeSize(o.native.Get(), MF_MT_FRAME_SIZE, &o.w, &o.h)) || !o.w || !o.h) return why = L"The clip has no picture", false;
    MFGetAttributeRatio(o.native.Get(), MF_MT_FRAME_RATE, &o.fn, &o.fd);
    if (!o.fn || !o.fd) o.fn = 60, o.fd = 1;
    o.w &= ~1u, o.h &= ~1u;
    ComPtr<IMFMediaType> nv12, got;
    MFCreateMediaType(&nv12);
    nv12->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    nv12->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    if (!card) MFSetAttributeSize(nv12.Get(), MF_MT_FRAME_SIZE, o.w, o.h); // a decoder alone has only its own size to give
    o.r->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    o.r->SetStreamSelection(kVideo, TRUE);
    if (FAILED(o.r->SetCurrentMediaType(kVideo, nullptr, nv12.Get())) || FAILED(o.r->GetCurrentMediaType(kVideo, &got))) return why = L"The clip couldn't be decoded", false;
    UINT32 strideU = MFGetAttributeUINT32(got.Get(), MF_MT_DEFAULT_STRIDE, o.w);
    o.stride = (int)strideU > 0 ? (int)strideU : (int)o.w;
    return true;
}

sys::clips::Encode EncodeFor(const Job& j, const Opened& o) { // the finished clip's size, rate and bits
    sys::clips::Encode how;
    int ow = 0, oh = 0;
    clipedit::OutSize(j.e.shape, (int)o.w, (int)o.h, ow, oh);
    how.w = (UINT)ow, how.h = (UINT)oh, how.fn = sys::clips::RoundRate(o.fn, o.fd), how.fd = 1, how.gentle = j.gentle;
    if (j.copy) {
        if (j.copy->w > 1 && j.copy->h > 1) how.w = j.copy->w & ~1u, how.h = j.copy->h & ~1u;
        if (j.copy->fps) how.fn = j.copy->fps;
        how.bits = j.copy->bits, how.peak = j.copy->peak;
        return how;
    }
    const double w = o.w, h = o.h, a = (double)ow / oh;
    const double kept = a < w / h ? h * h * a : w * w / a; // the clip's own pixels in the frame: made bigger, they say no more than they did
    how.bits = BitsFor(ow, oh, how.fn, SourceBits(j.src, o.r.Get()) * (std::min)(kept, (double)ow * oh) / (w * h));
    return how;
}

class Pictures { // the clip's pictures, the one nearest each moment asked for. moments only go forward
public:
    Pictures(IMFSourceReader* from, double start, LONGLONG halfSlot) : r(from), half(halfSlot) { Seek(r, start); }

    IMFSample* At(double s, std::wstring& why) { // null: why says
        LONGLONG want = (LONGLONG)(s * kSec);
        bool there = next && nextAt > want; // the picture after that moment is in hand already: a screen that stood still for long, nothing to jump over
        if (cur && !ended && !there && (double)(want - curAt) / kSec > kSeekGap) { // a long removed part: jump over it, not through it. past the last picture there's nothing to jump to: it stays, while longer sound plays out
            Seek(r, s);
            before = cur;
            cur.Reset(), next.Reset(), ended = false;
        }
        for (;;) { // the latest picture at or before that moment plus half a slot: the one rule the studio and the timeline use too
            Read();
            if (next && (!cur || sys::frames::Shows(nextAt, want, half))) {
                cur = next, curAt = nextAt;
                next.Reset();
                continue;
            }
            break;
        }
        if (broken) return why = L"The clip couldn't be read", nullptr; // never a clip that freezes halfway and calls itself saved
        if (!cur) cur = before; // jumped past the last picture: the one before the jump stays, while longer sound plays out
        before.Reset();
        if (!cur) why = L"The clip has no picture there";
        return cur.Get();
    }

    bool Broken() const { return broken; } // a read failed: the clip is at fault, not the way it was being made

private:
    void Read() {
        while (!next && !ended) {
            DWORD flags = 0;
            LONGLONG ts = 0;
            ComPtr<IMFSample> s;
            if (const HRESULT hr = r->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &flags, &ts, &s); FAILED(hr)) {
                wchar_t say[80];
                swprintf_s(say, L"render: a picture couldn't be read, 0x%08X\n", (unsigned)hr);
                OutputDebugStringW(say);
                ended = broken = true;
            } else if (flags & MF_SOURCE_READERF_ENDOFSTREAM) ended = true;
            else if (s) next = s, nextAt = ts;
        }
    }

    IMFSourceReader* r; // the caller's
    const LONGLONG half;
    ComPtr<IMFSample> cur, next, before;
    LONGLONG curAt = -1, nextAt = -1;
    bool ended = false, broken = false;
};

using Put = std::function<bool(IMFSample* pic, double src, LONGLONG at, LONGLONG dur, std::wstring& why)>; // one picture of the clip made into one of the finished clip's, and written

bool WriteAll(const Job& j, LONGLONG rate, Pictures& pics, IMFSinkWriter* sw, const Put& put, std::wstring& why) {
    const double fps = (double)rate;
    const size_t total = (size_t)std::floor(clipedit::OutLength(j.e) * fps);
    for (size_t k = 0; k < total; ++k) {
        if (j.Stopped()) return why = sys::clips::kStopped, false;
        double s = clipedit::ToSrc(j.e, k / fps);
        IMFSample* pic = pics.At(s, why);
        if (!pic) return false;
        LONGLONG at = (LONGLONG)k * kSec / rate, after = (LONGLONG)(k + 1) * kSec / rate; // each from the count, so rounding never adds up to a drift
        if (!put(pic, s, at, after - at, why)) return false;
        if (!j.sound.To((double)(k + 1) / fps)) return why = L"The clip's sound couldn't be written", false; // up to the end of this frame, so the two stay interleaved
        if (k + 1 < total) j.sound.EndIfSpent(); // the sound ends before the picture: said once, or the pictures left would wait for more of it
        if (j.percent) *j.percent = (int)(100 * (k + 1) / (std::max)(total, (size_t)1));
    }
    if (FAILED(sw->Finalize())) return why = L"The new clip couldn't be finished", false;
    return true;
}

bool Plainly(const Opened& o) { // a decoder pads its pictures right and below. one whose picture starts further in has to be cut out by windows
    ComPtr<IMFMediaType> now;
    MFVideoArea area{};
    UINT32 got = 0;
    if (FAILED(o.r->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &now))) return false;
    if (FAILED(now->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8*)&area, sizeof(area), &got)) || got != sizeof(area)) return true; // unsaid: all of it
    return !area.OffsetX.value && !area.OffsetX.fract && !area.OffsetY.value && !area.OffsetY.fract;
}

bool DiskFull(const std::wstring& file) {
    ULARGE_INTEGER left{};
    return GetDiskFreeSpaceExW(file.substr(0, file.find_last_of(L'\\') + 1).c_str(), &left, nullptr, nullptr) && left.QuadPart < kNoRoom;
}

Made OnCard(const Job& j, std::wstring& why) { // decoded, placed and encoded on the graphics card. NotThisWay: the processor can do it, over whatever was begun
    if (!kUseCard || !Card::Usable()) return Made::NotThisWay;
    Card card; // first, so it's the last to go
    Opened o;
    std::wstring skip; // what stops only this way isn't for telling
    if (!card.Open() || !Open(j.src, card.Manager(), o, skip)) return Made::NotThisWay;
    const sys::clips::Encode how = EncodeFor(j, o);
    const LONGLONG rate = how.fn;
    const double start = clipedit::ToSrc(j.e, 0); // past a part removed at the front: not decoded through
    Pictures pics(o.r.Get(), start, kSec / rate / 2);
    IMFSample* first = pics.At(start, skip);
    Card::Job job;
    job.w = (int)o.w, job.h = (int)o.h, job.ow = (int)how.w, job.oh = (int)how.h;
    clipedit::Place(j.e, start, job.w, job.h, job.ow, job.oh, job.place);
    job.drawn = (j.e.moving && j.e.spots.size() > 1) || std::fabs(job.place[1]) >= kPlainEps || std::fabs(job.place[3]) >= kPlainEps;
    if (!first || !Plainly(o) || MFGetAttributeUINT32(o.native.Get(), MF_MT_VIDEO_NOMINAL_RANGE, 0) == MFNominalRange_0_255) return Made::NotThisWay; // the shader and the video engine are told 16..235
    if (!card.Fit(first, job, how) || !card.Proves(first, how, o.native.Get(), j.cancel)) return j.Stopped() ? (why = sys::clips::kStopped, Made::No) : Made::NotThisWay;
    ComPtr<IMFSinkWriter> sw;
    DWORD vs = 0;
    if (!card.OpenWriter(j.out, how, o.native.Get(), &sw, vs)) return Made::NotThisWay;
    j.sound.Open(sw.Get());
    if (FAILED(sw->BeginWriting())) return Made::NotThisWay;
    const auto put = [&](IMFSample* pic, double s, LONGLONG at, LONGLONG dur, std::wstring& say) {
        float place[6];
        clipedit::Place(j.e, s, job.w, job.h, job.ow, job.oh, place); // a moving frame is where it is at this moment
        ComPtr<IMFSample> made;
        if (!card.Draw(pic, place, at, dur, j.cancel, &made)) return say = j.Stopped() ? sys::clips::kStopped : L"The graphics card stopped halfway", false;
        if (FAILED(sw->WriteSample(vs, made.Get()))) return say = L"The disk is full or the clip couldn't be written", false;
        return true;
    };
    if (WriteAll(j, rate, pics, sw.Get(), put, why)) return Made::Yes;
    if (j.Stopped() || DiskFull(j.out) || pics.Broken()) return Made::No; // a clip that can't be read can't be read the other way either: the card isn't to blame
    OutputDebugStringW((L"render: the card stopped halfway, the processor makes it from here on: " + why + L"\n").c_str());
    Card::GiveUp(); // whatever it was, it's made the other way from here on
    return why.clear(), Made::NotThisWay;
}

Made OnProcessor(const Job& j, std::wstring& why) {
    Opened o;
    if (!Open(j.src, nullptr, o, why)) return Made::No;
    const sys::clips::Encode how = EncodeFor(j, o);
    const int w = (int)o.w, h = (int)o.h, ow = (int)how.w, oh = (int)how.h;
    const LONGLONG rate = how.fn;
    ComPtr<IMFMediaType> in;
    MFCreateMediaType(&in);
    in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    in->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    in->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    in->SetUINT32(MF_MT_DEFAULT_STRIDE, (UINT32)ow);
    MFSetAttributeSize(in.Get(), MF_MT_FRAME_SIZE, (UINT32)ow, (UINT32)oh);
    MFSetAttributeRatio(in.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    ComPtr<IMFSinkWriter> sw;
    DWORD vs = 0;
    if (!sys::clips::OpenWriter(j.out, how, in.Get(), o.native.Get(), &sw, vs, why)) return Made::No;
    j.sound.Open(sw.Get());
    if (FAILED(sw->BeginWriting())) return why = L"The new clip couldn't be started", Made::No;
    const int bands = j.gentle ? (std::clamp)((int)std::thread::hardware_concurrency() / 2, 1, kBands) : kBands; // beside a game: half the cores at most
    std::vector<BYTE> frame;
    const auto put = [&](IMFSample* pic, double s, LONGLONG at, LONGLONG dur, std::wstring& say) {
        float place[6];
        clipedit::Place(j.e, s, w, h, ow, oh, place); // a moving frame is where it is at this moment
        if (!Picture(pic, w, h, o.stride, place, ow, oh, bands, frame)) return say = L"A picture in the clip couldn't be read", false;
        if (!WriteBytes(sw.Get(), vs, frame.data(), frame.size(), at, dur)) return say = L"The disk is full or the clip couldn't be written", false;
        return true;
    };
    Pictures pics(o.r.Get(), clipedit::ToSrc(j.e, 0), kSec / rate / 2);
    return WriteAll(j, rate, pics, sw.Get(), put, why) ? Made::Yes : Made::No;
}

}

bool Render(const std::wstring& src, const clipedit::Edit& e, const audiofx::Pcm& sound, const std::wstring& out, std::atomic<int>* percent, std::wstring& why, std::atomic<bool>* cancel, bool gentle) {
    sys::clips::Behind behind;
    StartMf();
    if (!clipedit::Transformed(e) && !clipedit::Retimed(e)) {
        Made made = KeepPictures(src, e, sound, out, percent, cancel, why);
        if (made != Made::NotThisWay) return made == Made::Yes;
    }
    Track track(sound, kAudioBytes);
    Job j{src, e, out, nullptr, track, percent, cancel, gentle};
    Made made = OnCard(j, why);
    if (made == Made::NotThisWay) made = OnProcessor(j, why);
    return made == Made::Yes;
}

Made MakeCopy(const std::wstring& src, const clipedit::Edit& e, const audiofx::Pcm* sound, const SmallCopy& copy, const std::wstring& out, std::atomic<int>* percent, std::wstring& why, std::atomic<bool>* cancel, bool gentle) {
    sys::clips::Behind behind;
    StartMf();
    if (!sound && (clipedit::Retimed(e) || clipedit::SoundWork(e))) return why = L"The clip's sound isn't ready yet", Made::No; // its own no longer fits the pictures
    std::unique_ptr<Sound> track;
    if (sound) track = std::make_unique<Track>(*sound, copy.soundBytes);
    else track = std::make_unique<Own>(src, e, copy.soundBytes);
    Job j{src, e, out, &copy, *track, percent, cancel, gentle};
    Made made = OnCard(j, why);
    if (made == Made::NotThisWay && !copy.cardOnly) made = OnProcessor(j, why);
    return made;
}

}
