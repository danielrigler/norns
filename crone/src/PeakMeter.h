#pragma once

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

    float get() const {
        return val;
    }
    float getPos() const {
        return Taper::Vu::getPos(val);
    }
};
} // namespace crone
