#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <netlistmgr.h>
#include <netioapi.h>
#include <wlanapi.h>
#include <winhttp.h>

#include "sys.h"
#include "version.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <thread>

namespace sys {

namespace {

std::wstring ListedName(const GUID& adapter) {  // the network's name as windows lists it: that list isn't behind location access, wi-fi's own is
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::wstring name;
    INetworkListManager* nlm = nullptr;
    IEnumNetworkConnections* all = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(NetworkListManager), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&nlm))) && SUCCEEDED(nlm->GetNetworkConnections(&all)) && all) {
        INetworkConnection* c = nullptr;
        ULONG got = 0;
        while (name.empty() && all->Next(1, &c, &got) == S_OK && c) {
            GUID id{};
            INetwork* net = nullptr;
            BSTR b = nullptr;
            if (SUCCEEDED(c->GetAdapterId(&id)) && id == adapter && SUCCEEDED(c->GetNetwork(&net)) && net && SUCCEEDED(net->GetName(&b)) && b) name.assign(b, SysStringLen(b));
            if (b) SysFreeString(b);
            if (net) net->Release();
            c->Release();
        }
    }
    if (all) all->Release();
    if (nlm) nlm->Release();
    if (SUCCEEDED(com)) CoUninitialize();
    return name;
}

}  // namespace

namespace detail {

constexpr int kResolveMs = 10000;  // dns timeout
constexpr int kConnMs = 10000;
constexpr int kSendMs = 10000;
constexpr int kRecvMs = 15000;  // longer, slow apis stream late
constexpr ULONGLONG kRetryCapSec = 24 * 60 * 60;  // no server gets to silence us for more than a day
constexpr wchar_t kAgent[] = L"Astraeus v" APP_VER_W L" (https://github.com/Icetist/Astraeus)";  // who asks and where to find us: the free services want both

namespace {

void LogHttp(const wchar_t* what, DWORD code) {
    wchar_t buf[128];
    swprintf_s(buf, L"[sys] HTTP %ls failed: %lu\n", what, code);
    OutputDebugStringW(buf);
}

struct HttpH {  // raii winhttp handle
    HINTERNET h = nullptr;
    HttpH() = default;
    explicit HttpH(HINTERNET handle) : h(handle) {}
    HttpH(const HttpH&) = delete;  // no copy, would double close
    HttpH& operator=(const HttpH&) = delete;
    ~HttpH() {
        if (h) WinHttpCloseHandle(h);
    }
};

DWORD RetryAfter(HINTERNET req) {  // seconds the server asks us to stay away, 0 if it doesn't say; it may give a number or a date
    wchar_t text[64] = {};
    DWORD bytes = sizeof(text) - sizeof(wchar_t);
    if (!WinHttpQueryHeaders(req, WINHTTP_QUERY_RETRY_AFTER, WINHTTP_HEADER_NAME_BY_INDEX, text, &bytes, WINHTTP_NO_HEADER_INDEX)) return 0;
    if (text[0] >= L'0' && text[0] <= L'9') return static_cast<DWORD>((std::min)(_wcstoui64(text, nullptr, 10), kRetryCapSec));
    SYSTEMTIME when{};
    FILETIME at{}, now{};
    if (!WinHttpTimeToSystemTime(text, &when) || !SystemTimeToFileTime(&when, &at)) return 0;
    GetSystemTimeAsFileTime(&now);
    const ULONGLONG a = (static_cast<ULONGLONG>(at.dwHighDateTime) << 32) | at.dwLowDateTime;
    const ULONGLONG n = (static_cast<ULONGLONG>(now.dwHighDateTime) << 32) | now.dwLowDateTime;
    return a <= n ? 0 : static_cast<DWORD>((std::min)((a - n) / 10000000 + 1, kRetryCapSec));  // 100 ns ticks, rounded up
}

class LiveReq {  // publishes request handle so another thread can cancel
public:
    LiveReq(HINTERNET req, std::atomic<bool>& stop, std::atomic<void*>& slot)
        : stop_(stop), slot_(slot) {
        slot_.store(req);  // visible to HttpCancel from now on
    }
    LiveReq(const LiveReq&) = delete;
    LiveReq& operator=(const LiveReq&) = delete;
    ~LiveReq() {
        if (void* h = slot_.exchange(nullptr)) WinHttpCloseHandle(static_cast<HINTERNET>(h));  // exchange: only one side closes
    }
    bool Cancelled() const { return stop_.load(); }

private:
    std::atomic<bool>& stop_;
    std::atomic<void*>& slot_;
};

bool ReadBody(HINTERNET req, std::string& body, const LiveReq& active, size_t maxBytes) {
    char chunk[8192];
    for (;;) {
        if (active.Cancelled()) return false;  // check between chunks
        DWORD read = 0;
        if (!WinHttpReadData(req, chunk, sizeof(chunk), &read)) return false;  // fails if handle closed by cancel
        if (read == 0) return true;  // zero bytes = end of body
        if (body.size() + read > maxBytes) return false;  // too big, treat as error
        body.append(chunk, read);
    }
}

}

void HttpCancel(std::atomic<bool>& stop, std::atomic<void*>& slot) {
    stop.store(true);  // set flag first so worker bails after unblock
    if (void* h = slot.exchange(nullptr)) WinHttpCloseHandle(static_cast<HINTERNET>(h));  // cancel closes handle to unblock read
}

// as HttpGet, and says how the server answered: the status, 0 if it never did, and the seconds it asks to wait when busy
bool HttpAsk(const wchar_t* url, std::string& body, std::atomic<bool>& stop, std::atomic<void*>& slot, size_t maxBytes, std::wstring* redirect, DWORD* answered,
             DWORD* retrySec) {
    body.clear();
    if (answered) *answered = 0;
    if (retrySec) *retrySec = 0;
    if (redirect) redirect->clear();
    if (!url || stop.load()) return false;

    wchar_t host[256] = {};
    wchar_t path[2048] = {};
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    uc.lpszHostName = host;  // caller buffers, crack copies into them
    uc.dwHostNameLength = ARRAYSIZE(host);
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = ARRAYSIZE(path);
    wchar_t extra[2048] = {};
    uc.lpszExtraInfo = extra;  // query string lands here, not in path
    uc.dwExtraInfoLength = ARRAYSIZE(extra);
    if (!WinHttpCrackUrl(url, 0, 0, &uc)) {
        OutputDebugStringW(L"[sys] WinHttpCrackUrl failed\n");
        return false;
    }
    std::wstring object = std::wstring(path) + extra;  // rejoin path + query for request
    const bool secure = uc.nScheme == INTERNET_SCHEME_HTTPS;

    static const HINTERNET session = [] {  // one session for the app's life: connections to a host are kept alive and reused, no new handshake per request
        HINTERNET s = WinHttpOpen(kAgent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);  // honors system/pac proxy
        if (s) WinHttpSetTimeouts(s, kResolveMs, kConnMs, kSendMs, kRecvMs);  // ms; defaults are too long
        return s;
    }();
    if (!session) {
        OutputDebugStringW(L"[sys] WinHttpOpen failed\n");
        return false;
    }
    HttpH connect(WinHttpConnect(session, host, uc.nPort, 0));  // no network io yet, just binds host
    if (!connect.h) return false;

    HINTERNET req = WinHttpOpenRequest(connect.h, L"GET", object.c_str(), nullptr, WINHTTP_NO_REFERER,
                                       WINHTTP_DEFAULT_ACCEPT_TYPES, secure ? WINHTTP_FLAG_SECURE : 0);
    if (!req) return false;
    LiveReq active(req, stop, slot);  // owns req; closes it on scope exit
    if (active.Cancelled()) return false;  // cancel may have raced before slot was set
    if (redirect) {
        DWORD off = WINHTTP_DISABLE_REDIRECTS;  // the caller wants where it points, not what's there
        WinHttpSetOption(req, WINHTTP_OPTION_DISABLE_FEATURE, &off, sizeof(off));
    }

    if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        active.Cancelled() || !WinHttpReceiveResponse(req, nullptr) || active.Cancelled()) {  // recheck after each blocking call
        if (!active.Cancelled()) LogHttp(L"request", GetLastError());  // cancel errors are expected, skip log
        return false;
    }
    DWORD status = 0;
    DWORD size = sizeof(status);
    if (!WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,  // status as dword, not text
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX)) {
        LogHttp(L"status", status);
        return false;
    }
    if (answered) *answered = status;
    if (retrySec && (status == 429 || status == 503)) *retrySec = RetryAfter(req);
    if (redirect && status >= 300 && status < 400) {
        wchar_t where[2048] = {};
        DWORD bytes = sizeof(where);
        if (!WinHttpQueryHeaders(req, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX, where, &bytes, WINHTTP_NO_HEADER_INDEX)) return false;
        *redirect = where;
        return !redirect->empty();
    }
    if (status != 200) {
        LogHttp(L"status", status);
        return false;
    }
    return ReadBody(req, body, active, maxBytes) && !body.empty();  // empty body counts as failure
}

bool HttpGet(const wchar_t* url, std::string& body, std::atomic<bool>& stop, std::atomic<void*>& slot, size_t maxBytes, std::wstring* redirect) {
    return HttpAsk(url, body, stop, slot, maxBytes, redirect, nullptr, nullptr);
}

}

namespace {

constexpr ULONGLONG kInfoMs = 10 * 1000;  // re-pick nic every 10s
constexpr ULONGLONG kWanMs = 10 * 60 * 1000;  // public ip refresh, 10 min
constexpr ULONGLONG kWanRetry = 60 * 1000;  // backoff after failed lookup
constexpr ULONG kProbe = 0x08080808;  // 8.8.8.8, same bytes either endian
constexpr wchar_t kWanUrl[] = L"https://api.ipify.org";  // returns bare ip as text

}

bool Online() {  // a way out to the internet at all: a route table lookup, nothing sent
    SOCKADDR_INET dest{}, source{};
    dest.Ipv4.sin_family = AF_INET;
    dest.Ipv4.sin_addr.S_un.S_addr = kProbe;
    MIB_IPFORWARD_ROW2 route{};
    return GetBestRoute2(nullptr, 0, nullptr, &dest, 0, &route, &source) == NO_ERROR;
}

namespace {

std::wstring Ipv4Str(const SOCKADDR* sa) {
    if (!sa || sa->sa_family != AF_INET) return {};  // ipv4 only
    const auto* in = reinterpret_cast<const sockaddr_in*>(sa);
    const unsigned char* b = reinterpret_cast<const unsigned char*>(&in->sin_addr);  // network order bytes
    wchar_t buf[16];  // max "255.255.255.255" + nul
    swprintf_s(buf, L"%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
    return buf;
}

std::wstring ToWide(const char* s, int len) {
    if (!s || len <= 0) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s, len, nullptr, 0);  // first pass: size only
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, len, w.data(), n);  // explicit len, ssid not nul terminated
    return w;
}

bool IsIp(const std::string& s) {  // loose sanity check, rejects html error pages
    if (s.empty() || s.size() > 45) return false;  // 45 = max ipv6 text length
    for (char c : s) {  // digits, dots, colons, hex for v6
        const bool ok = (c >= '0' && c <= '9') || c == '.' || c == ':' || (c >= 'a' && c <= 'f') ||
                        (c >= 'A' && c <= 'F');
        if (!ok) return false;
    }
    return true;
}

}

struct NetSrc::Impl {
    ULONGLONG infoTick = 0;
    bool haveInfo = false;
    bool online = false;
    NET_LUID luid{};  // active nic id, stable across renames
    IFTYPE ifType = 0;
    std::wstring adapter, lanIp, ssid;
    int signal = -1;  // wifi quality 0-100, -1 = n/a
    ULONG64 prevIn = 0, prevOut = 0;  // last octet counters for rate
    LARGE_INTEGER prevQpc{};
    bool haveCnt = false;  // false until we have a baseline
    LARGE_INTEGER qpcHz{};
    HANDLE wlan = nullptr;  // opened lazily, only on wifi
    bool wlanBad = false;  // wlan service missing, stop retrying
    std::mutex wanMu;  // guards wanIp between worker and ui
    std::wstring wanIp;
    std::thread wanTh;
    std::atomic<bool> wanBusy{false};  // one lookup in flight at a time
    std::atomic<bool> stop{false};
    std::atomic<void*> wanReq{nullptr};  // live request handle for cancel
    std::atomic<ULONGLONG> wanNext{0};  // tick when next lookup allowed

    Impl() {
        QueryPerformanceFrequency(&qpcHz);
    }

    ~Impl() {
        detail::HttpCancel(stop, wanReq);  // unblock worker so join is quick
        if (wanTh.joinable()) wanTh.join();
        if (wlan) WlanCloseHandle(wlan, nullptr);
    }

    void UpdInfo(bool wlanNow) {
        const ULONGLONG now = GetTickCount64();
        if (haveInfo && now - infoTick < kInfoMs) return;  // throttle, nic lookup is costly; the network page's signal moves every 10s too
        infoTick = now;
        haveInfo = true;

        const NET_LUID oldLuid = luid;
        const bool wasOnline = online;
        PickNic();
        if (oldLuid.Value != luid.Value) haveCnt = false;  // nic changed, old counters meaningless
        const bool joined = oldLuid.Value != luid.Value || online != wasOnline;  // a switch of network drops the link for a moment, so it lands here too

        if (!online || ifType != IF_TYPE_IEEE80211) {  // 802.11 = wifi
            ssid.clear();
            signal = -1;
            return;
        }
        if (!joined && !wlanNow) return;  // windows counts each wi-fi query as a location read: once per connection, not on a timer
        ssid.clear();
        signal = -1;
        QueryWlan();
    }

    void PickNic() {
        online = false;
        adapter.clear();
        lanIp.clear();
        luid.Value = 0;
        ifType = 0;
        SOCKADDR_INET dest{};
        dest.Ipv4.sin_family = AF_INET;
        dest.Ipv4.sin_addr.S_un.S_addr = kProbe;  // probe route to 8.8.8.8 to find active nic
        MIB_IPFORWARD_ROW2 route{};
        SOCKADDR_INET source{};  // filled with local ip used for that route
        const DWORD rc = GetBestRoute2(nullptr, 0, nullptr, &dest, 0, &route, &source);  // no packets sent, table lookup
        if (rc != NO_ERROR) return;  // no default route = offline
        MIB_IF_ROW2 row{};
        row.InterfaceLuid = route.InterfaceLuid;
        if (GetIfEntry2Ex(MibIfEntryNormalWithoutStatistics, &row) != NO_ERROR ||  // skip stats, cheaper
            row.OperStatus != IfOperStatusUp || row.Type == IF_TYPE_SOFTWARE_LOOPBACK) {
            return;
        }
        online = true;
        luid = route.InterfaceLuid;
        ifType = row.Type;
        adapter = row.Alias;  // friendly name, e.g. "Wi-Fi"
        lanIp = Ipv4Str(reinterpret_cast<const SOCKADDR*>(&source.Ipv4));
    }

    void QueryWlan() {
        if (!wlan && !wlanBad) {
            DWORD wlanVer = 0;
            if (WlanOpenHandle(2, nullptr, &wlanVer, &wlan) != ERROR_SUCCESS) {  // 2 = vista+ client api
                OutputDebugStringW(L"[sys] WlanOpenHandle failed; name from the network list\n");
                wlan = nullptr;
                wlanBad = true;
            }
        }
        if (wlanBad) {
            GUID ifGuid{};
            if (ConvertInterfaceLuidToGuid(&luid, &ifGuid) == NO_ERROR) ssid = ListedName(ifGuid);
            return;
        }
        GUID ifGuid{};
        if (ConvertInterfaceLuidToGuid(&luid, &ifGuid) != NO_ERROR) return;  // wlan api keys by guid not luid

        DWORD size = 0;
        WLAN_CONNECTION_ATTRIBUTES* attrs = nullptr;
        WLAN_OPCODE_VALUE_TYPE type{};
        const DWORD rc = WlanQueryInterface(wlan, &ifGuid, wlan_intf_opcode_current_connection, nullptr, &size, reinterpret_cast<void**>(&attrs), &type);  // api allocates attrs
        if (rc != ERROR_SUCCESS || !attrs) {  // access denied: location is off, and windows 11 24h2 on hides the name behind it
            wchar_t line[96];
            swprintf_s(line, L"[sys] wi-fi connection query failed: %lu; name from the network list\n", rc);
            OutputDebugStringW(line);
            if (attrs) WlanFreeMemory(attrs);
            ssid = ListedName(ifGuid);
            return;
        }
        if (attrs->isState == wlan_interface_state_connected) {
            const DOT11_SSID& s = attrs->wlanAssociationAttributes.dot11Ssid;
            const ULONG len = s.uSSIDLength <= DOT11_SSID_MAX_LENGTH ? s.uSSIDLength : DOT11_SSID_MAX_LENGTH;  // clamp to 32 bytes
            ssid = ToWide(reinterpret_cast<const char*>(s.ucSSID), static_cast<int>(len));
            signal = static_cast<int>(attrs->wlanAssociationAttributes.wlanSignalQuality);
        }
        WlanFreeMemory(attrs);  // must free with wlan allocator
    }

    void ReadIO(Net& n) {
        if (!online) {
            haveCnt = false;
            return;
        }
        MIB_IF_ROW2 row{};
        row.InterfaceLuid = luid;
        if (GetIfEntry2(&row) != NO_ERROR || row.OperStatus != IfOperStatusUp) {  // full row incl. octet counters
            haveCnt = false;
            online = false;
            haveInfo = false;  // force nic re-pick next sample
            ssid.clear();
            signal = -1;
            return;
        }
        LARGE_INTEGER qpc;
        QueryPerformanceCounter(&qpc);
        if (haveCnt && qpcHz.QuadPart > 0) {
            const double secs = static_cast<double>(qpc.QuadPart - prevQpc.QuadPart) /  // real elapsed, not timer interval
                                static_cast<double>(qpcHz.QuadPart);
            if (secs > 0) {
                const ULONG64 dIn = row.InOctets >= prevIn ? row.InOctets - prevIn : 0;  // counter reset gives 0 not huge
                const ULONG64 dOut = row.OutOctets >= prevOut ? row.OutOctets - prevOut : 0;
                n.downBps = static_cast<double>(dIn) / secs;  // bytes per sec
                n.upBps = static_cast<double>(dOut) / secs;
            }
        }
        prevIn = row.InOctets;
        prevOut = row.OutOctets;
        prevQpc = qpc;
        haveCnt = true;
    }

    void StartWan(HWND notify, UINT msg) {
        const ULONGLONG now = GetTickCount64();
        if (wanBusy.load() || now < wanNext.load() || stop.load()) return;
        if (wanTh.joinable()) wanTh.join();  // reap finished worker, busy is false so no wait
        wanBusy.store(true);
        wanNext.store(now + kWanRetry);  // assume failure; success pushes it to kWanMs
        try {
            wanTh = std::thread([this, notify, msg] { WanJob(notify, msg); });
        } catch (...) {
            wanBusy.store(false);
            OutputDebugStringW(L"[sys] could not start WAN IP thread\n");
        }
    }

    void WanJob(HWND notify, UINT msg) {
        try {
            std::string body;
            if (detail::HttpGet(kWanUrl, body, stop, wanReq)) {
                while (!body.empty() && (body.back() == '\n' || body.back() == '\r' || body.back() == ' ')) {  // trim trailing whitespace
                    body.pop_back();
                }
                if (IsIp(body)) {
                    std::wstring ip(body.begin(), body.end());
                    {
                        std::lock_guard<std::mutex> lock(wanMu);
                        wanIp = std::move(ip);
                    }
                    wanNext.store(GetTickCount64() + kWanMs);
                    if (!stop.load() && notify && IsWindow(notify)) PostMessageW(notify, msg, 0, 0);  // wake ui thread to repaint
                }
            }
        } catch (...) {
            OutputDebugStringW(L"[sys] WAN IP worker failed\n");
        }
        wanBusy.store(false);
    }
};

NetSrc::NetSrc() {
    try {
        impl = std::make_unique<Impl>();
    } catch (...) {
        OutputDebugStringW(L"[sys] NetSampler init failed\n");
    }
}

NetSrc::~NetSrc() = default;

Net NetSrc::Sample(bool refreshInfo, bool wlanNow) {
    Net n;
    try {
        if (!impl) return n;
        if (refreshInfo || !impl->haveInfo || wlanNow) impl->UpdInfo(wlanNow);
        impl->ReadIO(n);
        n.online = impl->online;
        n.adapter = impl->adapter;
        n.lanIp = impl->lanIp;
        n.ssid = impl->ssid;
        n.wifiLink = impl->online && impl->ifType == IF_TYPE_IEEE80211;
        n.signal = impl->signal;
        std::lock_guard<std::mutex> lock(impl->wanMu);  // worker may be writing wanIp
        n.wanIp = impl->wanIp;
    } catch (...) {
        OutputDebugStringW(L"[sys] NetSampler::Sample failed\n");
    }
    return n;
}

void NetSrc::FetchWan(HWND notify, UINT msg) {
    try {
        if (!impl) return;
        impl->StartWan(notify, msg);
    } catch (...) {
        OutputDebugStringW(L"[sys] RequestWanIp failed\n");
    }
}

}
