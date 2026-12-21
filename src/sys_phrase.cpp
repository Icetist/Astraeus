// The spoken clip phrase. Windows' speech recognizer is given a list of exactly one phrase, so it isn't transcribing
// anything: it only answers whether what it heard was that phrase, and how sure it is. It runs on this pc, with no
// internet, and opens the microphone in shared mode the way voice chat apps do, so they all keep it at the same time.
// Silence costs next to nothing: the engine wakes only when someone speaks. A session Windows ends (a long silence,
// the microphone unplugged) is started again.
#include "sys_phrase.h"

#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Media.SpeechRecognition.h>

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace sys::phrase {

struct Listener::Impl {
    std::mutex mu;
    std::condition_variable cv;
    bool stop = false, ended = false, on = false;
    ULONGLONG deadAt = 0, hitAt = 0; // when its thread gave up, 0 while it runs; when the phrase was last heard
    std::wstring phrase, why;
};

namespace {

using namespace winrt::Windows::Media::SpeechRecognition;

constexpr auto kEndSilence = std::chrono::milliseconds(500); // shorter cut the phrase off mid-word: most tries came back rejected
constexpr auto kStayOn = std::chrono::hours(24); // a session listens this long before Windows ends it, then it starts again
constexpr auto kRetry = std::chrono::seconds(2); // a session that ended badly waits this long before trying again
constexpr ULONGLONG kTryAgainMs = 30000; // one that couldn't start tries again this often: the setting it needs may be on by now
constexpr ULONGLONG kEchoMs = 3000; // heard again this soon, it's the same wish
constexpr int kLeadUsualMs = 1500, kLeadMaxMs = 5000; // saying it and the silence after; a start further back than this isn't believed
constexpr HRESULT kPrivacy = (HRESULT)0x80045509; // speech privacy policy not accepted

std::wstring Trimmed(std::wstring s) {
    while (!s.empty() && iswspace(s.back())) s.pop_back();
    while (!s.empty() && iswspace(s.front())) s.erase(s.begin());
    return s;
}

int LeadMs(const SpeechRecognitionResult& r) { // how long ago the phrase began
    try {
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(winrt::clock::now() - r.PhraseStartTime()).count();
        if (ms > 0 && ms <= kLeadMaxMs) return (int)ms;
    } catch (winrt::hresult_error const&) { // not told: the usual
    }
    return kLeadUsualMs;
}

struct Gone { // however the thread ends, it's no longer listening and may be tried again
    std::shared_ptr<Listener::Impl> s;
    ~Gone() {
        std::lock_guard<std::mutex> lock(s->mu);
        s->on = false;
        s->deadAt = GetTickCount64();
    }
};

void Run(std::shared_ptr<Listener::Impl> s, std::wstring phrase, HWND notify, UINT msg) {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    Gone gone{s};
    try {
        SpeechRecognizer rec;
        auto words = winrt::single_threaded_vector<winrt::hstring>({winrt::hstring(phrase)});
        rec.Constraints().Append(SpeechRecognitionListConstraint(words, L"clip"));
        SpeechRecognitionCompilationResult compiled = rec.CompileConstraintsAsync().get();
        if (compiled.Status() != SpeechRecognitionResultStatus::Success) {
            std::lock_guard<std::mutex> lock(s->mu);
            s->why = L"Windows' speech recognition isn't set up for your language";
            return;
        }
        rec.Timeouts().EndSilenceTimeout(kEndSilence);
        SpeechContinuousRecognitionSession session = rec.ContinuousRecognitionSession();
        session.AutoStopSilenceTimeout(kStayOn);
        auto heard = session.ResultGenerated(winrt::auto_revoke, [s, notify, msg](auto&&, SpeechContinuousRecognitionResultGeneratedEventArgs const& a) {
            SpeechRecognitionResult r = a.Result();
            // a made-up word like "astra" never scores above low, even said clearly: other speech comes back rejected
            if (r.Status() != SpeechRecognitionResultStatus::Success || r.Confidence() == SpeechRecognitionConfidence::Rejected || r.Text().empty()) return;
            {
                std::lock_guard<std::mutex> lock(s->mu);
                ULONGLONG now = GetTickCount64();
                if (s->stop || (s->hitAt && now - s->hitAt < kEchoMs)) return;
                s->hitAt = now;
            }
            PostMessageW(notify, msg, (WPARAM)LeadMs(r), 0);
        });
        auto over = session.Completed(winrt::auto_revoke, [s](auto&&, auto&&) {
            std::lock_guard<std::mutex> lock(s->mu);
            s->ended = true;
            s->cv.notify_all();
        });
        session.StartAsync().get();
        {
            std::lock_guard<std::mutex> lock(s->mu);
            s->on = true;
            s->why.clear();
        }
        std::unique_lock<std::mutex> lock(s->mu);
        while (!s->stop) {
            s->cv.wait(lock, [&] { return s->stop || s->ended; });
            if (s->stop) break;
            s->ended = false;
            lock.unlock();
            std::this_thread::sleep_for(kRetry); // windows ended it: listening again, unhurried
            try {
                session.StartAsync().get();
            } catch (...) { // the microphone may be gone for now: tried again after the wait
                std::lock_guard<std::mutex> relock(s->mu);
                s->ended = true;
            }
            lock.lock();
        }
        lock.unlock();
        try {
            session.StopAsync().get();
        } catch (...) {
        }
    } catch (winrt::hresult_error const& e) {
        std::lock_guard<std::mutex> lock(s->mu);
        HRESULT hr = e.code();
        s->why = hr == kPrivacy ? L"Turn on speech recognition in Windows Settings › Privacy › Speech"
                 : hr == E_ACCESSDENIED ? L"Let desktop apps use your microphone in Windows Settings › Privacy › Microphone"
                                        : L"Your microphone couldn't be listened to";
    } catch (...) { // out of memory comes as another kind: the app must not go down for it
        std::lock_guard<std::mutex> lock(s->mu);
        s->why = L"Your microphone couldn't be listened to";
    }
}

}

Listener::Listener() = default;

Listener::~Listener() { Stop(); }

void Listener::Start(const std::wstring& phrase, HWND notify, UINT msg) {
    std::wstring p = Trimmed(phrase);
    if (p.empty()) return Stop();
    std::wstring why; // a new try keeps saying what was wrong until it listens
    if (impl) {
        std::lock_guard<std::mutex> lock(impl->mu);
        if (impl->phrase == p && !impl->stop) {
            if (!impl->deadAt || GetTickCount64() - impl->deadAt < kTryAgainMs) return; // already listening for it, or failed a moment ago
            why = impl->why;
        }
    }
    Stop();
    impl = std::make_shared<Impl>();
    impl->phrase = p, impl->why = why;
    std::thread(Run, impl, p, notify, msg).detach(); // the engine starts in a moment or two: the ui doesn't wait
}

void Listener::Stop() {
    if (!impl) return;
    {
        std::lock_guard<std::mutex> lock(impl->mu);
        impl->stop = true;
    }
    impl->cv.notify_all();
    impl.reset(); // the thread keeps its own share until it has let go of the microphone
}

bool Listener::On() const {
    if (!impl) return false;
    std::lock_guard<std::mutex> lock(impl->mu);
    return impl->on;
}

std::wstring Listener::Phrase() const {
    if (!impl) return L"";
    std::lock_guard<std::mutex> lock(impl->mu);
    return impl->phrase;
}

std::wstring Listener::Why() const {
    if (!impl) return L"";
    std::lock_guard<std::mutex> lock(impl->mu);
    return impl->why;
}

}
