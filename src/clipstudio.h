#pragma once
#include <windows.h>
#include <d3d11.h>
#include <dcomp.h>
#include <dxgi1_3.h>
#include <mfmediaengine.h>

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "access.h"
#include "clipedit.h"
#include "model.h"
#include "sys_audiofx.h"
#include "sys_clips.h"
#include "sys_frames.h"
#include "sys_voice.h"
#include "theme.h"
#include "ui.h"

std::wstring StudioClock(double s, bool tenths); // 1:05, or 1:05.3

// The clip studio: one clip big over a quiet room, played with its sound by windows' own media engine on the gpu, with a
// timeline to trim it, undo and revert, and save over it or beside it. Built when a clip is opened and torn down when it's
// closed, so it costs nothing the rest of the time; while open it draws only while something moves or the clip plays.
class ClipStudio {
public:
    ClipStudio(Model& model, HMONITOR mon, const std::wstring& path);
    ~ClipStudio();
    ClipStudio(const ClipStudio&) = delete;
    ClipStudio& operator=(const ClipStudio&) = delete;

    bool Ok() const { return ctx != nullptr && engine != nullptr; }
    bool Done() const { return done; }
    bool Needs() const { return dirty || playing || leaving || busy || looking || restOwed; } // the main loop waits on it only then
    HANDLE Wait() const { return leaving && leaveTick ? leaveTick : owed && pollTick ? pollTick : frameWait; } // owed: the last wake drew nothing, so the swapchain has nothing to signal
    void Frame(const Theme& t);
    static constexpr wchar_t kNoMemory[] = L"Not enough memory for this"; // what a worker that ran out of memory says

private:
    using Cut = clipedit::Edit;
    struct Work { // what the worker threads hand back, under mu
        std::mutex mu;
        std::vector<std::pair<size_t, sys::clips::Picture>> strip; // timeline pictures made since the last frame took them, by slot
        int stripGen = 0; // which strip they're for: one started again leaves the old one's behind
        bool done = false, ok = false; // a save or rename finished
        int kind = 0; // 1 saved over, 2 saved a copy, 3 renamed, 4 copied small
        std::wstring text, newPath;
        std::atomic<int> pct{-1}; // a clip being made: how far along; kPctReady while its sound is still being read
        std::atomic<bool> cancel{false}; // esc while it's made: it stops at the next picture
        HWND orphan = nullptr; // the studio was left while it saved: the panel is told instead, when it's done
        bool told = false; // the panel has been told: never twice, whichever of the worker and the leaving studio gets there first
        std::shared_ptr<const sys::audiofx::Pcm> sound, song; // read off the ui thread, handed over here
        std::atomic<int> soundGen{0}; // counts the files opened: a sound read off the one before isn't taken for this one's
        int soundFor = 0; // which of them sound was read from
        bool soundDone = false, songDone = false, songBack = false; // songBack: a song the edit already has, read again
        std::vector<double> beats;
        std::wstring songWhy, songPath;
        std::wstring mixPath; // a mix written, and which edit it's for
        int mixVer = 0;
        bool mixDone = false;
        bool soundNoRoom = false; // the clip's sound didn't fit in memory: not the same as a clip without sound
        bool noRoom = false; // a worker ran out of memory: said once
        double keyFor = -1, keyAt = -1; // where a trim from keyFor really starts, found off the ui thread
        std::wstring keyFile; // of which clip
        bool keyDone = false;
    };

    static LRESULT CALLBACK Proc(HWND, UINT, WPARAM, LPARAM);
    static void Finish(const std::shared_ptr<Work>& w, HWND to); // a worker's done: the studio hears it, or the panel when the studio was left meanwhile
    static void TellPanel(HWND panel, const Work& w); // what a save that outlived the studio says, posted to the panel
    LRESULT Handle(UINT msg, WPARAM wp, LPARAM lp);
    bool MakeDev(UINT pxW, UINT pxH);
    void FreeDev(); // everything on the device, then the device
    bool Rebuild(HRESULT why); // the device was lost: made again in place, the edit, its steps and the playhead kept. false: it couldn't be
    bool MakeEngine();
    void Load();
    void Release(); // the file let go of: before it's replaced, renamed or binned
    void OnEngine(DWORD event);
    bool TakeFrame(); // true: a new picture came
    void SendSeek(double s, bool rough); // rough: the nearest keyframe will do, while a hand drags
    void Strip(); // pictures along the timeline's visible stretch, worked out off the ui thread
    double ViewA() const { return viewTo > viewFrom ? viewFrom : 0; } // the stretch the timeline shows: the whole clip unless it's zoomed
    double ViewB() const { return viewTo > viewFrom ? viewTo : len; }
    void ZoomView(double about, float notches); // ctrl+wheel: closer in or further out, the moment under the pointer staying put
    void PanView(double by); // the zoomed stretch moved along, kept inside the clip
    void AskKey(); // where a copy of the trim really starts, off the ui thread
    bool Snapped() const; // the trim's copy starts on a keyframe before the start handle
    void PlayAround(bool start); // a handle let go: the moments by it play once, then the playhead goes back to it
    void Leave();
    void Poke() { // something to draw. a wake that drew nothing set a sleep before the next look: cut short
        dirty = true;
        if (!owed || !pollTick) return;
        LARGE_INTEGER soon;
        soon.QuadPart = -1; // relative, the shortest there is
        SetWaitableTimer(pollTick, &soon, 0, nullptr, nullptr, FALSE);
    }

    void DrawTop(const Theme& t, float a);
    void DrawVideo(const Theme& t, const D2D1_RECT_F& r, float a);
    void DrawFraming(const Theme& t, const D2D1_RECT_F& frame, const float m[6], float k, float a); // the frame's guides and handles, and the picture moved, sized and turned in it
    void DrawBar(const Theme& t, float a);
    void Timeline(const Theme& t, const D2D1_RECT_F& r);
    void Ruler(const Theme& t, const D2D1_RECT_F& r); // the times along the top of the timeline
    void Bubble(const Theme& t, float x, float y, const std::wstring& text); // a time held up over the timeline
    bool Tool(const Theme& t, const char* id, const D2D1_RECT_F& r, const wchar_t* label, const wchar_t* tip, bool primary, bool live);
    bool IconTool(const Theme& t, const char* id, D2D1_POINT_2F c, int icon, const wchar_t* tip, bool live); // icon: a glyph, or one of the drawn ones
    void Tip(const D2D1_RECT_F& r, const wchar_t* text); // hovered: this explains it, after a moment
    void DrawTip(const Theme& t, double now);
    void DrawToast(const Theme& t); // how the last thing went, over the bar
    void AskLeave(const wchar_t* again); // an unsaved trim asks once

    // the effects panel and what it drives, in clipstudio_panel.cpp
    void DrawPanel(const Theme& t, const D2D1_RECT_F& r, float a);
    void PanelSpeed(const Theme& t, const D2D1_RECT_F& r);
    void PanelFrame(const Theme& t, const D2D1_RECT_F& r);
    void PanelSound(const Theme& t, const D2D1_RECT_F& r);
    void PanelMusic(const Theme& t, const D2D1_RECT_F& r);
    float PanelButton(const Theme& t, const char* id, float x, float y, float w, const wchar_t* label, const wchar_t* tip, bool primary, bool live, bool& hit); // returns the next row's top
    void Change(); // a step undo can go back to, and the mix made again if the sound changed
    void MixLater(); // the sound changed: mixed again once the edits settle
    void MixNow(); // off the ui thread
    void SyncMix(); // the mix plays along with the picture, in step
    void MixRate(double r); // the mix's speed, nudged to catch up a little drift without a jump
    void DropOldMixes(); // the mixes before the one playing: gone once the engine has let go of them
    static void SweepMixes(); // mixes left by an earlier run that ended badly: off the ui thread
    void LoadSound(); // the clip's own sound, for the mix and for finding quiet parts
    void PickSong();
    void ReadSong(const std::wstring& file, bool back); // off the ui thread. back: the edit has it already, only its sound was let go
    void TrimSongs(); // lets go of songs the edit doesn't use, past what this pc has room for
    std::shared_ptr<const sys::audiofx::Pcm> SongNow() const; // the edit's song as it is this moment; null when it has none or it's still to be read
    void CutQuiet();
    void OnBeat(); // splits and the ends moved onto the song's nearest beats
    void VoiceToggle();
    void SplitHere();
    void RemoveHere();
    bool Framing() const { return tab == kTabFrame; } // the picture can be moved, sized and turned in the frame, with what's left out showing faintly
    void PoseNow(const clipedit::Pose& p); // the frame changed at the playhead: a spot there when it moves, the clip held still for it
    int frameKind = 0; // dragging: 1 the picture, 2 its size, 3 its turn
    float grabZoom = 1, grabAngle = 0, grabDist = 1, grabTurn = 0;
    float quietAmt = 0.5f; // how readily a stretch counts as silent

    enum Tab : int { kTabSpeed, kTabFrame, kTabSound, kTabMusic };
    int tab = kTabSpeed;

    void Seek(double s);
    void StopLoop() { loopUntil = -1; } // the hand took over: a handle's little play is done with
    void StepFrame(int dir); // one frame on or back, by the file's own times
    void PlayEngine(); // the engine plays from the playhead: sent there first if the worker's pictures showed meanwhile
    void Toggle(); // play or pause from where it is
    void Preview(); // the kept part only, from its start
    void Commit(); // the handles as they are become a step undo can go back to
    void Undo(), Redo(), Revert();
    bool Edited() const;
    void SaveOver(), SaveCopy(), ShrinkCopy(), Bin(), StartName(), EndName(bool keep);
    void Say(const std::wstring& s) { said = s, saidAt = GetTickCount64(); }

    Model& model;
    std::wstring path, name, game;
    HWND hwnd = nullptr;
    float scale = 1, W = 0, H = 0;
    bool done = false, leaving = false, dirty = true;
    double leaveAt = 0, openedAt = 0, lastFrame = 0;
    HANDLE leaveTick = nullptr;

    Input input;
    Ui ui;
    ComPtr<ID3D11Device> d3d;
    ComPtr<ID2D1DeviceContext> ctx;
    ComPtr<IDXGISwapChain2> swap;
    ComPtr<ID2D1Bitmap1> backBuf;
    ComPtr<IDCompositionDevice> dcomp;
    ComPtr<IDCompositionTarget> target;
    ComPtr<IDCompositionVisual> visual;
    HANDLE frameWait = nullptr;
    std::unique_ptr<Canvas> canvas;

    ComPtr<IMFDXGIDeviceManager> manager;
    UINT managerToken = 0;
    ComPtr<IMFMediaEngine> engine;
    ComPtr<IMFMediaEngineEx> engineEx; // for rough seeks; null where windows hasn't got it
    ComPtr<IUnknown> notify;
    bool seeking = false, seekRough = false; // one seek at a time; the last was rough and wants an exact one once the hand rests
    double seekNext = -1, seekSentAt = 0; // the newest target, waiting for the one in flight
    double resumeAt = -1; // the device was made again: the playhead goes back here once the clip is open
    std::unique_ptr<sys::frames::Frames> frames; // paused, the pictures come from here: exact and at once, the engine left alone until it plays
    bool stale = false; // the engine isn't at the playhead: it's sent there when it plays
    bool fromFrames = false; // the picture showing is the worker's, not the engine's
    bool restOwed = false; // the exact full-size picture is asked for once the hand rests
    double movedAt = 0;
    int rebuilds = 0;
    HANDLE pollTick = nullptr; // wakes the studio to look for a picture when the last wake drew nothing
    bool owed = false; // a wake was taken without presenting: the swapchain's own signal won't come
    float drawnHead = -1; // the playhead as last drawn, pixels along the timeline
    int drawnTenth = -1, drawnPct = -2; // the clock's tenths and the progress, as last drawn
    bool looking = false; // a seek or a load: its picture is looked for until lookUntil
    double lookUntil = 0;
    ComPtr<ID3D11Texture2D> videoTex;
    ComPtr<ID2D1Bitmap1> videoBmp;
    DWORD vw = 0, vh = 0;
    bool haveFrame = false, playing = false, previewing = false;
    double len = 0, at = 0; // the clip's length and where it is, seconds

    Cut cut; // what's kept
    std::vector<Cut> steps; // undo's history, steps[stepAt] is now
    size_t stepAt = 0;
    int dragging = 0; // 1 the start handle, 2 the end, 3 the playhead
    bool busy = false; // a save or a rename on its way: the tools wait
    bool smallCopy = false; // what is being made is a small copy, not the edit: the message says which
    bool naming = false;
    std::wstring nameEdit;
    std::wstring said;
    ULONGLONG saidAt = 0;
    const wchar_t* tipNow = nullptr; // what the control under the mouse does, this frame
    const wchar_t* tipWas = nullptr; // and the last frame: the same one long enough, it shows
    D2D1_RECT_F tipRect{}, tipAt{}; // under the mouse now; where the showing tip points
    std::wstring tipText, toast; // what's showing, kept while it fades out
    double tipSince = 0;
    D2D1_RECT_F barRect{}; // the bar as last drawn: the toast sits over it
    bool binHeld = false, binFired = false; // the bin pressed, and whether that hold went through
    bool leaveAsked = false; // esc with an unsaved trim: once more leaves

    std::shared_ptr<const sys::audiofx::Pcm> gamePcm, songPcm; // the clip's sound, and the song the edit has now
    bool soundAsked = false, noSound = false, songBusy = false, muted = false;
    std::vector<double> beats; // that song's, its own seconds
    std::map<std::wstring, std::shared_ptr<const sys::audiofx::Pcm>> songs; // songs read this session: undo can bring one back, read again when it was let go
    std::map<std::wstring, std::vector<double>> songBeats; // of every one of them, kept: they're small
    std::wstring songFor; // the song songPcm and beats are
    std::wstring songGone; // the edit's song, when it couldn't be read again: not tried every frame
    float panelScroll = 0, panelContent = 0; // the panel scrolls when the screen is short
    double takeStarted = 0;
    ComPtr<IMFMediaEngine> mixEngine; // plays the mix, muted picture's sound under it
    ComPtr<IUnknown> mixNotify;
    std::vector<std::wstring> mixFiles; // made this session: deleted on leaving
    int mixWant = 0, mixMade = 0; // versions: asked for, and loaded
    bool mixBusy = false, mixing = false; // being made; one is playing
    double mixDue = 0;
    clipedit::Edit mixAsked, mixTiming; // the edit the mix being made is for, and the one playing is
    bool mixNudge = false; // the mix engine takes a speed a hair off 1
    static constexpr double kMixNudge = 0.02; // that hair: unheard, and it catches up a frame's drift in a second or two
    double mixRate = 1;
    bool quietAsked = false; // cut silent parts was pressed before the sound was read: it runs when it is
    float rateNow = 1; // the speed the clip plays at, for the part it's in
    ComPtr<ID2D1BitmapBrush> videoBrush; // the picture, cropped for a tall or square frame
    D2D1_RECT_F videoRect{}; // where the finished frame was drawn
    D2D1_POINT_2F frameGrab{};
    float grabX = 0.5f, grabY = 0.5f;
    std::unique_ptr<sys::voice::Take> take;
    double takeAt = 0; // out seconds the take started at
    bool knobBusy = false; // a slider held: one undo step when it's let go

    std::shared_ptr<Work> work;
    std::vector<ComPtr<ID2D1Bitmap>> strip; // the timeline's pictures, made on this device
    int stripCount = 0;
    double stripFrom = 0, stripTo = 0; // the stretch they cover
    std::vector<ComPtr<ID2D1Bitmap>> stripWas; // the ones before a zoom: drawn under the new ones until those are in
    double stripWasFrom = 0, stripWasTo = 0;
    double viewFrom = 0, viewTo = 0; // the timeline zoomed in on this stretch; equal: the whole clip
    double stripDue = 0; // a zoom or a pan settles: the strip is made again for what shows then
    bool autoPlayed = false; // the first opening's play from near the end: once a visit, never after a save or a rename
    double loopUntil = -1, loopBack = 0, loopAt = 0; // a handle's little play: stops here, then back to the handle; when it began
    double handleMovedAt = 0; // a handle last moved: held still a moment, letting go plays around it
    double keyAsked = -1, keyFrom = -1; // the trim start asked about, and where its copy really starts; -1 unknown
    bool keyBusy = false;
    std::wstring info; // the game, the day, the length and the size, under the name
    Access access; // what a screen reader sees
};
