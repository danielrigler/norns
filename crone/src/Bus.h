//
// Created by emb on 11/19/18.
//

#ifndef CRONE_BUS_H
#define CRONE_BUS_H

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstring>

#include "Utilities.h"

namespace crone {

template <size_t NumChannels, size_t BlockSize>
class Bus {
  private:
    typedef Bus<NumChannels, BlockSize> BusT;

  public:
    float buf[NumChannels][BlockSize];
    bool silent = true;

    void clear() {
        silent = true;
    }

    // samples for code that needs them, zeros if the bus is silent
    void fill(size_t numFrames) {
        if (silent) {
            for (auto &ch : buf) {
                memset(ch, 0, numFrames * sizeof(float));
            }
        }
    }

    // copy from bus to pointer array, with no scaling (overwrites previous contents)
    void copyTo(float *const dst[NumChannels], size_t numFrames) const {
        assert(numFrames < BlockSize);
        for (size_t ch = 0; ch < NumChannels; ++ch) {
            if (silent) {
                memset(dst[ch], 0, numFrames * sizeof(float));
            } else {
                memcpy(dst[ch], buf[ch], numFrames * sizeof(float));
            }
        }
    }

    // sum from bus, without amplitude scaling
    void addFrom(const BusT &b, size_t numFrames) {
        assert(numFrames < BlockSize);
        if (b.silent) {
            return;
        }
        if (silent) {
            b.copyTo(channels().p, numFrames);
        } else {
            for (size_t ch = 0; ch < NumChannels; ++ch) {
                for (size_t fr = 0; fr < numFrames; ++fr) {
                    buf[ch][fr] += b.buf[ch][fr];
                }
            }
        }
        silent = false;
    }

    // mix from bus, with smoothed amplitude
    void mixFrom(const BusT &b, size_t numFrames, LogRamp &level) {
        if (b.silent) {
            level.skip(numFrames);
            return;
        }
        const float *src[NumChannels];
        for (size_t ch = 0; ch < NumChannels; ++ch) {
            src[ch] = b.buf[ch];
        }
        mixFrom(src, numFrames, level);
    }

    // mix from pointer array, with smoothed amplitude
    void mixFrom(const float *const src[NumChannels], size_t numFrames, LogRamp &level) {
        assert(numFrames < BlockSize);
        if (level.steady()) {
            if (fabsf(level.value()) > silence) {
                mix(src, numFrames, level.value());
            }
            return;
        }
        float ramp[BlockSize];
        level.fill(ramp, numFrames);
        mix(src, numFrames, ramp);
    }

    // set from pointer array, with smoothed amplitude. gives the peak of each channel
    void setFrom(const float *const src[NumChannels], size_t numFrames, LogRamp &level, float peak[NumChannels]) {
        scale(src, channels().p, numFrames, level, peak);
        silent = std::all_of(peak, peak + NumChannels, [](float x) { return x == 0.f; });
    }

    // copy to pointer array, with smoothed amplitude. gives the peak of each channel
    void mixTo(float *const dst[NumChannels], size_t numFrames, LogRamp &level, float peak[NumChannels]) const {
        if (silent) {
            copyTo(dst, numFrames);
            level.skip(numFrames);
            std::fill(peak, peak + NumChannels, 0.f);
            return;
        }
        const float *src[NumChannels];
        for (size_t ch = 0; ch < NumChannels; ++ch) {
            src[ch] = buf[ch];
        }
        scale(src, dst, numFrames, level, peak);
    }

    // set from stereo bus with 2x2 level matrix. gives the peak of each channel
    void stereoMixFrom(const BusT &b, size_t numFrames, const float level[4], float peak[2]) {
        assert(numFrames < BlockSize);
        silent = b.silent;
        for (size_t ch = 0; ch < 2; ++ch) {
            float max = 0.f;
            if (!silent) {
                const float l0 = level[ch];
                const float l1 = level[ch + 2];
                for (size_t fr = 0; fr < numFrames; ++fr) {
                    const float x = b.buf[0][fr] * l0 + b.buf[1][fr] * l1;
                    buf[ch][fr] = x;
                    max = std::max(max, fabsf(x));
                }
            }
            peak[ch] = max;
        }
    }

    // set from two busses with balance coefficient (linear)
    void xfade(const BusT &a, const BusT &b, size_t numFrames, LogRamp &level) {
        assert(numFrames < BlockSize);
        float ramp[BlockSize];
        level.fill(ramp, numFrames);
        for (size_t ch = 0; ch < NumChannels; ++ch) {
            for (size_t fr = 0; fr < numFrames; ++fr) {
                const float x = a.buf[ch][fr];
                buf[ch][fr] = x + (b.buf[ch][fr] - x) * ramp[fr];
            }
        }
        silent = false;
    }

    // mix from mono->stereo bus, with level and pan (equal power)
    void panMixEpFrom(const Bus<1, BlockSize> &a, size_t numFrames, LogRamp &level, LogRamp &pan) {
        assert(numFrames < BlockSize);
        static_assert(NumChannels > 1, "using panMixFrom() on mono bus");
        const float *x[2] = {a.buf[0], a.buf[0]};
        const bool levelSteady = level.steady();
        if (pan.steady()) {
            const float g[2] = {cosf(pan.value() * (float)M_PI_2), sinf(pan.value() * (float)M_PI_2)};
            if (levelSteady) {
                if (fabsf(level.value()) <= silence) {
                    return;
                }
                mix(x[0], buf[0], numFrames, level.value() * g[0]);
                mix(x[1], buf[1], numFrames, level.value() * g[1]);
            } else {
                float ramp[2][BlockSize];
                level.fill(ramp[0], numFrames);
                for (size_t fr = 0; fr < numFrames; ++fr) {
                    ramp[1][fr] = ramp[0][fr] * g[1];
                    ramp[0][fr] *= g[0];
                }
                mix(x[0], buf[0], numFrames, ramp[0]);
                mix(x[1], buf[1], numFrames, ramp[1]);
            }
        } else {
            for (size_t fr = 0; fr < numFrames; ++fr) {
                const float y = x[0][fr] * level.update();
                const float c = pan.update() * (float)M_PI_2;
                const float l = y * cosf(c);
                const float r = y * sinf(c);
                buf[0][fr] = silent ? l : buf[0][fr] + l;
                buf[1][fr] = silent ? r : buf[1][fr] + r;
            }
        }
        silent = false;
    }

  private:
    static constexpr float silence = 1e-12f;

    struct Channels {
        float *p[NumChannels];
    };

    Channels channels() {
        Channels c;
        for (size_t ch = 0; ch < NumChannels; ++ch) {
            c.p[ch] = buf[ch];
        }
        return c;
    }

    static float at(float level, size_t) {
        return level;
    }

    static float at(const float *level, size_t fr) {
        return level[fr];
    }

    template <typename Level>
    void mix(const float *src, float *dst, size_t numFrames, Level level) const {
        if (silent) {
            for (size_t fr = 0; fr < numFrames; ++fr) {
                dst[fr] = src[fr] * at(level, fr);
            }
        } else {
            for (size_t fr = 0; fr < numFrames; ++fr) {
                dst[fr] += src[fr] * at(level, fr);
            }
        }
    }

    template <typename Level>
    void mix(const float *const src[NumChannels], size_t numFrames, Level level) {
        for (size_t ch = 0; ch < NumChannels; ++ch) {
            mix(src[ch], buf[ch], numFrames, level);
        }
        silent = false;
    }

    template <typename Level>
    static float scale(const float *src, float *dst, size_t numFrames, Level level) {
        float max = 0.f;
        for (size_t fr = 0; fr < numFrames; ++fr) {
            const float x = src[fr] * at(level, fr);
            dst[fr] = x;
            max = std::max(max, fabsf(x));
        }
        return max;
    }

    static void scale(const float *const src[NumChannels], float *const dst[NumChannels], size_t numFrames, LogRamp &level, float peak[NumChannels]) {
        assert(numFrames < BlockSize);
        if (level.steady()) {
            for (size_t ch = 0; ch < NumChannels; ++ch) {
                peak[ch] = scale(src[ch], dst[ch], numFrames, level.value());
            }
            return;
        }
        float ramp[BlockSize];
        level.fill(ramp, numFrames);
        for (size_t ch = 0; ch < NumChannels; ++ch) {
            peak[ch] = scale(src[ch], dst[ch], numFrames, (const float *)ramp);
        }
    }
};

} // namespace crone

#endif // CRONE_BUS_H
