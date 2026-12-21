#pragma once
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace sys {

struct Stats {
    double cpu = 0;  // 0..1
    double mem = 0;  // used fraction 0..1
    double memUsedGb = 0, memTotalGb = 0;
    double gpu = -1;  // -1 = no gpu counter
    int threads = 0;  // logical cpus
};

class StatSrc {  // pimpl keeps pdh headers out of here
public:
    StatSrc();
    ~StatSrc();
    StatSrc(const StatSrc&) = delete;
    StatSrc& operator=(const StatSrc&) = delete;
    Stats Sample();  // delta since last call, call on a timer
private:
    struct Impl;
    std::unique_ptr<Impl> impl;  // null if init failed
};

struct Net {
    std::wstring adapter;
    std::wstring ssid;  // empty unless on wifi
    int signal = -1;  // wifi quality 0-100, -1 = n/a
    std::wstring lanIp;
    std::wstring wanIp;  // filled async by FetchWan
    double upBps = 0, downBps = 0;  // bytes per sec
    bool online = false;
    bool wifiLink = false;  // online over wi-fi, even when windows won't say which network
};

class NetSrc {
public:
    NetSrc();
    ~NetSrc();
    NetSrc(const NetSrc&) = delete;
    NetSrc& operator=(const NetSrc&) = delete;
    Net Sample(bool refreshInfo = true, bool wlanNow = false);  // false: reuse last nic/ssid; wlanNow: the network page shows the signal, ask wi-fi again
    void FetchWan(HWND notify, UINT msg);  // background lookup, posts msg when done
private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

struct ProcRow {
    std::wstring name;  // no .exe, same-name processes merged
    double cpu = 0;  // share of all cores 0..1
    uint64_t memBytes = 0;  // private working set
};

class ProcSrc {
public:
    ProcSrc();
    ~ProcSrc();
    ProcSrc(const ProcSrc&) = delete;
    ProcSrc& operator=(const ProcSrc&) = delete;
    std::vector<ProcRow> Top(size_t n);  // first call has zero cpu, needs baseline
private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

class AudioDev {
public:
    static AudioDev Spk();  // default render endpoint
    static AudioDev Micro();  // default capture endpoint
    AudioDev(AudioDev&&) noexcept;
    AudioDev& operator=(AudioDev&&) noexcept;
    ~AudioDev();
    bool Refresh();  // rebind if default device changed
    bool Ready() const;
    float Level() const;  // scalar 0..1
    void SetLevel(float level);
    bool Muted() const;
    void SetMuted(bool muted);
private:
    explicit AudioDev(int flow);  // EDataFlow as int, avoids mmdeviceapi include
    struct Impl;
    std::unique_ptr<Impl> impl;
};

struct OutDev {
    std::wstring id;  // endpoint id string
    std::wstring name;
    bool headphones = false;
};

std::vector<OutDev> ListOuts(std::wstring& defaultId);
bool SetOut(const std::wstring& id);
std::vector<OutDev> ListIns(std::wstring& defaultId); // microphones, the same shape
bool SetIn(const std::wstring& id);

bool IsPortable();

class Meter {
public:
    Meter();
    ~Meter();
    Meter(const Meter&) = delete;
    Meter& operator=(const Meter&) = delete;
    bool Refresh();
    bool Read(float& left, float& right);  // peak per channel 0..1
private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

class Bright {  // wmi brightness on worker thread
public:
    Bright();
    ~Bright();
    Bright(const Bright&) = delete;
    Bright& operator=(const Bright&) = delete;
    void ReadAsync(HWND notify, UINT msg);  // posts msg with percent in wparam, -1 if unknown
    void Set(int percent);  // non-blocking, latest value wins
private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

// what the forecast left out stays unknown, never 0: -1, or these where a number below zero means something
constexpr double kNoTemp = -1000;
constexpr int kNoZone = 100000;

struct WxHour {
    int hour = 0;  // local hour of day
    double tempC = 0;
    int code = 0;
    bool day = true;
    int rainPct = -1;  // chance of rain
    double rainMm = -1;
};

struct WxDay {
    int y = 0, m = 0, d = 0;
    double hiC = 0, loC = 0;
    int code = 0;
    int rainPct = -1;
};

struct Wx {
    bool valid = false;
    double tempC = 0, highC = 0, lowC = 0;
    int code = 0;  // wmo weather code
    bool isDay = true;
    std::wstring place;
    WxHour hours[8];  // the next hours, from the one after now
    int nHours = 0;
    WxDay days[5];  // the days after today
    int nDays = 0;
    double feelsC = kNoTemp;
    double windKmh = -1, rainMm = -1, uvMax = -1;  // rain: the whole day's
    int humidity = -1;  // percent
    int sunrise = -1, sunset = -1;  // minutes into the place's day; a sunset after midnight counts on past 1440. both or neither: there's no sunrise in a polar night
    int zoneMin = kNoZone;  // the place's clock ahead of utc, in minutes
    ULONGLONG at = 0;  // GetTickCount64 when it came
};
Wx& LatestWx();  // the forecast on screen, for what's drawn away from the model, which keeps it up to date. ui thread only
std::wstring WxSoon(const Wx& w, bool h24);  // "Rain around 3 PM", empty when none is likely in the next hours or it's already coming down

class WxSvc {
public:
    WxSvc();
    ~WxSvc();
    WxSvc(const WxSvc&) = delete;
    WxSvc& operator=(const WxSvc&) = delete;
    void Refresh(HWND notify, UINT msg);  // no-op while cached or busy
    Wx Get() const;  // thread-safe snapshot
    void SetCity(const std::wstring& name, HWND notify, UINT msg);  // a place typed in settings, looked up with open-meteo; empty goes back to ip lookup
    std::wstring City() const;  // what was typed, empty when found by ip
    enum CityState { kCityNone, kCitySearching, kCityFound, kCityMissing };
    int State() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

namespace power {
void Lock();
void Sleep();
void Restart();
void Shutdown();
void SignOut();
}

namespace detail { // winhttp get shared by weather, wan ip, updater
bool HttpGet(const wchar_t* url, std::string& body, std::atomic<bool>& stop, std::atomic<void*>& slot,
             size_t maxBytes = 256 * 1024, std::wstring* redirect = nullptr); // redirect: not followed, where it points lands here
void HttpCancel(std::atomic<bool>& stop, std::atomic<void*>& slot);
}
bool Online(); // any way out to the internet: a route lookup, nothing sent

class Updater { // checks github releases, stages a newer exe beside us; it takes our place once we've quit
public:
    Updater();
    ~Updater();
    Updater(const Updater&) = delete;
    Updater& operator=(const Updater&) = delete;
    enum Result : WPARAM { kInstalled, kCurrent, kFailed, kDownloading, kOffline, kUnverified }; // wparam of msg; downloading only for manual checks. failed: github didn't answer; offline: no network at all; unverified: the download wasn't the release's own
    void Check(HWND notify, UINT msg, bool manual = false); // background; posts kInstalled once the new exe is staged, a manual check also posts the other outcomes
    std::wstring Applied() const; // tag that was installed, or being fetched
private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
bool StartUpdate(bool boot = false); // a staged update waiting: start it, it takes our place once we've quit; false if it couldn't start
bool ApplyUpdate(const wchar_t* cmdline); // first thing at launch: true when this is the staged copy putting itself in place, which then leaves
bool HandOffUpdate(const wchar_t* cmdline); // once we're the one instance: a newer staged copy waiting is started to take our place, true if we should leave
bool FinishUpdate(const wchar_t* cmdline); // at launch: clean up, true right after an update

bool ReadFlag(const wchar_t* name, bool fallback); // persisted hkcu setting, fallback if missing
bool HasPrefs(); // anything saved yet: astraeus (or halobar) has run here before
void SaveFlag(const wchar_t* name, bool on);
int ReadNum(const wchar_t* name, int fallback);
std::wstring ClipText(); // clipboard text, empty if none
void SaveNum(const wchar_t* name, int value);
std::wstring ReadText(const wchar_t* name); // empty if missing
void SaveText(const wchar_t* name, const std::wstring& value);

struct Screen {
    std::wstring name; // device name, e.g. \\.\DISPLAY2, how a pick is remembered
    std::wstring id; // the monitor itself, the same after a replug: a dashboard's layout is kept under it
    RECT rc{};
    bool primary = false;
    int number = 0; // the number windows display settings shows
};
std::vector<Screen> ListScreens();
HMONITOR FindScreen(const std::wstring& name); // null if that screen isn't connected
HMONITOR FindScreenId(const std::wstring& id); // by Screen::id, null if that monitor isn't connected
void ForgetScreenIds(); // the displays changed
float Brightness(const RECT& r); // average luminance 0..1 of what's on screen there, from one tiny downscaled copy

void SetEco(bool on); // efficiency mode + low memory priority while idle
enum HoldWhy { kHoldAwake, kHoldLyrics, kHoldWhys };
void HoldDisplay(HoldWhy why, bool on); // the screen stays on until every hold is let go; each on needs its off. ui thread
void SetAwake(bool on);  // keep display awake: the switch's own hold
void OpenSnip();
void OpenUri(const wchar_t* uri);

}
