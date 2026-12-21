#pragma once
// The graphics card's side of making a clip again: one device that decodes, places, colours and encodes, so a picture never
// comes down to memory in between. sys_render.cpp decides which picture is wanted when; this makes it. Everything here may
// say no, and then the processor does the job instead: Proves has every step done once before the new file is begun, so
// that's nearly always known before anything is written; a card lost halfway has the clip started over
// without it. One worker thread at a time; windows' own threads only give surfaces back.
#include <windows.h>
#include <d3d10_1.h>
#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include "gpu_pic.h"
#include "grade.h"
#include "sys_clips.h"

namespace sys::render {

class Card {
public:
    struct Job { // what each picture goes through
        int w = 0, h = 0, ow = 0, oh = 0; // the clip's size and the finished one's
        float place[6] = {1, 0, 0, 0, 1, 0}; // as clipedit::Place gives it, at the start
        bool drawn = false; // turned, or moving along the clip: drawn to parts of a pixel. otherwise the video engine places it, which costs least
        const grade::Grade* look = nullptr; // its light and colour; null: as recorded
    };

    Card() = default;
    Card(const Card&) = delete;
    Card& operator=(const Card&) = delete;

    static bool Usable(); // false: it failed before, and isn't asked again until the app starts anew
    static void GiveUp();

    bool Open();
    IMFDXGIDeviceManager* Manager() const { return manager.Get(); } // for the reader, so its pictures come as textures on this device
    bool Fit(IMFSample* first, const Job& job, const sys::clips::Encode& how); // first: any decoded picture of the clip. false: it isn't on the card, or the card can't do this
    bool Proves(IMFSample* first, const sys::clips::Encode& how, IMFMediaType* source, const std::atomic<bool>* cancel); // a few pictures made and encoded into a file that goes at once: more than there are surfaces, so they're seen to come back too
    bool OpenWriter(const std::wstring& out, const sys::clips::Encode& how, IMFMediaType* source, IMFSinkWriter** writer, DWORD& stream) const;
    bool Draw(IMFSample* pic, const float place[6], LONGLONG at, LONGLONG dur, const std::atomic<bool>* cancel, IMFSample** out); // waits for a surface the encoder is done with. false: stopped, or the card let go

private:
    template <class T> using Com = Microsoft::WRL::ComPtr<T>;
    struct Returns;
    class SlotBack;
    struct Slot { // one nv12 picture, handed round between drawing and encoding
        Com<ID3D11Texture2D> tex;
        Com<ID3D11VideoProcessorOutputView> view;
        Com<IMFAsyncCallback> back;
    };

    bool MakeSlot();
    int FreeSlot(const std::atomic<bool>* cancel); // -1: none came back in time
    bool MakeProcessor(UINT fromW, UINT fromH, bool rgb, const sys::clips::Encode& how);
    bool Rects(const float m[6], RECT& from, RECT& to) const; // false: nothing of the picture is in the frame
    bool MakeCanvas();
    bool Paint(ID3D11Texture2D* tex, UINT slice, const float m[6], LONGLONG stamp);
    bool TextureOf(IMFSample* pic, Com<ID3D11Texture2D>& tex, UINT& slice) const;
    bool Writer(const wchar_t* file, const sys::clips::Encode& how, IMFMediaType* source, IMFSinkWriter** writer, DWORD& stream) const; // file null: into one that goes by itself

    Com<ID3D11Device> dev;
    Com<ID3D11DeviceContext> ctx;
    Com<ID3D10Multithread> mt;
    Com<ID3D11VideoDevice> vdev;
    Com<ID3D11VideoContext> vctx;
    Com<IMFDXGIDeviceManager> manager;
    Com<ID3D11VideoProcessorEnumerator> vpEnum;
    Com<ID3D11VideoProcessor> vp;
    UINT inW = 0, inH = 0; // the size the decoder's textures have: its padding included

    Job job;
    GpuPic pass;
    grade::Grade look;
    grade::Table table;
    bool graded = false;
    Com<ID3D11Texture2D> pic, canvas; // the decoder's picture where a shader can read it, and the finished one before it's nv12
    Com<ID3D11ShaderResourceView> luma, chroma;
    Com<ID3D11RenderTargetView> canvasTo;
    Com<ID3D11VideoProcessorInputView> canvasFrom;
    LONGLONG copied = -1; // the time of the picture in pic
    uint64_t copies = 0;
    uint32_t drawn = 0;

    std::shared_ptr<Returns> returns;
    std::vector<Slot> slots;
    size_t nextSlot = 0;
    ULONGLONG patience = 0;
};

}
