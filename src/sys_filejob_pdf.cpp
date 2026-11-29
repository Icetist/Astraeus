// A pdf's pages as pictures, through windows' own pdf renderer: 300 dpi, white behind, one file a page beside the pdf.
#include "filejob_impl.h"

#include <winrt/Windows.Data.Pdf.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Imaging.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.Storage.h>

#include <algorithm>

namespace sys::filejob {

namespace {

constexpr double kDpi = 300, kDip = 96; // a page's size comes in dips: 1/96 inch
constexpr double kSideMax = 12000; // a poster-sized page still renders, just not at 300 dpi

bool WriteNew(const std::wstring& path, const uint8_t* p, size_t n) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD put = 0;
    bool ok = WriteFile(h, p, (DWORD)n, &put, nullptr) && put == n;
    CloseHandle(h);
    if (!ok) DeleteFileW(path.c_str());
    return ok;
}

}

HRESULT PdfPages(FileJob::Run& r, const std::wstring& src, const std::wstring& dir, int format, uint64_t size, std::unordered_set<std::wstring>& taken) {
    using namespace winrt::Windows::Data::Pdf;
    using namespace winrt::Windows::Storage;
    using namespace winrt::Windows::Storage::Streams;
    using winrt::Windows::Graphics::Imaging::BitmapEncoder;
    try {
        StorageFile file = StorageFile::GetFileFromPathAsync(Plain(src)).get(); // a worker thread in the multithreaded apartment: get() may block here
        PdfDocument doc = PdfDocument::LoadFromFileAsync(file).get();
        uint32_t n = doc.PageCount();
        std::wstring leaf = Leaf(src);
        size_t dot = leaf.find_last_of(L'.');
        std::wstring stem = dot == std::wstring::npos ? leaf : leaf.substr(0, dot);
        uint64_t base = r.bytes;
        for (uint32_t i = 0; i < n; ++i) {
            if (r.Stop()) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
            PdfPage page = doc.GetPage(i);
            auto sz = page.Size();
            PdfPageRenderOptions opt;
            opt.DestinationWidth((uint32_t)(std::clamp)(sz.Width * kDpi / kDip, 1.0, kSideMax));
            opt.BitmapEncoderId(format == FileJob::kJpg ? BitmapEncoder::JpegEncoderId() : BitmapEncoder::PngEncoderId());
            InMemoryRandomAccessStream mem;
            page.RenderToStreamAsync(mem, opt).get();
            uint32_t len = (uint32_t)mem.Size();
            DataReader rd(mem.GetInputStreamAt(0));
            rd.LoadAsync(len).get();
            std::vector<uint8_t> bytes(len);
            rd.ReadBytes(bytes);
            std::wstring to = Free(dir, stem + (n > 1 ? L" page " + std::to_wstring(i + 1) : L"") + L"." + Ext(format), &taken);
            if (to.empty() || !WriteNew(to, bytes.data(), bytes.size())) return HRESULT_FROM_WIN32(to.empty() ? ERROR_FILE_EXISTS : GetLastError());
            r.Made(to);
            r.bytes = base + size * (i + 1) / (std::max)(n, 1u);
            r.Tell();
        }
        return S_OK;
    } catch (winrt::hresult_error const& e) {
        return e.code(); // locked with a password, or not a pdf after all
    }
}

}
