// Pictures from one format to another, on every core at once as far as free memory goes: windows' own codecs read
// anything it can open and write what it has an encoder for; icons and pdfs are put together here from png and jpeg.
// A photo's orientation is applied, so it comes out the way it looks; its metadata isn't carried over. Each lands beside
// its original, never over anything.
#include "filejob_impl.h"

#include <mferror.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <thread>

#include "mem.h"

using Microsoft::WRL::ComPtr;

namespace sys {

namespace {

constexpr UINT kIcoSizes[] = {256, 128, 64, 48, 32, 24, 16};
constexpr double kPdfPt = 72.0 / 96.0; // a pixel at 96 dpi, in points
constexpr double kDpi = 96;
constexpr UINT kProbePx = 4;
constexpr uint64_t kPxBytes = 7; // a photo at work, a pixel: 4 decoded and 3 more laid on white or kept by its codec
constexpr uint64_t kIcoPxBytes = 4; // an icon's square beside it
constexpr uint64_t kFreeShare = 4; // all the photos at work together: at most one part in this many of the free memory
constexpr size_t kWriteMost = 1u << 30; // one WriteFile takes a dword's worth
constexpr uint8_t kAv1 = 3; // WICHeifCompressionAV1, by value: older sdks don't name it
const wchar_t* const kExt[FileJob::kFormats] = {L"jpg", L"png", L"webp", L"heic", L"avif", L"tif", L"bmp", L"gif", L"ico", L"pdf",
                                                L"mp4", L"wmv", L"mp3", L"m4a", L"wav", L"flac", L"wma"};

const GUID* Container(int f) {
    switch (f) {
    case FileJob::kJpg: return &GUID_ContainerFormatJpeg;
    case FileJob::kPng: return &GUID_ContainerFormatPng;
    case FileJob::kWebp: return &GUID_ContainerFormatWebp;
    case FileJob::kHeic:
    case FileJob::kAvif: return &GUID_ContainerFormatHeif;
    case FileJob::kTiff: return &GUID_ContainerFormatTiff;
    case FileJob::kBmp: return &GUID_ContainerFormatBmp;
    case FileJob::kGif: return &GUID_ContainerFormatGif;
    default: return nullptr;
    }
}

bool Opaque(int f) { return f == FileJob::kJpg || f == FileJob::kBmp || f == FileJob::kHeic || f == FileJob::kAvif || f == FileJob::kPdf; } // see-through parts go white
bool Lossy(int f) { return f == FileJob::kJpg || f == FileJob::kWebp || f == FileJob::kHeic || f == FileJob::kAvif || f == FileJob::kPdf; }

ComPtr<IWICImagingFactory> Factory() {
    ComPtr<IWICImagingFactory> f;
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f));
    return f;
}

UINT Orientation(IWICBitmapFrameDecode* fr) {
    ComPtr<IWICMetadataQueryReader> q;
    if (FAILED(fr->GetMetadataQueryReader(&q))) return 1;
    PROPVARIANT v;
    PropVariantInit(&v);
    UINT o = 1;
    if (SUCCEEDED(q->GetMetadataByName(L"System.Photo.Orientation", &v)) && v.vt == VT_UI2) o = v.uiVal;
    PropVariantClear(&v);
    return o;
}

WICBitmapTransformOptions Turn(UINT o) { // exif orientation to the turn that undoes it
    switch (o) {
    case 2: return WICBitmapTransformFlipHorizontal;
    case 3: return WICBitmapTransformRotate180;
    case 4: return WICBitmapTransformFlipVertical;
    case 5: return (WICBitmapTransformOptions)(WICBitmapTransformRotate90 | WICBitmapTransformFlipHorizontal);
    case 6: return WICBitmapTransformRotate90;
    case 7: return (WICBitmapTransformOptions)(WICBitmapTransformRotate270 | WICBitmapTransformFlipHorizontal);
    case 8: return WICBitmapTransformRotate270;
    default: return WICBitmapTransformRotate0;
    }
}

struct Source { // a picture opened, its pixels not read yet
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> fr;
    UINT w = 0, h = 0;
};

HRESULT Open(IWICImagingFactory* f, const std::wstring& path, Source& out) {
    HRESULT hr = f->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &out.dec);
    if (SUCCEEDED(hr)) hr = out.dec->GetFrame(0, &out.fr); // an animation or a multi-page tiff: its first picture
    if (SUCCEEDED(hr)) hr = out.fr->GetSize(&out.w, &out.h);
    return hr;
}

bool NoAlpha(IWICImagingFactory* f, IWICBitmapSource* src) { // its format can't hold any see-through; in doubt, no
    WICPixelFormatGUID px;
    ComPtr<IWICComponentInfo> info;
    ComPtr<IWICPixelFormatInfo2> fmt;
    BOOL clear = TRUE;
    WICPixelFormatNumericRepresentation kind = WICPixelFormatNumericRepresentationIndexed;
    if (FAILED(src->GetPixelFormat(&px)) || FAILED(f->CreateComponentInfo(px, &info)) || FAILED(info.As(&fmt))) return false;
    if (FAILED(fmt->SupportsTransparency(&clear)) || FAILED(fmt->GetNumericRepresentation(&kind))) return false;
    return !clear && kind != WICPixelFormatNumericRepresentationIndexed; // a palette may have clear colours whatever the format says
}

HRESULT Load(IWICImagingFactory* f, IWICBitmapFrameDecode* fr, UINT maxSide, bool flat, ComPtr<IWICBitmap>& out) { // upright, sized, straight bgra; flat: bgr if nothing in it can be see-through
    HRESULT hr = S_OK;
    ComPtr<IWICBitmapSource> cur;
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(hr = f->CreateFormatConverter(&conv)) || FAILED(hr = conv->Initialize(fr, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
        return hr;
    cur = conv;
    UINT w = 0, h = 0;
    cur->GetSize(&w, &h);
    if (maxSide && (std::max)(w, h) > maxSide) {
        double k = (double)maxSide / (std::max)(w, h);
        ComPtr<IWICBitmapScaler> sc;
        UINT nw = (std::max)(1u, (UINT)(w * k + 0.5)), nh = (std::max)(1u, (UINT)(h * k + 0.5));
        if (SUCCEEDED(f->CreateBitmapScaler(&sc)) && SUCCEEDED(sc->Initialize(cur.Get(), nw, nh, WICBitmapInterpolationModeHighQualityCubic))) cur = sc;
    }
    if (flat && NoAlpha(f, fr)) { // after the scaler, so it sees what it would with alpha: the same pixels come out
        ComPtr<IWICFormatConverter> bgr;
        if (SUCCEEDED(f->CreateFormatConverter(&bgr)) &&
            SUCCEEDED(bgr->Initialize(cur.Get(), GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
            cur = bgr;
    }
    if (WICBitmapTransformOptions t = Turn(Orientation(fr)); t != WICBitmapTransformRotate0) {
        ComPtr<IWICBitmapFlipRotator> rot;
        if (SUCCEEDED(f->CreateBitmapFlipRotator(&rot)) && SUCCEEDED(rot->Initialize(cur.Get(), t))) cur = rot;
    }
    return f->CreateBitmapFromSource(cur.Get(), WICBitmapCacheOnLoad, &out);
}

HRESULT White(IWICImagingFactory* f, IWICBitmap* src, ComPtr<IWICBitmap>& out) { // over white, no alpha left: for formats without it
    UINT w = 0, h = 0;
    src->GetSize(&w, &h);
    HRESULT hr = f->CreateBitmap(w, h, GUID_WICPixelFormat24bppBGR, WICBitmapCacheOnLoad, &out);
    if (FAILED(hr)) return hr;
    WICRect all = {0, 0, (INT)w, (INT)h};
    ComPtr<IWICBitmapLock> a, b;
    if (FAILED(hr = src->Lock(&all, WICBitmapLockRead, &a)) || FAILED(hr = out->Lock(&all, WICBitmapLockWrite, &b))) return hr;
    UINT sa = 0, sb = 0, na = 0, nb = 0;
    BYTE *pa = nullptr, *pb = nullptr;
    a->GetStride(&sa);
    b->GetStride(&sb);
    a->GetDataPointer(&na, &pa);
    b->GetDataPointer(&nb, &pb);
    for (UINT y = 0; y < h; ++y) {
        const BYTE* s = pa + (size_t)y * sa;
        BYTE* d = pb + (size_t)y * sb;
        for (UINT x = 0; x < w; ++x, s += 4, d += 3) {
            UINT al = s[3];
            for (int c = 0; c < 3; ++c) d[c] = (BYTE)((s[c] * al + 255 * (255 - al) + 127) / 255);
        }
    }
    return S_OK;
}

HRESULT Matte(IWICBitmap* bmp) { // gif's clear is all or nothing: faint goes clear, the rest is laid on white
    UINT w = 0, h = 0;
    bmp->GetSize(&w, &h);
    WICRect all = {0, 0, (INT)w, (INT)h};
    ComPtr<IWICBitmapLock> lk;
    HRESULT hr = bmp->Lock(&all, WICBitmapLockWrite, &lk);
    if (FAILED(hr)) return hr;
    UINT stride = 0, n = 0;
    BYTE* p = nullptr;
    lk->GetStride(&stride);
    lk->GetDataPointer(&n, &p);
    constexpr UINT kHalf = 128;
    for (UINT y = 0; y < h; ++y)
        for (BYTE* px = p + (size_t)y * stride; px < p + (size_t)y * stride + (size_t)w * 4; px += 4) {
            UINT al = px[3];
            if (al < kHalf) {
                px[0] = px[1] = px[2] = px[3] = 0;
                continue;
            }
            for (int c = 0; c < 3; ++c) px[c] = (BYTE)((px[c] * al + 255 * (255 - al) + 127) / 255);
            px[3] = 255;
        }
    return S_OK;
}

HRESULT Encode(IWICImagingFactory* f, IWICBitmapSource* src, int fmt, int quality, IStream* stream) {
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> bag;
    HRESULT hr = f->CreateEncoder(*Container(fmt == FileJob::kPdf ? FileJob::kJpg : fmt == FileJob::kIco ? FileJob::kPng : fmt), nullptr, &enc);
    if (SUCCEEDED(hr)) hr = enc->Initialize(stream, WICBitmapEncoderNoCache);
    if (SUCCEEDED(hr)) hr = enc->CreateNewFrame(&frame, &bag);
    if (FAILED(hr)) return hr;
    if (bag && Lossy(fmt)) {
        PROPBAG2 opt = {};
        opt.pstrName = (LPOLESTR)L"ImageQuality";
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_R4;
        v.fltVal = (std::clamp)(quality, 1, 100) / 100.0f;
        bag->Write(1, &opt, &v);
    }
    if (bag && fmt == FileJob::kAvif) {
        PROPBAG2 opt = {};
        opt.pstrName = (LPOLESTR)L"HeifCompressionMethod";
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_UI1;
        v.bVal = kAv1;
        if (FAILED(bag->Write(1, &opt, &v))) return E_NOTIMPL; // no av1 here: never a heic called avif
    }
    UINT w = 0, h = 0;
    src->GetSize(&w, &h);
    if (FAILED(hr = frame->Initialize(bag.Get())) || FAILED(hr = frame->SetSize(w, h)) || FAILED(hr = frame->SetResolution(kDpi, kDpi))) return hr;
    WICPixelFormatGUID want = GUID_WICPixelFormat32bppBGRA, have;
    src->GetPixelFormat(&have);
    if (fmt == FileJob::kGif) want = GUID_WICPixelFormat8bppIndexed;
    else if (have == GUID_WICPixelFormat24bppBGR) want = have;
    if (FAILED(hr = frame->SetPixelFormat(&want))) return hr; // the encoder says what it takes
    ComPtr<IWICBitmapSource> feed = src;
    if (want != have) {
        ComPtr<IWICFormatConverter> conv;
        ComPtr<IWICPalette> pal;
        bool indexed = want == GUID_WICPixelFormat8bppIndexed;
        if (indexed) {
            if (FAILED(hr = f->CreatePalette(&pal)) || FAILED(hr = pal->InitializeFromBitmap(src, 256, TRUE))) return hr; // its own 256 colours, one of them clear
            frame->SetPalette(pal.Get());
            WICColor cols[256] = {};
            UINT n = 0;
            pal->GetColors(256, cols, &n);
            ComPtr<IWICMetadataQueryWriter> meta;
            for (UINT i = 0; i < n; ++i)
                if ((cols[i] >> 24) == 0 && SUCCEEDED(frame->GetMetadataQueryWriter(&meta))) { // gif marks its clear colour itself: wic doesn't
                    PROPVARIANT v;
                    PropVariantInit(&v);
                    v.vt = VT_BOOL;
                    v.boolVal = VARIANT_TRUE;
                    meta->SetMetadataByName(L"/grctlext/TransparencyFlag", &v);
                    v.vt = VT_UI1;
                    v.bVal = (BYTE)i;
                    meta->SetMetadataByName(L"/grctlext/TransparentColorIndex", &v);
                    break;
                }
        }
        if (FAILED(hr = f->CreateFormatConverter(&conv)) ||
            FAILED(hr = conv->Initialize(src, want, indexed ? WICBitmapDitherTypeErrorDiffusion : WICBitmapDitherTypeNone, pal.Get(), 0,
                                         indexed ? WICBitmapPaletteTypeCustom : WICBitmapPaletteTypeMedianCut)))
            return hr;
        feed = conv;
    }
    if (FAILED(hr = frame->WriteSource(feed.Get(), nullptr)) || FAILED(hr = frame->Commit())) return hr;
    return enc->Commit();
}

HRESULT ToMemory(IWICImagingFactory* f, IWICBitmapSource* src, int fmt, int quality, std::string& out) {
    ComPtr<IStream> s;
    HRESULT hr = CreateStreamOnHGlobal(nullptr, TRUE, &s);
    if (SUCCEEDED(hr)) hr = Encode(f, src, fmt, quality, s.Get());
    if (FAILED(hr)) return hr;
    HGLOBAL g = nullptr;
    STATSTG st = {};
    if (FAILED(hr = s->Stat(&st, STATFLAG_NONAME)) || FAILED(hr = GetHGlobalFromStream(s.Get(), &g))) return hr;
    const char* p = (const char*)GlobalLock(g);
    if (!p) return E_OUTOFMEMORY;
    out.assign(p, (size_t)st.cbSize.QuadPart);
    GlobalUnlock(g);
    return S_OK;
}

HRESULT Square(IWICImagingFactory* f, IWICBitmap* src, ComPtr<IWICBitmap>& out) { // centred on a clear square: icons aren't stretched
    UINT w = 0, h = 0;
    src->GetSize(&w, &h);
    UINT side = (std::max)(w, h);
    HRESULT hr = f->CreateBitmap(side, side, GUID_WICPixelFormat32bppBGRA, WICBitmapCacheOnLoad, &out);
    if (FAILED(hr)) return hr;
    WICRect all = {0, 0, (INT)side, (INT)side};
    ComPtr<IWICBitmapLock> lk;
    if (FAILED(hr = out->Lock(&all, WICBitmapLockWrite, &lk))) return hr;
    UINT stride = 0, n = 0;
    BYTE* p = nullptr;
    lk->GetStride(&stride);
    lk->GetDataPointer(&n, &p);
    memset(p, 0, n);
    WICRect from = {0, 0, (INT)w, (INT)h};
    size_t off = (size_t)((side - h) / 2) * stride + (size_t)((side - w) / 2) * 4;
    return src->CopyPixels(&from, stride, (UINT)(n - off), p + off);
}

void Le(std::string& s, uint32_t v, int bytes) {
    for (int i = 0; i < bytes; ++i) s.push_back((char)(uint8_t)(v >> (8 * i)));
}

HRESULT Icon(IWICImagingFactory* f, IWICBitmap* src, std::string& out) { // every size windows asks for, each a png inside
    ComPtr<IWICBitmap> sq;
    HRESULT hr = Square(f, src, sq);
    if (FAILED(hr)) return hr;
    std::vector<std::string> pngs;
    for (UINT px : kIcoSizes) {
        ComPtr<IWICBitmapScaler> sc;
        std::string png;
        if (FAILED(hr = f->CreateBitmapScaler(&sc)) || FAILED(hr = sc->Initialize(sq.Get(), px, px, WICBitmapInterpolationModeHighQualityCubic)) ||
            FAILED(hr = ToMemory(f, sc.Get(), FileJob::kPng, 100, png)))
            return hr;
        pngs.push_back(std::move(png));
    }
    constexpr uint32_t kHead = 6, kDir = 16;
    Le(out, 0, 2);
    Le(out, 1, 2);
    Le(out, (uint32_t)pngs.size(), 2);
    uint32_t at = kHead + kDir * (uint32_t)pngs.size();
    for (size_t i = 0; i < pngs.size(); ++i) {
        out.push_back((char)(kIcoSizes[i] >= 256 ? 0 : kIcoSizes[i])); // 0 means 256
        out.push_back((char)(kIcoSizes[i] >= 256 ? 0 : kIcoSizes[i]));
        out.push_back(0);
        out.push_back(0);
        Le(out, 1, 2);
        Le(out, 32, 2);
        Le(out, (uint32_t)pngs[i].size(), 4);
        Le(out, at, 4);
        at += (uint32_t)pngs[i].size();
    }
    for (const auto& p : pngs) out += p;
    return S_OK;
}

struct Page { // a picture made: a pdf's page, or a whole file
    std::string bytes;
    UINT w = 0, h = 0;
};

DWORD Pdf(HANDLE out, std::vector<Page>& pages, const FileJob::Run& r) { // one picture a page, each page its picture's size; straight to disk, each jpeg let go once it's there. 0, or why not
    std::string s = "%PDF-1.4\n%\xE2\xE3\xCF\xD3\n"; // what goes out next
    uint64_t base = 0; // where s starts in the file
    DWORD err = 0;
    auto put = [&](const std::string& b) {
        for (size_t n = 0; n < b.size() && !err;) {
            DWORD w = 0;
            if (!WriteFile(out, b.data() + n, (DWORD)(std::min)(b.size() - n, kWriteMost), &w, nullptr)) err = GetLastError();
            else if (!w) err = ERROR_DISK_FULL;
            n += w;
        }
        base += b.size();
    };
    std::vector<uint64_t> at;
    char line[256];
    auto obj = [&] { at.push_back(base + s.size()); };
    obj();
    s += "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n";
    obj();
    s += "2 0 obj\n<< /Type /Pages /Kids [";
    for (size_t k = 0; k < pages.size(); ++k) snprintf(line, sizeof line, "%zu 0 R ", 3 + 3 * k), s += line;
    snprintf(line, sizeof line, "] /Count %zu >>\nendobj\n", pages.size());
    s += line;
    for (size_t k = 0; k < pages.size() && !err; ++k) {
        if (r.Stop()) return ERROR_CANCELLED;
        size_t p = 3 + 3 * k;
        double w = pages[k].w * kPdfPt, h = pages[k].h * kPdfPt;
        obj();
        snprintf(line, sizeof line, "%zu 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 %.2f %.2f] /Resources << /XObject << /Im0 %zu 0 R >> >> /Contents %zu 0 R >>\nendobj\n", p, w, h, p + 2, p + 1);
        s += line;
        char draw[96];
        int dn = snprintf(draw, sizeof draw, "q %.2f 0 0 %.2f 0 0 cm /Im0 Do Q", w, h);
        obj();
        snprintf(line, sizeof line, "%zu 0 obj\n<< /Length %d >>\nstream\n", p + 1, dn);
        s += line;
        s += draw;
        s += "\nendstream\nendobj\n";
        obj();
        snprintf(line, sizeof line, "%zu 0 obj\n<< /Type /XObject /Subtype /Image /Width %u /Height %u /ColorSpace /DeviceRGB /BitsPerComponent 8 /Filter /DCTDecode /Length %zu >>\nstream\n",
                 p + 2, pages[k].w, pages[k].h, pages[k].bytes.size());
        s += line;
        put(s);
        put(pages[k].bytes);
        std::string().swap(pages[k].bytes);
        s = "\nendstream\nendobj\n";
    }
    uint64_t xref = base + s.size();
    snprintf(line, sizeof line, "xref\n0 %zu\n0000000000 65535 f \n", at.size() + 1);
    s += line;
    for (uint64_t o : at) snprintf(line, sizeof line, "%010llu 00000 n \n", o), s += line;
    snprintf(line, sizeof line, "trailer\n<< /Size %zu /Root 1 0 R >>\nstartxref\n%llu\n%%%%EOF\n", at.size() + 1, xref);
    s += line;
    put(s);
    return err;
}

DWORD WritePdf(const std::wstring& path, std::vector<Page>& pages, const FileJob::Run& r) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return GetLastError();
    DWORD err = Pdf(h, pages, r);
    CloseHandle(h);
    if (err) DeleteFileW(path.c_str()); // half a pdf is no pdf
    return err;
}

bool Write(const std::wstring& path, const std::string& bytes) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD put = 0;
    bool ok = WriteFile(h, bytes.data(), (DWORD)bytes.size(), &put, nullptr) && put == bytes.size();
    CloseHandle(h);
    if (!ok) DeleteFileW(path.c_str());
    return ok;
}

class Allowance { // the memory a job's photos share: one waits while the others fill it, but one alone always goes, however large
public:
    explicit Allowance(uint64_t bytes) : most(bytes) {}
    bool Take(uint64_t n, const FileJob::Run& r) { // false: the job was called off
        std::unique_lock<std::mutex> g(m);
        cv.wait(g, [&] { return r.Stop() || !holders || (used <= most && n <= most - used); }); // whoever is waited for gives back soon, called off or not: that wakes this
        if (r.Stop()) return false;
        ++holders;
        used += n;
        return true;
    }
    void Give(uint64_t n) {
        {
            std::lock_guard<std::mutex> g(m);
            --holders;
            used -= n;
        }
        cv.notify_all();
    }

private:
    const uint64_t most;
    std::mutex m;
    std::condition_variable cv;
    uint64_t used = 0;
    unsigned holders = 0;
};

struct Share { // one photo's part of it, given back on the way out
    Allowance& from;
    const uint64_t bytes;
    const bool ok;
    Share(Allowance& a, uint64_t n, const FileJob::Run& r) : from(a), bytes(n), ok(a.Take(n, r)) {}
    ~Share() {
        if (ok) from.Give(bytes);
    }
    Share(const Share&) = delete;
    Share& operator=(const Share&) = delete;
};

uint64_t Cost(const Source& p, int fmt) { // at full size even if it's made smaller: many codecs decode all of it first
    uint64_t side = (std::max)(p.w, p.h);
    return (uint64_t)p.w * p.h * kPxBytes + (fmt == FileJob::kIco ? side * side * kIcoPxBytes : 0);
}

HRESULT Make(IWICImagingFactory* f, Source& pic, const FileJob::Spec& s, Page& out) { // the picture as its new file's bytes; everything bigger is gone again on return
    ComPtr<IWICBitmap> bmp;
    HRESULT hr = Load(f, pic.fr.Get(), s.maxSide, Opaque(s.format), bmp);
    pic = {}; // read: the codec's own buffers go
    if (FAILED(hr)) return hr;
    WICPixelFormatGUID have = {};
    bmp->GetPixelFormat(&have);
    if (Opaque(s.format) && have != GUID_WICPixelFormat24bppBGR) {
        ComPtr<IWICBitmap> flat;
        if (FAILED(hr = White(f, bmp.Get(), flat))) return hr;
        bmp = std::move(flat); // the one with alpha isn't kept through the encoding
    }
    if (s.format == FileJob::kGif && FAILED(hr = Matte(bmp.Get()))) return hr;
    bmp->GetSize(&out.w, &out.h);
    return s.format == FileJob::kIco ? Icon(f, bmp.Get(), out.bytes) : ToMemory(f, bmp.Get(), s.format, s.quality, out.bytes);
}

std::wstring Stem(const std::wstring& path) {
    std::wstring leaf = filejob::Leaf(path);
    size_t dot = leaf.find_last_of(L'.');
    return dot == std::wstring::npos || dot == 0 ? leaf : leaf.substr(0, dot);
}

std::wstring Hr(HRESULT hr) {
    if (hr == WINCODEC_ERR_COMPONENTNOTFOUND || hr == MF_E_TOPO_CODEC_NOT_FOUND || hr == MF_E_UNSUPPORTED_BYTESTREAM_TYPE || hr == MF_E_INVALIDMEDIATYPE)
        return L"Windows has no codec for this here";
    if (hr == filejob::kNoSound) return L"there's no sound in it";
    if (hr == filejob::kNoPicture) return L"there's no picture in it";
    if (hr == E_NOTIMPL) return L"Windows can't write that format here";
    return filejob::Why(HRESULT_FACILITY(hr) == FACILITY_WIN32 ? HRESULT_CODE(hr) : (DWORD)hr);
}

}

bool FileJob::CanMake(int fmt) {
    static int known[kFormats] = {}; // 0 not asked, 1 yes, -1 no; asked on the ui thread only
    if (fmt < 0 || fmt >= kFormats) return false;
    if (fmt >= kMp4) {
        if (!known[fmt]) known[fmt] = filejob::MediaCanMake(fmt) ? 1 : -1;
        return known[fmt] > 0;
    }
    if (fmt == kIco) return CanMake(kPng);
    if (fmt == kPdf) return CanMake(kJpg);
    if (!known[fmt]) {
        ComPtr<IWICImagingFactory> f = Factory();
        ComPtr<IWICBitmap> bmp;
        std::string out;
        known[fmt] = f && SUCCEEDED(f->CreateBitmap(kProbePx, kProbePx, GUID_WICPixelFormat32bppBGRA, WICBitmapCacheOnLoad, &bmp)) &&
                             SUCCEEDED(ToMemory(f.Get(), bmp.Get(), fmt, 90, out)) && !out.empty()
                         ? 1
                         : -1; // a real tiny picture written: an encoder that's listed but missing its codec says no here
    }
    return known[fmt] > 0;
}

namespace filejob {

const wchar_t* Ext(int format) { return format >= 0 && format < FileJob::kFormats ? kExt[format] : L""; }

void Others(FileJob::Run& r, const FileJob::Spec& s, const std::vector<std::pair<std::wstring, uint64_t>>& list, std::unordered_set<std::wstring>& taken) {
    for (const auto& [src, size] : list) { // one at a time: the graphics card's encoder is already all of it
        if (r.Stop()) break;
        r.Doing(Leaf(src));
        uint64_t before = r.bytes;
        HRESULT hr = S_OK;
        if (FileJob::MediaOf(src) == FileJob::kDocument) {
            hr = PdfPages(r, src, s.to.empty() ? Parent(src) : s.to, s.format, size, taken);
        } else {
            std::wstring to = Free(s.to.empty() ? Parent(src) : s.to, Stem(src) + L"." + kExt[s.format], &taken);
            if (to.empty()) hr = HRESULT_FROM_WIN32(ERROR_FILE_EXISTS);
            else hr = s.format == FileJob::kGif ? VideoGif(r, src, to, s.maxSide, size) : Transcode(r, src, to, s.format, s.maxSide, size);
            if (SUCCEEDED(hr)) r.Made(to);
            else if (!to.empty()) DeleteFileW(to.c_str()); // half a file is no file
        }
        if (FAILED(hr) && hr != HRESULT_FROM_WIN32(ERROR_CANCELLED)) r.Fail(Leaf(src) + L": " + Hr(hr));
        r.bytes = before + size;
        ++r.files;
        r.Tell();
    }
}

void Convert(FileJob::Run& r, const FileJob::Spec& s) {
    std::vector<std::wstring> files; // pictures, many at once
    std::vector<std::pair<std::wstring, uint64_t>> others; // sound, video and pdfs, one by one
    uint64_t total = 0;
    for (const auto& p : s.from) {
        WIN32_FILE_ATTRIBUTE_DATA a;
        if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &a) || (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        int media = FileJob::MediaOf(p);
        uint64_t size = (uint64_t)a.nFileSizeHigh << 32 | a.nFileSizeLow;
        if (!FileJob::Fits(media, s.format)) {
            r.Fail(Leaf(p) + L": it can't become " + FileJob::FormatName(s.format));
            continue;
        }
        if (media == FileJob::kPicture) files.push_back(p);
        else others.push_back({p, size});
        total += size;
    }
    {
        std::lock_guard<std::mutex> g(r.lock);
        r.st.total = total;
        r.st.count = (uint32_t)(files.size() + others.size());
    }
    r.Tell(true);
    std::unordered_set<std::wstring> taken;
    if (!others.empty()) Others(r, s, others, taken);
    bool pdf = s.format == FileJob::kPdf;
    std::vector<Page> pages(pdf ? files.size() : 0);
    std::vector<char> ok(files.size(), 0);
    std::mutex names;
    std::atomic<size_t> next{0};
    const uint64_t avail = mem::Avail();
    Allowance allow(avail ? avail / kFreeShare : UINT64_MAX); // unknown: nothing is held back on a guess
    auto work = [&] {
        HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        ComPtr<IWICImagingFactory> f = Factory();
        for (size_t i; f && (i = next++) < files.size() && !r.Stop();) {
            const std::wstring& src = files[i];
            r.Doing(Leaf(src));
            Source pic;
            Page made;
            HRESULT hr = Open(f.Get(), src, pic);
            Share share(allow, SUCCEEDED(hr) ? Cost(pic, s.format) : 0, r); // till it's written: a bmp's or a tiff's bytes are as big as the picture
            if (!share.ok) break;
            if (SUCCEEDED(hr)) hr = Make(f.Get(), pic, s, made);
            if (SUCCEEDED(hr) && pdf) pages[i] = std::move(made);
            if (SUCCEEDED(hr) && !pdf) {
                std::wstring to;
                {
                    std::lock_guard<std::mutex> g(names);
                    to = Free(s.to.empty() ? Parent(src) : s.to, Stem(src) + L"." + kExt[s.format], &taken);
                }
                if (to.empty() || !Write(to, made.bytes)) hr = to.empty() ? HRESULT_FROM_WIN32(ERROR_FILE_EXISTS) : HRESULT_FROM_WIN32(GetLastError());
                else r.Made(to);
            }
            if (FAILED(hr)) r.Fail(Leaf(src) + L": " + Hr(hr));
            ok[i] = SUCCEEDED(hr);
            WIN32_FILE_ATTRIBUTE_DATA a;
            if (GetFileAttributesExW(src.c_str(), GetFileExInfoStandard, &a)) r.bytes += (uint64_t)a.nFileSizeHigh << 32 | a.nFileSizeLow;
            ++r.files;
            r.Tell();
        }
        f.Reset();
        if (SUCCEEDED(co)) CoUninitialize();
    };
    if (files.empty()) return;
    unsigned workers = (std::min)((unsigned)files.size(), Workers(false)); // decoding is cpu work: every core, whatever the disk
    std::vector<std::thread> pool;
    for (unsigned k = 1; k < workers; ++k) pool.emplace_back(work);
    work();
    for (auto& t : pool) t.join();
    if (!pdf || r.Stop()) return;
    std::vector<Page> kept;
    for (size_t i = 0; i < files.size(); ++i)
        if (ok[i]) kept.push_back(std::move(pages[i]));
    if (kept.empty()) return;
    std::wstring to = Free(s.to.empty() ? Parent(files[0]) : s.to, Stem(files[0]) + L".pdf", &taken); // a stack becomes one pdf, a page each
    DWORD err = to.empty() ? ERROR_FILE_EXISTS : WritePdf(to, kept, r);
    if (!err) r.Made(to);
    else if (err != ERROR_CANCELLED) r.Fail(Stem(files[0]) + L".pdf: " + Why(err));
}

}

}
