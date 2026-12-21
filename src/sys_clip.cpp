// The clip recorder. Windows' capture of one window (never the screen: only the game ends up in a clip) hands frames to the gpu,
// where they're cropped to the game's own area, scaled and turned into nv12, then the hardware h.264 encoder packs them. What
// comes out is kept in blocks (clipring.h): a short stretch in memory, a long one in a temp file, whole groups of pictures at a
// time. The sound is the game's own (or all but astraeus', so its own cues never land in a clip), caught by windows' per-process
// loopback and kept as plain samples beside it, a tenth of a second at a time. Saving reads the stretch back into an mp4 as it
// is, no second encode, and encodes the sound to aac on the way, on a thread that gives way to the game. The key press only notes
// the time: pictures lie in groups that never change once full, so a save takes hold of them in a moment and reads them alone.
#include "sys_clip.h"

#include "clipcard.h"
#include "clipgovern.h"
#include "clippace.h"
#include "clipring.h"
#include "mem.h"

#include <audioclient.h>
#include <audiopolicy.h>
#include <avrt.h>
#include <audioclientactivationparams.h>
#include <codecapi.h>
#include <d3d11_4.h>
#include <dwmapi.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mftransform.h>
#include <mmdeviceapi.h>
#include <shlobj.h>
#include <strmif.h>
#include <tlhelp32.h>
#include <wrl/client.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <deque>
#include <iterator>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mmdevapi.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "avrt.lib")
#pragma comment(lib, "shell32.lib")

using Microsoft::WRL::ComPtr;
namespace WGC = winrt::Windows::Graphics::Capture;
namespace WGX = winrt::Windows::Graphics::DirectX;

namespace sys::clip {
namespace {

constexpr LONGLONG kSec = 10000000; // media foundation's clock: 100 ns
constexpr int kSurfaces = 6, kSurfacesSmall = 4; // nv12 pictures handed round to the encoder: it reads some while the next is drawn. a small pc starts with fewer
constexpr int kSurfacesMax = 12; // more only once they ran out: without low delay an encoder holds on to several
constexpr uint32_t kTrackProof = 4; // pictures come out with no surface ever given back: this encoder never says, so they just go round
constexpr LONGLONG kStuckAfter = kSec / 2; // no surface back for this long: the encoder is stuck
constexpr int64_t kFillMax = 15; // ticks filled with the last picture again: 250 ms at 60, past that the game really stands still
constexpr size_t kQueueBusy = 2; // this many waiting for the encoder: no time for repeats
constexpr DWORD kPollMs = 4; // an encoder that can't call back is asked this often, while it owes something
constexpr LONGLONG kPollFor = kSec / 5; // and no longer than this after its last picture: some keep one back for good
constexpr DWORD kLastCallMs = 200; // stopping waits this long at most for the encoder's last calls
constexpr int kFramesKept = 3, kFramesSmall = 2; // the capture's own buffers: one shown, one read, one spare so a late read loses nothing; a small pc does without
constexpr double kNearRate = 0.01; // a screen this close to the clip's rate, or a multiple of it, sets the rate: 59.94 isn't forced onto 60
constexpr LONGLONG kMinInterval = 10000; // 1 ms: the least time asked for between two captured pictures
constexpr double kHalfSlack = 0.05; // a 240 hz screen's two refreshes count as half a 60 fps picture, rounding or not
constexpr double kPlainHz = 60; // when windows doesn't know the screen's
constexpr LONGLONG kKeepExtra = 2 * kSec; // kept beyond the longest clip, so a whole group of pictures always covers it
constexpr LONGLONG kKeyEvery = kSec; // a clip starts at most this much before where it was asked to
constexpr LONGLONG kResumeSlack = kSec / 4; // a picture's stamp may lie a tick or two before it was caught: this much before resuming still counts as after
constexpr LONGLONG kRefreshEvery = kSec; // a still game still gets a picture this often: keyframes keep coming
constexpr UINT kRate = 48000, kChannels = 2, kBits = 16; // the sound kept: what aac takes
constexpr UINT kAacBytes = 24000; // 192 kbit/s
constexpr REFERENCE_TIME kAudioBuffer = 5000000; // 500 ms windows holds for us: it's only fetched now and then
constexpr DWORD kAudioWaitMs = 200;
constexpr DWORD kSoundEveryMs = 100; // sound comes ten times as often, but nobody has to wake for each bit of it
constexpr LONGLONG kSoundEvery = kSoundEveryMs * kSec / 1000;
constexpr LONGLONG kSoundHole = 80000; // 8 ms missing between two bits that were fetched together: windows didn't hold them all
constexpr int kSoundHoles = 3; // and after this many it's fetched each time there is some, as windows asks to
constexpr UINT kAudioChunk = 4800; // frames kept, and written, at a time: 100 ms
constexpr uint32_t kQuietMost = 60 * kRate; // a long silence is listed a minute at a time
constexpr LONGLONG kSoundGap = 200000; // a bit stamped 20 ms off where the last one ended, or windows saying so, is a real gap: silence in between. less is wobble, the save's fit takes it out
constexpr LONGLONG kFitHalf = 5 * kSec; // a save fits the device's clock to windows' stamps over 10 s around each tenth
constexpr double kDriftMost = 0.001; // a fitted rate further than this from 48 khz is wobble, not a clock
constexpr UINT kFadeFrames = kRate * 3 / 1000; // 3 ms in and out at a real gap: no click
constexpr float kCeiling = 0.8913f; // -1 db: the mix never reaches the rail
constexpr UINT kLookFrames = kRate / 200; // the limiter sees 5 ms ahead
constexpr float kAttackSecs = 0.001f, kReleaseSecs = 0.1f; // how fast it takes the gain down, and gives it back
constexpr DWORD kReopenMs = 500, kReopenSlowMs = 5000; // a sound that failed is opened again after this; after kReopenTries in a row, less often
constexpr int kReopenTries = 10;
constexpr DWORD kHeadsetLookMs = 5000; // a headset's microphone, left out or shared: whether another app uses it is looked at this often
constexpr int kOneSided = 8, kOneSidedLoud = 64; // a microphone whose one side stays under the first while the other passes the second: one-sided, folded to both
constexpr int kParentsMost = 8; // a game's starters looked through for whose sound it is
constexpr HRESULT kLeftOut = MAKE_HRESULT(SEVERITY_ERROR, FACILITY_ITF, 0x2a1); // the headset's microphone, not opened on purpose
constexpr HRESULT kNoProcess = __HRESULT_FROM_WIN32(ERROR_NOT_FOUND); // the game's process is gone, until it's followed to another
constexpr int kSoftFps[] = {30, 20, 15}; // the processor encoding: kept light so the game isn't starved, and lighter still on one that can't keep up
constexpr int kSoftSlowest = (int)(sizeof kSoftFps / sizeof kSoftFps[0]) - 1;
constexpr int kSoftHeight = 720, kSoftHeightSmall = 480; // the second once this pc couldn't keep up
constexpr int kCopies = 3; // pictures on their way back from the gpu at once: none of them is ever waited for
constexpr int kMemories = 3; // pictures in memory: one being filled, one waiting, one being encoded
constexpr int kFresh = 4; // beside a memory's number: not encoded yet
constexpr DWORD kCopyPollMs = 8; // windows doesn't say when a copy is done: asked this often, only while one is under way
constexpr LONGLONG kJudgeEvery = 3 * kSec; // the encoding is timed over this long before the rate changes
constexpr double kTooSlow = 0.5; // a picture that takes more of its time than this to encode: fewer of them
constexpr double kEasy = 0.25; // under this much of the next faster rate's: that rate again
constexpr int kEasyRounds = 10; // but only after this many easy rounds in a row, 30 s: a loading screen shouldn't slow a clip for good, nor the rate go up and down
constexpr unsigned kFewCores = 4; // logical processors: up to this many, one thread and the fastest settings
constexpr UINT32 kFewThreads = 1, kMoreThreads = 2; // the encoder takes every core otherwise
constexpr UINT32 kFastest = 0, kFast = 33; // of 100: the most an encoder may trade for speed, and a third of the way to its best
constexpr UINT kNvidia = 0x10DE, kAmd = 0x1002, kIntel = 0x8086, kQualcomm = 0x5143;
constexpr UINT kVendors[] = {kNvidia, kAmd, kIntel, kQualcomm}; // real graphics, not a virtual display's
constexpr SIZE_T kOwnMemory = (SIZE_T)2 << 30; // an intel card with this much of its own isn't the small one inside a processor
enum { kPeak, kEven, kPlain, kLadder }; // the encoder's settings, best first: a mean with room above it for what's hard, an even rate over a second, an even rate without delay as for a call
constexpr double kPeakRoom = 1.5, kPeakWide = 2; // the peak over the mean; the second where the encoder has power to spare
constexpr UINT32 kEffortLight = 33, kEffortAmd = 50, kEffortFull = 66; // of 100, as kFastest: a small graphics chip shares its power with the game
constexpr UINT32 kAmdBitsMost = 3; // a pixel of each picture: past it their even rate only pads
constexpr int kKeyNet = 10; // seconds between the encoder's own keyframes while the clip's clock asks for one each second: never two in a row
constexpr int kKeylessSecs = 3; // this many seconds of pictures without one: it doesn't listen
constexpr int kStepHeights[] = {0, 0, 1440, 1080, 720}; // what's asked for, then at most 60 a second, then smaller: all on the graphics card before the processor has to
constexpr int kSteps = (int)(sizeof kStepHeights / sizeof kStepHeights[0]);
constexpr int kStepFps = 60;
constexpr LONGLONG kProofFor = 2 * kSec; // a first picture has to come out within this. a busy pc takes a moment to wake its encoder, and one that answers ends the wait at once
constexpr int kProofPictures = 16; // sent before saying that was all: some settle their output with the first and give it with a later one, and without low delay a few are held
constexpr LONGLONG kProofsFor = 6 * kSec; // for one encoder, all its tries together
constexpr uint32_t kFirstPictures = 10; // after these something has to come out,
constexpr LONGLONG kMuteFor = kSec; // this soon
enum { kDisorder = 1, kKeyless = 2 }; // what's wrong with the encoder's pictures: not in the order they went in; no keyframe when asked
constexpr LONGLONG kThroughFor = kSec / 10; // a save waits this long at most for the pictures still in the encoder
constexpr DWORD kThroughPollMs = 5;
constexpr LONGLONG kPressSlack = kSec / 20; // a picture's place may lie this much after it was caught: one seen as the key went down is in the clip
constexpr std::chrono::seconds kHoldFor{60}; // a clip that couldn't be written is kept this long for another try
constexpr int kInsist = 10; // tries while another program, a virus scanner mostly, has a new file open for a moment
constexpr DWORD kInsistMs = 100;
constexpr double kShortBy = 0.5; // seconds a finished file may fall short of what was written into it
constexpr uint64_t kFileSpare = 1u << 20; // a clip's file beside its pictures and sound: the index, and some to spare
constexpr size_t kLengthsKept = 16; // clips saved lately whose length is still known
constexpr int kInViews = 4; // the capture's own buffers, each read through a view made once
constexpr int kDrainMax = 16; // outputs taken after one cpu-encoded picture, at most
constexpr LONGLONG kLookEvery = kSec / 2; // the game's window is looked at this often: its area, its size, whether it's minimised
constexpr LONGLONG kBreak = kSec * 5 / 2; // between two pictures: the repeats come every second, so the pc slept
constexpr LONGLONG kTooShort = 3 * kSec; // a size that has been there for less than this isn't a clip yet: the one before it is
constexpr LONGLONG kAwayAfter = kSec; // minimised this long: nothing is kept till it's back
constexpr LONGLONG kSettled = 2 * kSec; // a new size has to stay this long
constexpr LONGLONG kBuildEvery = 5 * kSec; // between two encoders at least
constexpr LONGLONG kDrainFor = kSec / 5; // the old encoder's last pictures are waited for this long at most
constexpr LONG kSizeSlack = 16; // pixels: less isn't worth a new encoder
constexpr LONG kLeastSide = 64; // a window smaller than this isn't a game's
constexpr int kMinimised = 8, kGone = 16; // beside the header's: the game's window is minimised, or closed
constexpr size_t kNewsMost = 4; // finished pictures left with the encoder at most before its thread wakes for them alone
constexpr int kReopensMost = 10; // times the capture couldn't be opened again, about a second apart: this recording won't come back
constexpr LONGLONG kReopenEvery = kSec / 2; // between two tries at least, whatever else wakes the thread
constexpr int kRefusalsMost = 3; // pictures the encoder failed on in a row before it's given up
constexpr LONGLONG kSilentFor = 3 * kSec, kSilentSoft = 10 * kSec; // nothing out of the encoder for this long, though it's owed: it's dead. the processor's may starve for a while in a heavy game
constexpr uint32_t kOwedMost = 16; // and at least this many pictures went in: some encoders hold a few back, and a still game sends one a second
constexpr LONGLONG kGrace = 5 * kSec; // after a start, a new encoder or a break it isn't judged for this long
constexpr DWORD kActivateMs = 5000; // windows takes a moment to hand a process's sound over
constexpr UINT kMaxSide = 4096; // the encoders' limit
constexpr uint64_t kPcmPerSec = kRate * kChannels * kBits / 8; // a second of plain sound
constexpr LONGLONG kGovernEvery = kSec; // the governor looks at how full the pc is this often, on the encoder's thread
constexpr int kLeastFps = 30; // it halves the rate down to this, never below
constexpr double kLeanBits = 0.7; // its last step: this much of the mean bitrate, where the encoder lets that change on the way
constexpr double kHeldShare = 0.05; // pictures that found no free surface, of those due in that second: more and the encoder is behind
constexpr LONGLONG kLagMost = kSec / 5; // a picture this long from going into the encoder to coming out is late,
constexpr LONGLONG kLagPictures = 8; // unless it's within this many pictures' time: some encoders keep a few back anyway
constexpr double kConvertShare = 0.5; // the gpu's conversion of one picture taking more of a picture's time than this: the card is full
constexpr uint32_t kTimeEvery = 16; // pictures between two timed conversions
constexpr uint64_t kMemLow = 200ull << 20; // free memory under this, on a small pc or one running out: full
constexpr double kCardFull = 0.95; // the card's 3d engine busy this much of a second: the game waits on it, and every bit of ours is the game's
constexpr double kCardRoom = 0.85; // under this the card has room again: only then a step back up, so a game that fills it never sees it flap
constexpr double kOursMatters = 0.03; // our part of that engine: under this, fewer pictures would spare a strong card next to nothing
constexpr size_t kFedKept = 32; // pictures in the encoder whose time of going in is remembered
enum { kSaidTiming = 1, kSaidBudget = 2, kSaidCard = 4, kSaidBits = 8, kSaidFixedBits = 16, kSaidLoad = 32 }; // the governor's fallbacks, each told once
constexpr WAVEFORMATEX kSoundFormat{WAVE_FORMAT_PCM, (WORD)kChannels, kRate, (DWORD)kPcmPerSec, (WORD)(kChannels * kBits / 8), (WORD)kBits, 0};

LONGLONG Now() { // the same clock windows stamps the sound with
    static const LONGLONG freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f.QuadPart; }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (LONGLONG)((double)c.QuadPart * kSec / freq);
}

std::atomic<bool> tooSlow{false}; // this pc couldn't encode its pictures in time: the next recording is smaller

bool MayUseHardware() { // a test build without it goes the way of a pc that has no encoder
#ifdef CLIP_FORCE_CPU
    return false;
#else
    return true;
#endif
}

bool FailsNow([[maybe_unused]] uint32_t fed) { // a test build whose encoder gives up after that many pictures, to see the recording come back
#ifdef CLIP_FAIL_AFTER
    return fed >= CLIP_FAIL_AFTER;
#else
    return false;
#endif
}

ULONG Holders(IUnknown* p) { // how many hold it, the one asking included
    p->AddRef();
    return p->Release();
}

int FramesKept() { return mem::Now() >= mem::Small ? kFramesSmall : kFramesKept; }

bool MemoryShort() { // the governor's look at memory: a small pc, or one running out, with little left right now
    const uint64_t avail = mem::Avail();
    return mem::Now() >= mem::Small && avail && avail < kMemLow;
}

bool SavingPower() { // windows' battery saver is on
    SYSTEM_POWER_STATUS s{};
    return GetSystemPowerStatus(&s) && (s.SystemStatusFlag & SYSTEM_STATUS_FLAG_POWER_SAVING_ON);
}

struct Refresh { // the screen a window is on, in 100 ns a refresh
    double mode = kSec / kPlainHz; // as its mode says, whole hertz
    double measured = 0; // as windows measures it, 0: not known, it's only told for the main screen
};

Refresh RefreshOf(HWND w) {
    Refresh r;
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST), &mi)) return r;
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1) r.mode = (double)kSec / dm.dmDisplayFrequency; // 0 and 1 mean the hardware's default
    LARGE_INTEGER f{};
    DWM_TIMING_INFO ti{};
    ti.cbSize = sizeof(ti);
    if ((mi.dwFlags & MONITORINFOF_PRIMARY) && QueryPerformanceFrequency(&f) && SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &ti))) r.measured = (double)ti.qpcRefreshPeriod * kSec / (double)f.QuadPart;
    return r;
}

double GridPeriod(const Refresh& r, int fps) { // between two of the clip's pictures
    const double period = (double)kSec / (std::max)(fps, 1);
    if (r.measured <= 0) return period;
    const double whole = std::round(period / r.measured) * r.measured; // as many refreshes as fit best
    return std::abs(whole - period) <= period * kNearRate ? whole : period;
}

LONGLONG MinInterval(const Refresh& r, int fps) { // what windows may leave out: never below twice the clip's rate, and set between two refreshes so wobble doesn't decide
    const double k = std::floor((double)kSec / (std::max)(fps, 1) / 2 / r.mode + kHalfSlack);
    return k < 1 ? kMinInterval : (std::max)(kMinInterval, (LONGLONG)((k - 0.5) * r.mode));
}

void LetFaster(const WGC::GraphicsCaptureSession& s, LONGLONG interval) { // windows 11 24h2 and later hold pictures back on their own, about a 60th apart: at 60 hz a hair of wobble then loses many
    try {
        if (winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(L"Windows.Graphics.Capture.GraphicsCaptureSession", L"MinUpdateInterval")) s.MinUpdateInterval(winrt::Windows::Foundation::TimeSpan{interval});
    } catch (...) { // windows' own pace, then
    }
}

SIZE ClientOf(HWND w) {
    RECT rc{};
    GetClientRect(w, &rc);
    return {rc.right, rc.bottom};
}

bool TooSmall(SIZE s) { return (std::min)(s.cx, s.cy) < kLeastSide; }

bool Apart(SIZE a, SIZE b) { return std::abs(a.cx - b.cx) > kSizeSlack || std::abs(a.cy - b.cy) > kSizeSlack; }

SIZE Target(SIZE game, int tallest) { // the clip's size for a game's. tallest: 0 as it is
    UINT w = (UINT)(std::max)(game.cx, 2L), h = (UINT)(std::max)(game.cy, 2L);
    if (tallest > 0 && h > (UINT)tallest) w = (UINT)((double)w * tallest / h), h = (UINT)tallest; // scaled down, never up
    const double fit = (std::min)(1.0, (double)kMaxSide / (std::max)(w, h));
    return {(LONG)(std::max)((UINT)(w * fit) & ~1u, 2u), (LONG)(std::max)((UINT)(h * fit) & ~1u, 2u)}; // nv12 halves both sides
}

RECT CropOf(HWND w) { // the game's own area within its window's picture: less the frame and the title bar. empty: not known
    RECT frame{}, client{};
    POINT origin{0, 0};
    if (!w || FAILED(DwmGetWindowAttribute(w, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame))) || !GetClientRect(w, &client) || !ClientToScreen(w, &origin)) return {};
    return {origin.x - frame.left, origin.y - frame.top, origin.x - frame.left + client.right, origin.y - frame.top + client.bottom};
}

struct Shot { // one window being captured
    HWND window = nullptr;
    WGC::GraphicsCaptureItem item{nullptr};
    WGC::Direct3D11CaptureFramePool pool{nullptr};
    WGC::GraphicsCaptureSession session{nullptr};
    winrt::event_token arrived{}, closed{};
    winrt::Windows::Graphics::SizeInt32 poolSize{}, seenSize{}; // the capture's buffers; the window as last seen
    RECT crop{}; // the game's area within the captured frame
    Refresh refresh; // the screen it's on
    LONGLONG since = 0; // when it was opened: nothing it hands over is older
    std::shared_ptr<std::atomic<bool>> alive; // false once the window is gone; null: not being captured
    bool Alive() const { return !alive || *alive; }
};

void CloseShot(const Shot& s) {
    try {
        if (s.pool) s.pool.FrameArrived(s.arrived), s.pool.Close();
        if (s.item) s.item.Closed(s.closed);
        if (s.session) s.session.Close();
    } catch (...) {
    }
}

struct Card { // the graphics card it's recorded on
    LUID id{};
    UINT vendor = 0;
    bool light = false; // the small one inside an intel processor: it shares memory and power with the game
};

Card Describe(IDXGIAdapter* a) {
    DXGI_ADAPTER_DESC d{};
    if (!a || FAILED(a->GetDesc(&d))) return {};
    return {d.AdapterLuid, d.VendorId, d.VendorId == kIntel && d.DedicatedVideoMemory < kOwnMemory};
}

std::vector<ComPtr<IDXGIAdapter1>> CardsFor(HMONITOR mon) { // the real ones, the one showing the game first: its pictures are already there. never empty: null stands for windows' own choice
    std::vector<ComPtr<IDXGIAdapter1>> cards;
    ComPtr<IDXGIFactory1> factory;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        ComPtr<IDXGIAdapter1> a;
        for (UINT i = 0; SUCCEEDED(factory->EnumAdapters1(i, &a)); ++i, a.Reset()) {
            DXGI_ADAPTER_DESC1 d{};
            a->GetDesc1(&d);
            if ((d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) || std::none_of(std::begin(kVendors), std::end(kVendors), [&](UINT v) { return v == d.VendorId; })) continue; // a virtual display or the basic driver: no encoder, slow copies
            bool shows = false;
            ComPtr<IDXGIOutput> o;
            for (UINT j = 0; !shows && SUCCEEDED(a->EnumOutputs(j, &o)); ++j, o.Reset()) {
                DXGI_OUTPUT_DESC od{};
                shows = SUCCEEDED(o->GetDesc(&od)) && od.Monitor == mon;
            }
            cards.insert(shows ? cards.begin() : cards.end(), a);
        }
    }
    if (cards.empty()) cards.emplace_back();
    return cards;
}

struct Learned { // about one card's encoder, for as long as the app runs
    struct Proof {
        UINT width = 0, height = 0;
        int fps = 0, settings = 0;
        bool operator==(const Proof&) const = default;
    };
    LUID card{};
    int settings = kPeak; // the best of them that works
    bool byCount = false; // it makes no keyframe when asked: every so many pictures, then
    std::vector<Proof> proven; // a picture came out of it like this: not tried again at every game
};

std::mutex learnedMu;
std::vector<Learned> learned;

Learned& LearnedOf(const LUID& id) { // learnedMu held
    for (Learned& l : learned)
        if (l.card.LowPart == id.LowPart && l.card.HighPart == id.HighPart) return l;
    Learned& l = learned.emplace_back();
    l.card = id;
    return l;
}

std::vector<ComPtr<IMFActivate>> Encoders(bool hw, const Card& card) { // the h.264 ones: that card's, or the processor's
    const MFT_REGISTER_TYPE_INFO in{MFMediaType_Video, MFVideoFormat_NV12}, out{MFMediaType_Video, MFVideoFormat_H264};
    const UINT32 flags = (hw ? MFT_ENUM_FLAG_HARDWARE : MFT_ENUM_FLAG_SYNCMFT) | MFT_ENUM_FLAG_SORTANDFILTER;
    std::vector<ComPtr<IMFActivate>> list;
    IMFActivate** found = nullptr;
    UINT32 count = 0;
    auto take = [&] {
        for (UINT32 i = 0; i < count; ++i) list.emplace_back().Attach(found[i]);
        CoTaskMemFree(found);
        found = nullptr, count = 0;
    };
    if (hw) { // by the card itself, where windows can: two cards of one maker look the same otherwise
        static const auto onCard = reinterpret_cast<decltype(&MFTEnum2)>(GetProcAddress(GetModuleHandleW(L"mfplat.dll"), "MFTEnum2")); // not in the first windows 10
        ComPtr<IMFAttributes> which;
        if (onCard && SUCCEEDED(MFCreateAttributes(&which, 1)) && SUCCEEDED(which->SetBlob(MFT_ENUM_ADAPTER_LUID, reinterpret_cast<const UINT8*>(&card.id), sizeof(card.id))) &&
            SUCCEEDED(onCard(MFT_CATEGORY_VIDEO_ENCODER, flags, &in, &out, which.Get(), &found, &count)))
            take();
        if (!list.empty()) return list;
        found = nullptr, count = 0;
    }
    if (SUCCEEDED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, flags, &in, &out, &found, &count))) take();
    if (!hw) return list;
    std::erase_if(list, [&](const ComPtr<IMFActivate>& a) { // another maker's can't read this card's pictures
        constexpr wchar_t kPrefix[] = L"VEN_";
        constexpr size_t kPrefixLen = std::size(kPrefix) - 1;
        wchar_t maker[32] = {};
        if (FAILED(a->GetString(MFT_ENUM_HARDWARE_VENDOR_ID_Attribute, maker, (UINT32)std::size(maker), nullptr))) return false;
        return _wcsnicmp(maker, kPrefix, kPrefixLen) == 0 && wcstoul(maker + kPrefixLen, nullptr, 16) != card.vendor;
    });
    return list;
}

ComPtr<IMFMediaBuffer> Wrapped(ID3D11Texture2D* tex) { // a surface as the encoder takes it. null: it can't be
    ComPtr<IMFMediaBuffer> buf;
    ComPtr<IMF2DBuffer> flat;
    DWORD len = 0;
    if (FAILED(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), tex, 0, FALSE, &buf))) return nullptr;
    if (SUCCEEDED(buf.As(&flat)) && SUCCEEDED(flat->GetContiguousLength(&len))) buf->SetCurrentLength(len);
    return buf;
}

bool Knows(ICodecAPI* c, const GUID& key) { return c && c->IsSupported(&key) == S_OK; }

bool Tell(ICodecAPI* c, const GUID& key, UINT32 v, VARTYPE vt) {
    if (!c) return false;
    VARIANT var;
    VariantInit(&var);
    var.vt = vt;
    if (vt == VT_BOOL) var.boolVal = v ? VARIANT_TRUE : VARIANT_FALSE;
    else var.ulVal = v;
    return SUCCEEDED(c->SetValue(&key, &var));
}

int64_t Read(ICodecAPI* c, const GUID& key) { // what it took, -1: it doesn't say
    VARIANT v;
    VariantInit(&v);
    if (!c || FAILED(c->GetValue(&key, &v))) return -1;
    int64_t got = -1;
    if (v.vt == VT_BOOL) got = v.boolVal ? 1 : 0;
    else if (v.vt == VT_UI4) got = (int64_t)v.ulVal;
    else if (v.vt == VT_I4) got = (int64_t)v.lVal;
    else if (v.vt == VT_UI8) got = (int64_t)v.ullVal;
    VariantClear(&v);
    return got;
}

void Label(IMFMediaType* t, bool on) { // which colours the numbers stand for, as Convert makes them: without it a player has to guess
    if (!on) {
        t->DeleteItem(MF_MT_VIDEO_PRIMARIES), t->DeleteItem(MF_MT_TRANSFER_FUNCTION);
        t->DeleteItem(MF_MT_YUV_MATRIX), t->DeleteItem(MF_MT_VIDEO_NOMINAL_RANGE);
        return;
    }
    t->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    t->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
    t->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    t->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
}

struct Format { // what one encoder made its pictures as
    UINT width = 0, height = 0, bitrate = 0;
    int fps = 60;
    std::vector<BYTE> header;
};

bool Joins(const Format& a, const Format& b) { return &a == &b || (a.width == b.width && a.height == b.height && !a.header.empty() && a.header == b.header); } // one clip can hold both

struct Run { // pictures of one encoder with no break in between
    int id = 0;
    LONGLONG lost = 0; // the time cut out before it since the start: while the pc slept or nobody saw the game
    std::shared_ptr<const Format> format;
};

struct Packet { // a picture's bytes are in the ring; this says where
    uint64_t pos = 0;
    uint32_t len = 0;
    LONGLONG at = 0, dur = 0; // now() clock
    bool key = false;
    int run = 0; // which one it belongs to
};

struct Group { // pictures from one keyframe to the next. once another begins it never changes again, so a save shares it and reads it without a lock
    std::vector<Packet> pics; // never empty
};

struct Sound { // a chunk of sound kept: in the ring, unless it was silence
    LONGLONG at = 0; // its first frame by windows' own stamps, as they came: a save fits the device's clock to them
    uint64_t pos = 0; // silence has one too: nothing from before it is needed for it
    uint32_t frames = 0;
    bool silent = false;
    bool fresh = false; // a real gap before it: it doesn't go on from the one before
    LONGLONG End() const { return at + (LONGLONG)frames * kSec / kRate; }
};

std::vector<BYTE> SequenceHeader(const std::vector<BYTE>& frame) { // h.264's sps and pps out of a keyframe, start codes and all, when the encoder doesn't say
    std::vector<BYTE> out;
    size_t i = 0, n = frame.size();
    auto start = [&](size_t at) { return at + 3 <= n && frame[at] == 0 && frame[at + 1] == 0 && (frame[at + 2] == 1 || (at + 4 <= n && frame[at + 2] == 0 && frame[at + 3] == 1)); };
    while (i < n && !start(i)) ++i;
    while (i < n) {
        size_t head = frame[i + 2] == 1 ? 3 : 4, j = i + head;
        while (j < n && !start(j)) ++j;
        if (i + head < n) {
            int type = frame[i + head] & 0x1F;
            if (type == 7 || type == 8) out.insert(out.end(), frame.begin() + (ptrdiff_t)i, frame.begin() + (ptrdiff_t)j);
        }
        i = j;
    }
    return out;
}

class Activation : public winrt::implements<Activation, IActivateAudioInterfaceCompletionHandler> { // windows hands the loopback over on another thread
public:
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    AUDIOCLIENT_ACTIVATION_PARAMS params{}; // here, so they last as long as windows may read them
    ~Activation() { CloseHandle(done); }
    STDMETHODIMP ActivateCompleted(IActivateAudioInterfaceAsyncOperation*) override {
        SetEvent(done);
        return S_OK;
    }
};

class MicWatch : public winrt::implements<MicWatch, IMMNotificationClient> { // windows tells of microphones coming, going and becoming the default, on a thread of its own: it only notes it and wakes the microphone's thread
public:
    std::atomic<bool> moved{false};
    explicit MicWatch(HANDLE wake) {
        if (!DuplicateHandle(GetCurrentProcess(), wake, GetCurrentProcess(), &turn, 0, FALSE, DUPLICATE_SAME_ACCESS)) turn = nullptr; // its own: a late call never finds it closed
    }
    ~MicWatch() {
        if (turn) CloseHandle(turn);
    }
    STDMETHODIMP OnDeviceStateChanged(LPCWSTR, DWORD) override { return Note(); }
    STDMETHODIMP OnDeviceAdded(LPCWSTR) override { return Note(); }
    STDMETHODIMP OnDeviceRemoved(LPCWSTR) override { return Note(); }
    STDMETHODIMP OnDefaultDeviceChanged(EDataFlow flow, ERole, LPCWSTR) override { return flow == eCapture ? Note() : S_OK; }
    STDMETHODIMP OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

private:
    HRESULT Note() {
        moved = true;
        if (turn) SetEvent(turn);
        return S_OK;
    }
    HANDLE turn = nullptr;
};

void Trace(const wchar_t* step, HRESULT hr) { // a sound that failed leaves a trace
    wchar_t line[256];
    swprintf_s(line, L"[clip] sound: %s (0x%08lx)\n", step, (unsigned long)hr);
    OutputDebugStringW(line);
}

std::wstring FolderOf(DWORD pid) { // where the process's program lies, lowercase with its last backslash. empty: it can't be asked
    std::wstring dir;
    const HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return dir;
    wchar_t path[MAX_PATH * 2];
    DWORD n = (DWORD)std::size(path);
    if (QueryFullProcessImageNameW(p, 0, path, &n)) {
        dir.assign(path, n);
        dir.erase(dir.find_last_of(L'\\') + 1);
        CharLowerBuffW(dir.data(), (DWORD)dir.size());
    }
    CloseHandle(p);
    return dir;
}

ULONGLONG BornOf(DWORD pid) { // when the process began, 0: it can't be asked
    const HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return 0;
    FILETIME made{}, ended{}, kernel{}, user{};
    const ULONGLONG at = GetProcessTimes(p, &made, &ended, &kernel, &user) ? ((ULONGLONG)made.dwHighDateTime << 32 | made.dwLowDateTime) : 0;
    CloseHandle(p);
    return at;
}

bool SharedFolder(const std::wstring& dir) { // a drive's root or windows' own: its starters run many other apps, and their whole tree would be heard (a store app's frame host under the com launcher)
    if (std::count(dir.begin(), dir.end(), L'\\') < 2) return true;
    wchar_t win[MAX_PATH] = {};
    const UINT n = GetWindowsDirectoryW(win, (UINT)std::size(win));
    if (!n || n >= std::size(win)) return false;
    std::wstring root(win, n);
    if (root.back() != L'\\') root += L'\\';
    CharLowerBuffW(root.data(), (DWORD)root.size());
    return dir.compare(0, root.size(), root) == 0;
}

DWORD SoundTarget(HWND w) { // whose sound the game's is: the window's process, or its highest starter still inside the game's folder. 0: no process
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    const std::wstring dir = pid ? FolderOf(pid) : std::wstring();
    ULONGLONG born = pid ? BornOf(pid) : 0;
    if (dir.empty() || !born || SharedFolder(dir)) return pid;
    const HANDLE all = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (all == INVALID_HANDLE_VALUE) return pid;
    std::vector<std::pair<DWORD, DWORD>> parents; // a process and its parent
    PROCESSENTRY32W e{};
    e.dwSize = sizeof(e);
    for (BOOL more = Process32FirstW(all, &e); more; more = Process32NextW(all, &e)) parents.emplace_back(e.th32ProcessID, e.th32ParentProcessID);
    CloseHandle(all);
    for (int i = 0; i < kParentsMost; ++i) {
        const auto it = std::find_if(parents.begin(), parents.end(), [&](const auto& p) { return p.first == pid; });
        const DWORD up = it == parents.end() ? 0 : it->second;
        if (!up || up == pid) break;
        const std::wstring upDir = FolderOf(up);
        const ULONGLONG upBorn = BornOf(up);
        if (upDir.empty() || upDir.compare(0, dir.size(), dir) != 0 || !upBorn || upBorn >= born) break; // outside the folder, or a newer process that took a gone parent's number
        pid = up, born = upBorn;
    }
    return pid;
}

constexpr PROPERTYKEY kEnumeratorKey = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 24}; // PKEY_Device_EnumeratorName, without the functiondiscoverykeys header

bool Headset(IMMDevice* d) { // a bluetooth microphone: opening it turns the headset to its call mode, and the game's sound in it goes thin
    ComPtr<IPropertyStore> props;
    PROPVARIANT v;
    PropVariantInit(&v);
    bool bt = false;
    if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, &props)) && SUCCEEDED(props->GetValue(kEnumeratorKey, &v)) && v.vt == VT_LPWSTR && v.pwszVal) bt = _wcsnicmp(v.pwszVal, L"BTH", 3) == 0; // bthenum, bthhfenum, bthledevice
    PropVariantClear(&v);
    return bt;
}

bool InUse(IMMDevice* d) { // another app has this microphone open and running: the headset is in its call mode already
    ComPtr<IAudioSessionManager2> sessions;
    ComPtr<IAudioSessionEnumerator> list;
    int count = 0;
    if (FAILED(d->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(sessions.GetAddressOf()))) || FAILED(sessions->GetSessionEnumerator(&list)) || FAILED(list->GetCount(&count))) return false;
    for (int i = 0; i < count; ++i) {
        ComPtr<IAudioSessionControl> one;
        ComPtr<IAudioSessionControl2> two;
        AudioSessionState state = AudioSessionStateInactive;
        DWORD pid = 0;
        if (FAILED(list->GetSession(i, &one)) || FAILED(one.As(&two)) || FAILED(two->GetState(&state)) || state != AudioSessionStateActive) continue;
        two->GetProcessId(&pid); // a session of several processes says so and leaves it 0
        if (pid != GetCurrentProcessId()) return true;
    }
    return false;
}

void FullSpeed() { // the app runs in windows' efficiency mode, which would leave this thread on a slow clock when a game fills the pc. older windows says no: fine
    THREAD_POWER_THROTTLING_STATE speed{THREAD_POWER_THROTTLING_CURRENT_VERSION, THREAD_POWER_THROTTLING_EXECUTION_SPEED, 0};
    SetThreadInformation(GetCurrentThread(), ThreadPowerThrottling, &speed, sizeof(speed));
    MEMORY_PRIORITY_INFORMATION memory{MEMORY_PRIORITY_NORMAL};
    SetThreadInformation(GetCurrentThread(), ThreadMemoryPriority, &memory, sizeof(memory));
}

struct Desk { // the saves of the whole app: one goes on after its recorder is gone
    std::mutex mu; // never held for the disk: the ui thread takes it too
    std::condition_variable news;
    int underway = 0, held = 0; // being written; failed and kept for another try
    uint32_t again = 0, letGo = 0; // go up as those are to be tried again, or given up
    struct Saved {
        std::wstring file;
        double secs = 0; // how long it really is
        bool mute = false; // the game gave no sound
    };
    std::deque<Saved> lengths; // the newest clips
    std::mutex nameMu; // held while the disk is asked whether a name is free
    std::vector<std::wstring> names; // of files not there yet, so no two saves pick the same
};

Desk& Saves() {
    static Desk* const desk = new Desk; // never taken down: a save may outlast everything else as the app goes
    return *desk;
}

void ForgetHeld() { // memory runs out: the clips that couldn't be written go
    Desk& d = Saves();
    {
        std::lock_guard<std::mutex> lock(d.mu);
        ++d.letGo;
    }
    d.news.notify_all();
}

struct Arrivals { // windows tells of new pictures on a thread of its own, perhaps once more after the recorder is gone: shared, so that's harmless
    const HANDLE ready = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::atomic<uint32_t> count{0};
    std::atomic<bool> turn{true}; // something other than a picture happened: the encoder's thread looks at how things stand
    std::atomic<LONGLONG> since{0}; // when the first one nobody woke for came, 0: none
    Arrivals() = default;
    Arrivals(const Arrivals&) = delete;
    Arrivals& operator=(const Arrivals&) = delete;
    ~Arrivals() { CloseHandle(ready); }
};

struct Returns { // which surfaces the encoder still holds
    std::atomic<int> out[kSurfacesMax]{}; // samples on their way, for each: a picture sent twice is out twice
    std::atomic<uint32_t> back{0}; // samples given back since the start
};

class SlotBack : public winrt::implements<SlotBack, IMFAsyncCallback> { // called when the encoder lets go of a sample of one surface
public:
    SlotBack(std::shared_ptr<Returns> to, int which, DWORD on) : returns(std::move(to)), slot(which), workQueue(on) {}
    STDMETHODIMP GetParameters(DWORD* flags, DWORD* on) override {
        if (!workQueue) return E_NOTIMPL;
        *flags = 0, *on = workQueue;
        return S_OK;
    }
    STDMETHODIMP Invoke(IMFAsyncResult*) override {
        --returns->out[slot], ++returns->back;
        return S_OK;
    }

private:
    const std::shared_ptr<Returns> returns;
    const int slot;
    const DWORD workQueue;
};

class EncoderNews : public winrt::implements<EncoderNews, IMFAsyncCallback> { // the encoder's events as they happen, gathered for its thread. nothing of the recorder's is touched: the last call may come after it's gone
public:
    const HANDLE ready = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    EncoderNews(IMFMediaEventGenerator* of, DWORD on) : from(of), workQueue(on) {}
    ~EncoderNews() { CloseHandle(ready); }
    bool Listen() { return SUCCEEDED(from->BeginGetEvent(this, nullptr)); }
    bool Quiet(bool hungry) { // before sleeping: whether pictures wait for the encoder to ask. if none do, its news wakes nobody and is read with the next picture: one wake for both. false: there's news already
        std::lock_guard<std::mutex> lock(mu);
        wanted = hungry;
        return !hungry || types.empty();
    }
    bool Take(std::vector<MediaEventType>& into) { // false: the encoder failed, nothing more will come
        std::lock_guard<std::mutex> lock(mu);
        into.clear();
        into.swap(types);
        return !failed;
    }
    void Close() { // after the encoder is shut down: no call reaches for it any more
        std::unique_lock<std::mutex> lock(mu);
        from.Reset();
        done.wait_for(lock, std::chrono::milliseconds(kLastCallMs), [this] { return inside == 0; });
    }
    STDMETHODIMP GetParameters(DWORD* flags, DWORD* on) override {
        if (!workQueue) return E_NOTIMPL;
        *flags = 0, *on = workQueue;
        return S_OK;
    }
    STDMETHODIMP Invoke(IMFAsyncResult* result) override {
        ComPtr<IMFMediaEventGenerator> source;
        {
            std::lock_guard<std::mutex> lock(mu);
            if (!from) return S_OK;
            source = from, ++inside;
        }
        ComPtr<IMFMediaEvent> ev;
        MediaEventType type = MEUnknown;
        bool tell = true;
        bool ok = SUCCEEDED(source->EndGetEvent(result, &ev)) && ev && SUCCEEDED(ev->GetType(&type)) && type != MEError;
        if (ok) {
            std::lock_guard<std::mutex> lock(mu);
            types.push_back(type); // before asking for the next one, so they stay in order
            tell = wanted || (type != METransformNeedInput && type != METransformHaveOutput) || types.size() >= kNewsMost;
        }
        ok = ok && SUCCEEDED(source->BeginGetEvent(this, nullptr));
        source.Reset();
        {
            std::lock_guard<std::mutex> lock(mu);
            failed = failed || !ok;
            --inside;
        }
        done.notify_all();
        if (tell || !ok) SetEvent(ready);
        return S_OK;
    }

private:
    std::mutex mu;
    std::condition_variable done;
    ComPtr<IMFMediaEventGenerator> from;
    std::vector<MediaEventType> types;
    int inside = 0; // calls busy with the encoder right now
    bool failed = false;
    bool wanted = true; // pictures wait, or nothing is recorded: whatever the encoder says is news
    const DWORD workQueue;
};

struct Source { // a sound being kept: the game's, or the microphone's
    std::mutex mu; // its thread's, and a save's that fetches the last of it
    ComPtr<IAudioCaptureClient> from; // null: not running
    std::vector<int16_t> pcm; // the tenth of a second being filled, interleaved
    LONGLONG at = 0; // when that starts
    uint32_t frames = 0; // in it so far
    bool loud = false; // anything in it but silence
    bool startsFresh = false; // it begins after a real gap
    bool fresh = true; // the next one does
    LONGLONG end = 0; // where windows' stamps say the next bit should start, 0: nothing yet to follow on from
    HRESULT broke = S_OK; // what windows said when a fetch failed: the stream is gone and is opened again
    LONGLONG due = 0; // when windows' next one should start by its own stamps, 0: none came yet
    int holes = 0; // times it didn't, by a little
    bool calm = true; // fetched now and then; false: whenever there is some
    std::atomic<int> want{0}; // 0 none; the game's sound: 1 its own, 2 everything but astraeus'; the microphone: 1
    std::atomic<bool> look{false}; // the game moved to another window, or another microphone was picked: whose sound it is, is looked at again
    std::atomic<bool> open{false}, heard{false}, headset{false}; // what Heard tells
    std::atomic<HRESULT> hr{S_OK};
    HRESULT told = S_OK; // its thread's: the failure last written to the debug output
    const HANDLE turn = CreateEventW(nullptr, FALSE, FALSE, nullptr); // that changed, or there's something to record again, or no more
    std::deque<Sound> kept; // under keepMu, not mu, as the next
    uint64_t keptFrames = 0; // in it: by this and not by the clock, or a night's sleep would push out everything from before it
    Source() = default;
    Source(const Source&) = delete;
    Source& operator=(const Source&) = delete;
    ~Source() { CloseHandle(turn); }
};

struct Picture { // one waiting for the encoder
    int slot = 0;
    LONGLONG at = 0; // when it's shown in the clip
    bool again = false; // the last one sent once more
};

struct Copy { // a picture on its way back from the gpu, for the processor to encode
    ComPtr<ID3D11Texture2D> tex;
    LONGLONG at = 0; // when it's shown in the clip
};

struct Memory { // and one that has arrived, used again and again
    ComPtr<IMFSample> sample;
    ComPtr<IMFMediaBuffer> buf;
};

class Impl final : public Recorder {
public:
    Impl(const Options& o) : opt(o), asked(o), tried(o), keepSecs(o.keepSecs) {}
    ~Impl() override {
        Stop();
        CloseHandle(stopEvent);
        CloseHandle(softReady);
    }

    bool Begin(HWND game, DWORD pid, std::wstring& why, Trouble& kind);
    void Pause(bool on) override;
    bool Paused() const override { return paused; }
    bool Follow(HWND w) override;
    void Suspend(int why, bool on) override {
        if (!stop) Away(why, on);
    }
    void Change(const Options& o) override;
    void Finish() override;
    bool Alive() const override { return !stop && !(away & kGone); }
    size_t Bytes() const override;
    bool OnDisk() const override { return ring->OnDisk(); }
    double Room() const override { return ring->Seconds(); }
    void LowMemory() override { ring->Spill(), ForgetHeld(); }
    double Seconds() const override;
    double Length(int secs) const override;
    bool Lost() const override { return failed || stuck || ring->Broken(); }
    State Health() const override;
    bool HardwareEncoder() const override { return hardware; }
    Stats Counts() const override;
    Setup Encoder() const override {
        std::lock_guard<std::mutex> lock(madeMu);
        return made;
    }
    Ease Eased() const override { return {easedFps.load(), lighter.load()}; }
    bool Strained() const override { return strained; }
    Hearing Hears() const override {
        Hearing h;
        h.game = {gameSound.open, gameSound.heard, gameSound.hr}, h.mic = {micSound.open, micSound.heard, micSound.hr};
        h.headset = micSound.headset;
        return h;
    }
    void Save(int secs, int after, const std::wstring& path, HWND notify, UINT msg) override;

private:
    enum class Opened { Yes, Unfit, None }; // none: there are no more of them
    enum class Fit { Taken, NoSize, NoRate }; // the encoder takes the types and settings; not this size or rate; not these settings
    bool MakeDevice(IDXGIAdapter1* pick);
    void Size(SIZE game, int tallest);
    void SetFps(int fps);
    int Tallest(int asks, bool hw) const;
    bool Build(SIZE game, bool hw, bool cpu, bool prove, std::wstring& why);
    void DropSurfaces();
    void Rebuild(SIZE game);
    void StartEncoding();
    void EndEncoding(bool whole);
    void Drain();
    uint64_t PerSec() const;
    void TakeChange();
    void Turn();
    void Away(int why, bool on);
    bool Rest(LONGLONG now);
    bool Open(HWND w, Shot Impl::*as);
    void CloseCapture();
    void Reopen();
    WGC::Direct3D11CaptureFrame NextFrame(Shot& s);
    bool TakePicture();
    void KeepPicture(const WGC::Direct3D11CaptureFrame& frame);
    void Queue(int slot, int64_t tick);
    void HoldStill();
    void Owe() {
        if (owed++ == 0) owedSince = Now();
    }
    bool MakeTexture(ComPtr<ID3D11Texture2D>& tex);
    bool MakeSurface(int slot) { return MakeTexture(surfaces[slot]); }
    int FreeSlot();
    LONGLONG Period() const { return kSec / (std::max)(FpsNow(), 1); } // between two of the clip's pictures as it records now
    bool MakeEncoder(SIZE game, bool hw, bool prove);
    bool Settle(SIZE game, bool hw, UINT32 which, int fps, bool prove);
    Opened OpenEncoder(bool hw, UINT32 which);
    Fit SetTypes(bool hw, int settings);
    bool Proves();
    void Doubt();
    void EncodeLoop();
    DWORD WaitMs() const;
    void Look(LONGLONG now);
    bool Convert(ID3D11Texture2D* src, UINT cw, UINT ch, int slot);
    void CopyOut(LONGLONG at);
    void ReadBack();
    bool Fill(Memory& m, const D3D11_MAPPED_SUBRESOURCE& from, LONGLONG at);
    void SoftLoop();
    void Judge(LONGLONG took);
    int SoftFps(int step) const { return (std::min)(opt.fps, kSoftFps[step]); }
    int FpsNow() const { return hardware ? (std::max)(opt.fps >> halved, (std::min)(opt.fps, kLeastFps)) : SoftFps(softStep); } // what the clip keeps right now
    int HalvesMost() const; // even halves of the rate the governor may take
    void Govern(LONGLONG now);
    void Steer();
    bool StartTiming();
    void EndTiming();
    void ReadTiming();
    bool OverBudget();
    void Through(LONGLONG at);
    void Say(uint32_t what, const wchar_t* step, HRESULT hr);
    ComPtr<IMFSample> MakeSample(const Picture& p);
    void Feed(const Picture& p);
    void Give(IMFSample* sample, LONGLONG at);
    void Send();
    void Listen();
    void TakeNews();
    void Heard(MediaEventType type);
    void CloseEncoder();
    HRESULT PullOutput(ComPtr<IMFSample>& got);
    HRESULT TakeOutput();
    void LetThrough(LONGLONG end);
    void Keep(Packet&& p);
    const Run& RunOf(int id) const { return runs[(size_t)(id - runs.front().id)]; } // keepMu held, as for the next two
    LONGLONG Closed(const Packet& p) const; // when it's shown with the breaks before it cut out
    const Packet& Newest() const { return video.back()->pics.back(); } // there has to be one
    struct Range { // of the groups kept; last is one past the end
        size_t first = 0, last = 0;
        size_t count = 0; // of the last one's pictures
    };
    Range Pick(LONGLONG span, LONGLONG end) const;
    void StartSounds();
    void SoundLoop(Source& s);
    HRESULT OpenGameSound(int which, DWORD pid, HANDLE ready, ComPtr<IAudioClient>& client);
    HRESULT MicDevice(ComPtr<IMMDevice>& device, std::wstring& id, bool& named);
    HRESULT OpenMic(HANDLE ready, ComPtr<IAudioClient>& client);
    void WatchMics(bool on);
    bool Moved(Source& s, int which, DWORD pid);
    HRESULT Hear(Source& s, int which, IAudioClient* client, IAudioCaptureClient* capture, HANDLE ready, HANDLE exited, DWORD pid);
    HRESULT Fetch(Source& s);
    void AddSound(Source& s, const BYTE* data, uint32_t frames, LONGLONG at, bool broken);
    void KeepSound(Source& s);
    void ForgetOld();
    void Stop();
    std::shared_ptr<struct Snapshot> TakeSnap(LONGLONG span, LONGLONG end); // what a save writes
    std::mutex saveMu; // for the next three
    std::condition_variable saveCv;
    int snapping = 0; // saves that haven't taken hold of what they write yet
    bool stopping = false;
    std::atomic<bool> hurry{false}; // a pause waits for them

    Options opt; // what it runs with; written by the encoder's thread with frameMu held
    Options asked, tried; // what it should run with, under frameMu; and what the newest encoder was made for, or at least tried
    std::atomic<int> keepSecs;
    std::atomic<bool> changed{false}; // asked did
    UINT width = 0, height = 0, bitrate = 0;
    SIZE built{}; // the game's size the encoder was made for
    std::atomic<bool> stop{false}, paused{false}, forceKey{false}, finishing{false};
    std::atomic<int> away{0}; // why nothing is worth recording, a bit each; what's kept stays
    std::atomic<uint32_t> epoch{0}; // goes up with each pause: what was under way then is dropped
    LONGLONG pausedAt = 0; // the ui thread's
    std::atomic<LONGLONG> breakAt{0}; // when it went on after being away: the time before it is cut out
    std::atomic<LONGLONG> keptFrom{0}; // pictures from before this aren't kept: some encoders hold one back, and it would come out after the pause
    std::atomic<bool> failed{false}, stuck{false}; // the encoder gave up; or it has kept every surface for too long
    std::atomic<uint32_t> owed{0}; // pictures kept since the encoder last gave one
    std::atomic<LONGLONG> owedSince{0}, graceUntil{0}; // when the first of them was; no judging before this
    const HANDLE stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::atomic<bool> hardware{false};

    Card card; // dev's
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11VideoDevice> vdev;
    ComPtr<ID3D11VideoContext> vctx;
    ComPtr<ID3D11VideoProcessorEnumerator> vpEnum;
    ComPtr<ID3D11VideoProcessor> vp;
    UINT vpW = 0, vpH = 0; // the size the processor was made for
    RECT vpArea{}; // what it was last told to read
    ComPtr<ID3D11VideoProcessorOutputView> outViews[kSurfacesMax]; // made once per surface, not per frame
    struct InView {
        ID3D11Texture2D* tex = nullptr; // the capture's buffer it reads
        ComPtr<ID3D11VideoProcessorInputView> view;
    };
    InView inViews[kInViews];
    int inNext = 0;
    const std::shared_ptr<Arrivals> arrivals = std::make_shared<Arrivals>(); // the game drew: the encoder's thread wakes for it
    ComPtr<ID3D11Texture2D> surfaces[kSurfacesMax];
    WGX::Direct3D11::IDirect3DDevice rtDevice{nullptr};

    // the encoder's thread alone, once it runs
    int slots = 0, nextSlot = 0, lastSlot = -1; // surfaces made; where to look for a free one first; the newest picture, kept to be sent again
    std::deque<Picture> queue; // converted, in order, waiting for the encoder to ask
    LONGLONG lastAt = 0; // when the newest is shown, 0: nothing a hole could be filled from
    LONGLONG lastQueued = 0, fullSince = 0; // when the newest was queued; since when no surface is free
    std::shared_ptr<Returns> returns = std::make_shared<Returns>();
    uint32_t trackFrom = 0; // pictures that came out before this encoder's first
    winrt::com_ptr<SlotBack> slotBacks[kSurfacesMax];
    winrt::com_ptr<EncoderNews> news; // null: the encoder is asked instead
    std::vector<MediaEventType> heard;
    bool tracked = false; // the encoder says when it's done with a surface
    DWORD workQueue = 0; // media foundation's own thread with media scheduling, for the encoder's calls; 0: its plain one
    LONGLONG lookedAt = 0, iconicSince = 0; // when the game's window was last looked at; since when it's minimised, 0: it isn't
    SIZE wish{}, refused{}; // the size the game seems to have now; one no encoder could be had for
    LONGLONG wishSince = 0, builtAt = 0; // since when, 0: the encoder fits; when it was last made anew
    bool resting = false; // nothing is recorded: paused, or nobody sees the game
    LONGLONG restedAt = 0;
    int reopens = 0; // tries to open the capture again that failed in a row
    LONGLONG reopenedAt = 0; // the last one
    uint32_t seenEpoch = 0;
    bool drained = false; // the encoder has nothing left
    int capped = 0; // the encoder only took pictures this tall at most, 0: as asked
    LONGLONG muteSince = 0; // since when something should have come out of it
    uint32_t fedFrom = 0; // pictures fed before this encoder's first

    // the processor encoding. the thread above takes, converts and reads back, none of it waiting; the encoding is on one of its own that always loses to the game
    Copy copies[kCopies]; // a ring, the thread above alone
    int firstCopy = 0, copying = 0; // the oldest under way, and how many
    Memory memories[kMemories];
    int filling = 0; // the memory the thread above may write
    std::atomic<int> waiting{1}; // the one between the two, with kFresh if it's yet to be encoded. swapped, never locked: the slow thread can't hold up the fast one
    int encoding = 2; // the encoding thread's
    std::thread soft;
    enum SoftEnd { kSoftOn, kSoftLast, kSoftNow }; // go on; stop after what waits; stop at once
    std::atomic<int> softEnd{kSoftOn};
    const HANDLE softReady = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::atomic<int> softStep{0}; // which of kSoftFps: the encoding thread decides, the one above follows
    LONGLONG softSince = 0, softBusy = 0; // the encoding thread's: since when it's being timed, and how long it encoded
    int softDone = 0, softEasy = 0; // pictures since then; easy rounds in a row

    std::mutex captureMu; // one capture opened or closed at a time. before frameMu
    std::mutex frameMu; // the capture: followed on the ui thread, read on the encoder's
    Pace pace; // which pictures are kept, and their times
    Shot cur, coming; // the game's window; the one it moved to, until that has a picture
    bool shut = false; // closed for now, only the window is known: nothing is copied for nobody

    LONGLONG lastKey = 0; // the last keyframe's time in the clip; the thread that feeds the encoder alone
    ComPtr<IMFTransform> mft;
    ComPtr<IMFMediaEventGenerator> events;
    ComPtr<ICodecAPI> codec;
    ComPtr<IMFDXGIDeviceManager> manager;
    UINT managerToken = 0;
    bool async = false, providesSamples = false;
    DWORD outSize = 0;
    ComPtr<IMFSample> ownOut; // what an encoder without its own writes into, again and again
    int needInput = 0;
    int refusals = 0; // pictures it failed on in a row; the thread that feeds it alone
    LONGLONG lastOut = 0; // the newest picture's time that came out, and pictures since a keyframe did; the thread that takes its output alone
    int sinceKey = 0;
    std::atomic<int> fault{0}; // kDisorder, kKeyless
    std::atomic<LONGLONG> lastFed{0}; // the newest picture's time that went in
    mutable std::mutex madeMu;
    Setup made; // what Encoder tells
    bool offered = false; // this pc has an encoder of some kind, whether or not it could be started
    bool skipping = false; // a picture couldn't be kept: those after it build on it, so none are till a keyframe. the thread that takes the encoder's output alone

    mutable std::mutex keepMu; // what's kept, shared with saves. a source's lock comes before it, the ring's own after
    std::shared_ptr<Ring> ring = std::make_shared<Ring>(); // shared with saves: one still writing outlives the recorder
    std::deque<std::shared_ptr<Group>> video; // the last one is still filling
    std::deque<Run> runs; // those of the pictures kept, their ids one after another
    Source gameSound, micSound;
    std::atomic<HWND> soundWindow{nullptr}; // the game's sound is its process's, or its starter's
    mutable std::mutex earMu; // for the next
    std::wstring micId; // as Options has it
    ComPtr<IMMDeviceEnumerator> devices; // the microphone's thread alone, from here to micShared
    winrt::com_ptr<MicWatch> micWatch;
    std::wstring micOpen; // the id of the one open
    bool micShared = false; // a headset's, open because another app uses it too
    ULONGLONG micLookedAt = 0;
    std::shared_ptr<const Format> format; // what the encoder makes now, null until its first keyframe. the thread that takes its output alone

    // the governor: the encoder's thread alone, but for the atomics, which the page reads
    Governor governor;
    LONGLONG governedAt = 0; // its last look
    uint32_t heldSeen = 0, fedSeen = 0; // the counts as it last looked
    int strainRun = 0; // seconds in a row it was full with nothing left to ease
    LONGLONG slowest = 0, converted = 0; // since its last look: the longest a picture took through the encoder, and a timed conversion on the gpu
    struct FedAt {
        LONGLONG at = 0, when = 0; // the picture's time in the clip; when it went into the encoder
    };
    FedAt fedAt[kFedKept];
    size_t fedNext = 0;
    ComPtr<ID3D11Query> timing[3]; // whether the gpu's clock held, and its time before and after one conversion
    uint32_t toTime = 0; // pictures converted, every kTimeEvery-th timed
    bool timingOn = true, timingDue = false; // false: the card has no timestamps; one is on its way
    ComPtr<IDXGIAdapter3> memCard; // dev's card, asked about its video memory; null: it can't say
    CardLoad cardLoad; // how full dev's card is, and our part of it. opened with dev, read by the governor alone
    bool leaned = false; // the encoder was told the lower bitrate
    uint32_t said = 0; // kSaid*: fallbacks told of already
    std::atomic<int> halved{0}, easedFps{0}; // times the rate is halved; and what it is then, 0: as asked
    std::atomic<bool> lighter{false}, strained{false};

    struct { // what Counts tells
        std::atomic<uint32_t> refused{0}, held{0}, dropped{0}, repeated{0}, fed{0}, encoded{0}, unkept{0}, late{0}, wakes{0};
        std::atomic<LONGLONG> longest{0};
    } tally;

    std::thread encoder, listener, micListener;
};

bool Impl::MakeDevice(IDXGIAdapter1* pick) {
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    if (FAILED(D3D11CreateDevice(pick, pick ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels, 2, D3D11_SDK_VERSION, &dev, nullptr, &ctx))) return false;
    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(dev.As(&mt))) mt->SetMultithreadProtected(TRUE); // the encoder works on it from its own threads
    if (FAILED(dev.As(&vdev)) || FAILED(ctx.As(&vctx))) return false;
    ComPtr<IDXGIDevice> dxgi;
    if (FAILED(dev.As(&dxgi))) return false;
    winrt::com_ptr<::IInspectable> insp;
    if (FAILED(CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), insp.put()))) return false;
    rtDevice = insp.as<WGX::Direct3D11::IDirect3DDevice>();
    ComPtr<IDXGIAdapter> on;
    card = SUCCEEDED(dxgi->GetAdapter(&on)) ? Describe(on.Get()) : Card{};
    memCard.Reset();
    if (const HRESULT hr = on ? on.As(&memCard) : E_NOINTERFACE; FAILED(hr)) Say(kSaidCard, L"the card doesn't tell its video memory budget", hr); // windows 10 and later do
    if (const long st = cardLoad.Open(card.id)) Say(kSaidLoad, L"the card doesn't tell how busy it is", (HRESULT)st);
    manager.Reset();
    if (SUCCEEDED(MFCreateDXGIDeviceManager(&managerToken, &manager))) manager->ResetDevice(dev.Get(), managerToken);
    return true;
}

bool Impl::Open(HWND w, Shot Impl::*as) { // captureMu held, or no thread of ours running yet
    bool cursor = false;
    int fps = 0;
    {
        std::lock_guard<std::mutex> lock(frameMu);
        cursor = opt.cursor, fps = FpsNow(); // as the governor has it: windows hands over no more than are kept
    }
    Shot s;
    try {
        auto interop = winrt::get_activation_factory<WGC::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        if (FAILED(interop->CreateForWindow(w, winrt::guid_of<WGC::GraphicsCaptureItem>(), winrt::put_abi(s.item))) || !s.item) return false;
        s.window = w, s.poolSize = s.seenSize = s.item.Size();
        s.pool = WGC::Direct3D11CaptureFramePool::CreateFreeThreaded(rtDevice, WGX::DirectXPixelFormat::B8G8R8A8UIntNormalized, FramesKept(), s.poolSize);
        s.session = s.pool.CreateCaptureSession(s.item);
        s.session.IsCursorCaptureEnabled(cursor);
        try {
            s.session.IsBorderRequired(false); // windows 11: no yellow frame round the game
        } catch (...) {
        }
        s.refresh = RefreshOf(w);
        LetFaster(s.session, MinInterval(s.refresh, fps));
        s.crop = CropOf(w); // before the first picture, or it would show the title bar
        s.arrived = s.pool.FrameArrived([a = arrivals](const WGC::Direct3D11CaptureFramePool&, const winrt::Windows::Foundation::IInspectable&) { // only a nod: windows' thread runs as slowly as the rest of the app, the encoder's doesn't
            LONGLONG none = 0;
            ++a->count;
            a->since.compare_exchange_strong(none, Now());
            SetEvent(a->ready);
        });
        s.alive = std::make_shared<std::atomic<bool>>(true);
        s.closed = s.item.Closed([a = arrivals, mine = s.alive](const WGC::GraphicsCaptureItem&, const winrt::Windows::Foundation::IInspectable&) { // not ours to reach for: the call may come as the recorder goes
            *mine = false;
            a->turn = true;
            SetEvent(a->ready);
        });
        s.since = Now();
    } catch (...) {
        CloseShot(s);
        return false;
    }
    Shot was;
    {
        std::lock_guard<std::mutex> lock(frameMu);
        was = std::exchange(this->*as, s); // before it starts: its first nod finds it here
    }
    CloseShot(was);
    try {
        s.session.StartCapture();
        return true;
    } catch (...) {
    }
    {
        std::lock_guard<std::mutex> lock(frameMu);
        this->*as = Shot{};
        if (as == &Impl::cur) cur.window = w; // still the one to record, once it can be
    }
    CloseShot(s);
    return false;
}

void Impl::CloseCapture() { // nothing is copied any more; which window it was stays known
    std::lock_guard<std::mutex> one(captureMu);
    Shot a, b;
    {
        std::lock_guard<std::mutex> lock(frameMu); // waits out a frame being taken
        a = std::exchange(cur, Shot{}), b = std::exchange(coming, Shot{});
        cur.window = b.pool ? b.window : a.window;
        shut = true;
        for (auto& v : inViews) v = InView{}; // or they'd keep its buffers for as long as it's closed
    }
    CloseShot(a), CloseShot(b);
}

void Impl::Reopen() {
    if (reopens && Now() - reopenedAt < kReopenEvery) return;
    reopenedAt = Now();
    std::lock_guard<std::mutex> one(captureMu);
    HWND w = nullptr;
    {
        std::lock_guard<std::mutex> lock(frameMu);
        w = cur.window;
    }
    graceUntil = Now() + kGrace;
    if (!Open(w, &Impl::cur)) { // just after unlocking windows may not be ready: asked again in a second
        if (FAILED(dev->GetDeviceRemovedReason()) || ++reopens >= kReopensMost) failed = true; // the card was lost meanwhile, or it's no use: another recording is started instead
        return;
    }
    reopens = 0;
    std::lock_guard<std::mutex> lock(frameMu);
    shut = false;
    pace.Retime(GridPeriod(cur.refresh, FpsNow()));
}

WGC::Direct3D11CaptureFrame Impl::NextFrame(Shot& s) { // the oldest one windows has ready, null: none. frameMu held
    WGC::Direct3D11CaptureFrame frame{nullptr};
    if (!s.pool) return frame;
    try {
        frame = s.pool.TryGetNextFrame();
        if (frame || (s.seenSize.Width == s.poolSize.Width && s.seenSize.Height == s.poolSize.Height)) return frame;
        s.poolSize = s.seenSize; // the window changed size: the capture follows, once the pictures already there are taken
        for (auto& v : inViews) v = InView{}; // the old buffers go with the old pool
        s.pool.Recreate(rtDevice, WGX::DirectXPixelFormat::B8G8R8A8UIntNormalized, FramesKept(), s.poolSize);
    } catch (...) {
    }
    return nullptr;
}

bool Impl::TakePicture() { // false: none left
    Shot old;
    {
        std::lock_guard<std::mutex> lock(frameMu);
        WGC::Direct3D11CaptureFrame frame = NextFrame(cur);
        if (!frame && coming.pool) {
            frame = NextFrame(coming);
            if (frame) { // the game's other window has its first picture: from here on it's that one, and no tick went without
                old = std::exchange(cur, std::exchange(coming, Shot{}));
                for (auto& v : inViews) v = InView{}; // the old capture's buffers go with it
                pace.Retime(GridPeriod(cur.refresh, FpsNow()));
            }
        }
        if (!frame) return false;
        try {
            KeepPicture(frame);
        } catch (...) { // windows took it back half way: nothing was counted yet
            ++tally.dropped;
        }
        try {
            frame.Close(); // the buffer goes straight back to windows
        } catch (...) {
        }
    }
    if (old.pool) CloseShot(old);
    return true;
}

void Impl::KeepPicture(const WGC::Direct3D11CaptureFrame& frame) { // frameMu held
    const auto size = frame.ContentSize();
    if (size.Width > 0 && size.Height > 0 && (size.Width != cur.seenSize.Width || size.Height != cur.seenSize.Height)) {
        cur.seenSize = size;
        if (const RECT c = CropOf(cur.window); !IsRectEmpty(&c)) cur.crop = c; // its area within the window changes with it, not half a second later
    }
    if (paused || resting) {
        lastAt = 0; // no hole is filled across a pause
        ++tally.refused;
        return;
    }
    const int64_t tick = pace.Take((std::max)((LONGLONG)frame.SystemRelativeTime().count(), cur.since)); // by when windows caught it, on the clock the sound is stamped with. a new capture's first one may be of a window that has long stood still
    if (tick < 0) { // faster than the clip's rate: let go here, nothing copied or converted
        ++tally.refused;
        return;
    }
    Owe();
    if (failed) {
        ++tally.dropped;
        return;
    }
    const int slot = FreeSlot();
    if (slot < 0) { // the encoder is behind: the work is saved, and the picture before this one stays up a tick longer
        ++tally.held;
        return;
    }
    auto access = frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
    ComPtr<ID3D11Texture2D> tex;
    if (FAILED(access->GetInterface(IID_PPV_ARGS(&tex)))) {
        ++tally.dropped;
        return;
    }
    D3D11_TEXTURE2D_DESC d;
    tex->GetDesc(&d);
    const UINT w = (std::min)((UINT)(std::max)(size.Width, 1), d.Width), h = (std::min)((UINT)(std::max)(size.Height, 1), d.Height);
    const bool timed = StartTiming();
    const bool converts = Convert(tex.Get(), w, h, slot);
    if (timed) EndTiming();
    if (!converts) { // straight from windows' buffer into the encoder's picture: one pass on the gpu
        ++tally.dropped;
        return;
    }
    Queue(slot, tick);
    if (async && (int)queue.size() > needInput) ctx->Flush(); // it waits for the encoder: the copy is sent off now, before windows gets its buffer back
}

void Impl::Queue(int slot, int64_t tick) { // a new picture, and before it the last one again for every tick the game drew nothing for; frameMu held
    const LONGLONG at = pace.At(tick);
    if (!hardware) { // the processor is spared the repeats
        lastSlot = slot, lastAt = at, lastQueued = Now();
        return CopyOut(at);
    }
    if (queue.size() >= kQueueBusy) {
        std::erase_if(queue, [](const Picture& p) { return p.again; }); // the encoder is behind: repeats are the first to go
    } else if (lastSlot >= 0 && lastAt > 0) { // a steady rate is easier on editors and on the encoder's bit budget
        const int64_t missing = std::llround((double)(at - lastAt) / pace.period) - 1; // by the time, not the tick: those start over with another screen
        if (missing > 0 && missing <= kFillMax)
            for (int64_t back = missing; back > 0; --back) queue.push_back({lastSlot, pace.At(tick - back), true});
    }
    queue.push_back({slot, at, false});
    lastSlot = slot, lastAt = at, lastQueued = Now();
}

void Impl::HoldStill() { // nothing new for a second: the last picture again, so keyframes keep coming
    const LONGLONG now = Now();
    if (paused || resting || lastSlot < 0 || now - lastQueued < kRefreshEvery) return;
    lastQueued = now;
    if (!queue.empty() || copying) return; // the encoder has yet to take the last one
    Owe();
    std::lock_guard<std::mutex> lock(frameMu);
    lastAt = pace.At(pace.Hold(now - Period())); // a tick back: one caught just now and still on its way here keeps its place
    if (!hardware) { // its surface still has it
        ++tally.repeated;
        return CopyOut(lastAt);
    }
    queue.push_back({lastSlot, lastAt, true});
}

bool Impl::MakeTexture(ComPtr<ID3D11Texture2D>& tex) { // one the encoder reads
    D3D11_TEXTURE2D_DESC d{width, height, 1, 1, DXGI_FORMAT_NV12, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | (hardware ? D3D11_BIND_VIDEO_ENCODER : 0u), 0, 0};
    if (SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &tex))) return true;
    d.BindFlags = D3D11_BIND_RENDER_TARGET; // not every driver lets the encoder flag through
    return SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &tex));
}

int Impl::FreeSlot() { // a surface nobody reads, -1: none
    if (!hardware && copying < kCopies) { // one surface is enough: its picture is copied out before the next is drawn
        fullSince = 0, stuck = false;
        return 0;
    }
    auto busy = [&](int slot) { return slot == lastSlot || (tracked && returns->out[slot] > 0) || std::any_of(queue.begin(), queue.end(), [&](const Picture& p) { return p.slot == slot; }); };
    for (int i = 0; hardware && i < slots; ++i) {
        const int slot = (nextSlot + i) % slots;
        if (busy(slot)) continue;
        nextSlot = slot + 1, fullSince = 0, stuck = false;
        return slot;
    }
    if (hardware && slots < kSurfacesMax && MakeSurface(slots)) return slots++;
    if (tracked && !returns->back && tally.encoded - trackFrom >= kTrackProof) { // it never says when it's done: the surfaces just go round, the oldest first
        tracked = false;
        return FreeSlot();
    }
    const LONGLONG now = Now();
    if (!fullSince) fullSince = now;
    else if (now - fullSince > kStuckAfter) stuck = true;
    return -1;
}

void Impl::SetFps(int fps) {
    std::lock_guard<std::mutex> lock(frameMu);
    opt.fps = fps;
}

bool Impl::MakeEncoder(SIZE game, bool hw, bool prove) { // the first that takes what's asked for, or the most of it. prove: only one that a picture came out of
    const int fps = opt.fps;
    hardware = hw;
    bool ok = false;
    Opened got = Opened::Unfit;
    for (UINT32 which = 0; !ok && (got = OpenEncoder(hw, which)) != Opened::None; ++which) ok = got == Opened::Yes && Settle(game, hw, which, fps, prove);
    if (ok) return true;
    if (mft) CloseEncoder();
    SetFps(fps);
    hardware = false;
    return false;
}

Impl::Opened Impl::OpenEncoder(bool hw, UINT32 which) { // anew each time: one that was shut down stays so
    if (mft) CloseEncoder();
    const auto list = Encoders(hw, card);
    if (!list.empty()) offered = true;
    if (which >= list.size()) return Opened::None;
    auto unfit = [&] {
        mft.Reset(), events.Reset(), codec.Reset();
        return Opened::Unfit;
    };
    if (FAILED(list[which]->ActivateObject(IID_PPV_ARGS(&mft)))) return unfit();
    ComPtr<IMFAttributes> attr;
    async = false;
    if (SUCCEEDED(mft->GetAttributes(&attr)) && attr) {
        UINT32 isAsync = 0;
        if (SUCCEEDED(attr->GetUINT32(MF_TRANSFORM_ASYNC, &isAsync)) && isAsync) {
            attr->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
            async = true;
        }
        UINT32 aware = 0;
        if (hw && SUCCEEDED(attr->GetUINT32(MF_SA_D3D11_AWARE, &aware)) && aware && manager)
            if (FAILED(mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(manager.Get())))) return unfit();
        if (hw && !aware) return unfit(); // a hardware encoder that can't read gpu pictures isn't worth the copy
    }
    if (async && FAILED(mft.As(&events))) return unfit();
    if (async && !hw) return unfit(); // the encoding thread only knows the plain way: a picture in, its bytes out
    mft.As(&codec);
    return Opened::Yes;
}

bool Impl::Settle(SIZE game, bool hw, UINT32 which, int fps, bool prove) { // one encoder: as much of the size and rate as it takes, and the best of the settings that work
    const LONGLONG until = Now() + kProofsFor;
    const int asks = Tallest(opt.height, hw);
    int from = kPeak;
    if (hw) {
        std::lock_guard<std::mutex> lock(learnedMu);
        from = LearnedOf(card.id).settings;
    }
    Learned::Proof before;
    for (int step = 0; step < (hw ? kSteps : 1); ++step) {
        const int most = kStepHeights[step], tall = !most ? asks : asks > 0 ? (std::min)(asks, most) : most;
        SetFps(step ? (std::min)(fps, kStepFps) : fps);
        Size(game, tall);
        Learned::Proof now{width, height, opt.fps, 0};
        if (now == before) continue; // no less than the step before
        before = now;
        for (int r = from; r < kLadder; ++r) {
            if (!mft && OpenEncoder(hw, which) != Opened::Yes) return false;
            const Fit fit = SetTypes(hw, r);
            if (fit == Fit::NoSize) continue;
            if (fit == Fit::NoRate) {
                from = r + 1;
                CloseEncoder();
                continue;
            }
            now.settings = r;
            bool known = !hw || !prove;
            if (!known) {
                std::lock_guard<std::mutex> lock(learnedMu);
                const auto& proven = LearnedOf(card.id).proven;
                known = std::find(proven.begin(), proven.end(), now) != proven.end();
            }
            if (!known) {
                const bool good = Proves();
                CloseEncoder(); // it has been through its end: the real one starts fresh
                if (!good && Now() > until) return false;
                if (!good) continue;
                {
                    std::lock_guard<std::mutex> lock(learnedMu);
                    LearnedOf(card.id).proven.push_back(now);
                }
                if (OpenEncoder(hw, which) != Opened::Yes || SetTypes(hw, r) != Fit::Taken) return false;
            }
            capped = most ? tall : 0;
            Setup m;
            {
                std::lock_guard<std::mutex> lock(madeMu);
                made.step = step;
                m = made;
            }
            wchar_t line[512];
            swprintf_s(line, L"[clip] encoder %04x step %d settings %d: %dx%d at %d, mode %lld mean %lld peak %lld buffer %lld effort %lld low delay %lld cabac %lld group %lld b %lld profile %d colours %d keys %d\n", m.vendor, m.step, m.settings, m.width, m.height, m.fps,
                       m.rateMode, m.mean, m.peak, m.buffer, m.effort, m.lowLatency, m.cabac, m.group, m.bPictures, m.profile, m.colours ? 1 : 0, m.forcesKeys ? 1 : 0);
            OutputDebugStringW(line); // once for each encoder: what it took, not what it was asked
            return true;
        }
    }
    return false;
}

bool Impl::Proves() { // blank pictures through it as a game's would go, until one comes out: some take every setting and then never give one back
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<IMFSample> out;
    int sent = 0;
    if (!MakeTexture(tex)) return false;
    auto send = [&]() -> bool { // the next one, or that there are no more
        if (sent > kProofPictures) return true;
        if (sent++ == kProofPictures) {
            mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            return SUCCEEDED(mft->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0));
        }
        ComPtr<IMFSample> sample; // its own each time: the encoder may still hold the last
        const ComPtr<IMFMediaBuffer> buf = Wrapped(tex.Get());
        if (!buf || FAILED(MFCreateSample(&sample))) return false;
        sample->AddBuffer(buf.Get());
        sample->SetSampleTime((sent - 1) * Period());
        sample->SetSampleDuration(Period());
        return SUCCEEDED(mft->ProcessInput(0, sample.Get(), 0));
    };
    if (!async) {
        while (sent <= kProofPictures) {
            if (!send()) return false;
            for (int guard = 0; guard < kDrainMax && SUCCEEDED(PullOutput(out)); ++guard)
                if (out) return true;
        }
        return false;
    }
    const LONGLONG until = Now() + kProofFor;
    while (Now() < until) {
        ComPtr<IMFMediaEvent> ev;
        MediaEventType type = MEUnknown;
        const HRESULT hr = events->GetEvent(MF_EVENT_FLAG_NO_WAIT, &ev);
        if (hr == MF_E_NO_EVENTS_AVAILABLE) {
            Sleep(1);
            continue;
        }
        if (FAILED(hr) || !ev || FAILED(ev->GetType(&type)) || type == MEError || type == METransformDrainComplete) return false;
        if (type == METransformNeedInput) {
            if (!send()) return false;
        } else if (type == METransformHaveOutput) {
            if (FAILED(PullOutput(out))) return false;
            if (out) return true;
        }
    }
    return false;
}

Impl::Fit Impl::SetTypes(bool hw, int settings) { // what it refuses is left out, or the next settings are for it
    struct Setting {
        const GUID* key;
        UINT32 v;
        VARTYPE vt;
        bool told = false;
    };
    ICodecAPI* const c = codec.Get();
    const bool plain = settings == kPlain, light = hw && card.light;
    const UINT32 most = LevelLimit(width, height, opt.fps);
    bitrate = Bitrate(opt.quality, width, height, opt.fps, light);
    if (hw && card.vendor == kAmd && settings != kPeak) bitrate = (UINT)(std::min)((uint64_t)bitrate, (uint64_t)width * height * (uint64_t)opt.fps * kAmdBitsMost);
    const double room = hw && (card.vendor == kNvidia || card.vendor == kAmd) ? kPeakWide : kPeakRoom;
    const UINT32 peak = (UINT32)(std::min)((double)most, bitrate * room);
    bool forces = Knows(c, CODECAPI_AVEncVideoForceKeyFrame);
    if (hw && forces) {
        std::lock_guard<std::mutex> lock(learnedMu);
        forces = !LearnedOf(card.id).byCount;
    }
    if (plain || Knows(c, CODECAPI_AVEncMPVDefaultBPictureCount)) Tell(c, CODECAPI_AVEncMPVDefaultBPictureCount, 0, VT_UI4); // what comes out stays in the order it went in
    const bool mayHold = hw && !plain && Read(c, CODECAPI_AVEncMPVDefaultBPictureCount) <= 0; // nobody waits for a picture here, so the encoder may take its time. the processor's would keep more pictures in memory for it, on more threads
    const UINT32 mode = settings == kPeak ? (UINT32)eAVEncCommonRateControlMode_PeakConstrainedVBR : (UINT32)eAVEncCommonRateControlMode_CBR;
    const UINT32 group = (UINT32)(opt.fps * (forces && !plain ? kKeyNet : 1)); // a clip starts within a second of where it was asked to: the clock's keyframes see to that, or else the count
    std::vector<Setting> wants{{&CODECAPI_AVEncCommonRateControlMode, mode, VT_UI4}, {&CODECAPI_AVEncCommonMeanBitRate, bitrate, VT_UI4}};
    if (settings == kPeak) wants.push_back({&CODECAPI_AVEncCommonMaxBitRate, peak, VT_UI4}); // the third, looked at below
    if (!plain) wants.push_back({&CODECAPI_AVEncCommonBufferSize, bitrate / 8, VT_UI4}); // bytes: a second of it, so a keyframe can be as big as it has to
    wants.push_back({&CODECAPI_AVEncMPVGOPSize, group, VT_UI4});
    wants.push_back({&CODECAPI_AVLowLatencyMode, mayHold ? 0u : 1u, VT_BOOL});
    if (hw && !plain) {
        if (card.vendor != kQualcomm) wants.push_back({&CODECAPI_AVEncCommonQualityVsSpeed, light ? kEffortLight : card.vendor == kAmd ? kEffortAmd : kEffortFull, VT_UI4});
        wants.push_back({&CODECAPI_AVEncH264CABACEnable, 1, VT_BOOL}); // the same bits look better with it
    } else if (!hw) { // the processor's: kept to a core or two, or it would take them all from the game
        const bool few = std::thread::hardware_concurrency() <= kFewCores;
        wants.push_back({&CODECAPI_AVEncNumWorkerThreads, few ? kFewThreads : kMoreThreads, VT_UI4});
        wants.push_back({&CODECAPI_AVEncCommonQualityVsSpeed, few ? kFastest : kFast, VT_UI4});
        wants.push_back({&CODECAPI_AVEncH264CABACEnable, 1, VT_BOOL}); // off unless asked for
    }
    for (Setting& s : wants) s.told = (plain || Knows(c, *s.key)) && Tell(c, *s.key, s.v, s.vt);
    auto refusesMode = [&] { // it may nod at a mode and keep its own
        const int64_t got = Read(c, CODECAPI_AVEncCommonRateControlMode);
        return !plain && (!wants[0].told || (got >= 0 && got != (int64_t)mode));
    };
    if (refusesMode()) return Fit::NoRate;
    ComPtr<IMFMediaType> outType, inType;
    if (FAILED(MFCreateMediaType(&outType)) || FAILED(MFCreateMediaType(&inType))) return Fit::NoSize;
    outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    outType->SetUINT32(MF_MT_AVG_BITRATE, bitrate);
    inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    for (IMFMediaType* t : {outType.Get(), inType.Get()}) {
        t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(t, MF_MT_FRAME_SIZE, width, height);
        MFSetAttributeRatio(t, MF_MT_FRAME_RATE, (UINT32)opt.fps, 1);
        MFSetAttributeRatio(t, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    }
    UINT32 profile = 0;
    bool taken = false, labelled = false;
    for (UINT32 tries : {(UINT32)eAVEncH264VProfile_High, (UINT32)eAVEncH264VProfile_Main, 0u}) { // an older encoder: main, then whatever it likes
        if (tries) outType->SetUINT32(MF_MT_MPEG2_PROFILE, tries);
        else outType->DeleteItem(MF_MT_MPEG2_PROFILE);
        profile = tries;
        Label(outType.Get(), true);
        taken = labelled = SUCCEEDED(mft->SetOutputType(0, outType.Get(), 0));
        if (taken) break;
        Label(outType.Get(), false); // the colours' names are worth less than the profile
        taken = SUCCEEDED(mft->SetOutputType(0, outType.Get(), 0));
        if (taken) break;
    }
    if (!taken) return Fit::NoSize;
    Label(inType.Get(), true);
    if (FAILED(mft->SetInputType(0, inType.Get(), 0))) {
        Label(inType.Get(), false);
        labelled = false;
        taken = SUCCEEDED(mft->SetInputType(0, inType.Get(), 0));
    }
    MFT_OUTPUT_STREAM_INFO info{};
    if (!taken || FAILED(mft->GetOutputStreamInfo(0, &info))) {
        mft->SetOutputType(0, nullptr, 0); // the next try starts clean
        return Fit::NoSize;
    }
    for (Setting& s : wants) { // some start over from their own once they know the size
        const int64_t got = plain ? -1 : Read(c, *s.key);
        if (got >= 0 && got != (int64_t)s.v && c->IsModifiable(s.key) == S_OK && Tell(c, *s.key, s.v, s.vt)) s.told = true;
    }
    if (refusesMode()) return Fit::NoRate;
    if (settings == kPeak) {
        const int64_t got = Read(c, CODECAPI_AVEncCommonMaxBitRate);
        if (got >= 0 ? got < (int64_t)bitrate : !wants[2].told) return Fit::NoRate; // a peak nobody knows could fill the disk
    }
    providesSamples = (info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
    outSize = (std::max)((DWORD)info.cbSize, (DWORD)(width * height * 3 / 2));
    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    Setup m;
    m.hardware = hw, m.vendor = hw ? card.vendor : 0, m.settings = settings;
    m.width = (int)width, m.height = (int)height, m.fps = opt.fps;
    m.rateMode = Read(c, CODECAPI_AVEncCommonRateControlMode), m.mean = Read(c, CODECAPI_AVEncCommonMeanBitRate), m.peak = Read(c, CODECAPI_AVEncCommonMaxBitRate), m.buffer = Read(c, CODECAPI_AVEncCommonBufferSize);
    m.effort = Read(c, CODECAPI_AVEncCommonQualityVsSpeed), m.lowLatency = Read(c, CODECAPI_AVLowLatencyMode), m.cabac = Read(c, CODECAPI_AVEncH264CABACEnable);
    m.group = Read(c, CODECAPI_AVEncMPVGOPSize), m.bPictures = Read(c, CODECAPI_AVEncMPVDefaultBPictureCount);
    m.profile = (int)profile, m.forcesKeys = forces, m.colours = labelled;
    std::lock_guard<std::mutex> lock(madeMu);
    made = m;
    return Fit::Taken;
}

void Impl::Doubt() { // an encoder that took its settings but doesn't work with them gets others. its own thread; a glance, unless something is wrong
    if (!hardware || failed || resting) {
        muteSince = 0;
        return;
    }
    bool mute = false;
    if (tally.encoded == trackFrom && (tally.fed - fedFrom >= kFirstPictures || stuck)) {
        const LONGLONG now = Now();
        if (!muteSince) muteSince = now;
        mute = now - muteSince >= kMuteFor;
    } else {
        muteSince = 0;
    }
    const int wrong = fault;
    if (!wrong && !mute) return;
    fault = 0, muteSince = 0;
    const int used = Encoder().settings;
    {
        std::lock_guard<std::mutex> lock(learnedMu);
        Learned& l = LearnedOf(card.id);
        const int settings = l.settings;
        const bool byCount = l.byCount;
        if (mute) l.proven.clear(), l.settings = (std::max)(l.settings, (std::min)(used + 1, (int)kPlain));
        if (wrong & kDisorder) l.settings = kPlain;
        if (wrong & kKeyless) l.byCount = true;
        if (l.settings == settings && l.byCount == byCount) return; // nothing left to try: if it's dead, Health says so
    }
    Rebuild(built);
}

void Impl::Size(SIZE game, int tallest) {
    const SIZE fit = Target(game, tallest);
    width = (UINT)fit.cx, height = (UINT)fit.cy;
}

int Impl::Tallest(int asks, bool hw) const { // the processor is kept to 720p, so the game keeps its share
    if (hw) return asks;
    const int most = tooSlow ? kSoftHeightSmall : kSoftHeight;
    return asks > 0 ? (std::min)(asks, most) : most;
}

bool Impl::Build(SIZE game, bool hw, bool cpu, bool prove, std::wstring& why) { // the encoder and its surfaces, for a game this big
    bool ok = hw && MayUseHardware() && MakeEncoder(game, true, prove);
    if (!ok && cpu) { // no hardware encoder: the processor does it, at 30 fps at most
        SetFps((std::min)(opt.fps, kSoftFps[0]));
        ok = MakeEncoder(game, false, false);
    }
    if (!ok) return why = L"No video encoder could be started", false;
    why = L"The graphics card couldn't make room for recording";
    const int want = !hardware ? 1 : mem::Now() < mem::Small ? kSurfaces : kSurfacesSmall; // the processor's is copied out at once: one does
    for (slots = 0; slots < want; ++slots)
        if (!MakeSurface(slots)) return false;
    if (!hardware) {
        D3D11_TEXTURE2D_DESC d{width, height, 1, 1, DXGI_FORMAT_NV12, {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0};
        for (Copy& c : copies)
            if (FAILED(dev->CreateTexture2D(&d, nullptr, &c.tex))) return false;
    }
    why.clear();
    built = game;
    return true;
}

uint64_t Impl::PerSec() const { return bitrate / 8 + (gameSound.want ? kPcmPerSec : 0) + (micSound.want ? kPcmPerSec : 0); }

bool Impl::Begin(HWND game, DWORD, std::wstring& why, Trouble& kind) { // whose sound it is, is read off the window on the sound's own thread
    kind = Trouble::Lasting;
    if (!Supported()) return why = L"This version of Windows can't record a single window", false;
    if (HidesItself(game)) return why = kHidden, false;
    kind = Trouble::Passing; // a window in between, a busy encoder, a driver starting over, a full disk: all of it can end
    const SIZE size = ClientOf(game);
    if (IsIconic(game) || TooSmall(size)) return why = kWaiting, false; // minimised, or a window that isn't the game's yet
    soundWindow = game, gameSound.want = opt.audio, micSound.want = opt.mic ? 1 : 0;
    {
        std::lock_guard<std::mutex> lock(earMu);
        micId = opt.micId;
    }
    const auto cards = CardsFor(MonitorFromWindow(game, MONITOR_DEFAULTTONEAREST));
    size_t on = cards.size(); // the one dev is on
    bool ok = false;
    for (size_t i = 0; !ok && i < cards.size() && MayUseHardware(); ++i) { // a card without an encoder doesn't mean the processor yet: the other one may have it
        if (!MakeDevice(cards[i].Get())) continue;
        on = i;
        ok = Build(size, true, false, true, why);
        if (!ok && mft) return false; // it has one, only no room for the pictures just now
    }
    if (!ok) {
        if (on != 0 && !MakeDevice(cards.front().Get())) return why = L"The graphics card couldn't be used for recording", false;
        if (!Build(size, false, true, false, why)) {
            if (!offered) kind = Trouble::Lasting; // a windows without one
            return false;
        }
    }
    if (!ring->Open(PerSec(), opt.keepSecs, why)) return false;
    if (!Open(game, &Impl::cur)) return why = L"Windows won't let this game's window be recorded", false;
    pace.Retime(GridPeriod(cur.refresh, FpsNow()));
    graceUntil = Now() + kGrace;
    encoder = std::thread([this] { EncodeLoop(); });
    StartSounds();
    return true;
}

void Impl::StartSounds() { // a thread each, only once it's wanted; after that it stays, asleep while it isn't
    if (gameSound.want && !listener.joinable()) listener = std::thread([this] { SoundLoop(gameSound); });
    if (micSound.want && !micListener.joinable()) micListener = std::thread([this] { SoundLoop(micSound); });
}

void Impl::Turn() { // something other than a picture happened: every thread looks at how things stand
    arrivals->turn = true;
    SetEvent(gameSound.turn), SetEvent(micSound.turn), SetEvent(arrivals->ready);
}

void Impl::Away(int why, bool on) {
    if (!on && (away & why)) graceUntil = Now() + kGrace; // first: what stands since before the break isn't held against the encoder
    const int was = on ? away.fetch_or(why) : away.fetch_and(~why);
    if (((was & why) != 0) != on) Turn();
}

void Impl::Change(const Options& o) {
    if (stop) return;
    {
        std::lock_guard<std::mutex> lock(frameMu);
        asked = o;
    }
    keepSecs = o.keepSecs, gameSound.want = o.audio, micSound.want = o.mic ? 1 : 0;
    {
        std::lock_guard<std::mutex> lock(earMu);
        if (micId != o.micId) micId = o.micId, micSound.look = true; // another microphone: opened anew
    }
    changed = true;
    StartSounds();
    Turn();
}

void Impl::TakeChange() { // what can be changed on the way; another quality, rate or size waits for Look
    {
        std::lock_guard<std::mutex> lock(frameMu);
        if (opt.cursor != asked.cursor) {
            opt.cursor = asked.cursor;
            for (Shot* s : {&cur, &coming}) {
                try {
                    if (s->session) s->session.IsCursorCaptureEnabled(opt.cursor);
                } catch (...) {
                }
            }
        }
        opt.steady = asked.steady;
    }
    if (opt.steady && governor.level) governor.Calm(), Steer(); // full quality from now on, without a new encoder
    ring->Fit(PerSec(), keepSecs);
    lookedAt = 0;
}

void Impl::DropSurfaces() { // everything made for one size; the encoder has let go of it
    queue.clear();
    slots = 0, nextSlot = 0, lastSlot = -1, lastAt = 0, fullSince = 0, stuck = false;
    vp.Reset(), vpEnum.Reset(), vpArea = {}; // Convert makes its views anew with it
    for (auto& v : inViews) v = InView{};
    for (int i = 0; i < kSurfacesMax; ++i) outViews[i].Reset(), surfaces[i].Reset();
    for (Copy& c : copies) c.tex.Reset();
    for (Memory& m : memories) m.sample.Reset(), m.buf.Reset();
    firstCopy = copying = 0, filling = 0, waiting = 1, encoding = 2;
    returns = std::make_shared<Returns>(), tracked = false; // one given back late doesn't count against the new ones
    trackFrom = tally.encoded, fedFrom = tally.fed;
    format = nullptr; // the next keyframe says what it is
    needInput = 0, lastKey = 0, skipping = false;
    lastOut = 0, sinceKey = 0, fault = 0, muteSince = 0;
    refusals = 0, owed = 0;
}

void Impl::Rebuild(SIZE game) { // another size, rate or quality: a new encoder, and what's kept stays. a moment in which the game hitches anyway
    const SIZE before = built;
    const bool was = hardware;
    graceUntil = Now() + kGrace; // its thread is busy here for a moment
    Options old;
    EndEncoding(true); // the last pictures of the old one are kept
    DropSurfaces();
    {
        std::lock_guard<std::mutex> lock(frameMu);
        old = opt, tried = asked;
        opt.fps = asked.fps, opt.quality = asked.quality, opt.height = asked.height;
    }
    std::wstring why;
    if (!Build(game, true, !was, false, why)) { // a graphics card that can't: rather the old size, scaled, than the processor
        refused = Target(game, Tallest(opt.height, was));
        if (mft) CloseEncoder();
        DropSurfaces();
        {
            std::lock_guard<std::mutex> lock(frameMu);
            opt.fps = old.fps, opt.quality = old.quality, opt.height = old.height;
        }
        if (!Build(before, true, true, false, why)) {
            if (mft) CloseEncoder();
            DropSurfaces();
            async = false, failed = true;
            return;
        }
    }
    ring->Fit(PerSec(), keepSecs);
    StartEncoding(); // first: the governor's steps are put to the new encoder, and the rate below is theirs
    {
        std::lock_guard<std::mutex> lock(frameMu);
        pace.Retime(GridPeriod(cur.refresh, FpsNow()));
        if (cur.session) LetFaster(cur.session, MinInterval(cur.refresh, FpsNow()));
    }
    builtAt = Now();
}

bool Impl::Convert(ID3D11Texture2D* src, UINT cw, UINT ch, int slot) { // windows' captured picture into this nv12 surface, cropped and scaled; frameMu held
    D3D11_TEXTURE2D_DESC sd;
    src->GetDesc(&sd);
    UINT sw = sd.Width, sh = sd.Height;
    RECT area = cur.crop;
    area.right = (std::min)(area.right, (LONG)cw), area.bottom = (std::min)(area.bottom, (LONG)ch); // never past what the window filled
    if (area.right - area.left < 2 || area.bottom - area.top < 2) area = {0, 0, (LONG)cw, (LONG)ch};
    if (!vp || vpW != sw || vpH != sh) { // made again when the captured size changes
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE, {(UINT)opt.fps, 1}, sw, sh, {(UINT)opt.fps, 1}, width, height, D3D11_VIDEO_USAGE_OPTIMAL_SPEED};
        vpEnum.Reset(), vp.Reset(), vpArea = {};
        for (auto& v : inViews) v = InView{};
        for (auto& v : outViews) v.Reset(); // they belong to the old processor
        if (FAILED(vdev->CreateVideoProcessorEnumerator(&cd, &vpEnum)) || FAILED(vdev->CreateVideoProcessor(vpEnum.Get(), 0, &vp))) return false;
        vpW = sw, vpH = sh;
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE inCs{}, outCs{};
        inCs.RGB_Range = 0; // full range rgb from the game
        outCs.YCbCr_Matrix = 1, outCs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235; // bt.709, as players expect
        vctx->VideoProcessorSetStreamColorSpace(vp.Get(), 0, &inCs);
        vctx->VideoProcessorSetOutputColorSpace(vp.Get(), &outCs);
        D3D11_VIDEO_COLOR black{};
        black.YCbCr = {0.0625f, 0.5f, 0.5f, 1.0f};
        vctx->VideoProcessorSetOutputBackgroundColor(vp.Get(), TRUE, &black);
        vctx->VideoProcessorSetStreamFrameFormat(vp.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        vctx->VideoProcessorSetStreamAutoProcessingMode(vp.Get(), 0, FALSE);
    }
    if (!EqualRect(&area, &vpArea)) { // told once, not for every picture
        double fit = (std::min)((double)width / (std::max)(area.right - area.left, 1L), (double)height / (std::max)(area.bottom - area.top, 1L)); // the game whole, centred: a resized window is never stretched
        LONG dw = (LONG)((area.right - area.left) * fit), dh = (LONG)((area.bottom - area.top) * fit);
        RECT dst{((LONG)width - dw) / 2, ((LONG)height - dh) / 2, 0, 0};
        dst.right = dst.left + dw, dst.bottom = dst.top + dh;
        vctx->VideoProcessorSetStreamSourceRect(vp.Get(), 0, TRUE, &area);
        vctx->VideoProcessorSetStreamDestRect(vp.Get(), 0, TRUE, &dst);
        vpArea = area;
    }
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{0, D3D11_VPIV_DIMENSION_TEXTURE2D, {0, 0}};
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{D3D11_VPOV_DIMENSION_TEXTURE2D, {0}};
    ID3D11VideoProcessorInputView* in = nullptr;
    for (auto& v : inViews)
        if (v.tex == src) in = v.view.Get();
    if (!in) { // one of the capture's few buffers, seen for the first time: its view made once
        InView& v = inViews[inNext];
        inNext = (inNext + 1) % kInViews;
        v.view.Reset(), v.tex = nullptr;
        if (FAILED(vdev->CreateVideoProcessorInputView(src, vpEnum.Get(), &ivd, &v.view))) return false;
        v.tex = src, in = v.view.Get();
    }
    if (!outViews[slot] && FAILED(vdev->CreateVideoProcessorOutputView(surfaces[slot].Get(), vpEnum.Get(), &ovd, &outViews[slot]))) return false;
    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = in;
    return SUCCEEDED(vctx->VideoProcessorBlt(vp.Get(), outViews[slot].Get(), 0, 1, &stream));
}

void Impl::CopyOut(LONGLONG at) { // the processor encodes: the newest picture starts on its way back to memory. there's room, FreeSlot saw to it
    Copy& c = copies[(firstCopy + copying) % kCopies];
    ctx->CopyResource(c.tex.Get(), surfaces[0].Get());
    ctx->Flush(); // nobody waits for it, so it has to be sent off, and before windows gets its buffer back
    c.at = at, ++copying;
}

void Impl::ReadBack() { // the copies that are done, handed to the encoding thread; the others are left for the next time round, never waited for
    while (copying) {
        const Copy& c = copies[firstCopy];
        D3D11_MAPPED_SUBRESOURCE map{};
        const HRESULT hr = ctx->Map(c.tex.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &map);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return;
        const bool read = SUCCEEDED(hr) && Fill(memories[filling], map, c.at);
        if (SUCCEEDED(hr)) ctx->Unmap(c.tex.Get(), 0);
        firstCopy = (firstCopy + 1) % kCopies, --copying;
        if (!read) {
            ++tally.dropped;
            continue;
        }
        const int old = waiting.exchange(filling | kFresh);
        if (old & kFresh) ++tally.held; // the encoding is behind: the newer picture takes the place of the one that waited, and the one before stays up longer
        filling = old & ~kFresh;
        SetEvent(softReady);
    }
}

bool Impl::Fill(Memory& m, const D3D11_MAPPED_SUBRESOURCE& from, LONGLONG at) {
    const DWORD size = width * height * 3 / 2;
    if (!m.sample || Holders(m.sample.Get()) > 1 || Holders(m.buf.Get()) > 2) { // the first time, or the encoder still has it: that one is left to it
        m.sample.Reset(), m.buf.Reset();
        ComPtr<IMFSample> sample;
        if (FAILED(MFCreateMemoryBuffer(size, &m.buf)) || FAILED(MFCreateSample(&sample)) || FAILED(sample->AddBuffer(m.buf.Get()))) return false;
        m.sample = sample;
    }
    BYTE* dst = nullptr;
    if (FAILED(m.buf->Lock(&dst, nullptr, nullptr))) return false;
    const BYTE* src = static_cast<const BYTE*>(from.pData);
    for (UINT y = 0; y < height * 3 / 2; ++y) std::memcpy(dst + (size_t)y * width, src + (size_t)y * from.RowPitch, width); // the luma rows, then the chroma rows under them
    m.buf->Unlock();
    m.buf->SetCurrentLength(size);
    m.sample->DeleteAllItems(); // whatever the encoder noted on it last time
    m.sample->SetSampleTime(at);
    m.sample->SetSampleDuration(kSec / (std::max)(FpsNow(), 1));
    return true;
}

ComPtr<IMFSample> Impl::MakeSample(const Picture& p) { // null: something failed
    const ComPtr<IMFMediaBuffer> buf = Wrapped(surfaces[p.slot].Get()); // anew for every picture: given the same one twice, intel's encoder now and then never lets go of any
    if (!buf) return nullptr;
    ComPtr<IMFSample> sample;
    if (tracked) {
        ComPtr<IMFTrackedSample> t;
        if (SUCCEEDED(MFCreateTrackedSample(&t)) && SUCCEEDED(t.As(&sample)) && SUCCEEDED(t->SetAllocator(slotBacks[p.slot].get(), nullptr))) ++returns->out[p.slot]; // given back when the last hand lets go of it, ours included
        else sample.Reset(), tracked = false;
    }
    if (!sample && FAILED(MFCreateSample(&sample))) return nullptr;
    sample->AddBuffer(buf.Get());
    sample->SetSampleTime(p.at);
    sample->SetSampleDuration(Period());
    return sample;
}

void Impl::Feed(const Picture& p) {
    if (p.again) ++tally.repeated;
    ComPtr<IMFSample> sample = MakeSample(p);
    if (!sample) {
        ++tally.dropped;
        return;
    }
    Give(sample.Get(), p.at);
}

void Impl::Give(IMFSample* sample, LONGLONG at) { // into the encoder, on the thread that drives it
    const bool key = (at >= keptFrom && forceKey.exchange(false)) || at - lastKey >= kKeyEvery - Period() / 2; // a keyframe each second by the clip's clock, not by count, and after a pause, where the kept stretch starts over. half a picture early, so it falls on the encoder's own and not right after it
    if (key && codec) {
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_UI4, v.ulVal = 1;
        codec->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &v);
    }
    const HRESULT hr = FailsNow(tally.fed) ? E_FAIL : mft->ProcessInput(0, sample, 0);
    if (FAILED(hr)) {
        ++tally.dropped;
        if (key) forceKey = true; // the next one, then
        if (hr == MF_E_NOTACCEPTING) needInput = 0; // it'll ask again
        else if (++refusals >= kRefusalsMost) failed = true;
        return;
    }
    refusals = 0, lastFed = at;
    ++tally.fed;
    if (hardware) fedAt[fedNext] = {at, Now()}, fedNext = (fedNext + 1) % kFedKept; // the governor times it through
    if (key) lastKey = at;
    if (async) {
        --needInput;
        return;
    }
    for (int guard = 0; guard < kDrainMax && TakeOutput() == S_OK; ++guard) { // the cpu encoder: a picture in, then whatever it has ready out, until it wants more
    }
}

void Impl::Send() { // as many as the encoder asked for
    while (!queue.empty() && (!async || needInput > 0)) {
        const Picture p = queue.front();
        queue.pop_front();
        Feed(p);
    }
}

void Impl::SoftLoop() { // the processor's encoding: below everything the game runs, so a full pc costs the clip pictures and not the game
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    FullSpeed();
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    softSince = Now(), softBusy = 0, softDone = 0;
    while (softEnd == kSoftOn && WaitForSingleObject(softReady, INFINITE) == WAIT_OBJECT_0) {
        while (softEnd != kSoftNow && (waiting & kFresh)) {
            encoding = waiting.exchange(encoding) & ~kFresh;
            LONGLONG at = 0;
            memories[encoding].sample->GetSampleTime(&at);
            const LONGLONG from = Now();
            Give(memories[encoding].sample.Get(), at);
            Judge(Now() - from);
        }
    }
    if (softEnd == kSoftLast) Drain();
    CloseEncoder();
    CoUninitialize();
}

void Impl::Judge(LONGLONG took) { // fewer pictures when one takes too much of its time, more again once it has long been easy
    softBusy += took, ++softDone;
    const LONGLONG now = Now();
    if (now - softSince < kJudgeEvery) return;
    const double each = (double)softBusy / softDone;
    const int step = softStep;
    softSince = now, softBusy = 0, softDone = 0;
    if (each > kTooSlow * kSec / (std::max)(SoftFps(step), 1)) {
        softEasy = 0;
        if (step < kSoftSlowest) softStep = step + 1;
    } else if (step == 0 || each > kEasy * kSec / (std::max)(SoftFps(step - 1), 1)) {
        softEasy = 0;
    } else if (++softEasy >= kEasyRounds) {
        softEasy = 0, softStep = step - 1;
    }
}

void Impl::Listen() { // the encoder calls back when it wants a picture or has one done, and when it lets go of a surface
    if (!hardware) return;
    DWORD taskIndex = 0;
    if (FAILED(MFLockSharedWorkQueue(L"Capture", 0, &taskIndex, &workQueue))) workQueue = 0; // media scheduling for those calls too, or a busy pc makes them late
    for (int i = 0; i < kSurfacesMax; ++i) slotBacks[i] = winrt::make_self<SlotBack>(returns, i, workQueue);
    tracked = true;
    if (!async) return;
    auto n = winrt::make_self<EncoderNews>(events.Get(), workQueue);
    if (n->Listen()) news = n;
}

void Impl::TakeNews() {
    if (!async) return;
    if (news) {
        if (!news->Take(heard)) failed = true;
        for (MediaEventType type : heard) Heard(type);
        return;
    }
    ComPtr<IMFMediaEvent> ev;
    while (SUCCEEDED(events->GetEvent(MF_EVENT_FLAG_NO_WAIT, ev.ReleaseAndGetAddressOf())) && ev) {
        MediaEventType type = MEUnknown;
        ev->GetType(&type);
        Heard(type);
    }
}

void Impl::Heard(MediaEventType type) {
    if (type == METransformNeedInput) ++needInput;
    else if (type == METransformHaveOutput) TakeOutput();
    else if (type == METransformDrainComplete) drained = true;
    else if (type == MEError) failed = true;
}

HRESULT Impl::PullOutput(ComPtr<IMFSample>& got) { // one finished picture. none, though it went well: only its type was settled, the picture is still in there
    MFT_OUTPUT_DATA_BUFFER out{};
    got.Reset();
    if (!providesSamples) { // the same memory each time: it's copied out before the next
        ComPtr<IMFMediaBuffer> buf;
        if (ownOut && SUCCEEDED(ownOut->GetBufferByIndex(0, &buf))) {
            ownOut->DeleteAllItems();
            buf->SetCurrentLength(0);
        } else {
            ownOut.Reset();
            if (FAILED(MFCreateMemoryBuffer(outSize, &buf)) || FAILED(MFCreateSample(&ownOut))) return E_OUTOFMEMORY;
            ownOut->AddBuffer(buf.Get());
        }
        out.pSample = ownOut.Get();
    }
    DWORD status = 0;
    const HRESULT hr = mft->ProcessOutput(0, 1, &out, &status);
    if (out.pEvents) out.pEvents->Release();
    if (hr == MF_E_TRANSFORM_STREAM_CHANGE) { // the encoder settled its output: take what it offers
        ComPtr<IMFMediaType> t;
        if (SUCCEEDED(mft->GetOutputAvailableType(0, 0, &t))) mft->SetOutputType(0, t.Get(), 0);
        return S_OK; // asked again
    }
    if (providesSamples) got.Attach(out.pSample); // ours to release
    else got = ownOut;
    if (FAILED(hr)) return got.Reset(), hr; // MF_E_TRANSFORM_NEED_MORE_INPUT: drained
    return got ? S_OK : E_FAIL;
}

HRESULT Impl::TakeOutput() {
    ComPtr<IMFSample> sample;
    if (const HRESULT hr = PullOutput(sample); FAILED(hr) || !sample) return hr;
    ++tally.encoded;
    owed = 0;
    Packet p;
    p.key = MFGetAttributeUINT32(sample.Get(), MFSampleExtension_CleanPoint, FALSE) != 0;
    sample->GetSampleTime(&p.at);
    if (hardware) Through(p.at);
    const bool behind = p.at < lastOut; // another order than they went in: no clip can be written from that
    lastOut = (std::max)(lastOut, p.at);
    if (paused || p.at < keptFrom) return S_OK; // one from before the pause, only now done: not even copied
    sinceKey = p.key ? 0 : sinceKey + 1;
    if (hardware && sinceKey > kKeylessSecs * FpsNow()) fault |= kKeyless, sinceKey = 0;
    if (behind) fault |= kDisorder, skipping = true, forceKey = true;
    if (behind || (skipping && !p.key)) {
        ++tally.unkept;
        return S_OK;
    }
    ComPtr<IMFMediaBuffer> buf;
    BYTE* data = nullptr;
    DWORD len = 0;
    if (FAILED(sample->ConvertToContiguousBuffer(&buf)) || FAILED(buf->Lock(&data, nullptr, &len))) { // lost: those after it build on it
        skipping = true, forceKey = true, ++tally.unkept;
        return E_FAIL;
    }
    if (p.key && !format) {
        ComPtr<IMFMediaType> t;
        UINT32 size = 0;
        std::vector<BYTE> h;
        if (SUCCEEDED(mft->GetOutputCurrentType(0, &t)) && SUCCEEDED(t->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &size)) && size) {
            h.resize(size);
            t->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, h.data(), size, nullptr);
        }
        if (h.empty()) h = SequenceHeader(std::vector<BYTE>(data, data + len));
        auto f = std::make_shared<Format>();
        f->width = width, f->height = height, f->bitrate = bitrate, f->fps = opt.fps, f->header = std::move(h);
        format = std::move(f);
    }
    const bool put = ring->Put(data, len, p.pos); // the one copy made of it
    p.len = len;
    buf->Unlock();
    if (!put) {
        ++tally.unkept;
        if (!skipping || p.key) forceKey = true; // the sooner one comes, the shorter the hole
        skipping = true;
        return S_OK;
    }
    skipping = false;
    if (FAILED(sample->GetSampleDuration(&p.dur)) || p.dur <= 0) p.dur = Period(); // not every encoder passes it on, and the last picture is shown for this long
    Keep(std::move(p));
    return S_OK;
}

LONGLONG Impl::Closed(const Packet& p) const { return p.at - RunOf(p.run).lost; }

void Impl::Keep(Packet&& p) {
    std::lock_guard<std::mutex> lock(keepMu);
    if (paused || p.at < keptFrom || !format) return; // one from before the pause, only now done
    const bool opens = runs.empty() || runs.back().format != format;
    if (opens && !p.key) return; // a kept stretch always opens on a keyframe, and so does each encoder's
    const LONGLONG gap = video.empty() ? 0 : p.at - Newest().at, resumed = breakAt;
    const bool broke = !video.empty() && (gap > kBreak || (Newest().at < resumed && p.at >= resumed)); // the repeats leave no gap this long: the pc slept, or nobody saw the game
    if (opens || broke) {
        Run r;
        r.format = format;
        if (!runs.empty()) r.id = runs.back().id + 1, r.lost = runs.back().lost + (broke ? (std::max)(gap - Newest().dur, 0LL) : 0LL);
        runs.push_back(std::move(r));
    } else if (gap > tally.longest) {
        tally.longest = gap;
    }
    p.run = runs.back().id;
    if (p.key || video.empty()) {
        video.push_back(std::make_shared<Group>());
        video.back()->pics.reserve((size_t)(std::max)(format->fps, 1) + 1); // a second of them, as keyframes come: no growing on the way
    }
    video.back()->pics.push_back(p);
    const LONGLONG keep = (LONGLONG)keepSecs.load() * kSec + kKeepExtra, newest = Closed(p);
    bool left = false;
    while (video.size() > 1 && (newest - Closed(video[1]->pics.front()) >= keep || ring->Gone(video.front()->pics.front().pos))) { // a group leaves once the next alone still covers the longest clip, or once the ring let go of it
        video.pop_front();
        left = true;
    }
    while (runs.front().id < video.front()->pics.front().run) runs.pop_front();
    if (left) ForgetOld();
}

void Impl::ForgetOld() { // keepMu held: sound from before the first picture goes, and then what nothing points at any more
    if (video.empty()) return;
    const Packet& first = video.front()->pics.front();
    uint64_t oldest = first.pos;
    for (Source* s : {&gameSound, &micSound}) {
        while (!s->kept.empty() && (s->kept.front().End() < first.at || (!s->kept.front().silent && ring->Gone(s->kept.front().pos)))) s->keptFrames -= s->kept.front().frames, s->kept.pop_front();
        if (!s->kept.empty()) oldest = (std::min)(oldest, s->kept.front().pos);
    }
    ring->Forget(oldest);
}

DWORD Impl::WaitMs() const { // how long the encoder's thread may sleep if nothing happens
    constexpr LONGLONG ms = kSec / 1000;
    if (copying) return kCopyPollMs;
    const LONGLONG since = Now() - lastQueued;
    if (async && !news && since < kPollFor && (!queue.empty() || tally.fed != tally.encoded)) return kPollMs;
    if (resting) return !paused && (away == kMinimised || (shut && away == 0)) ? (DWORD)(kRefreshEvery / ms) : INFINITE; // windows doesn't say when a game is back from being minimised
    if (lastSlot < 0) return (DWORD)(kRefreshEvery / ms);
    return (DWORD)(std::clamp)((kRefreshEvery - since) / ms + 1, (LONGLONG)1, kRefreshEvery / ms); // a still game wakes it once a second, for its keyframe
}

void Impl::Look(LONGLONG now) { // twice a second at most: the game's window, and whether the encoder still fits it
    if (now - lookedAt <= kLookEvery) return;
    lookedAt = now;
    if (FAILED(dev->GetDeviceRemovedReason())) failed = true; // the driver started over, or the card is gone: nothing made on it works any more
    HWND w = nullptr;
    Options want;
    {
        std::lock_guard<std::mutex> lock(frameMu);
        w = cur.window, want = asked;
    }
    if (IsIconic(w)) { // a moment of it is nothing: some games do it as they change the screen's size
        wishSince = 0;
        if (!iconicSince) iconicSince = now;
        else if (now - iconicSince >= kAwayAfter) Away(kMinimised, true);
        return;
    }
    iconicSince = 0;
    if (const RECT c = CropOf(w); !IsRectEmpty(&c)) {
        std::lock_guard<std::mutex> lock(frameMu);
        if (cur.window == w) cur.crop = c;
    }
    const SIZE game = ClientOf(w);
    if (failed || GetForegroundWindow() != w || TooSmall(game)) { // only once it's in front: a window in passing isn't worth a new encoder
        wishSince = 0;
        return;
    }
    const int asks = Tallest(want.height, hardware);
    const SIZE fit = Target(game, !capped || Apart(game, built) ? asks : asks > 0 ? (std::min)(asks, capped) : capped); // an encoder that took no more than this is asked again only for another size
    const bool other = want.quality != tried.quality || want.fps != tried.fps || want.height != tried.height;
    const bool sized = Apart(fit, {(LONG)width, (LONG)height}) && Apart(fit, refused);
    if (!sized) wishSince = 0;
    else if (!wishSince || fit.cx != wish.cx || fit.cy != wish.cy) wish = fit, wishSince = now;
    if ((other || (sized && now - wishSince >= kSettled)) && now - builtAt >= kBuildEvery) wishSince = 0, Rebuild(game);
}

bool Impl::Rest(LONGLONG now) { // true: nothing is recorded just now. the capture is closed and opened again here, and the sounds follow
    if (away & kMinimised) {
        HWND w = nullptr;
        {
            std::lock_guard<std::mutex> lock(frameMu);
            w = cur.window;
        }
        if (!IsIconic(w)) Away(kMinimised, false);
    }
    if (!arrivals->turn.exchange(false) && !shut) return resting; // nothing happened but pictures
    if (const uint32_t e = epoch; e != seenEpoch) { // paused: what was on its way goes too, or an old picture would open the clip after it
        seenEpoch = e;
        for (const Picture& p : queue)
            if (!p.again) ++tally.refused;
        queue.clear();
        lastSlot = -1, lastAt = 0;
    }
    bool gone = false;
    {
        std::lock_guard<std::mutex> lock(frameMu);
        gone = shut ? !IsWindow(cur.window) : !cur.Alive() && (!coming.pool || !coming.Alive()); // the one it moved to may close before its first picture
    }
    if (gone != ((away & kGone) != 0)) Away(kGone, gone); // the game closed: its last picture isn't held till somebody notices
    const bool off = paused || (away & ~kMinimised) != 0; // a minimised one draws nothing: its capture can stay, and is there at once when it's back
    if (off && !shut) CloseCapture();
    else if (!off && shut) Reopen();
    const bool rests = paused || away != 0 || shut;
    if (rests == resting) return resting;
    resting = rests, lastAt = 0; // no hole is filled across it
    owed = 0;
    if (rests) {
        restedAt = now;
    } else {
        lastSlot = -1, lookedAt = iconicSince = wishSince = 0;
        breakAt = (std::max)(now - kResumeSlack, restedAt); // what's kept goes on from here, the time between cut out
        forceKey = true;
    }
    return resting;
}

void Impl::StartEncoding() {
    Listen();
    if (!hardware) softEnd = kSoftOn, soft = std::thread([this] { SoftLoop(); });
    leaned = false; // a new encoder starts at the full bitrate
    const HRESULT modifiable = hardware && codec ? codec->IsModifiable(&CODECAPI_AVEncCommonMeanBitRate) : E_NOTIMPL;
    if (hardware && modifiable != S_OK) Say(kSaidFixedBits, L"the encoder's bitrate can't change on the way, so only the rate eases", modifiable);
    governor.most = hardware ? HalvesMost() + (modifiable == S_OK ? 1 : 0) : 0; // the processor's encoding eases itself (Judge)
    Steer(); // the steps taken so far, put to this encoder
}

int Impl::HalvesMost() const {
    int n = 0;
    for (int f = opt.fps; f % 2 == 0 && f / 2 >= kLeastFps; f /= 2) ++n; // 120: 60, then 30
    return n;
}

void Impl::Say(uint32_t what, const wchar_t* step, HRESULT hr) { // a fallback leaves a trace, once
    if (said & what) return;
    said |= what;
    wchar_t line[256];
    swprintf_s(line, L"[clip] governor: %s (0x%08lx); it goes on without that\n", step, (unsigned long)hr);
    OutputDebugStringW(line);
}

void Impl::Steer() { // the governor's level put into effect: first an even half of the rate, then fewer bits. the encoder and its file stay as they are
    governor.level = (std::min)(governor.level, governor.most);
    const int halves = hardware ? (std::min)(governor.level, HalvesMost()) : 0;
    const bool lean = hardware && governor.level > halves;
    halved = halves; // the encoder's thread retimes the grid and windows' pace with it on its next turn
    if (lean != leaned && codec) {
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_UI4, v.ulVal = lean ? (ULONG)(bitrate * kLeanBits) : (ULONG)bitrate;
        if (const HRESULT hr = codec->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &v); SUCCEEDED(hr)) {
            leaned = lean;
        } else { // said it could, then didn't: the rate is all there is to ease
            Say(kSaidBits, L"the encoder refused another mean bitrate", hr);
            governor.most = HalvesMost(), governor.level = (std::min)(governor.level, governor.most);
        }
        std::lock_guard<std::mutex> lock(madeMu);
        made.mean = Read(codec.Get(), CODECAPI_AVEncCommonMeanBitRate);
    }
    easedFps = halves ? FpsNow() : 0;
    lighter = leaned;
}

bool Impl::StartTiming() { // every so many pictures the gpu's clock is read before and after the conversion. frameMu held
    if (!hardware || !timingOn || timingDue || ++toTime % kTimeEvery) return false;
    if (!timing[0]) {
        const D3D11_QUERY kinds[] = {D3D11_QUERY_TIMESTAMP_DISJOINT, D3D11_QUERY_TIMESTAMP, D3D11_QUERY_TIMESTAMP};
        for (size_t i = 0; i < std::size(kinds); ++i) {
            const D3D11_QUERY_DESC d{kinds[i], 0};
            if (const HRESULT hr = dev->CreateQuery(&d, &timing[i]); FAILED(hr)) {
                for (auto& q : timing) q.Reset();
                timingOn = false;
                Say(kSaidTiming, L"the card has no timestamps for the conversion", hr);
                return false;
            }
        }
    }
    ctx->Begin(timing[0].Get());
    ctx->End(timing[1].Get());
    return true;
}

void Impl::EndTiming() {
    ctx->End(timing[2].Get());
    ctx->End(timing[0].Get());
    timingDue = true;
}

void Impl::ReadTiming() { // the last timed conversion, if the gpu got to it: never waited for, nothing is flushed for it
    if (!timingDue) return;
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT ticks{};
    const HRESULT hr = ctx->GetData(timing[0].Get(), &ticks, sizeof(ticks), D3D11_ASYNC_GETDATA_DONOTFLUSH);
    if (hr == S_FALSE) return; // not done yet: next time
    timingDue = false;
    UINT64 before = 0, after = 0;
    if (hr != S_OK || ticks.Disjoint || !ticks.Frequency) return; // the card's clock changed speed meanwhile: not to be trusted
    if (ctx->GetData(timing[1].Get(), &before, sizeof(before), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK || ctx->GetData(timing[2].Get(), &after, sizeof(after), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK || after < before) return;
    converted = (std::max)(converted, (LONGLONG)((after - before) * (UINT64)kSec / ticks.Frequency));
}

bool Impl::OverBudget() { // this app's video memory past what windows grants it: the game's is being pushed out too
    if (!memCard) return false;
    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
    if (const HRESULT hr = memCard->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info); FAILED(hr)) {
        Say(kSaidBudget, L"the card's video memory budget can't be read", hr);
        memCard.Reset();
        return false;
    }
    return info.Budget && info.CurrentUsage > info.Budget;
}

void Impl::Through(LONGLONG at) { // a picture came out: how long it took since it went in, the slowest kept
    for (const FedAt& f : fedAt)
        if (f.when && f.at == at) {
            slowest = (std::max)(slowest, Now() - f.when);
            return;
        }
}

void Impl::Govern(LONGLONG now) { // once a second, from what's counted anyway: whether the pc is full, and a step down or back up
    if (now - governedAt < kGovernEvery) return;
    const LONGLONG span = governedAt ? now - governedAt : kGovernEvery;
    governedAt = now;
    ReadTiming();
    const uint32_t heldNow = tally.held, fedNow = tally.fed;
    const uint32_t waited = heldNow - heldSeen, went = fedNow - fedSeen;
    heldSeen = heldNow, fedSeen = fedNow;
    const LONGLONG through = std::exchange(slowest, 0), gpu = std::exchange(converted, 0);
    if (!hardware || failed || opt.steady) return; // the processor's encoding has its own; always full quality has none
    CardLoad::Share card3d;
    const bool cardKnown = cardLoad.Look(card3d); // every second, so each look covers one
    if (resting || now < graceUntil) { // nothing to judge, or a start or a new encoder settling: neither full nor calm
        governor.Second(false, false);
        strainRun = 0;
        return;
    }
    const double due = (double)FpsNow() * (double)span / kSec; // pictures the clip's rate asked for meanwhile
    const bool behind = waited > due * kHeldShare; // the encoder still had every surface
    const bool late = went >= due / 2 && through > (std::max)(kLagMost, kLagPictures * Period()); // only while pictures come: a still game's last one waits for the next
    const bool busy = (double)gpu > (double)Period() * kConvertShare;
    const bool squeezed = ring->Behind() || MemoryShort() || OverBudget();
    const bool saver = SavingPower();
    const bool ownFull = behind || late || busy || squeezed;
    const bool cardFull = cardKnown && card3d.busy >= kCardFull && card3d.ours >= kOursMatters && governor.level < HalvesMost(); // only fewer pictures spare the card: fewer bits don't
    const bool cardRoom = !cardKnown || card3d.busy < kCardRoom;
    const bool full = ownFull || cardFull;
    strainRun = ownFull && governor.level >= governor.most ? strainRun + 1 : 0; // a full card alone never makes the next start smaller
    if (strainRun >= Governor::kBadSecs) strained = true;
    if (!governor.Second(full || (saver && governor.level == 0), !full && !saver && cardRoom)) return; // battery saver: a step down, and none back up while it's on
    Steer();
    wchar_t line[256];
    swprintf_s(line, L"[clip] governor: step %d of %d, %d fps%s; held %u, through %lld ms, conversion %lld us, disk or memory %d, battery saver %d, card %.0f%% ours %.0f%%\n", governor.level, governor.most, FpsNow(), leaned ? L", lighter" : L"", waited,
               through / (kSec / 1000), gpu / (kSec / 1000000), squeezed ? 1 : 0, saver ? 1 : 0, card3d.busy * 100, card3d.ours * 100);
    OutputDebugStringW(line);
}

void Impl::EndEncoding(bool whole) { // whole: what's still on its way is kept first
    if (!soft.joinable()) {
        if (whole) Drain();
        return CloseEncoder();
    }
    const LONGLONG until = Now() + kDrainFor;
    while (whole && (copying || (waiting & kFresh)) && Now() < until) {
        if (!(waiting & kFresh)) ReadBack();
        Sleep(1);
    }
    softEnd = whole ? kSoftLast : kSoftNow;
    SetEvent(softReady);
    SetThreadPriority(soft.native_handle(), THREAD_PRIORITY_NORMAL); // someone waits for it now: its last picture shouldn't take for ever on a full pc
    soft.join(); // it drove the encoder, so it lets go of it
}

void Impl::Drain() { // the pictures the encoder still has, on the thread that drives it
    if (!mft || failed) return;
    const LONGLONG until = Now() + kDrainFor;
    auto wait = [&] {
        if (!news) Sleep(1);
        else if (news->Quiet(true)) WaitForSingleObject(news->ready, kPollMs);
        TakeNews();
        return !failed && Now() < until;
    };
    Send();
    while (!queue.empty() && wait()) Send();
    drained = false;
    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
    if (FAILED(mft->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0))) return;
    if (async) {
        while (!drained && wait()) {
        }
        return;
    }
    for (int guard = 0; guard < kDrainMax && TakeOutput() == S_OK; ++guard) {
    }
}

void Impl::EncodeLoop() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    FullSpeed();
    DWORD taskIndex = 0;
    HANDLE task = AvSetMmThreadCharacteristicsW(L"Capture", &taskIndex); // windows' media scheduling: a busy game can't starve it into stutter
    if (task) AvSetMmThreadPriority(task, AVRT_PRIORITY_HIGH);
    StartEncoding();
    int pacedAt = FpsNow(); // the rate the grid runs at
    while (!stop) {
        const HANDLE waits[] = {stopEvent, arrivals->ready, news ? news->ready : nullptr}; // each time round: another encoder has another one
        const DWORD count = news ? 3u : 2u;
        const DWORD ms = !news || news->Quiet(!queue.empty() || resting) ? WaitMs() : 0;
        const DWORD woke = WaitForMultipleObjects(count, waits, FALSE, ms); // asleep until the game drew or the encoder has news
        if (stop || woke == WAIT_FAILED) break;
        ++tally.wakes;
        TakeNews(); // first: what it's done with frees surfaces, what it asks for is fed at once below
        ReadBack(); // as here: a copy that's done makes room for the next
        Govern(Now());
        if (const int want = FpsNow(); want != pacedAt) { // the processor's encoding or the governor changed it: the grid goes on from its last tick, and windows hands over no more than that
            std::lock_guard<std::mutex> lock(frameMu);
            pace.Retime(GridPeriod(cur.refresh, want));
            if (cur.session) LetFaster(cur.session, MinInterval(cur.refresh, want));
            pacedAt = want;
        }
        if (woke != WAIT_OBJECT_0 + 2) { // anything but the encoder's news
            const LONGLONG now = Now(), since = arrivals->since.exchange(0);
            if (since && now - since > Period() / 2) ++tally.late;
            if (changed.exchange(false)) TakeChange();
            if (!Rest(now)) Look(now);
            while (!stop && TakePicture()) Send();
        }
        HoldStill();
        Send();
        Doubt();
    }
    EndEncoding(finishing);
    queue.clear();
    if (!hardware && softStep > 0) tooSlow = true;
    if (task) AvRevertMmThreadCharacteristics(task);
    CoUninitialize();
}

void Impl::CloseEncoder() { // let go on the thread that drove it
    if (mft) {
        mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        ComPtr<IMFShutdown> down;
        if (SUCCEEDED(mft.As(&down))) down->Shutdown(); // one that calls back has it: its threads stop, and it forgets us
    }
    if (news) news->Close();
    news = nullptr;
    mft.Reset(), events.Reset(), codec.Reset(), ownOut.Reset();
    if (!workQueue) return;
    const ULONGLONG until = GetTickCount64() + kLastCallMs;
    while (tracked && std::any_of(std::begin(returns->out), std::end(returns->out), [](const std::atomic<int>& n) { return n > 0; }) && GetTickCount64() < until) Sleep(1); // the last surfaces come back over this queue
    MFUnlockWorkQueue(workQueue);
    workQueue = 0;
}

HRESULT Impl::OpenGameSound(int which, DWORD pid, HANDLE ready, ComPtr<IAudioClient>& client) { // 1 the game's own, 2 everything but astraeus: its cues stay out
    auto handler = winrt::make_self<Activation>();
    AUDIOCLIENT_ACTIVATION_PARAMS& ap = handler->params;
    ap.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    ap.ProcessLoopbackParams.TargetProcessId = pid;
    ap.ProcessLoopbackParams.ProcessLoopbackMode = which == 1 ? PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE : PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE;
    PROPVARIANT pv{};
    pv.vt = VT_BLOB;
    pv.blob.cbSize = sizeof(ap);
    pv.blob.pBlobData = reinterpret_cast<BYTE*>(&ap);
    ComPtr<IActivateAudioInterfaceAsyncOperation> op;
    HRESULT hr = ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &pv, handler.get(), &op); // one app's sound: documented from build 20348
    if (FAILED(hr)) return hr;
    const HANDLE waits[] = {stopEvent, handler->done};
    const DWORD got = WaitForMultipleObjects(2, waits, FALSE, kActivateMs);
    if (got != WAIT_OBJECT_0 + 1) return got == WAIT_TIMEOUT ? __HRESULT_FROM_WIN32(ERROR_TIMEOUT) : E_ABORT; // too late, or it's over: the answer finds the handler, not us
    HRESULT made = E_FAIL;
    ComPtr<IUnknown> unk;
    if (FAILED(hr = op->GetActivateResult(&made, &unk))) return hr;
    if (FAILED(made)) return made;
    if (FAILED(hr = unk.As(&client))) return hr;
    if (FAILED(hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK, kAudioBuffer, 0, &kSoundFormat, nullptr))) return hr;
    return client->SetEventHandle(ready);
}

HRESULT Impl::MicDevice(ComPtr<IMMDevice>& device, std::wstring& id, bool& named) { // the microphone asked for: the one windows uses for voice chat, or one by its id. the microphone's thread
    std::wstring want;
    {
        std::lock_guard<std::mutex> lock(earMu);
        want = micId;
    }
    named = !want.empty();
    HRESULT hr = E_POINTER;
    if (!devices && FAILED(hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&devices)))) return hr;
    if (named) hr = devices->GetDevice(want.c_str(), &device); // unplugged: failed until it's back, windows' default isn't taken instead
    else if (FAILED(hr = devices->GetDefaultAudioEndpoint(eCapture, eCommunications, &device))) hr = devices->GetDefaultAudioEndpoint(eCapture, eConsole, &device);
    if (FAILED(hr)) return hr;
    DWORD state = 0;
    if (FAILED(hr = device->GetState(&state))) return hr;
    if (state != DEVICE_STATE_ACTIVE) return AUDCLNT_E_DEVICE_INVALIDATED;
    LPWSTR raw = nullptr;
    if (FAILED(hr = device->GetId(&raw))) return hr;
    id = raw;
    CoTaskMemFree(raw);
    return S_OK;
}

HRESULT Impl::OpenMic(HANDLE ready, ComPtr<IAudioClient>& client) { // turned by windows into the same 48 khz stereo the game's sound is kept in
    ComPtr<IMMDevice> device;
    std::wstring id;
    bool named = false;
    HRESULT hr = MicDevice(device, id, named);
    if (FAILED(hr)) return hr;
    micShared = false, micLookedAt = GetTickCount64();
    micSound.headset = false;
    if (!named && Headset(device.Get())) {
        if (!InUse(device.Get())) return micSound.headset = true, kLeftOut; // picked by name, it's opened all the same
        micShared = true;
    }
    if (FAILED(hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.GetAddressOf())))) return hr;
    if (FAILED(hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY, kAudioBuffer, 0, &kSoundFormat, nullptr))) return hr;
    if (FAILED(hr = client->SetEventHandle(ready))) return hr;
    micOpen = id;
    return S_OK;
}

void Impl::WatchMics(bool on) { // the microphone's thread: one plugged back in or made the default is opened at once
    if (!on) {
        if (devices && micWatch) devices->UnregisterEndpointNotificationCallback(micWatch.get());
        micWatch = nullptr;
        devices.Reset();
        return;
    }
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&devices));
    if (FAILED(hr)) return Trace(L"microphones can't be listed; each is opened again every half second instead", hr);
    micWatch = winrt::make_self<MicWatch>(micSound.turn);
    if (FAILED(hr = devices->RegisterEndpointNotificationCallback(micWatch.get()))) {
        micWatch = nullptr;
        Trace(L"windows doesn't tell of microphones coming and going; each is opened again every half second instead", hr);
    }
}

bool Impl::Moved(Source& s, int which, DWORD pid) { // the sound's thread: another process's, or another microphone, is to be heard now
    if (&s == &gameSound) return which == 1 && s.look.exchange(false) && SoundTarget(soundWindow) != pid;
    const bool news = (micWatch && micWatch->moved.exchange(false)) | s.look.exchange(false);
    const ULONGLONG now = GetTickCount64();
    const bool due = micShared && now - micLookedAt >= kHeadsetLookMs;
    if (!news && !due) return false;
    if (due) micLookedAt = now;
    ComPtr<IMMDevice> device;
    std::wstring id;
    bool named = false;
    if (FAILED(MicDevice(device, id, named))) return false; // the open one goes on until windows says it's gone
    if (id != micOpen) return true;
    return micShared && !named && !InUse(device.Get()); // the other app let go of the headset: so does this one
}

void Impl::SoundLoop(Source& s) { // one sound's thread, from when it's first wanted to the end: the rest goes on undisturbed while it's switched or opened again
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    DWORD taskIndex = 0;
    FullSpeed();
    HANDLE task = AvSetMmThreadCharacteristicsW(L"Audio", &taskIndex); // sound taken on time even with the processor busy
    HANDLE ready = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    const bool game = &s == &gameSound;
    if (!game) WatchMics(true);
    const HANDLE waits[] = {stopEvent, s.turn};
    DWORD gone = 0; // a process that ended: not opened again
    int fails = 0;
    while (!stop) {
        const int which = s.want;
        if (!which) { // not wanted: until something changes
            s.open = false, s.hr = S_OK, s.headset = false, fails = 0;
            WaitForMultipleObjects(2, waits, FALSE, INFINITE);
            continue;
        }
        s.look = false;
        DWORD pid = 0;
        HANDLE exited = nullptr;
        HRESULT hr = S_OK;
        ComPtr<IAudioClient> client;
        ComPtr<IAudioCaptureClient> capture;
        if (game) {
            pid = which == 1 ? SoundTarget(soundWindow) : GetCurrentProcessId();
            if (which == 1 && (!pid || pid == gone)) hr = kNoProcess;
            else {
                if (which == 1) exited = OpenProcess(SYNCHRONIZE, FALSE, pid); // its end wakes this thread: a starter gone, the game's own may be another
                hr = OpenGameSound(which, pid, ready, client);
            }
        } else {
            hr = OpenMic(ready, client);
        }
        if (SUCCEEDED(hr)) hr = client->GetService(IID_PPV_ARGS(&capture));
        if (SUCCEEDED(hr)) {
            s.open = true, s.heard = false, s.hr = S_OK, s.told = S_OK, fails = 0;
            hr = Hear(s, which, client.Get(), capture.Get(), ready, exited, pid);
            s.open = false;
        }
        if (exited) {
            if (WaitForSingleObject(exited, 0) == WAIT_OBJECT_0) gone = pid;
            CloseHandle(exited);
        }
        if (stop) break;
        if (SUCCEEDED(hr)) continue; // another process, microphone or choice: opened at once
        s.hr = hr;
        if (hr != s.told && hr != kLeftOut && hr != kNoProcess) s.told = hr, Trace(game ? L"the game's sound failed; it's opened again" : L"the microphone failed; it's opened again", hr);
        const DWORD rest = hr == kNoProcess ? INFINITE : hr == kLeftOut ? kHeadsetLookMs : ++fails > kReopenTries ? kReopenSlowMs : kReopenMs; // a microphone plugged back in wakes it at once
        WaitForMultipleObjects(2, waits, FALSE, rest);
    }
    if (!game) WatchMics(false);
    CloseHandle(ready);
    if (task) AvRevertMmThreadCharacteristics(task);
    CoUninitialize();
}

HRESULT Impl::Hear(Source& s, int which, IAudioClient* client, IAudioCaptureClient* capture, HANDLE ready, HANDLE exited, DWORD pid) { // until the end, until another sound is wanted, or until it fails: windows gathers it, and it's fetched ten times a second. S_FALSE: whose sound it is changed
    {
        std::lock_guard<std::mutex> lock(s.mu);
        s.pcm.assign((size_t)kAudioChunk * kChannels, 0);
        s.from = capture, s.due = 0, s.holes = 0, s.calm = true, s.broke = S_OK, s.end = 0; // a stream opened anew starts after a gap
    }
    HANDLE waits[4] = {stopEvent, s.turn};
    DWORD count = 2;
    if (exited) waits[count++] = exited;
    const DWORD calmCount = count, gotExit = exited ? WAIT_OBJECT_0 + 2 : WAIT_FAILED;
    waits[count++] = ready;
    bool calm = true, going = false;
    HRESULT hr = S_OK;
    while (!stop && s.want == which && hr == S_OK) {
        if (Moved(s, which, pid)) {
            hr = S_FALSE;
            break;
        }
        if (paused || away != 0) { // nothing to hear: windows lets go of the microphone too
            if (going) {
                std::lock_guard<std::mutex> lock(s.mu);
                Fetch(s); // up to here it's kept
                client->Stop(), client->Reset();
                s.due = 0, going = false;
            }
            if (WaitForMultipleObjects(calmCount, waits, FALSE, INFINITE) == gotExit) hr = S_FALSE;
            continue;
        }
        if (!going) {
            if (FAILED(hr = client->Start())) break;
            going = true;
        }
        const DWORD got = WaitForMultipleObjects(calm ? calmCount : count, waits, FALSE, calm ? kSoundEveryMs : kAudioWaitMs);
        if (stop) break;
        if (got == gotExit) hr = S_FALSE; // the process ended: whose sound it is is looked at again
        std::lock_guard<std::mutex> lock(s.mu);
        if (FAILED(Fetch(s)) || FAILED(s.broke)) hr = s.broke; // a save's fetch may have found it gone
        calm = s.calm;
    }
    std::lock_guard<std::mutex> lock(s.mu);
    if (going && SUCCEEDED(s.broke)) Fetch(s), client->Stop();
    KeepSound(s);
    s.from.Reset();
    return FAILED(s.broke) ? s.broke : hr;
}

HRESULT Impl::Fetch(Source& s) { // all windows has ready; s.mu held. a failure: the stream is gone, its thread opens it again
    UINT32 frames = 0;
    HRESULT hr = S_OK;
    for (bool later = false; s.from && SUCCEEDED(hr = s.from->GetNextPacketSize(&frames)) && frames; later = true) {
        BYTE* data = nullptr;
        DWORD flags = 0;
        UINT64 qpc = 0;
        if (FAILED(hr = s.from->GetBuffer(&data, &frames, &flags, nullptr, &qpc)) || hr == AUDCLNT_S_BUFFER_EMPTY) break;
        LONGLONG at = (LONGLONG)qpc; // stamped by windows on the clock the pictures use
        if (!qpc) at = later && s.due ? s.due : Now() - (LONGLONG)frames * kSec / kRate, s.calm = false; // not stamped: when it came has to do, so it's fetched as it comes
        else if (s.due && at - s.due > kSoundHole && at - s.due < kSoundEvery && ++s.holes >= kSoundHoles) s.calm = false; // a longer one is the sound itself starting late
        s.due = at + (LONGLONG)frames * kSec / kRate;
        if (!paused) AddSound(s, flags & AUDCLNT_BUFFERFLAGS_SILENT ? nullptr : data, frames, at, (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) != 0);
        s.from->ReleaseBuffer(frames);
    }
    if (FAILED(hr)) s.broke = hr;
    return hr;
}

void FoldOneSided(int16_t* p, uint32_t frames) { // a microphone that fills one side only: that side on both
    int left = 0, right = 0;
    for (uint32_t i = 0; i < frames; ++i) left = (std::max)(left, std::abs((int)p[2 * i])), right = (std::max)(right, std::abs((int)p[2 * i + 1]));
    const int from = right <= kOneSided && left > kOneSidedLoud ? 0 : left <= kOneSided && right > kOneSidedLoud ? 1 : -1;
    if (from < 0) return;
    for (uint32_t i = 0; i < frames; ++i) p[2 * i + 1 - from] = p[2 * i + from];
}

void Impl::AddSound(Source& s, const BYTE* data, uint32_t frames, LONGLONG at, bool broken) { // null: silence. s.mu held
    if (broken || !s.end || at > s.end + kSoundGap || at < s.end - kSoundGap) KeepSound(s), s.fresh = true; // a real gap: what's before it ends there. less is the stamps' wobble, and the save's fit takes it out
    const LONGLONG first = at;
    uint32_t done = 0;
    while (frames) {
        if (!s.frames) s.at = first + (LONGLONG)done * kSec / kRate, s.startsFresh = std::exchange(s.fresh, false);
        const uint32_t n = (std::min)(frames, kAudioChunk - s.frames);
        const size_t samples = (size_t)n * kChannels;
        int16_t* to = s.pcm.data() + (size_t)s.frames * kChannels;
        if (data) {
            std::memcpy(to, data, samples * sizeof(int16_t));
            data += samples * sizeof(int16_t);
            if (&s == &micSound) FoldOneSided(to, n);
            if (!s.loud) s.loud = std::any_of(to, to + samples, [](int16_t v) { return v != 0; });
            if (s.loud) s.heard = true;
        } else {
            std::fill_n(to, samples, (int16_t)0);
        }
        s.frames += n, frames -= n, done += n;
        s.end = first + (LONGLONG)done * kSec / kRate;
        if (s.frames == kAudioChunk) KeepSound(s);
    }
}

void Impl::KeepSound(Source& s) { // the part filled so far goes to the ring and is listed; s.mu held
    if (!s.frames) return;
    Sound k;
    k.at = s.at, k.frames = s.frames, k.silent = !s.loud, k.fresh = s.startsFresh; // silence takes no room
    s.frames = 0, s.loud = false;
    if (k.silent) k.pos = ring->End();
    else if (!ring->Put(s.pcm.data(), (size_t)k.frames * kChannels * sizeof(int16_t), k.pos)) return void(s.fresh = true); // the disk is behind: this bit stays silent, a gap the next doesn't go on from
    std::lock_guard<std::mutex> lock(keepMu);
    std::deque<Sound>& into = s.kept;
    if (k.silent && !into.empty() && into.back().silent && into.back().frames < kQuietMost && !k.fresh) into.back().frames += k.frames, into.back().pos = k.pos;
    else into.push_back(k);
    s.keptFrames += k.frames;
    const uint64_t keep = (uint64_t)(keepSecs.load() + 2 * kKeepExtra / kSec) * kRate;
    while (s.keptFrames - into.front().frames > keep) s.keptFrames -= into.front().frames, into.pop_front();
    if (video.empty()) { // no picture yet to go by
        uint64_t oldest = ring->End();
        for (const Source* o : {&gameSound, &micSound})
            if (!o->kept.empty()) oldest = (std::min)(oldest, o->kept.front().pos);
        ring->Forget(oldest);
    }
}

void Impl::Pause(bool on) {
    if (stop || paused == on) return;
    if (on) {
        {
            std::unique_lock<std::mutex> lock(saveMu); // a save asked for before takes what there is first, one still waiting out its seconds too
            hurry = true;
            saveCv.notify_all();
            saveCv.wait(lock, [this] { return snapping == 0; });
            hurry = false;
        }
        pausedAt = Now();
        paused = true; // first, so nothing still on its way is kept after the clearing
        for (Source* s : {&gameSound, &micSound}) {
            std::lock_guard<std::mutex> lock(s->mu);
            s->frames = 0, s->loud = false, s->end = 0;
        }
    }
    {
        std::lock_guard<std::mutex> lock(keepMu);
        video.clear(), runs.clear(); // nothing from before the pause joins what comes after
        for (Source* s : {&gameSound, &micSound}) s->kept.clear(), s->keptFrames = 0;
        ring->Forget(ring->End()); // and its memory goes back
    }
    if (on) {
        ++epoch;
        return Turn();
    }
    keptFrom = (std::max)(Now() - kResumeSlack, pausedAt);
    graceUntil = Now() + kGrace;
    paused = false;
    forceKey = true; // after it: a keyframe made while still paused would be thrown away
    Turn();
}

bool Impl::Follow(HWND w) { // the old window goes on until the new one has a picture
    if (stop) return false;
    std::lock_guard<std::mutex> one(captureMu);
    bool known = true;
    Shot extra;
    {
        std::lock_guard<std::mutex> lock(frameMu);
        if (shut) cur.window = w; // opened when there's something to record again
        else if (w == cur.window && cur.Alive()) extra = std::exchange(coming, Shot{}); // back before the other one came
        else known = coming.pool && w == coming.window;
    }
    CloseShot(extra);
    if (!known && !Open(w, &Impl::coming)) return false;
    DWORD was = 0, now = 0;
    GetWindowThreadProcessId(soundWindow.exchange(w), &was);
    GetWindowThreadProcessId(w, &now);
    if (was != now) gameSound.look = true; // a starter handed over: the sound's thread looks whose it is now
    Turn();
    return true;
}

void Impl::Finish() {
    finishing = true;
    Stop();
    DropSurfaces();
    for (auto& q : timing) q.Reset();
    memCard.Reset();
    vctx.Reset(), vdev.Reset(), ctx.Reset(), dev.Reset();
    rtDevice = nullptr;
}

State Impl::Health() const {
    if (stop || failed || ring->Broken()) return State::Lost;
    if (paused || away != 0 || arrivals->count == 0) return State::Waiting; // a closed window too: the game's next one is followed, and what's kept goes on
    const LONGLONG now = Now(), nod = arrivals->since, most = hardware ? kSilentFor : kSilentSoft;
    if (now < graceUntil) return State::Ok;
    if (nod && now - nod > most) return State::Lost; // its thread never came for a picture: it hangs in the driver
    return owed >= kOwedMost && now - owedSince > most ? State::Lost : State::Ok;
}

size_t Impl::Bytes() const { return (size_t)ring->Used(); }

Stats Impl::Counts() const {
    Stats s;
    s.arrived = arrivals->count, s.refused = tally.refused, s.held = tally.held, s.dropped = tally.dropped;
    s.repeated = tally.repeated, s.fed = tally.fed, s.encoded = tally.encoded, s.unkept = tally.unkept, s.late = tally.late;
    s.wakes = tally.wakes, s.writes = ring->Writes();
    s.longestMs = (double)tally.longest * 1000 / kSec;
    return s;
}

double Impl::Seconds() const {
    std::lock_guard<std::mutex> lock(keepMu);
    return video.empty() ? 0 : (double)(Closed(Newest()) + Newest().dur - Closed(video.front()->pics.front())) / kSec;
}

Impl::Range Impl::Pick(LONGLONG span, LONGLONG end) const { // the pictures of a clip that long that ends there. keepMu held
    if (video.empty()) return {};
    size_t last = video.size();
    while (last > 1 && video[last - 1]->pics.front().at > end) --last; // begun after the key went down
    const std::vector<Packet>& tail = video[last - 1]->pics;
    size_t count = (size_t)(std::upper_bound(tail.begin(), tail.end(), end, [](LONGLONG t, const Packet& p) { return t < p.at; }) - tail.begin());
    count = (std::max)(count, (size_t)1);
    auto together = [&](size_t until) { // where the stretch that ends before this place begins: as far back as the pictures fit into one clip. another size always opens a group
        size_t r = (size_t)(video[until - 1]->pics.front().run - runs.front().id);
        while (r > 0 && Joins(*runs[r - 1].format, *runs[r].format)) --r;
        const int opens = runs[r].id;
        return (size_t)(std::partition_point(video.begin(), video.begin() + (ptrdiff_t)until, [opens](const std::shared_ptr<Group>& g) { return g->pics.front().run < opens; }) - video.begin());
    };
    auto length = [&](size_t group, const Packet& to) { return Closed(to) + to.dur - Closed(video[group]->pics.front()); };
    const Packet* newest = &tail[count - 1];
    size_t first = together(last);
    if (first && length(first, *newest) < kTooShort) { // the size changed this very moment, maybe as the game closed: what was before it is the clip
        const size_t before = together(first);
        const Packet& was = video[first - 1]->pics.back();
        if (length(before, was) > length(first, *newest)) newest = &was, last = first, first = before, count = video[last - 1]->pics.size();
    }
    const LONGLONG from = Closed(*newest) + newest->dur - (std::max)(span, kSec);
    const auto after = std::partition_point(video.begin() + (ptrdiff_t)first + 1, video.begin() + (ptrdiff_t)last, [&](const std::shared_ptr<Group>& g) { return Closed(g->pics.front()) <= from; });
    return {(size_t)(after - video.begin()) - 1, last, count}; // the last keyframe at or before the start: the clip is never short
}

double Impl::Length(int secs) const {
    const LONGLONG end = Now() + kPressSlack;
    std::lock_guard<std::mutex> lock(keepMu);
    const Range r = Pick(secs * kSec, end);
    if (r.first == r.last) return 0;
    const Packet& newest = video[r.last - 1]->pics[r.count - 1];
    return (std::min)((double)secs, (double)(Closed(newest) + newest.dur - Closed(video[r.first]->pics.front())) / kSec);
}

struct Span { // a stretch of pictures with nothing cut out
    LONGLONG from = 0, to = 0, lost = 0; // now() clock; how much was cut out before it
};

struct Snapshot { // what one save writes: where it all is in the ring, and a hold on it, so recording goes on meanwhile
    std::unique_ptr<Stretch> kept;
    std::vector<Packet> video;
    std::vector<Sound> audio, mic; // as kept, windows' own stamps on them: the save fits them to the clock
    std::vector<Span> spans; // the stretches of pictures, and the breaks cut out before each
    std::vector<BYTE> header;
    UINT width = 0, height = 0, bitrate = 0;
    int fps = 60;
    bool sound = false;
    bool unheard = false; // the game's sound was wanted, and it failed or was silent all through
};

constexpr double kTick = (double)kSec / kRate; // one frame of sound at 48 khz, on the clock

float Hermite(float a, float b, float c, float d, float f) { // between b and c, f of the way: smooth through all four
    const float c1 = 0.5f * (c - a), c2 = a - 2.5f * b + 2 * c - 0.5f * d, c3 = 0.5f * (d - a) + 1.5f * (b - c);
    return ((c3 * f + c2) * f + c1) * f + b;
}

class SoundLine { // one source's sound in a save. each stretch without a real gap is fitted to the clock over 10 s and read at the rate found, so a device a little fast or slow stays with the pictures, and never jumps
public:
    SoundLine(const std::vector<Sound>& list, Stretch& from) : chunks(list), ring(from) {
        for (size_t i = 0; i < chunks.size(); ++i) {
            if (runs.empty() || chunks[i].fresh) runs.push_back(Run{i, i});
            runs.back().last = i + 1;
        }
        for (Run& r : runs) Fit(r);
        Trim();
    }
    void Add(double t, float* to) { // the sound heard at t on the now() clock, added to one frame
        Run* r = Find(t);
        if (!r) return;
        size_t k = r->lastLaid;
        if (k + 1 >= r->time.size() || t < r->time[k] || t >= r->time[k + 1]) k = r->lastLaid = (size_t)(std::upper_bound(r->time.begin(), r->time.end() - 1, t) - r->time.begin()) - 1; // t is within it: never before the first
        double p = r->frame[k] + (t - r->time[k]) * (r->frame[k + 1] - r->frame[k]) / (r->time[k + 1] - r->time[k]);
        if (!r->shifted) r->shift = p - std::floor(p + 0.5), r->shifted = true; // its first frame on the clip's own: a device at 48 khz is copied as it is
        p -= r->shift;
        const double fadeT = kFadeFrames * kTick;
        const float g = (float)(std::min)({1.0, (t - r->from) / fadeT, (r->until - t) / fadeT});
        if (g <= 0) return;
        const LONGLONG whole = (LONGLONG)r->frame.back();
        const LONGLONG i0 = (LONGLONG)std::floor(p);
        const float f = (float)(p - (double)i0);
        const int16_t* at[4];
        for (int j = 0; j < 4; ++j) at[j] = FrameAt(*r, (std::clamp)(i0 - 1 + j, (LONGLONG)0, whole - 1));
        for (UINT ch = 0; ch < kChannels; ++ch) {
            float v[4];
            for (int j = 0; j < 4; ++j) v[j] = at[j] ? at[j][ch] / 32768.0f : 0;
            to[ch] += g * (f == 0 ? v[1] : Hermite(v[0], v[1], v[2], v[3], f));
        }
    }

private:
    struct Run {
        size_t first = 0, last = 0; // its chunks
        std::vector<double> frame, time; // where each chunk begins within it, and when by the fit; one more for its end
        double from = 0, until = 0; // the part it's heard in: a later one overwrites it
        double shift = 0;
        bool shifted = false;
        size_t lastLaid = 0, read = 0; // the chunk last laid and last read
    };
    struct Held {
        size_t chunk = SIZE_MAX;
        bool ok = false;
        std::vector<int16_t> pcm;
    };
    void Fit(Run& r) {
        const size_t n = r.last - r.first;
        r.frame.resize(n + 1), r.time.resize(n + 1);
        double f = 0;
        for (size_t i = 0; i < n; ++i) r.frame[i] = f, f += chunks[r.first + i].frames;
        r.frame[n] = f;
        const LONGLONG base = chunks[r.first].at;
        auto stamp = [&](size_t i) { return (double)(chunks[r.first + i].at - base); };
        size_t lo = 0, hi = 0;
        double slope = kTick;
        for (size_t i = 0; i < n; ++i) {
            const double t = stamp(i);
            while (lo < i && stamp(lo) < t - kFitHalf) ++lo;
            while (hi < n && (hi <= i || stamp(hi) <= t + kFitHalf)) ++hi;
            double sx = 0, sy = 0, sxx = 0, sxy = 0;
            const double m = (double)(hi - lo);
            for (size_t j = lo; j < hi; ++j) {
                const double x = r.frame[j] - r.frame[i], y = stamp(j) - t;
                sx += x, sy += y, sxx += x * x, sxy += x * y;
            }
            const double mx = sx / m, my = sy / m, vxx = sxx - sx * mx, vxy = sxy - sx * my;
            slope = r.frame[hi - 1] - r.frame[lo] >= kRate && vxx > 0 ? (std::clamp)(vxy / vxx, kTick * (1 - kDriftMost), kTick * (1 + kDriftMost)) : kTick; // under a second to go by: as it says it is
            r.time[i] = (double)base + t + my - slope * mx;
            if (i > 0) r.time[i] = (std::max)(r.time[i], r.time[i - 1] + 0.5 * kTick * chunks[r.first + i - 1].frames); // always on
        }
        r.time[n] = r.time[n - 1] + slope * chunks[r.last - 1].frames;
    }
    void Trim() { // where two stretches of one source overlap, the later is heard: nothing within one source is added up
        for (Run& r : runs) r.from = r.time.front(), r.until = r.time.back();
        for (size_t a = 0; a < runs.size(); ++a)
            for (size_t b = a + 1; b < runs.size(); ++b) {
                Run& r = runs[a];
                const Run& l = runs[b];
                if (l.from <= r.from && l.until > r.from) r.from = (std::min)(l.until, r.until);
                else if (l.from > r.from && l.from < r.until) r.until = l.from;
            }
        for (size_t i = 0; i < runs.size(); ++i)
            if (runs[i].from < runs[i].until) order.push_back(i);
        std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return runs[a].from < runs[b].from; });
    }
    Run* Find(double t) { // the stretch heard at t, null: silence
        if (order.empty()) return nullptr;
        auto covers = [&](size_t h) { return h < order.size() && runs[order[h]].from <= t && (h + 1 == order.size() || t < runs[order[h + 1]].from); };
        if (!covers(hint) && covers(hint + 1)) ++hint; // the usual change: on to the next
        else if (!covers(hint)) {
            const size_t up = (size_t)(std::upper_bound(order.begin(), order.end(), t, [&](double v, size_t i) { return v < runs[i].from; }) - order.begin());
            if (up == 0) return nullptr;
            hint = up - 1;
        }
        Run& r = runs[order[hint]];
        return t < r.until ? &r : nullptr;
    }
    const int16_t* FrameAt(Run& r, LONGLONG at) { // one frame of a stretch, null: silence or not there any more
        size_t k = r.read;
        const double x = (double)at;
        if (k + 1 >= r.frame.size() || x < r.frame[k] || x >= r.frame[k + 1]) k = r.read = (size_t)(std::upper_bound(r.frame.begin(), r.frame.end() - 1, x) - r.frame.begin()) - 1;
        const size_t chunk = r.first + k;
        if (chunks[chunk].silent) return nullptr;
        const int16_t* pcm = Pcm(chunk);
        return pcm ? pcm + (size_t)(at - (LONGLONG)r.frame[k]) * kChannels : nullptr;
    }
    const int16_t* Pcm(size_t chunk) { // read from the ring once, and kept while it's near
        for (Held& h : held)
            if (h.chunk == chunk) return h.ok ? h.pcm.data() : nullptr;
        Held& h = held[nextHeld++ % std::size(held)];
        h.chunk = chunk;
        h.pcm.resize((size_t)chunks[chunk].frames * kChannels);
        h.ok = ring.Get(chunks[chunk].pos, h.pcm.data(), h.pcm.size() * sizeof(int16_t)); // the disk didn't take it: that bit is silence
        return h.ok ? h.pcm.data() : nullptr;
    }
    const std::vector<Sound>& chunks;
    Stretch& ring;
    std::vector<Run> runs;
    std::vector<size_t> order; // of the runs heard, by when they begin
    size_t hint = 0;
    Held held[3];
    size_t nextHeld = 0;
};

class SoundTracks { // a save's sound, laid out on the pictures' timeline a tenth of a second at a time, read from the ring as it goes: what wasn't heard is silence. mixed in float, then held under -1 db
public:
    struct Track {
        DWORD stream = 0;
        bool game = false; // the game under the voice, or the voice alone
        size_t at = 0; // frames written
        float env = 1; // its limiter's gain
    };
    SoundTracks(IMFSinkWriter* to, const Snapshot& from, LONGLONG opens, size_t count)
        : frames(count), w(to), s(from), start(opens), game(from.audio, *from.kept), mic(from.mic, *from.kept), attack(1 - std::exp(-1.0f / (kRate * kAttackSecs))), release(1 - std::exp(-1.0f / (kRate * kReleaseSecs))) {}
    void UpTo(size_t to) { // whole pieces until every track has reached it, in turn, so no track runs ahead of another
        to = (std::min)(to, frames);
        for (bool more = true; more;) {
            more = false;
            for (Track& t : tracks) {
                if (t.at >= to) continue;
                more = true;
                if (Piece(t)) continue;
                w->NotifyEndOfSegment(t.stream); // this track stops here; the others don't wait for it
                t.at = frames;
            }
        }
    }
    const size_t frames; // the whole clip's
    std::vector<Track> tracks;

private:
    bool Piece(Track& t) {
        const size_t n = (std::min)((size_t)kAudioChunk, frames - t.at), ahead = n + kLookFrames; // a little past it too: the limiter sees a peak coming
        Lay(t.at, ahead);
        need.resize(ahead), mix.resize(ahead * kChannels);
        for (size_t i = 0; i < ahead; ++i) {
            float peak = 0;
            for (UINT ch = 0; ch < kChannels; ++ch) {
                const size_t k = i * kChannels + ch;
                mix[k] = (t.game ? gameHeard[k] : 0) + micHeard[k]; // the game and the voice added, in float: nothing wraps or clips here
                peak = (std::max)(peak, std::fabs(mix[k]));
            }
            need[i] = peak > kCeiling ? kCeiling / peak : 1.0f;
        }
        piece.resize(n * kChannels);
        low.clear();
        for (size_t i = 0, j = 0; i < n; ++i) { // the least gain needed over the next 5 ms, eased into
            for (; j < ahead && j <= i + kLookFrames; ++j) {
                while (!low.empty() && need[low.back()] >= need[j]) low.pop_back();
                low.push_back(j);
            }
            while (low.front() < i) low.pop_front();
            const float want = need[low.front()];
            t.env += (want - t.env) * (want < t.env ? attack : release);
            const float g = (std::min)(t.env, need[i]); // never over the ceiling, even before the gain gets there
            for (UINT ch = 0; ch < kChannels; ++ch) piece[i * kChannels + ch] = (int16_t)std::lrint((std::clamp)(mix[i * kChannels + ch] * g, -1.0f, 1.0f) * 32767.0f);
        }
        ComPtr<IMFSample> sample;
        ComPtr<IMFMediaBuffer> buf;
        BYTE* dst = nullptr;
        const DWORD bytes = (DWORD)(n * kChannels * sizeof(int16_t));
        if (FAILED(MFCreateMemoryBuffer(bytes, &buf)) || FAILED(buf->Lock(&dst, nullptr, nullptr))) return false;
        std::memcpy(dst, piece.data(), bytes);
        buf->Unlock();
        buf->SetCurrentLength(bytes);
        if (FAILED(MFCreateSample(&sample))) return false;
        sample->AddBuffer(buf.Get());
        sample->SetSampleTime((LONGLONG)t.at * kSec / kRate);
        sample->SetSampleDuration((LONGLONG)n * kSec / kRate);
        if (FAILED(w->WriteSample(t.stream, sample.Get()))) return false;
        t.at += n;
        return true;
    }
    void Lay(size_t at, size_t n) { // both sources for these frames of the clip; the tracks take turns on the same ones
        if (at == laidAt && n <= laidN) return;
        laidAt = at, laidN = n;
        gameHeard.assign(n * kChannels, 0), micHeard.assign(n * kChannels, 0);
        for (size_t i = 0; i < n; ++i) {
            const double t = ClockOf(at + i);
            game.Add(t, &gameHeard[i * kChannels]);
            mic.Add(t, &micHeard[i * kChannels]);
        }
    }
    double ClockOf(size_t frame) { // the now() clock a frame of the clip was heard at: the breaks cut out are put back
        const double c = (double)start + (double)frame * kTick;
        const std::vector<Span>& sp = s.spans;
        if (sp.empty()) return c;
        while (spanAt + 1 < sp.size() && c >= (double)(sp[spanAt + 1].from - sp[spanAt + 1].lost)) ++spanAt;
        while (spanAt > 0 && c < (double)(sp[spanAt].from - sp[spanAt].lost)) --spanAt;
        return c + (double)sp[spanAt].lost;
    }
    IMFSinkWriter* w;
    const Snapshot& s;
    const LONGLONG start;
    SoundLine game, mic;
    const float attack, release;
    size_t laidAt = SIZE_MAX, laidN = 0, spanAt = 0;
    std::vector<float> gameHeard, micHeard, mix, need;
    std::vector<int16_t> piece;
    std::deque<size_t> low;
};

size_t Opening(const Snapshot& s) { // the first keyframe that can still be read: the clip opens on it. none: one past the end
    std::vector<BYTE> probe;
    for (size_t i = 0; i < s.video.size(); ++i) {
        if (!s.video[i].key) continue;
        probe.resize(s.video[i].len);
        if (s.kept->Get(s.video[i].pos, probe.data(), probe.size())) return i;
    }
    return s.video.size();
}

HRESULT Write(const Snapshot& s, const std::wstring& path, double& secs, const wchar_t*& what) { // secs: how long it came out. what: what failed, in plain words
    const size_t first = Opening(s);
    if (first == s.video.size()) return what = L"The recording couldn't be read back from the disk", E_FAIL;
    const LONGLONG start = s.video[first].at, end = s.video.back().at + s.video.back().dur;
    HRESULT hr = S_OK;
    ComPtr<IMFAttributes> attr;
    MFCreateAttributes(&attr, 1); // throttling stays on: the clip goes to the disk as it's read instead of gathering in memory. no graphics card asked for: the pictures are only copied
    attr->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4); // an mp4 whatever the name: it's written as .part first
    ComPtr<IMFSinkWriter> w;
    if (FAILED(hr = MFCreateSinkWriterFromURL(path.c_str(), nullptr, attr.Get(), &w))) return what = L"The clips folder can't be written to", hr;
    ComPtr<IMFMediaType> vt;
    MFCreateMediaType(&vt);
    vt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    vt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    vt->SetUINT32(MF_MT_AVG_BITRATE, s.bitrate);
    vt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(vt.Get(), MF_MT_FRAME_SIZE, s.width, s.height);
    MFSetAttributeRatio(vt.Get(), MF_MT_FRAME_RATE, (UINT32)s.fps, 1);
    MFSetAttributeRatio(vt.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    if (!s.header.empty()) vt->SetBlob(MF_MT_MPEG_SEQUENCE_HEADER, s.header.data(), (UINT32)s.header.size());
    DWORD vs = 0, as = 0, ms = 0;
    bool voice = false;
    Label(vt.Get(), true);
    if (FAILED(hr = w->AddStream(vt.Get(), &vs))) Label(vt.Get(), false), hr = w->AddStream(vt.Get(), &vs); // rather unnamed colours than no clip
    if (FAILED(hr) || FAILED(hr = w->SetInputMediaType(vs, vt.Get(), nullptr))) return what = L"The video couldn't be written", hr; // the same type in and out: copied, not encoded again
    bool sound = s.sound;
    if (sound) {
        ComPtr<IMFMediaType> at, pcm;
        MFCreateMediaType(&at);
        at->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        at->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
        at->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kRate);
        at->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kChannels);
        at->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, kBits);
        at->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, kAacBytes);
        MFCreateMediaType(&pcm);
        pcm->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        pcm->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        pcm->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kRate);
        pcm->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kChannels);
        pcm->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, kBits);
        pcm->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, kChannels * kBits / 8);
        pcm->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, kRate * kChannels * kBits / 8);
        sound = SUCCEEDED(w->AddStream(at.Get(), &as)) && SUCCEEDED(w->SetInputMediaType(as, pcm.Get(), nullptr));
        voice = sound && !s.mic.empty() && SUCCEEDED(w->AddStream(at.Get(), &ms)) && SUCCEEDED(w->SetInputMediaType(ms, pcm.Get(), nullptr)); // the voice alone as a second track, to turn down later in an editor
    }
    if (FAILED(hr = w->BeginWriting())) return what = L"The clip couldn't be started", hr;
    SoundTracks laid(w.Get(), s, start, (size_t)((end - start) * kRate / kSec));
    if (sound) laid.tracks.push_back({as, true}); // the game and the voice together, what any player plays
    if (voice) laid.tracks.push_back({ms, false}); // the voice alone
    LONGLONG upTo = start; // what's written ends here
    for (size_t i = first; i < s.video.size(); ++i) {
        const Packet& p = s.video[i];
        const LONGLONG dur = i + 1 < s.video.size() ? s.video[i + 1].at - p.at : p.dur; // a held picture says how long it's held
        ComPtr<IMFSample> sample;
        ComPtr<IMFMediaBuffer> buf;
        BYTE* dst = nullptr;
        if (FAILED(hr = MFCreateMemoryBuffer(p.len, &buf)) || FAILED(hr = buf->Lock(&dst, nullptr, nullptr))) return what = L"Out of memory while saving", hr;
        const bool read = s.kept->Get(p.pos, dst, p.len);
        buf->Unlock();
        if (!read) break; // a hole can't be played across: the clip ends before it
        buf->SetCurrentLength(p.len);
        if (FAILED(hr = MFCreateSample(&sample))) return what = L"Out of memory while saving", hr;
        sample->AddBuffer(buf.Get());
        sample->SetSampleTime(p.at - start);
        sample->SetSampleDuration(dur);
        if (p.key) sample->SetUINT32(MFSampleExtension_CleanPoint, TRUE);
        if (FAILED(hr = w->WriteSample(vs, sample.Get()))) return what = L"The clip couldn't be written", hr;
        upTo = p.at + dur;
        laid.UpTo((size_t)((upTo - start) * kRate / kSec)); // the sound up to this picture's end before the next one: neither stream is ever far ahead, not even when the clip opens late
    }
    secs = (double)(upTo - start) / kSec;
    if (FAILED(hr = w->Finalize())) return what = L"The clip couldn't be finished", hr; // the sound is as long as the pictures by now, also when they ended at a hole
    return S_OK;
}

uint64_t Big(const BYTE* p, int bytes) { // a number as an mp4 has them, the big end first
    uint64_t v = 0;
    for (int i = 0; i < bytes; ++i) v = v << 8 | p[i];
    return v;
}

constexpr uint32_t Kind(const char (&s)[5]) { return (uint32_t)(BYTE)s[0] << 24 | (uint32_t)(BYTE)s[1] << 16 | (uint32_t)(BYTE)s[2] << 8 | (uint32_t)(BYTE)s[3]; }

bool ReadAt(HANDLE f, uint64_t at, BYTE* to, DWORD n) {
    OVERLAPPED o{};
    o.Offset = (DWORD)at, o.OffsetHigh = (DWORD)(at >> 32);
    DWORD got = 0;
    return ReadFile(f, to, n, &got, &o) && got == n;
}

struct Box { // an mp4 is boxes within boxes
    uint32_t kind = 0;
    uint64_t body = 0, end = 0; // from the file's start
};

bool BoxAt(HANDLE f, uint64_t at, uint64_t end, Box& b) { // false: none that fits in there
    constexpr DWORD kHead = 8;
    BYTE h[2 * kHead];
    if (end - at < kHead || !ReadAt(f, at, h, kHead)) return false;
    uint64_t size = Big(h, 4), head = kHead;
    if (size == 1) { // too big for its short form
        if (end - at < 2 * kHead || !ReadAt(f, at + kHead, h + kHead, kHead)) return false;
        size = Big(h + kHead, 8), head = 2 * kHead;
    } else if (size == 0) { // to the end
        size = end - at;
    }
    if (size < head || size > end - at) return false;
    b.kind = (uint32_t)Big(h + 4, 4), b.body = at + head, b.end = at + size;
    return true;
}

bool Within(HANDLE f, const Box& in, uint32_t kind, Box& b) { // the first of that kind directly inside
    for (uint64_t at = in.body; at < in.end && BoxAt(f, at, in.end, b); at = b.end)
        if (b.kind == kind) return true;
    return false;
}

bool Whole(HANDLE f, double& secs) { // the boxes run right to the file's end and the index is among them: it's written last
    constexpr DWORD kTimes = 36, kMaker = 12; // bytes of a box, as far as its times go, or what kind of track it is
    secs = 0;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(f, &size)) return false;
    const uint64_t all = (uint64_t)size.QuadPart;
    Box b, index, head;
    for (uint64_t at = 0; at < all; at = b.end) {
        if (!BoxAt(f, at, all, b)) return false;
        if (b.kind == Kind("moov")) index = b;
    }
    BYTE d[kTimes];
    if (!index.kind || !Within(f, index, Kind("mvhd"), head) || !ReadAt(f, head.body, d, kTimes)) return false;
    const uint64_t scale = Big(d + (d[0] == 1 ? 20 : 12), 4); // ticks a second. a box's second form has longer numbers
    for (uint64_t at = index.body; at < index.end && BoxAt(f, at, index.end, b); at = b.end) {
        Box media, maker;
        if (b.kind != Kind("trak") || !Within(f, b, Kind("mdia"), media) || !Within(f, media, Kind("hdlr"), maker)) continue;
        if (!ReadAt(f, maker.body, d, kMaker) || Big(d + 8, 4) != Kind("vide") || !Within(f, b, Kind("tkhd"), head) || !ReadAt(f, head.body, d, kTimes)) continue;
        const bool longer = d[0] == 1;
        const uint64_t ticks = Big(d + (longer ? 28 : 20), longer ? 8 : 4);
        if (scale && ticks != (longer ? UINT64_MAX : (uint64_t)UINT32_MAX)) secs = (double)ticks / (double)scale; // all ones: it doesn't say
    }
    return true;
}

template <class F> DWORD Insist(F&& step) { // windows' error, 0: it went well in the end
    for (int i = 1;; ++i) {
        if (step()) return ERROR_SUCCESS;
        const DWORD e = GetLastError();
        if (i >= kInsist || (e != ERROR_SHARING_VIOLATION && e != ERROR_LOCK_VIOLATION && e != ERROR_ACCESS_DENIED)) return e ? e : ERROR_GEN_FAILURE;
        Sleep(kInsistMs);
    }
}

HRESULT Settle(const std::wstring& file, double secs, const wchar_t*& what) { // what's written is really on the disk, and as long as it should be
    what = L"The clip couldn't be finished";
    HANDLE f = INVALID_HANDLE_VALUE;
    const DWORD shut = Insist([&] {
        f = CreateFileW(file.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        return f != INVALID_HANDLE_VALUE;
    });
    if (shut) return HRESULT_FROM_WIN32(shut);
    const DWORD e = FlushFileBuffers(f) ? 0 : GetLastError();
    double got = 0;
    const bool whole = Whole(f, got);
    CloseHandle(f);
    if (e && e != ERROR_INVALID_FUNCTION && e != ERROR_NOT_SUPPORTED) return HRESULT_FROM_WIN32(e); // not every drive can be told to
    if (whole && (got <= 0 || got + kShortBy >= secs)) return S_OK;
    what = L"The file came out shorter than the clip";
    return E_FAIL;
}

uint64_t Needs(const Snapshot& s) { // bytes the file takes, about
    uint64_t bytes = kFileSpare;
    for (const Packet& p : s.video) bytes += p.len;
    const double secs = (double)(s.video.back().at + s.video.back().dur - s.video.front().at) / kSec;
    return bytes + (s.sound ? (uint64_t)(secs * kAacBytes) * (s.mic.empty() ? 1 : 2) : 0);
}

std::wstring Reason(HRESULT hr, const std::wstring& path, uint64_t needs, const wchar_t* what) {
    constexpr uint64_t kMb = 1000000;
    const bool known = HRESULT_FACILITY(hr) == FACILITY_WIN32 || HRESULT_FACILITY(hr) == FACILITY_STORAGE; // both number windows' errors the same
    switch (known ? HRESULT_CODE(hr) : 0) {
    case ERROR_DISK_FULL:
    case ERROR_HANDLE_DISK_FULL:
    case ERROR_DISK_QUOTA_EXCEEDED: {
        const std::wstring drive = path.size() > 1 && path[1] == L':' ? path.substr(0, 2) : std::wstring(L"the clips drive");
        return L"No room on " + drive + L" (needs " + std::to_wstring((needs + kMb - 1) / kMb) + L" MB)";
    }
    case ERROR_ACCESS_DENIED: return L"Windows blocked it: see Controlled folder access";
    case ERROR_WRITE_PROTECT: return L"The clips drive is write protected";
    case ERROR_PATH_NOT_FOUND:
    case ERROR_NOT_READY:
    case ERROR_BAD_NETPATH: return L"The clips folder can't be reached";
    default: return what;
    }
}

class FreeName { // a name nothing has and no other save has picked, kept from them until the file is there
public:
    explicit FreeName(const std::wstring& wish) : stem(wish.substr(0, wish.find_last_of(L'.'))) { Next(); }
    ~FreeName() {
        std::lock_guard<std::mutex> lock(Saves().nameMu);
        std::erase(Saves().names, path);
    }
    FreeName(const FreeName&) = delete;
    FreeName& operator=(const FreeName&) = delete;
    void Next() {
        Desk& d = Saves();
        std::lock_guard<std::mutex> lock(d.nameMu);
        std::erase(d.names, path);
        do {
            path = stem + (++n > 1 ? L" " + std::to_wstring(n) : std::wstring()) + L".mp4";
        } while (std::find(d.names.begin(), d.names.end(), path) != d.names.end() || GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES);
        d.names.push_back(path);
    }
    const std::wstring& Path() const { return path; }

private:
    const std::wstring stem;
    std::wstring path;
    int n = 0;
};

bool Place(const Snapshot& s, const std::wstring& wish, std::wstring& said) { // the whole of one save. said: the file's path, or why there's none
    const uint64_t needs = Needs(s);
    const wchar_t* what = L"The clips folder can't be written to";
    auto fail = [&](HRESULT hr) {
        said = Reason(hr, wish, needs, what);
        return false;
    };
    const size_t slash = wish.find_last_of(L'\\');
    const std::wstring dir = slash == std::wstring::npos ? std::wstring(L".") : wish.substr(0, slash);
    const int made = SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    if (GetFileAttributesW(dir.c_str()) == INVALID_FILE_ATTRIBUTES) return fail(HRESULT_FROM_WIN32((DWORD)made));
    ULARGE_INTEGER room{};
    if (GetDiskFreeSpaceExW(dir.c_str(), &room, nullptr, nullptr) && room.QuadPart < needs) return fail(HRESULT_FROM_WIN32(ERROR_DISK_FULL)); // known before half of it is written
    FreeName name(wish);
    const std::wstring part = name.Path() + L".part"; // written under another name: a long clip takes minutes, and isn't listed (or opened) half done
    double secs = 0;
    HRESULT hr = Write(s, part, secs, what);
    if (SUCCEEDED(hr)) hr = Settle(part, secs, what);
    if (FAILED(hr)) {
        DeleteFileW(part.c_str()); // a half-written clip isn't left behind
        return fail(hr);
    }
    while (const DWORD e = Insist([&] { return MoveFileExW(part.c_str(), name.Path().c_str(), 0) != FALSE; })) { // never over another file
        if (e != ERROR_ALREADY_EXISTS && e != ERROR_FILE_EXISTS) return fail(HRESULT_FROM_WIN32(e)); // it's whole, so it stays: it gets its name at a later start
        name.Next(); // someone else took it meanwhile
    }
    said = name.Path();
    Desk& d = Saves();
    std::lock_guard<std::mutex> lock(d.mu);
    d.lengths.push_back({said, secs, s.unheard});
    if (d.lengths.size() > kLengthsKept) d.lengths.pop_front();
    return true;
}

void WriteOut(const std::shared_ptr<const Snapshot>& snap, const std::wstring& path, HWND notify, UINT msg, std::shared_ptr<Underway> here) { // on the save's own thread; nothing of the recorder's is touched
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL); // the game first. not windows' background mode: starved for minutes, it would hold on to the ring's blocks as long
    MEMORY_PRIORITY_INFORMATION memory{MEMORY_PRIORITY_LOW};
    SetThreadInformation(GetCurrentThread(), ThreadMemoryPriority, &memory, sizeof(memory));
    Desk& d = Saves();
    for (;;) {
        std::wstring said = L"Nothing recorded yet";
        const bool some = !snap->video.empty(), ok = some && Place(*snap, path, said), hold = some && !ok;
        uint32_t again = 0, letGo = 0;
        if (hold) { // before it's told: the answer may come at once
            std::lock_guard<std::mutex> lock(d.mu);
            ++d.held, again = d.again, letGo = d.letGo;
        }
        auto* text = new std::wstring(said);
        if (!notify || !PostMessageW(notify, msg, ok ? 1 : 0, reinterpret_cast<LPARAM>(text))) delete text;
        here.reset();
        if (!hold) return;
        {
            std::unique_lock<std::mutex> lock(d.mu);
            d.news.wait_for(lock, kHoldFor, [&] { return d.again != again || d.letGo != letGo; }); // asleep till then, and nothing polls
            if (d.again == again) { // not asked for
                --d.held;
                return;
            }
        }
        here = std::make_shared<Underway>();
    }
}

void Impl::Save(int secs, int after, const std::wstring& path, HWND notify, UINT msg) {
    const LONGLONG pressed = Now() + kPressSlack; // noted here; all the rest is the thread's
    auto here = std::make_shared<Underway>();
    {
        std::lock_guard<std::mutex> lock(saveMu);
        ++snapping;
    }
    std::thread([this, secs, after, pressed, path, notify, msg, here = std::move(here)]() mutable { // recording goes on meanwhile
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        LONGLONG end = pressed;
        if (after > 0) {
            std::unique_lock<std::mutex> lock(saveMu);
            saveCv.wait_for(lock, std::chrono::seconds(after), [this] { return stopping || hurry; }); // the game closing, or a pause, ends the wait early: what there is, is kept
            end = (std::min)(Now() + kPressSlack, pressed + after * kSec);
        }
        LetThrough(end);
        std::shared_ptr<const Snapshot> snap = TakeSnap(secs * kSec + end - pressed, end); // before this thread gives way to the game: what it took hold of can't be overwritten any more
        {
            std::lock_guard<std::mutex> lock(saveMu);
            --snapping;
            saveCv.notify_all(); // still locked: the recorder may be gone the moment it isn't
        }
        WriteOut(snap, path, notify, msg, std::move(here));
        snap.reset();
        CoUninitialize();
    }).detach();
}

void Impl::LetThrough(LONGLONG end) { // the last pictures before the key are still in the encoder, and the moment is often in them
    const LONGLONG due = (std::min)(lastFed.load(), end), until = Now() + kThroughFor;
    while (!stop && !hurry && !paused && !failed && Now() < until) {
        {
            std::lock_guard<std::mutex> lock(keepMu);
            if (!video.empty() && Newest().at >= due) return;
        }
        SetEvent(arrivals->ready); // its thread leaves finished ones lying till the next picture otherwise
        Sleep(kThroughPollMs);
    }
}

std::shared_ptr<Snapshot> Impl::TakeSnap(LONGLONG span, LONGLONG end) { // what's kept is only taken hold of under the lock; the sorting out comes after it
    auto snap = std::make_shared<Snapshot>();
    for (Source* s : {&gameSound, &micSound}) { // the sound up to this very moment, the part-filled tenth with it
        std::lock_guard<std::mutex> lock(s->mu);
        Fetch(*s);
        KeepSound(*s);
    }
    std::vector<std::shared_ptr<const Group>> groups; // full ones, shared
    std::vector<Packet> tail; // the last one's pictures, copied: it may still be filling
    std::vector<Run> known;
    std::vector<Sound> game, mic;
    bool loud = false; // the game's sound had something in the clip
    {
        std::lock_guard<std::mutex> lock(keepMu);
        Range r = Pick(span, end);
        if (r.first == r.last) return snap;
        if (ring->Lost(video[r.first]->pics.front().pos)) // the disk didn't take something since: the stretch after that, if it opens on a keyframe yet
            for (size_t i = r.first + 1; i < r.last; ++i)
                if (!ring->Lost(video[i]->pics.front().pos)) {
                    r.first = i;
                    break;
                }
        groups.assign(video.begin() + (ptrdiff_t)r.first, video.begin() + (ptrdiff_t)r.last - 1);
        const std::vector<Packet>& last = video[r.last - 1]->pics;
        tail.assign(last.begin(), last.begin() + (ptrdiff_t)r.count);
        known.assign(runs.begin(), runs.end());
        const Packet& opens = video[r.first]->pics.front();
        uint64_t oldest = opens.pos;
        auto take = [&](const std::deque<Sound>& kept, std::vector<Sound>& to) {
            const auto from = std::partition_point(kept.begin(), kept.end(), [&](const Sound& c) { return c.End() <= opens.at - kFitHalf; }); // from up to 5 s before: the fit has as much to go by at the clip's start as anywhere
            if (from == kept.end()) return;
            oldest = (std::min)(oldest, from->pos); // they lie in the ring in order
            to.assign(from, kept.end());
        };
        take(gameSound.kept, game), take(micSound.kept, mic);
        loud = std::any_of(game.begin(), game.end(), [&](const Sound& c) { return !c.silent && c.End() > opens.at; });
        snap->kept = Ring::Hold(ring, oldest);
    }
    const int firstRun = known.front().id;
    std::vector<Span> spans;
    size_t count = tail.size();
    for (const auto& g : groups) count += g->pics.size();
    snap->video.reserve(count);
    auto lay = [&](const std::vector<Packet>& pics) { // the breaks cut out
        for (Packet p : pics) {
            const LONGLONG lost = known[(size_t)(p.run - firstRun)].lost;
            if (spans.empty() || spans.back().lost != lost) spans.push_back({p.at, 0, lost});
            spans.back().to = p.at + p.dur;
            p.at -= lost;
            snap->video.push_back(p);
        }
    };
    for (const auto& g : groups) lay(g->pics);
    lay(tail);
    snap->audio = std::move(game), snap->mic = std::move(mic), snap->spans = std::move(spans); // laid on the clip's timeline as it's written
    const Format& f = *known[(size_t)(tail.back().run - firstRun)].format;
    snap->header = f.header, snap->width = f.width, snap->height = f.height, snap->bitrate = f.bitrate, snap->fps = f.fps;
    snap->sound = gameSound.want || micSound.want || !snap->audio.empty() || !snap->mic.empty(); // switched off since: what was heard before is still in it
    snap->unheard = gameSound.want && (!loud || (!gameSound.open && FAILED(gameSound.hr.load()))); // only then: a quiet moment in a game isn't a fault
    return snap;
}

void Impl::Stop() {
    {
        std::unique_lock<std::mutex> lock(saveMu); // saves waiting out their seconds take what there is now, before it goes
        stopping = true;
        saveCv.notify_all();
        saveCv.wait(lock, [this] { return snapping == 0; });
    }
    stop = true;
    SetEvent(stopEvent); // every thread wakes to see it
    if (encoder.joinable()) encoder.join();
    CloseCapture(); // after it: it may have been opening one
    if (listener.joinable()) listener.join();
    if (micListener.joinable()) micListener.join();
    if (mft) CloseEncoder(); // its thread never ran: the start failed half way
    if (manager) manager.Reset();
}

std::once_flag started;

}

std::unique_ptr<Recorder> Recorder::Start(HWND game, DWORD pid, const Options& o, std::wstring& why, Trouble* kind) {
    std::call_once(started, [] { MFStartup(MF_VERSION, MFSTARTUP_LITE); }); // once, for the app's life: shut down with it
    Trouble unasked;
    Trouble& trouble = kind ? *kind : unasked;
    trouble = Trouble::Passing;
    if (!game || !IsWindow(game)) return why = L"The game's window is gone", nullptr;
    auto r = std::make_unique<Impl>(o);
    if (!r->Begin(game, pid, why, trouble)) return nullptr;
    trouble = Trouble::None;
    return r;
}

bool HidesItself(HWND w) {
    DWORD affinity = WDA_NONE;
    return GetWindowDisplayAffinity(w, &affinity) && affinity != WDA_NONE;
}

Underway::Underway() {
    Desk& d = Saves();
    std::lock_guard<std::mutex> lock(d.mu);
    ++d.underway;
}

Underway::~Underway() {
    Desk& d = Saves();
    {
        std::lock_guard<std::mutex> lock(d.mu);
        --d.underway;
    }
    d.news.notify_all();
}

bool WaitUnderway(DWORD ms) {
    Desk& d = Saves();
    std::unique_lock<std::mutex> lock(d.mu);
    return d.news.wait_for(lock, std::chrono::milliseconds(ms), [&d] { return d.underway == 0; });
}

int Held() {
    Desk& d = Saves();
    std::lock_guard<std::mutex> lock(d.mu);
    return d.held;
}

int Again() {
    Desk& d = Saves();
    int n = 0;
    {
        std::lock_guard<std::mutex> lock(d.mu);
        n = std::exchange(d.held, 0);
        if (n) ++d.again;
    }
    if (n) d.news.notify_all();
    return n;
}

double SavedSecs(const std::wstring& path) {
    Desk& d = Saves();
    std::lock_guard<std::mutex> lock(d.mu);
    for (const Desk::Saved& c : d.lengths)
        if (c.file == path) return c.secs;
    return 0;
}

bool SavedMute(const std::wstring& path) {
    Desk& d = Saves();
    std::lock_guard<std::mutex> lock(d.mu);
    for (const Desk::Saved& c : d.lengths)
        if (c.file == path) return c.mute;
    return false;
}

bool Finished(const std::wstring& path, double& secs) {
    secs = 0;
    const HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    const bool whole = Whole(f, secs);
    CloseHandle(f);
    return whole;
}

double Estimate(const Options& o) {
    static const bool light = Describe(CardsFor(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY)).front().Get()).light; // once: it doesn't change while the app runs
    const SIZE fit = Target({GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)}, o.height);
    return Bitrate(o.quality, (uint32_t)fit.cx, (uint32_t)fit.cy, o.fps, light);
}

bool FitsMemory(double bytesPerSec, int secs) { return Ring::FitsMemory((uint64_t)bytesPerSec, secs); }

bool Supported() {
    try {
        return WGC::GraphicsCaptureSession::IsSupported();
    } catch (...) {
        return false;
    }
}

}
