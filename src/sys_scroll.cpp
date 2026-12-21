// The scrolling capture. What scrolls under the picked point is looked up in the accessibility tree; it's moved to its
// top, then on by a bit over half a view at a time to exact places, and asked where it is: when it can go no further the
// page is done. An app whose tree says nothing gets the wheel instead, tried round the area until something moves. The
// area is read straight off the screen. Two views are matched by the shift that makes their rows agree, exactly where
// it can, else most nearly (a page drawn at a scaled display's half pixels never repeats a row exactly). It ends at the
// page's end, on esc, when the mouse is taken back, or at a size that would no longer fit in memory comfortably.
#include "sys_scroll.h"

#include <ole2.h> // before uiautomation: windows.h is lean here, without com
#include <uiautomation.h>
#include <wrl/client.h>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstring>
#include <new>
#include <vector>

#include "mem.h"

using Microsoft::WRL::ComPtr;

namespace sys::scroll {

namespace {

constexpr DWORD kGoneMs = 200; // the overlay just closed: the screen shows what's under it again by now
constexpr DWORD kTickMs = 30; // while the page moves: looked at this often until it holds still
constexpr ULONGLONG kSettleMaxMs = 2500; // smooth scrolling, or a page still loading: this long at most
constexpr ULONGLONG kStartMaxMs = 600; // a step that hasn't moved anything by now didn't move it
constexpr DWORD kGrowMs = 700; // at the end: a page that loads more as it's read has grown by now
constexpr DWORD kParkMs = 40; // the mouse just moved there: the app under it has noticed before the wheel turns
constexpr size_t kNoisePx = 400; // fewer pixels than this changed: a caret or a spinner, the page held still
constexpr int kMaxSteps = 400;
constexpr size_t kMaxPixels[] = {64u << 20, 32u << 20, 12u << 20}; // by mem::Level: the long picture this big at most, 256, 128 or 48 MB
constexpr uint64_t kAvailShare = 4; // and no more than this part of the memory free as it starts: copying it takes as much again
constexpr size_t kMinViews = 2; // but always room for this many views: less is no long picture
constexpr int kStillSteps = 3; // steps in a row that move nothing: the end of the page
constexpr int kBarMax = 3; // a bar that stays put is a third of the view at most
constexpr int kMinOverlap = 12; // rows two views must share to be matched
constexpr float kMatchShare = 0.8f; // of the shared rows with something on them, this many must agree exactly: a caret or an animation may differ
constexpr int kBuckets = 32; // a row's coarse look: its grey in this many runs across, for the near match
constexpr float kNearMax = 7.0f; // mean difference per run of rows near matched, of 255: a half pixel moves a little, another line a lot
constexpr int kCell = 16, kCellHits = 10; // a float is found in cells this many pixels across, each with at least this many edges that held still
constexpr LONG kFloatPad = 3; // round it, for its soft shadow
constexpr double kFloatMaxShare = 0.12; // a float covers this much of the view at most: anything bigger is the page's own, not a button over it
constexpr float kHintSlack = 0.15f; // the shift the tree's numbers foretell is searched this share of the view either way
constexpr LONG kMinScrollW = 48; // a moved box narrower than this was a caret or a spinner, not the page
constexpr float kProbes[][2] = {{0.5f, 0.5f}, {0.25f, 0.5f}, {0.75f, 0.5f}, {0.5f, 0.75f}, {0.5f, 0.3f}}; // where the wheel is tried, as shares of the area, after where it was picked
constexpr UINT kEdgeSkip = 4, kScrollbarSkip = 24, kNarrow = 96; // columns left out of a row's fingerprint; an area narrower than kNarrow keeps them all
constexpr LONG kHandSlack = 48; // the mouse this far from where it was: someone took it back, not a nudge
constexpr int kFirstNotches = 2, kMaxNotches = 15;
constexpr float kTurnShare = 0.55f; // a wheel turn aims to move the page this much of its view: plenty left to match
constexpr double kStepShare = 0.8; // an asked-for step: this much of the view, the rest overlaps
constexpr double kEndPct = 99.95; // scrolled this far: the end
constexpr int kAncestors = 40; // the tree climbed this high at most from the picked point to what scrolls
constexpr uint64_t kFnvBasis = 1469598103934665603ull, kFnvPrime = 1099511628211ull;
constexpr uint32_t kRgb = 0x00FFFFFF; // alpha isn't the page

class Screen { // an area of the screen, read through gdi: no frames to wait on, the screen as it is right now
public:
    UINT w = 0, h = 0;
    RECT at{};

    ~Screen() {
        if (mem) SelectObject(mem, old), DeleteDC(mem);
        if (bmp) DeleteObject(bmp);
        if (screen) ReleaseDC(nullptr, screen);
    }

    bool Open(HMONITOR m, const RECT& area) {
        MONITORINFO mi = {sizeof(mi)};
        if (!GetMonitorInfoW(m, &mi)) return false;
        const RECT& s = mi.rcMonitor;
        RECT in = {(std::max)(area.left, s.left), (std::max)(area.top, s.top), (std::min)(area.right, s.right), (std::min)(area.bottom, s.bottom)};
        if (in.right - in.left < kMinScrollW || in.bottom - in.top < kMinOverlap * 3) return false;
        w = (UINT)(in.right - in.left), h = (UINT)(in.bottom - in.top), at = in;
        screen = GetDC(nullptr);
        mem = screen ? CreateCompatibleDC(screen) : nullptr;
        if (!mem) return false;
        BITMAPINFO bi = {};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER), bi.bmiHeader.biWidth = (LONG)w, bi.bmiHeader.biHeight = -(LONG)h; // top down
        bi.bmiHeader.biPlanes = 1, bi.bmiHeader.biBitCount = 32, bi.bmiHeader.biCompression = BI_RGB;
        bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, reinterpret_cast<void**>(&bits), nullptr, 0);
        if (!bmp || !bits) return false;
        old = SelectObject(mem, bmp);
        return true;
    }

    bool Grab(std::vector<uint8_t>& px) {
        if (!BitBlt(mem, 0, 0, (int)w, (int)h, screen, at.left, at.top, SRCCOPY)) return false;
        GdiFlush();
        px.assign(bits, bits + (size_t)w * h * 4);
        return true;
    }

private:
    HDC screen = nullptr, mem = nullptr;
    HBITMAP bmp = nullptr;
    HGDIOBJ old = nullptr;
    uint8_t* bits = nullptr;
};

struct Page { // what scrolls, as the accessibility tree has it
    ComPtr<IUIAutomation> ua;
    ComPtr<IUIAutomationScrollPattern> sp;
    RECT box{};

    bool Find(POINT p) {
        ComPtr<IUIAutomationTreeWalker> walk;
        ComPtr<IUIAutomationElement> e;
        if (FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&ua))) || FAILED(ua->get_RawViewWalker(&walk)) ||
            FAILED(ua->ElementFromPoint(p, &e)))
            return false;
        for (int i = 0; e && i < kAncestors; ++i) { // the innermost that scrolls up and down: a chat's list rather than the app round it
            ComPtr<IUIAutomationScrollPattern> s;
            BOOL can = FALSE;
            RECT r;
            if (SUCCEEDED(e->GetCurrentPatternAs(UIA_ScrollPatternId, IID_PPV_ARGS(&s))) && s && SUCCEEDED(s->get_CurrentVerticallyScrollable(&can)) && can &&
                SUCCEEDED(e->get_CurrentBoundingRectangle(&r)) && r.right - r.left >= kMinScrollW && r.bottom - r.top >= kMinOverlap * 3) {
                sp = s, box = r;
                return true;
            }
            ComPtr<IUIAutomationElement> up;
            if (FAILED(walk->GetParentElement(e.Get(), &up))) break;
            e = up;
        }
        return false;
    }
    double Where() const {
        double p = -1;
        return SUCCEEDED(sp->get_CurrentVerticalScrollPercent(&p)) ? p : -1;
    }
    double View() const {
        double v = 100;
        return SUCCEEDED(sp->get_CurrentVerticalViewSize(&v)) ? v : 100;
    }
    bool To(double pct) const { return SUCCEEDED(sp->SetScrollPercent(UIA_ScrollPatternNoScroll, (std::clamp)(pct, 0.0, 100.0))); }
    bool Next() const { return SUCCEEDED(sp->Scroll(ScrollAmount_NoAmount, ScrollAmount_LargeIncrement)); } // a page down, for one that won't be placed exactly
};

bool Moved(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    if (a.size() != b.size()) return true;
    const uint32_t* pa = reinterpret_cast<const uint32_t*>(a.data());
    const uint32_t* pb = reinterpret_cast<const uint32_t*>(b.data());
    size_t n = a.size() / 4, diff = 0;
    for (size_t i = 0; i < n; ++i)
        if (((pa[i] ^ pb[i]) & kRgb) && ++diff > kNoisePx) return true;
    return false;
}

bool Settled(Screen& s, std::vector<uint8_t>& px, const std::vector<uint8_t>* before = nullptr) { // looks until two in a row are the same: the page stopped moving
    std::vector<uint8_t> last;
    ULONGLONG from = GetTickCount64();
    if (before) { // a step just went out: a browser starts moving a moment later, so first it waits for the page to leave where it was
        bool left = false;
        while (!left && GetTickCount64() - from < kStartMaxMs) {
            Sleep(kTickMs);
            if (!s.Grab(px)) return false;
            left = Moved(px, *before);
        }
        if (!left) return true; // nothing moved: that's the answer
        last = px;
    } else if (!s.Grab(last)) {
        return false;
    }
    while (GetTickCount64() - from < kSettleMaxMs) {
        Sleep(kTickMs);
        if (!s.Grab(px)) return false;
        if (!Moved(px, last)) return true;
        last.swap(px);
    }
    px.swap(last);
    return true;
}

struct Rows {
    std::vector<uint64_t> hash;
    std::vector<uint8_t> busy; // more than one colour across it: a blank row matches anywhere, so it never decides a match
    std::vector<uint8_t> look; // kBuckets greys a row
};

Rows Fingerprint(const std::vector<uint8_t>& px, UINT w, UINT h) {
    Rows r;
    r.hash.resize(h), r.busy.resize(h), r.look.resize((size_t)h * kBuckets);
    UINT from = w >= kNarrow ? kEdgeSkip : 0, to = w >= kNarrow ? w - kScrollbarSkip : w;
    UINT span = to - from;
    for (UINT y = 0; y < h; ++y) {
        const uint32_t* row = reinterpret_cast<const uint32_t*>(px.data() + (size_t)y * w * 4);
        uint64_t f = kFnvBasis;
        uint32_t first = row[from] & kRgb;
        bool busy = false;
        uint32_t sum[kBuckets] = {}, count[kBuckets] = {};
        for (UINT x = from; x < to; ++x) {
            uint32_t c = row[x] & kRgb;
            busy = busy || c != first;
            f = (f ^ c) * kFnvPrime;
            UINT k = (x - from) * kBuckets / span;
            sum[k] += ((c >> 16 & 0xFF) * 77 + (c >> 8 & 0xFF) * 150 + (c & 0xFF) * 29) >> 8;
            ++count[k];
        }
        r.hash[y] = f, r.busy[y] = busy;
        for (int k = 0; k < kBuckets; ++k) r.look[(size_t)y * kBuckets + k] = (uint8_t)(count[k] ? sum[k] / count[k] : 0);
    }
    return r;
}

struct Fit {
    int dy = -1; // how far the page moved up, in rows; 0 it didn't, -1 the views couldn't be matched
    int top = 0, bottom = 0; // rows at either end that stayed put: a bar
};

int StillRun(const Rows& a, const Rows& b, int h, bool fromTop) { // rows at one end the same in both views, up to the last one with something on it
    int run = 0, kept = 0;
    for (int i = 0; i < h / kBarMax; ++i) {
        int y = fromTop ? i : h - 1 - i;
        if (a.hash[(size_t)y] != b.hash[(size_t)y]) break;
        ++run;
        if (a.busy[(size_t)y]) kept = run; // blank rows past the bar's last line belong to the page
    }
    return kept;
}

Fit Match(const Rows& a, const Rows& b, int h, int top, int bottom, int hint) { // hint: the shift foretold, 0 when nothing is
    Fit fit;
    fit.top = top >= 0 ? top : StillRun(a, b, h, true);
    fit.bottom = bottom >= 0 ? bottom : StillRun(a, b, h, false);
    int lo = fit.top, hi = h - fit.bottom;
    if (hi - lo < kMinOverlap * 2) return fit;
    bool same = true;
    for (int y = lo; y < hi && same; ++y) same = a.hash[(size_t)y] == b.hash[(size_t)y];
    if (same) return fit.dy = 0, fit;
    int most = hi - lo - kMinOverlap, first = 1, last = most;
    if (hint > 0) { // the tree said how far: only round there, so a page that repeats itself can't be matched a line off
        int slack = (std::max)(kMinOverlap, (int)((hi - lo) * kHintSlack));
        first = (std::max)(1, hint - slack), last = (std::min)(most, hint + slack);
    }
    float best = 0;
    int bestBusy = 0;
    for (int dy = first; dy <= last; ++dy) { // exact first: rows that agree to the pixel
        int busy = 0, agree = 0;
        for (int y = lo; y < hi - dy; ++y)
            if (b.busy[(size_t)y] || a.busy[(size_t)(y + dy)]) {
                ++busy;
                agree += a.hash[(size_t)(y + dy)] == b.hash[(size_t)y];
            }
        if (busy < kMinOverlap / 2) continue;
        float share = (float)agree / busy;
        if (share >= kMatchShare && (share > best + 1e-4f || (share > best - 1e-4f && busy > bestBusy))) best = share, bestBusy = busy, fit.dy = dy;
    }
    if (fit.dy > 0) return fit;
    float closest = kNearMax; // then nearest: what a scaled display draws a fraction of a pixel off
    last = (std::min)(last, hi - lo - kMinOverlap * 2);
    for (int dy = first; dy <= last; ++dy) {
        int busy = 0;
        uint32_t off = 0;
        for (int y = lo; y < hi - dy; ++y)
            if (b.busy[(size_t)y] || a.busy[(size_t)(y + dy)]) {
                ++busy;
                const uint8_t* ra = &a.look[(size_t)(y + dy) * kBuckets];
                const uint8_t* rb = &b.look[(size_t)y * kBuckets];
                for (int k = 0; k < kBuckets; ++k) off += (uint32_t)std::abs((int)ra[k] - (int)rb[k]);
            }
        if (busy < kMinOverlap) continue;
        float mean = (float)off / ((float)busy * kBuckets);
        if (mean < closest) closest = mean, fit.dy = dy;
    }
    return fit;
}

struct Stitch { // the long picture, view by view
    struct Span { // rows of the picture, and the columns of them, still showing something that floats over the page
        int y0, y1, x0, x1;
    };
    struct Placed { // where a view's own rows went: its first row's place in the picture, and the rows of it that were taken
        int at, from, to;
    };
    UINT w = 0, h = 0;
    size_t row = 0, maxRows = 0;
    std::vector<uint8_t> a, out; // the last view placed; the picture so far
    Rows ra;
    int top = -1, bottom = -1; // the bars, once a first move shows them
    bool full = false;
    int viewAt = 0; // the picture's row the newest view's first row is
    RECT float_{}; // in the view: a button or a bubble that stays put on the screen while the page moves under it
    std::vector<Placed> placed;
    std::vector<Span> holes; // where it was caught: filled from a later view, once the page under it has scrolled clear

    bool Reserve() { // all the room it may need, once: growing would hold the old and the new together. pages not written yet take no memory
        const size_t least = (size_t)h * kMinViews;
        size_t most = kMaxPixels[mem::Now()];
        if (uint64_t avail = mem::Avail()) most = (std::min)(most, (size_t)(avail / kAvailShare / 4));
        maxRows = (std::max)(least, most / w);
        std::vector<uint8_t>().swap(out); // a first try's room goes before the next is asked for
        for (;;) {
            try {
                out.reserve(maxRows * row); // the footer counts in maxRows: it has its room too
                return true;
            } catch (const std::bad_alloc&) {
                if (maxRows <= least) return false;
                maxRows = (std::max)(least, maxRows / 2); // a shorter picture rather than none
            }
        }
    }

    bool Begin(const std::vector<uint8_t>& first, UINT width, UINT height) { // false: not even a short picture fits in memory
        w = width, h = height, row = (size_t)w * 4;
        if (!Reserve()) return false;
        a = first, ra = Fingerprint(a, w, h);
        out.insert(out.end(), first.begin(), first.end()); // not assigned: the reserved room stays
        placed = {{0, 0, (int)h}};
        return true;
    }

    RECT Floating(const std::vector<uint8_t>& b, int dy) const { // what stayed where it was on the screen while the page moved: flat colour and lines running down the page don't count, a patch of edges does
        int cols = (int)(w + kCell - 1) / kCell, rows = (int)(h + kCell - 1) / kCell;
        std::vector<uint16_t> hits((size_t)cols * rows);
        const uint32_t* pa = reinterpret_cast<const uint32_t*>(a.data());
        const uint32_t* pb = reinterpret_cast<const uint32_t*>(b.data());
        for (int y = top; y + 1 < (int)h - bottom; ++y)
            for (int x = 0; x < (int)w; ++x) {
                size_t i = (size_t)y * w + x;
                uint32_t v = pb[i] & kRgb;
                if (v != (pa[i] & kRgb) || v == (pb[i + w] & kRgb)) continue; // it moved, or it's no edge across
                ++hits[(size_t)(y / kCell) * cols + x / kCell];
            }
        RECT r = {LONG_MAX, LONG_MAX, -1, -1};
        for (int cy = 0; cy < rows; ++cy)
            for (int cx = 0; cx < cols; ++cx)
                if (hits[(size_t)cy * cols + cx] >= kCellHits)
                    r = {(std::min)(r.left, (LONG)(cx * kCell)), (std::min)(r.top, (LONG)(cy * kCell)), (std::max)(r.right, (LONG)((cx + 1) * kCell)), (std::max)(r.bottom, (LONG)((cy + 1) * kCell))};
        if (r.right < 0 || dy <= 0) return {};
        r = {(std::max)(r.left - kFloatPad, 0L), (std::max)(r.top - kFloatPad, (LONG)top), (std::min)(r.right + kFloatPad, (LONG)w), (std::min)(r.bottom + kFloatPad, (LONG)(h - bottom))};
        bool bubble = (r.bottom - r.top) * 2 < (LONG)h && (double)(r.right - r.left) * (r.bottom - r.top) < (double)w * h * kFloatMaxShare; // a sidebar that doesn't scroll is no bubble: there's no page under it to bring back
        return bubble ? r : RECT{};
    }

    void Mark(const Placed& p) { // the part of a view's own rows the float covered
        int y0 = (std::max)(p.from, (int)float_.top), y1 = (std::min)(p.to, (int)float_.bottom);
        if (y1 > y0) holes.push_back({p.at + y0, p.at + y1, (int)float_.left, (int)float_.right});
    }

    void Fill(const std::vector<uint8_t>& v) { // rows under a float, now clear of it in this view: the page as it really is there
        int rows = (int)(out.size() / row);
        std::vector<Span> left;
        for (const Span& s : holes) {
            int run = -1;
            for (int y = s.y0; y <= s.y1; ++y) {
                int vy = y - viewAt;
                bool clear = y < s.y1 && y < rows && vy >= top && vy < (int)h - bottom && (vy < float_.top || vy >= float_.bottom);
                if (clear) memcpy(out.data() + (size_t)y * row + (size_t)s.x0 * 4, v.data() + (size_t)vy * row + (size_t)s.x0 * 4, (size_t)(s.x1 - s.x0) * 4);
                if (!clear && y < s.y1 && run < 0) run = y;
                if ((clear || y == s.y1) && run >= 0) left.push_back({run, y, s.x0, s.x1}), run = -1;
            }
        }
        holes.swap(left);
    }

    int Add(const std::vector<uint8_t>& b, int hint) { // rows added: 0 nothing moved, -1 it couldn't be placed
        Rows rb = Fingerprint(b, w, h);
        Fit fit = Match(ra, rb, (int)h, top, bottom, hint);
        if (fit.dy < 0 && hint > 0 && hint < (int)h - fit.top - fit.bottom - kMinOverlap) fit.dy = hint; // the views won't line up (something on the page changed): where the page says it went
        if (fit.dy <= 0) return fit.dy;
        if (top < 0) { // the bars are known now: the footer leaves the picture and comes back once, at the end
            top = fit.top, bottom = fit.bottom;
            out.resize((size_t)(h - bottom) * row);
            placed[0].to = (int)h - bottom;
        }
        RECT f = Floating(b, fit.dy);
        size_t have = out.size() / row;
        size_t add = (std::min)((size_t)fit.dy, maxRows > have + bottom ? maxRows - have - bottom : 0);
        size_t from = (size_t)(h - bottom - fit.dy);
        out.insert(out.end(), b.begin() + from * row, b.begin() + (from + add) * row);
        viewAt += fit.dy;
        placed.push_back({viewAt, (int)from, (int)(from + add)});
        if (f.right > f.left) { // a float seen: every view's rows under it are marked, the earlier ones too the first time
            bool grew = float_.right <= float_.left || f.left < float_.left || f.top < float_.top || f.right > float_.right || f.bottom > float_.bottom;
            float_ = float_.right > float_.left ? RECT{(std::min)(f.left, float_.left), (std::min)(f.top, float_.top), (std::max)(f.right, float_.right), (std::max)(f.bottom, float_.bottom)} : f;
            if (grew) {
                holes.clear();
                for (const Placed& p : placed) Mark(p);
            } else {
                Mark(placed.back());
            }
        } else if (float_.right > float_.left) {
            Mark(placed.back());
        }
        Fill(b);
        a = b, ra = std::move(rb);
        full = add < (size_t)fit.dy; // as long as it can be
        return fit.dy;
    }
    void Footer() {
        if (bottom > 0) out.insert(out.end(), a.begin() + (size_t)(h - bottom) * row, a.end());
    }

    void Trim() { // a short page gives back the room it never used; a long one has little over, not worth a copy
        if (out.capacity() / 2 < out.size()) return;
        try {
            out.shrink_to_fit();
        } catch (const std::bad_alloc&) { // no room for the copy: it stays as it is
        }
    }
};

void Wheel(int notches) { // down is negative, as windows counts it
    INPUT in[kMaxNotches] = {};
    int n = (std::min)(std::abs(notches), kMaxNotches);
    for (int i = 0; i < n; ++i) {
        in[i].type = INPUT_MOUSE;
        in[i].mi.dwFlags = MOUSEEVENTF_WHEEL;
        in[i].mi.mouseData = (DWORD)(notches < 0 ? -WHEEL_DELTA : WHEEL_DELTA);
    }
    SendInput((UINT)n, in, sizeof(INPUT));
}

RECT Changed(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, UINT w, UINT h) { // the box round every pixel that differs; empty when none does
    const uint32_t* pa = reinterpret_cast<const uint32_t*>(a.data());
    const uint32_t* pb = reinterpret_cast<const uint32_t*>(b.data());
    LONG l = (LONG)w, t = (LONG)h, r = -1, btm = -1;
    for (UINT y = 0; y < h; ++y)
        for (UINT x = 0; x < w; ++x)
            if ((pa[(size_t)y * w + x] ^ pb[(size_t)y * w + x]) & kRgb) l = (std::min)(l, (LONG)x), r = (std::max)(r, (LONG)x), t = (std::min)(t, (LONG)y), btm = (std::max)(btm, (LONG)y);
    return r < 0 ? RECT{} : RECT{l, t, r + 1, btm + 1};
}

std::vector<uint8_t> Cut(const std::vector<uint8_t>& px, UINT w, const RECT& c) { // c in the picture's own pixels
    UINT cw = (UINT)(c.right - c.left);
    std::vector<uint8_t> out((size_t)cw * (c.bottom - c.top) * 4);
    for (LONG y = c.top; y < c.bottom; ++y) memcpy(out.data() + (size_t)(y - c.top) * cw * 4, px.data() + ((size_t)y * w + c.left) * 4, (size_t)cw * 4);
    return out;
}

bool Esc() { return (GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0; }

void Note(const wchar_t* why, int steps, size_t rows) { // one line in the app's log: why a capture ended where it did
    wchar_t exe[MAX_PATH] = {};
    DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring path(exe, n);
    path = path.substr(0, path.find_last_of(L'\\') + 1) + L"astraeus.log";
    wchar_t line[256];
    swprintf_s(line, L"scrolling capture: %s, %d steps, %zu rows\r\n", why, steps, rows);
    int len = WideCharToMultiByte(CP_UTF8, 0, line, -1, nullptr, 0, nullptr, nullptr);
    std::string utf8((size_t)(std::max)(len - 1, 0), '\0');
    WideCharToMultiByte(CP_UTF8, 0, line, -1, utf8.data(), len, nullptr, nullptr);
    HANDLE f = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD wrote = 0;
    WriteFile(f, utf8.data(), (DWORD)utf8.size(), &wrote, nullptr);
    CloseHandle(f);
}

bool Moves(POINT hand) { // the mouse was taken back: what's caught is kept
    POINT now;
    GetCursorPos(&now);
    return std::abs(now.x - hand.x) > kHandSlack || std::abs(now.y - hand.y) > kHandSlack;
}

}

std::unique_ptr<Capture> Capture::Start(HMONITOR mon, const RECT& rc, POINT at, HWND notify, UINT msg) {
    std::unique_ptr<Capture> c(new Capture());
    c->mon = mon, c->rc = rc, c->at = at, c->notify = notify, c->msg = msg;
    try {
        c->th = std::thread([p = c.get()] { p->Run(); });
    } catch (...) {
        return nullptr;
    }
    return c;
}

Capture::~Capture() {
    stop = true;
    if (th.joinable()) th.join();
}

bool Capture::Take(grab::Picture& out) {
    std::lock_guard<std::mutex> lock(mu);
    out = std::move(result);
    return !out.Empty();
}

void Capture::Run() {
    bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)); // the accessibility tree is asked from here
    int end = Go();
    if (com) CoUninitialize();
    if (IsWindow(notify)) PostMessageW(notify, msg, (WPARAM)end, 0);
}

int Capture::Go() {
    POINT was{};
    GetCursorPos(&was);
    Sleep(kGoneMs);
    Stitch st;
    int end = kNothing;
    auto keep = [&] {
        st.Footer();
        st.Trim();
        std::lock_guard<std::mutex> lock(mu);
        result.w = st.w, result.h = (UINT)(st.out.size() / st.row);
        for (size_t i = 3; i < st.out.size(); i += 4) st.out[i] = 255; // opaque, whatever the screen said
        result.px = std::move(st.out);
        return kGot;
    };

    POINT ask = PtInRect(&rc, at) ? at : POINT{(rc.left + rc.right) / 2, (rc.top + rc.bottom) / 2};
    Page page;
    RECT box{};
    if (page.Find(ask) && IntersectRect(&box, &page.box, &rc)) { // the app says what scrolls there: it's moved to exact places, top to end
        Screen s;
        if (!s.Open(mon, box)) return kNoScreen;
        std::vector<uint8_t> view, next;
        if (!s.Grab(view)) return kNoScreen;
        double home = page.Where(); // where it was read up to: put back there once it's caught
        struct Back {
            Page& page;
            double at;
            ~Back() {
                if (at >= 0) page.To(at);
            }
        } back{page, home};
        if (home > 0 && page.To(0) && !Settled(s, next, &view)) return kNoScreen; // from its top
        if (!next.empty()) view.swap(next);
        if (!st.Begin(view, s.w, s.h)) return kNoScreen;
        int still = 0;
        const wchar_t* why = L"took every step it could";
        for (int step = 0; step < kMaxSteps; ++step) {
            if (stop || Esc()) {
                why = L"stopped with esc";
                break;
            }
            if (Moves(was)) {
                why = L"stopped: the mouse moved";
                break;
            }
            double p = page.Where(), v = page.View();
            if (p >= kEndPct) { // the end, unless the page loads more as it's read
                Sleep(kGrowMs);
                p = page.Where(), v = page.View();
                if (p >= kEndPct) {
                    why = L"reached the end";
                    break;
                }
            }
            if (p < 0 || v <= 0 || v >= 100) {
                why = L"the page stopped saying where it is";
                break;
            }
            if (!page.To(p + kStepShare * 100.0 * v / (100.0 - v)) && !page.Next()) {
                why = L"the page wouldn't move";
                break;
            }
            if (!Settled(s, next, &view)) return kNoScreen;
            double q = page.Where();
            int hint = q > p ? (int)std::lround((q - p) / 100.0 * s.h * (100.0 / v - 1.0)) : 0; // the page's length from how much of it shows
            int got = st.Add(next, hint);
            view.swap(next);
            if (got < 0) {
                end = kLost, why = L"the views didn't line up";
                break;
            }
            if (got == 0) {
                if (q <= p) {
                    why = L"the page went no further";
                    break;
                }
                if (++still >= kStillSteps) {
                    why = L"the page said it moved but nothing changed";
                    break;
                }
                continue;
            }
            still = 0;
            steps = steps + 1;
            if (st.full) {
                why = L"reached the size limit";
                break;
            }
        }
        Note(why, steps.load(), st.out.size() / (st.row ? st.row : 1));
        if (steps.load() > 0) return keep();
    }

    // nothing in the tree, or what it named wouldn't move: the wheel is tried where it was picked, then round the area, until
    // something moves. the box that moved is the page; whatever stood still beside or above it stays out
    Screen whole;
    if (!whole.Open(mon, rc)) return kNoScreen;
    std::vector<uint8_t> a, b;
    if (!Settled(whole, a)) return kNoScreen;
    POINT home{};
    box = {};
    std::vector<POINT> tries;
    if (PtInRect(&whole.at, ask)) tries.push_back(ask);
    for (const auto& f : kProbes) tries.push_back({whole.at.left + (LONG)(whole.w * f[0]), whole.at.top + (LONG)(whole.h * f[1])});
    for (const POINT& p : tries) {
        if (stop || Esc()) break;
        SetCursorPos(p.x, p.y); // the wheel turns what's under the mouse
        Sleep(kParkMs);
        Wheel(-kFirstNotches);
        if (!Settled(whole, b, &a)) break;
        RECT c = Changed(a, b, whole.w, whole.h);
        if (c.right - c.left >= kMinScrollW && c.bottom - c.top >= kMinOverlap * 3) {
            box = c, home = p;
            break;
        }
        a.swap(b); // a caret blinked or nothing moved: the next try starts from here
    }
    if (box.right <= box.left) {
        SetCursorPos(was.x, was.y);
        return end;
    }
    RECT on = {whole.at.left + box.left, whole.at.top + box.top, whole.at.left + box.right, whole.at.top + box.bottom};
    if (!PtInRect(&on, home)) home = {(on.left + on.right) / 2, (on.top + on.bottom) / 2};
    SetCursorPos(home.x, home.y);
    Screen s;
    if (!s.Open(mon, on)) return kNoScreen;
    UINT w = (UINT)(box.right - box.left), h = (UINT)(box.bottom - box.top);
    if (s.w != w || s.h != h) return kNoScreen; // the box is inside the area, which is inside the screen: never so
    std::vector<uint8_t> view = Cut(b, whole.w, box), next;
    if (!st.Begin(Cut(a, whole.w, box), w, h)) return kNoScreen;
    int still = 0, notches = kFirstNotches, got = st.Add(view, 0); // the first turn already happened: it's the first step
    int turned = kFirstNotches; // every notch down, to turn back up once it's caught
    for (int step = 0; step < kMaxSteps && !stop; ++step) {
        if (step > 0) {
            if (Esc() || Moves(home)) break;
            Wheel(-notches);
            turned += notches;
            if (!Settled(s, next, &view)) break;
            got = st.Add(next, 0);
            view.swap(next);
        }
        if (got < 0) {
            end = kLost;
            break;
        }
        if (got == 0) {
            if (++still >= kStillSteps) break; // the end of the page
            continue;
        }
        still = 0;
        steps = steps + 1;
        if (st.full) break;
        float perNotch = (float)got / notches;
        notches = (std::clamp)((int)((h - st.top - st.bottom) * kTurnShare / (std::max)(perNotch, 1.0f)), 1, kMaxNotches);
    }
    SetCursorPos(home.x, home.y); // over the page again, so the way back turns it
    for (int left = turned; left > 0; left -= kMaxNotches) Wheel((std::min)(left, kMaxNotches)); // back up to where it was read
    SetCursorPos(was.x, was.y); // the mouse back where it was
    return steps.load() > 0 ? keep() : end;
}

}
