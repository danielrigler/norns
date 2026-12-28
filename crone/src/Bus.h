//
// Created by emb on 11/19/18.
//

#ifndef CRONE_BUS_H
#define CRONE_BUS_H

#include <cassert>
#include <cstring>

#include "Utilities.h"

namespace crone {

template <size_t NumChannels, size_t BlockSize>
class Bus {
  private:
    typedef Bus<NumChannels, BlockSize> BusT;

  public:
    float buf[NumChannels][BlockSize];

    // clear the entire bus
    void clear() {
        memset(buf, 0, sizeof(buf));
    }

    // clear the first N frames in the bus
    void clear(size_t numFrames) {
        assert(numFrames < BlockSize);
        for (size_t ch = 0; ch < NumChannels; ++ch) {
            memset(buf[ch], 0, numFrames * sizeof(float));
        }
    }

    // copy from bus, with no scaling (overwrites previous contents)
    void copyFrom(const Bus &b, size_t numFrames) {
        assert(numFrames < BlockSize);
        for (size_t ch = 0; ch < NumChannels; ++ch) {
            memcpy(buf[ch], b.buf[ch], numFrames * sizeof(float));
        }
    }

    // copy from bus to pointer array, with no scaling (overwrites previous contents)
    void copyTo(float *dst[NumChannels], size_t numFrames) const {
        assert(numFrames < BlockSize);
        for (size_t ch = 0; ch < NumChannels; ++ch) {
            memcpy(dst[ch], buf[ch], numFrames * sizeof(float));
        }
    }

    // sum from bus, without amplitude scaling
    void addFrom(const BusT &b, size_t numFrames) {
        assert(numFrames < BlockSize);
        for (size_t ch = 0; ch < NumChannels; ++ch) {
            for (size_t fr = 0; fr < numFrames; ++fr) {
                buf[ch][fr] += b.buf[ch][fr];
            }
        }
    }

    // mix from bus, with fixed amplitude
    void mixFrom(const BusT &b, size_t numFrames, float level) {
        const float *src[NumChannels];
        for (size_t ch = 0; ch < NumChannels; ++ch) {
            src[ch] = b.buf[ch];
        }
        mixFrom(src, numFrames, level);
    }

    // mix from bus, with smoothed amplitude
    void mixFrom(const BusT &b, size_t numFrames, LogRamp &level) {
        const float *src[NumChannels];
        for (size_t ch = 0; ch < NumChannels; ++ch) {
            src[ch] = b.buf[ch];
        }
        mixFrom(src, numFrames, level);
    }

    // apply smoothed amplitude
    void applyGain(size_t numFrames, LogRamp &level) {
        float *dst[NumChannels];
        for (size_t ch = 0; ch < NumChannels; ++ch) {
            dst[ch] = buf[ch];
        }
        scale(dst, dst, numFrames, level);
    }

    // mix from pointer array, with fixed amplitude
    void mixFrom(const float *const src[NumChannels], size_t numFrames, float level) {
        assert(numFrames < BlockSize);
        for (size_t ch = 0; ch < NumChannels; ++ch) {
            for (size_t fr = 0; fr < numFrames; ++fr) {
                buf[ch][fr] += src[ch][fr] * level;
            }
        }
    }

    // mix from pointer array, with smoothed amplitude
    void mixFrom(const float *const src[NumChannels], size_t numFrames, LogRamp &level) {
        assert(numFrames < BlockSize);
        if (level.steady()) {
            if (fabsf(level.value()) > silence) {
                mixFrom(src, numFrames, level.value());
            }
            return;
        }
        for (size_t fr = 0; fr < numFrames; ++fr) {
            const float l = level.update();
            for (size_t ch = 0; ch < NumChannels; ++ch) {
                buf[ch][fr] += src[ch][fr] * l;
            }
        }
    }

    // set from pointer array, with smoothed amplitude
    void setFrom(const float *const src[NumChannels], size_t numFrames, LogRamp &level) {
        float *dst[NumChannels];
        for (size_t ch = 0; ch < NumChannels; ++ch) {
            dst[ch] = buf[ch];
        }
        scale(src, dst, numFrames, level);
    }

    // set from pointer array, without scaling
    void setFrom(const float *const src[NumChannels], size_t numFrames) {
        assert(numFrames < BlockSize);
        for (size_t ch = 0; ch < NumChannels; ++ch) {
            memcpy(buf[ch], src[ch], numFrames * sizeof(float));
        }
    }

    // mix to pointer array, with smoothed amplitude
    void mixTo(float *dst[NumChannels], size_t numFrames, LogRamp &level) const {
        const float *src[NumChannels];
        for (size_t ch = 0; ch < NumChannels; ++ch) {
            src[ch] = buf[ch];
        }
        scale(src, dst, numFrames, level);
    }

    // mix from stereo bus with 2x2 level matrix
    void stereoMixFrom(BusT &b, size_t numFrames, const float level[4]) {
        assert(numFrames < BlockSize);
        for (size_t fr = 0; fr < numFrames; ++fr) {
            buf[0][fr] += b.buf[0][fr] * level[0] + b.buf[1][fr] * level[2];
            buf[1][fr] += b.buf[0][fr] * level[1] + b.buf[1][fr] * level[3];
        }
    }

    // mix from two busses with balance coefficient (linear)
    void xfade(BusT &a, BusT &b, size_t numFrames, LogRamp &level) {
        assert(numFrames < BlockSize);
        float x, y, c;
        for (size_t fr = 0; fr < numFrames; ++fr) {
            c = level.update();
            for (size_t ch = 0; ch < NumChannels; ++ch) {
                x = a.buf[ch][fr];
                y = b.buf[ch][fr];
                buf[ch][fr] = x + (y - x) * c;
            }
        }
    }

    // mix from two busses with balance coefficient (equal power)
    void xfadeEp(BusT &a, BusT &b, size_t numFrames, LogRamp &level) {
        assert(numFrames < BlockSize);
        float x, y, l, c, d;
        for (size_t fr = 0; fr < numFrames; ++fr) {
            l = level.update() * (float)M_PI_2;
            c = sinf(l);
            d = cosf(l);
            for (size_t ch = 0; ch < NumChannels; ++ch) {
                x = a.buf[ch][fr];
                y = b.buf[ch][fr];
                buf[ch][fr] = x * c + y * d;
            }
        }
    }

    // mix from mono->stereo bus, with level and pan (linear)
    void panMixFrom(const Bus<1, BlockSize> &a, size_t numFrames, LogRamp &level, LogRamp &pan) {
        assert(numFrames < BlockSize);
        static_assert(NumChannels > 1, "using panMixFrom() on mono bus");
        float l, c, x;
        for (size_t fr = 0; fr < numFrames; ++fr) {
            x = a.buf[0][fr];
            l = level.update();
            c = pan.update();
            buf[0][fr] += x * l * (1.f - c);
            buf[1][fr] += x * l * c;
        }
    }

    // mix from mono->stereo bus, with level and pan (equal power)
    void panMixEpFrom(const Bus<1, BlockSize> &a, size_t numFrames, LogRamp &level, LogRamp &pan) {
        assert(numFrames < BlockSize);
        static_assert(NumChannels > 1, "using panMixFrom() on mono bus");
        const float *x = a.buf[0];
        if (pan.steady()) {
            const float c = cosf(pan.value() * (float)M_PI_2);
            const float s = sinf(pan.value() * (float)M_PI_2);
            if (level.steady()) {
                const float l = level.value() * c;
                const float r = level.value() * s;
                for (size_t fr = 0; fr < numFrames; ++fr) {
                    buf[0][fr] += x[fr] * l;
                    buf[1][fr] += x[fr] * r;
                }
                return;
            }
            for (size_t fr = 0; fr < numFrames; ++fr) {
                const float y = x[fr] * level.update();
                buf[0][fr] += y * c;
                buf[1][fr] += y * s;
            }
            return;
        }
        for (size_t fr = 0; fr < numFrames; ++fr) {
            const float y = x[fr] * level.update();
            const float c = pan.update() * (float)M_PI_2;
            buf[0][fr] += y * cosf(c);
            buf[1][fr] += y * sinf(c);
        }
    }

  private:
    static constexpr float silence = 1e-12f;

    static void scale(const float *const src[NumChannels], float *const dst[NumChannels], size_t numFrames, LogRamp &level) {
        assert(numFrames < BlockSize);
        if (level.steady()) {
            const float l = level.value();
            for (size_t ch = 0; ch < NumChannels; ++ch) {
                for (size_t fr = 0; fr < numFrames; ++fr) {
                    dst[ch][fr] = src[ch][fr] * l;
                }
            }
            return;
        }
        for (size_t fr = 0; fr < numFrames; ++fr) {
            const float l = level.update();
            for (size_t ch = 0; ch < NumChannels; ++ch) {
                dst[ch][fr] = src[ch][fr] * l;
            }
        }
    }
};

} // namespace crone

#endif // CRONE_BUS_H
