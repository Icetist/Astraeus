#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace sys::clip {

struct Pace { // which pictures a clip keeps and when each is shown: an even grid of ticks, so a fast screen still gives the full rate and every gap is a whole number of ticks. times in 100 ns
    static constexpr double kEarly = 0.75; // a picture may come this much of a period before its tick: sooner, it's one too many
    static constexpr double kPull = 1.0 / 64; // how much of a picture's miss moves the grid's phase
    static constexpr double kPullMax = 200; // 20 us a picture at most: wobble averages out instead of being followed
    static constexpr double kOffMax = 0.5; // of a period: sound stays this close, however long a screen a hair off the rate runs
    static constexpr double kFast = 0.95; // pictures closer together than this many periods: a screen faster than the clip
    static constexpr double kStepEase = 1.0 / 32; // the spacing between pictures is learned over about this many

    int64_t t0 = 0; // the first picture's time: tick 0
    int64_t last = -1; // the last tick given out, -1: none yet
    double off = 0; // how far the pictures run from the grid, only to choose by: never in a stamp
    double period = 0; // between two ticks; not whole, a rounded one would drift a tick every few minutes
    double step = 1; // periods between two pictures offered, kept or not
    int64_t prev = 0; // the last one offered

    int64_t Take(int64_t at) { // the tick this picture is shown at, -1: let it go
        if (last < 0) {
            t0 = prev = at, last = 0, off = 0;
            return 0;
        }
        step += ((std::clamp)((double)(at - prev) / period, 0.0, 2.0) - step) * kStepEase;
        prev = at;
        const double pos = Pos(at);
        if (pos < (double)last + 1 - kEarly) return -1;
        const int64_t tick = (std::max)(last + 1, (int64_t)std::llround(pos));
        const double aim = step < kFast ? step / 2 - kEarly : 0; // on a fast screen the middle of where a kept one can fall, so wobble doesn't change which one is kept
        off += (std::clamp)((pos - (double)tick - aim) * period * kPull, -kPullMax, kPullMax);
        off = (std::clamp)(off, -period * kOffMax, period * kOffMax);
        return last = tick;
    }
    int64_t Hold(int64_t at) { // a tick for the last picture shown again
        return last = (std::max)(last + 1, (int64_t)std::llround(Pos(at)));
    }
    int64_t At(int64_t tick) const { return t0 + std::llround((double)tick * period); } // when a tick is shown
    void Retime(double p) { // another screen, another period: the grid goes on from its last tick, so no stamp runs backwards
        if (p == period) return;
        if (last > 0) t0 = At(last), last = 0;
        period = p;
    }

private:
    double Pos(int64_t at) const { return ((double)(at - t0) - off) / period; }
};

inline constexpr int kQualities = 4; // light, balanced, high, max
inline constexpr double kMbitAt1080[kQualities] = {8, 14, 24, 40}; // at 1080p60
inline constexpr double kSizeGrows = 0.75, kRateGrows = 0.6; // four times the pixels don't need four times the bits, nor does twice the rate twice as many
inline constexpr double kLeastMbit = 4;
inline constexpr double kLightBits[kQualities] = {0.048, 0.08, 0.13, 0.2}; // for each pixel of each picture, on the small graphics inside a processor: about 6, 10, 16 and 25 mbit/s at 1080p60
inline constexpr double kLightLeastMbit = 2;

inline uint32_t LevelLimit(uint32_t w, uint32_t h, int fps) { // bits a second h.264 lets pictures this big and this many have. the encoder picks the level; up to 1080p60 it can always go to 4.2
    const uint64_t blocks = (uint64_t)((w + 15) / 16) * ((h + 15) / 16), rate = blocks * (uint64_t)(std::max)(fps, 1);
    if (blocks > 22080 || rate > 589824) return 240000000; // 5.1 and up
    return blocks > 8704 || rate > 522240 ? 135000000u : 50000000u; // 5, or 4.2
}

inline uint32_t Bitrate(int quality, uint32_t w, uint32_t h, int fps, bool light) { // bits a second on average
    const int q = (std::clamp)(quality, 0, kQualities - 1);
    const double pixels = (double)w * h, rate = (std::max)(fps, 1);
    const double mbit = light ? (std::max)(kLightBits[q] * pixels * rate / 1e6, kLightLeastMbit)
                              : (std::max)(kMbitAt1080[q] * std::pow(pixels / (1920.0 * 1080), kSizeGrows) * std::pow(rate / 60, kRateGrows), kLeastMbit);
    return (uint32_t)(std::min)(mbit * 1e6, (double)LevelLimit(w, h, fps));
}

}
