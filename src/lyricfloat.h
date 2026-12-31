#pragma once
#include <windows.h>

#include <functional>
#include <memory>
#include <string>

#include "access.h"
#include "anim.h"
#include "deskpill.h"
#include "lyricview.h"
#include "model.h"
#include "theme.h"
#include "ui.h"

// Floating lyrics: a small card in a corner of the screen with the sung line lit word by word, over every window but Astraeus' own.
// It shows only while music plays, shrinks to a round cover with its minimize button, and glides to the nearest corner when dragged.
// It draws on the long pill's device, and only when something changed.
class LyricFloat {
public:
    explicit LyricFloat(Model& model);
    ~LyricFloat();
    LyricFloat(const LyricFloat&) = delete;
    LyricFloat& operator=(const LyricFloat&) = delete;

    bool Create();
    void SetShared(const std::shared_ptr<DeskPill::SharedDev>& s) { share = s; } // held only while it draws: a held one keeps the long pill from renewing it
    void Want(bool up); // the drawer's verdict: music plays and nothing covers the screen
    bool Up() const { return wantUp; }
    bool Holds() const { return ctx != nullptr; } // it has something on the shared device
    void Under(HWND top); // just beneath that window: astraeus' own panel stays over it
    void Second(); // the song's lyrics asked for and looked at; a frame if what shows changed
    void Refresh() { if (wantUp) Poke(); } // the theme moved
    HMONITOR Screen() const { return screen; }
    HWND Window() const { return hwnd; }

    bool Needs() const { return dirty; }
    HANDLE Wait() const { return frameWait; }
    bool Ready() const { return !frameWait || !dev || devGen != dev->gen || WaitForSingleObject(frameWait, 0) == WAIT_OBJECT_0; }
    void Frame(const Theme& look);

    std::function<void()> onOpen; // the cover clicked: the panel's media page
    std::function<void()> onFull; // the green light: the fullscreen player, and back to this card when it closes
    std::function<void()> onTidy; // gone: a good time to hand memory back

private:
    static LRESULT CALLBACK Proc(HWND, UINT, WPARAM, LPARAM);
    LRESULT Handle(UINT msg, WPARAM wp, LPARAM lp);
    void Poke() { dirty = true; }

    void Place(); // its screen and corner from what's saved
    D2D1_SIZE_F Form(float open) const; // the card at 1, the round cover at 0
    int GripAt(D2D1_POINT_2F m) const; // which of the card's free edges is under the mouse: 1 the side, 2 the top or bottom, 3 the corner between
    void SaveSize();
    POINT CornerAt(int corner, D2D1_SIZE_F size) const; // the form's top left, in screen pixels, tucked into that corner
    int NearestCorner(POINT center, HMONITOR& on) const;
    void FitWindow(); // its size for the form drawn now; while it changes over, room for the card
    void Land(); // a drag let go: the nearest corner, kept

    bool EnsureDev();
    bool MakeDevice();
    bool MakeSwap();
    void FreeDev();
    bool SizeBuffers(UINT w, UINT h);
    void SyncCover();
    void SyncLyrics(double now);

    void DrawCard(const Theme& t, const D2D1_RECT_F& r, float alpha, double songT);
    void DrawRound(const Theme& t, const D2D1_RECT_F& r, float alpha);

    Model& model;
    HWND hwnd = nullptr;
    HMONITOR screen = nullptr;
    RECT work{}; // the screen's work area, pixels
    float scale = 1;
    int corner = 3; // 0 top left, 1 top right, 2 bottom left, 3 bottom right
    bool wantUp = false, dirty = false, hot = false, tracking = false;
    anim::Spring appear; // 0 away .. 100 shown
    anim::Spring open; // 0 the round cover .. 100 the card
    POINT at{}; // the form's top left on the screen, pixels
    D2D1_SIZE_F drawn{}; // the window's size in dips
    bool grabbed = false, dragging = false;
    POINT grabFrom{}, grabAt{}; // where the press was, and the form's corner then
    bool gliding = false; // let go: on its way to a corner
    float glideX = 0, glideY = 0, glideVX = 0, glideVY = 0; // pixels, a critically damped glide
    POINT glideTo{};
    double lastFrame = 0;
    float cardW = 360, cardH = 164; // the card as stretched, dips
    int resizing = 0, gripHover = 0; // the free edges being dragged, or under the mouse: GripAt's bits
    POINT sizeFrom{}; // where the stretch began, screen pixels
    D2D1_SIZE_F sizeAt{}; // and the card's size then
    bool refit = false; // a form picked mid frame: the window and its buffers follow once the frame is done
    UINT singSync = 2; // vsyncs per frame while only the words light, about 30 a second at this screen's rate
    bool waiting = false; // the lyrics' dots are up while the lines are on their way
    bool locked = false; // every click goes through to what's under it
    bool peek = false; // locked, but the hand has rested on it: its buttons take clicks until it leaves
    ULONGLONG restSince = 0; // when the hand came to rest on it while locked
    double pausedAt = -1; // when the song paused; a long pause folds it to the round cover until it plays again
    bool folded = false; // folded by the pause, not by the person: never saved
    void SetLock(bool on);
    void SetThrough(bool on); // clicks go through the window, or land on it
    void LookForHand(); // locked: is the hand resting on it

    Input input;
    Ui ui;
    LPCWSTR cursor = IDC_ARROW;

    LyricView view;
    std::shared_ptr<const sys::Lyrics> doc;
    std::wstring docKey;
    double askedAt = -1, polledAt = 0, keyAt = 0;
    UINT_PTR lineTimer = 0;

    std::weak_ptr<DeskPill::SharedDev> share; // the long pill's device
    std::shared_ptr<DeskPill::SharedDev> dev; // held while it has something on it
    Access access; // what a screen reader is told
    uint32_t devGen = 0;
    ComPtr<ID2D1DeviceContext> ctx;
    ComPtr<IDXGISwapChain2> swap;
    ComPtr<ID2D1Bitmap1> buf;
    ComPtr<IDCompositionTarget> target;
    ComPtr<IDCompositionVisual2> visual;
    HANDLE frameWait = nullptr;
    UINT bufW = 0, bufH = 0;
    std::unique_ptr<Canvas> canvas;
    ComPtr<ID2D1Bitmap1> cover;
    ComPtr<ID2D1Bitmap> coverBlur;
    uint64_t coverId = ~0ull;
};
