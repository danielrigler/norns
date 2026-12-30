#pragma once

#include <algorithm>
#include <cmath>

#include "Taper.h"
#include "Utilities.h"

namespace crone {

class PeakMeter {
    float val;
    Slew slew;

  public:
    PeakMeter()
        : val(0),
          // hackery: hard-coded block size, samplerate, and rise/fall
          slew(48000 / 128, 0, 0.3) {
    }

    void update(float peak) {
        val = slew.process(peak);
    }

    void update(const float *src, size_t numFrames, float gain = 1.f) {
        float peak = 0.f;
        for (size_t i = 0; i < numFrames; ++i) {
            peak = std::max(peak, std::fabs(src[i]));
        }
        update(peak * gain);
    }

    float get() const {
        return val;
    }
    float getPos() const {
        return Taper::Vu::getPos(val);
    }
};
} // namespace crone
