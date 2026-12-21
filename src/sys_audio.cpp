#include "sys.h"

#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <string>

using Microsoft::WRL::ComPtr;

namespace sys {

namespace {

std::wstring IdOf(IMMDevice* device) { // empty when windows won't say
    LPWSTR raw = nullptr;
    std::wstring id = SUCCEEDED(device->GetId(&raw)) && raw ? raw : L"";
    CoTaskMemFree(raw);
    return id;
}

bool Bind(IMMDevice* device, const std::wstring& id, ComPtr<IAudioEndpointVolume>& vol, std::wstring& held) { // held: the id vol belongs to
    BOOL mute = FALSE;
    if (vol && !id.empty() && id == held && SUCCEEDED(vol->GetMute(&mute))) return true; // the same device and still answering: activating again is the slow part
    vol.Reset(); // another device, or the same one unplugged and back: its old endpoint is dead
    held.clear();
    if (FAILED(device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_INPROC_SERVER, nullptr, reinterpret_cast<void**>(vol.GetAddressOf())))) {
        vol.Reset(); // Activate may leave junk on failure
        return false;
    }
    held = id;
    return true;
}

}

struct AudioDev::Impl {
    EDataFlow flow = eRender; // speakers or mic
    ComPtr<IMMDeviceEnumerator> devEnum; // created once, reused across refreshes
    ComPtr<IAudioEndpointVolume> vol; // null until Refresh succeeds
    ComPtr<IAudioEndpointVolume> talk; // a mic's communications default when it's another device: what calls and chat apps listen to
    std::wstring volId, talkId; // the devices those two belong to: an unchanged default keeps its endpoint
    void Drop() { vol.Reset(), talk.Reset(), volId.clear(), talkId.clear(); }
};

AudioDev::AudioDev(int flow) { // int keeps mmdeviceapi out of the header
    try {
        impl = std::make_unique<Impl>();
        impl->flow = flow == eCapture ? eCapture : eRender; // anything else -> render
    } catch (...) {
        OutputDebugStringW(L"[sys] AudioEndpoint init failed\n"); // null impl = all calls no-op
    }
}

AudioDev::AudioDev(AudioDev&&) noexcept = default;
AudioDev& AudioDev::operator=(AudioDev&&) noexcept = default;
AudioDev::~AudioDev() = default;

AudioDev AudioDev::Spk() {
    AudioDev ep(eRender);
    ep.Refresh(); // failure ok, Ready() reports it
    return ep;
}

AudioDev AudioDev::Micro() {
    AudioDev ep(eCapture); // default recording device
    ep.Refresh();
    return ep;
}

bool AudioDev::Refresh() { // rebind to current default device
    if (!impl) return false;
    if (!impl->devEnum) {
        HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(&impl->devEnum));
        if (FAILED(hr)) {
            OutputDebugStringW(L"[sys] MMDeviceEnumerator unavailable (COM initialised?)\n");
            return false;
        }
    }
    ComPtr<IMMDevice> device;
    HRESULT hr = impl->devEnum->GetDefaultAudioEndpoint(impl->flow, eConsole, &device); // eConsole = what the volume flyout shows
    if (FAILED(hr) || !device) { // no device plugged in
        impl->Drop();
        return false;
    }
    const std::wstring id = IdOf(device.Get());
    if (!Bind(device.Get(), id, impl->vol, impl->volId)) {
        impl->Drop();
        OutputDebugStringW(L"[sys] IAudioEndpointVolume activation failed\n");
        return false;
    }
    ComPtr<IMMDevice> calls;
    std::wstring callId;
    if (impl->flow == eCapture && SUCCEEDED(impl->devEnum->GetDefaultAudioEndpoint(eCapture, eCommunications, &calls)) && calls) { // a headset set for calls only: muting just the other mic left it live
        callId = IdOf(calls.Get());
        if (id.empty() || callId == id) callId.clear(); // the same mic does both
    }
    if (callId.empty()) impl->talk.Reset(), impl->talkId.clear();
    else Bind(calls.Get(), callId, impl->talk, impl->talkId); // failure ok: the main mic works without it
    return true;
}

bool AudioDev::Ready() const {
    return impl && impl->vol; // false after device unplug until Refresh
}

float AudioDev::Level() const {
    if (!Ready()) return 0.0f;
    float v = 0.0f;
    if (FAILED(impl->vol->GetMasterVolumeLevelScalar(&v))) return 0.0f; // scalar = perceptual 0..1, not dB
    return std::clamp(v, 0.0f, 1.0f);
}

void AudioDev::SetLevel(float level) {
    if (!Ready()) return;
    const float v = std::clamp(level, 0.0f, 1.0f);
    if (FAILED(impl->vol->SetMasterVolumeLevelScalar(v, nullptr))) { // null context: we don't filter our own notifications
        OutputDebugStringW(L"[sys] SetMasterVolumeLevelScalar failed\n");
        return;
    }
    if (v > 0.0f && Muted()) SetMuted(false); // raising volume unmutes, like the windows flyout
}

bool AudioDev::Muted() const {
    if (!Ready()) return false;
    BOOL m = FALSE;
    if (FAILED(impl->vol->GetMute(&m))) return false;
    BOOL t = TRUE;
    if (impl->talk && SUCCEEDED(impl->talk->GetMute(&t)) && !t) return false; // muted only when both are: a live call mic counts as live
    return m != FALSE; // win32 BOOL -> bool
}

void AudioDev::SetMuted(bool muted) {
    if (!Ready()) return;
    if (FAILED(impl->vol->SetMute(muted ? TRUE : FALSE, nullptr))) {
        OutputDebugStringW(L"[sys] SetMute failed\n");
    }
    if (impl->talk) impl->talk->SetMute(muted ? TRUE : FALSE, nullptr); // the call mic goes with it
}

}
