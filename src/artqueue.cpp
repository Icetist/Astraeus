// The pages' picture queue: jobs in turn on one worker thread, pixels back to the ui thread, bitmaps made there.
#include "artqueue.h"

#include <wincodec.h>

#include <algorithm>
#include <deque>
#include <mutex>
#include <system_error>
#include <thread>
#include <vector>

#include "mem.h"
#include "model.h"

namespace {
constexpr ULONGLONG kOnScreenMs = 1000; // drawn this lately, a picture isn't dropped for room: it would only be asked for again
constexpr UINT kPanelMsg = WM_APP_SHELF; // the one that says a picture came in, and redraws whatever the panel shows, a pill too
}

struct ArtQueue::Shared {
    struct Job {
        std::wstring key;
        uint64_t ticket = 0;
        Make make = nullptr;
    };
    struct Done {
        std::wstring key;
        uint64_t ticket = 0;
        Picture pic; // empty: none to be had
    };
    std::mutex mu; // over all of it
    std::deque<Job> jobs;
    std::vector<Done> done;
    bool running = false;
    HWND panel = nullptr;

    void CallOff(uint64_t ticket) { // mu held. one already being made comes back to nobody
        std::erase_if(jobs, [ticket](const Job& j) { return j.ticket == ticket; });
    }
};

ArtQueue::ArtQueue(size_t most, ULONGLONG retry) : shared(std::make_shared<Shared>()), cap(most), retryMs(retry) {}

ID2D1Bitmap* ArtQueue::Get(Canvas& c, HWND panel, const std::wstring& key, Make make) {
    Collect();
    ULONGLONG now = GetTickCount64();
    auto it = entries.find(key);
    if (it == entries.end()) {
        MakeRoom(now);
        it = entries.try_emplace(key).first;
    }
    Entry& e = it->second;
    e.used = now;
    if (e.bmp) return e.bmp.Get();
    if (!e.pic.px.empty()) {
        D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        if (FAILED(c.Target()->CreateBitmap({e.pic.w, e.pic.h}, e.pic.px.data(), e.pic.w * 4, bp, &e.bmp))) return nullptr;
        return e.bmp.Get();
    }
    if (e.ticket) return nullptr; // on its way
    if (!e.missed || (retryMs && now - e.missedAt >= retryMs)) Ask(e, panel, key, make);
    return nullptr;
}

void ArtQueue::DropIf(const std::function<bool(const std::wstring& key)>& gone) {
    std::lock_guard<std::mutex> lock(shared->mu);
    for (auto it = entries.begin(); it != entries.end();) {
        if (!gone(it->first)) {
            ++it;
            continue;
        }
        if (it->second.ticket) shared->CallOff(it->second.ticket);
        it = entries.erase(it);
    }
}

void ArtQueue::Forget() {
    const bool lean = mem::Now() >= mem::Tight; // pixels held for a page nobody has open: asked for again when it is
    const ULONGLONG now = GetTickCount64();
    if (lean) Collect(); // what came in since the last frame goes too
    std::lock_guard<std::mutex> lock(shared->mu);
    for (auto it = entries.begin(); it != entries.end();) {
        Entry& e = it->second;
        e.bmp.Reset();
        if (lean && now - e.used >= kOnScreenMs) { // on screen until now, it's drawn on the next device at once: a pill mustn't blank
            if (e.ticket) shared->CallOff(e.ticket);
            it = entries.erase(it);
            continue;
        }
        if (e.missed && !e.ticket) it = entries.erase(it);
        else ++it;
    }
}

std::wstring ArtQueue::Path(const std::wstring& key) { return key.substr(0, key.find(L'|')); }

void ArtQueue::Collect() {
    std::vector<Shared::Done> done;
    {
        std::lock_guard<std::mutex> lock(shared->mu);
        done.swap(shared->done);
    }
    for (Shared::Done& d : done) {
        auto it = entries.find(d.key);
        if (it == entries.end() || it->second.ticket != d.ticket) continue; // dropped meanwhile, or asked again since: this one is old
        Entry& e = it->second;
        e.ticket = 0;
        e.missed = d.pic.px.empty();
        if (e.missed) e.missedAt = GetTickCount64();
        else e.pic = std::move(d.pic);
    }
}

void ArtQueue::MakeRoom(ULONGLONG now) {
    while (!entries.empty() && entries.size() >= cap) { // more than one goes when the cap came down
        auto old = std::min_element(entries.begin(), entries.end(), [](const auto& a, const auto& b) { return a.second.used < b.second.used; });
        if (now - old->second.used < kOnScreenMs) return;
        entries.erase(old);
    }
}

void ArtQueue::Ask(Entry& e, HWND panel, const std::wstring& key, Make make) {
    std::lock_guard<std::mutex> lock(shared->mu);
    e.ticket = ++tickets;
    shared->panel = panel;
    shared->jobs.push_back({key, e.ticket, make});
    if (shared->running) return;
    shared->running = true;
    try {
        std::thread([s = shared] {
            HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE); // windows' thumbnail makers want an apartment of their own
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL); // never in the panel's way
            for (;;) {
                Shared::Job job;
                {
                    std::lock_guard<std::mutex> held(s->mu);
                    if (s->jobs.empty()) {
                        s->running = false; // nothing left: the thread goes, no idle worker
                        break;
                    }
                    job = std::move(s->jobs.front());
                    s->jobs.pop_front();
                }
                Shared::Done d{job.key, job.ticket, {}};
                if (!job.make(job.key, d.pic)) d.pic = {};
                HWND to = nullptr;
                {
                    std::lock_guard<std::mutex> held(s->mu);
                    s->done.push_back(std::move(d));
                    to = s->panel;
                }
                if (to) PostMessageW(to, kPanelMsg, 0, 0);
            }
            if (SUCCEEDED(co)) CoUninitialize();
        }).detach();
    } catch (const std::system_error&) { // no thread to be had: the job waits for the next one asked
        shared->running = false;
        OutputDebugStringW(L"[art] worker thread failed\n");
    }
}

bool ArtQueue::Decode(const std::wstring& path, UINT maxPx, Picture& out) {
    ComPtr<IWICImagingFactory> wic; // its own: the app's goes at exit, which may come in the middle of this
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    UINT w = 0, h = 0;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) ||
        FAILED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder)) ||
        FAILED(decoder->GetFrame(0, &frame)) || FAILED(frame->GetSize(&w, &h)) || !w || !h) return false;
    ComPtr<IWICBitmapSource> source = frame;
    if (w > maxPx || h > maxPx) {
        float k = (float)maxPx / (std::max)(w, h); // longest side, shape kept
        w = (std::max)(1u, (UINT)(w * k + 0.5f)), h = (std::max)(1u, (UINT)(h * k + 0.5f));
        ComPtr<IWICBitmapScaler> scaler;
        if (FAILED(wic->CreateBitmapScaler(&scaler)) || FAILED(scaler->Initialize(frame.Get(), w, h, WICBitmapInterpolationModeFant))) return false;
        source = scaler;
    }
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(&conv)) || FAILED(conv->Initialize(source.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeMedianCut))) return false;
    out.px.resize((size_t)w * h);
    if (FAILED(conv->CopyPixels(nullptr, w * 4, (UINT)(out.px.size() * 4), reinterpret_cast<BYTE*>(out.px.data())))) return false;
    out.w = w, out.h = h;
    return true;
}

void ArtQueue::Shrink(Picture& pic, UINT maxPx) {
    UINT big = (std::max)(pic.w, pic.h);
    if (pic.px.empty() || big <= maxPx) return;
    float k = (float)maxPx / big;
    UINT w = (std::max)(1u, (UINT)(pic.w * k + 0.5f)), h = (std::max)(1u, (UINT)(pic.h * k + 0.5f));
    ComPtr<IWICImagingFactory> wic; // its own, as in Decode
    ComPtr<IWICBitmap> whole;
    ComPtr<IWICBitmapScaler> scaler;
    std::vector<uint32_t> px((size_t)w * h);
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) ||
        FAILED(wic->CreateBitmapFromMemory(pic.w, pic.h, GUID_WICPixelFormat32bppPBGRA, pic.w * 4, (UINT)(pic.px.size() * 4), reinterpret_cast<BYTE*>(pic.px.data()), &whole)) ||
        FAILED(wic->CreateBitmapScaler(&scaler)) || FAILED(scaler->Initialize(whole.Get(), w, h, WICBitmapInterpolationModeFant)) ||
        FAILED(scaler->CopyPixels(nullptr, w * 4, (UINT)(px.size() * 4), reinterpret_cast<BYTE*>(px.data())))) return;
    pic.px = std::move(px);
    pic.w = w, pic.h = h;
}
