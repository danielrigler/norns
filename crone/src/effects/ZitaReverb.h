#pragma once

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#include "faust/gui/APIUI.h"

class ZitaReverb {
  private:
    static constexpr int Lines = 8;
    static constexpr int Block = 64;
    static constexpr int MaxPreDelay = 8192;

    struct Ring {
        std::vector<float> buf;
        int pos = 0;

        void init(int len) {
            buf.assign(len, 0.f);
            pos = 0;
        }

        void read(float *dst, int n, int back = 0) const {
            const int len = static_cast<int>(buf.size());
            const int start = pos >= back ? pos - back : pos - back + len;
            const int a = std::min(n, len - start);
            memcpy(dst, buf.data() + start, a * sizeof(float));
            memcpy(dst + a, buf.data(), (n - a) * sizeof(float));
        }

        void write(const float *src, int n) {
            const int len = static_cast<int>(buf.size());
            const int a = std::min(n, len - pos);
            memcpy(buf.data() + pos, src, a * sizeof(float));
            memcpy(buf.data(), src + a, (n - a) * sizeof(float));
            pos += n;
            if (pos >= len) {
                pos -= len;
            }
        }
    };

    enum { PreDel,
           LfFc,
           LowRt60,
           MidRt60,
           HfDamp,
           NumParams };

    APIUI ui;
    float param[NumParams] = {20.f, 200.f, 1.f, 1.f, 6000.f};
    float applied[NumParams];
    float sampleRate = 48000.f;

    Ring preDelay[2];
    Ring comb[Lines];
    Ring allpass[Lines];
    float decayTime[Lines];

    int preDelayFrames = 0;
    float shelfIn, shelfPole;
    float pole[2][4], gain[2][4], low[2][4];
    float shelf[2][4], damp[2][4];
    float hist[2][Block + 2][4];

    void updateCoeffs() {
        if (memcmp(param, applied, sizeof(param)) == 0) {
            return;
        }
        memcpy(applied, param, sizeof(param));
        preDelayFrames = static_cast<int>(std::min<float>(MaxPreDelay, std::max(0.f, 0.001f * sampleRate * param[PreDel])));
        const float cosw = std::cos(6.28318548f / sampleRate * param[HfDamp]);
        const float t = 1.f / std::tan(3.14159274f / sampleRate * param[LfFc]);
        shelfIn = 1.f / (t + 1.f);
        shelfPole = (t - 1.f) / (t + 1.f);
        for (int j = 0; j < Lines; ++j) {
            const float g = std::exp(decayTime[j] / param[MidRt60]);
            const float q = (1.f - cosw * g * g) / (1.f - g * g);
            const float r = std::sqrt(std::max(0.f, q * q - 1.f));
            pole[j / 4][j % 4] = q - r;
            gain[j / 4][j % 4] = g * (r + (1.f - q));
            low[j / 4][j % 4] = std::exp(decayTime[j] / param[LowRt60]) / g - 1.f;
        }
    }

    void process(const float *const in[2], float *out0, float *out1, int n) {
        float x[2][Block];
        float y[Lines][Block];
        float u[Block], v[Block], w[Block];

        for (int ch = 0; ch < 2; ++ch) {
            preDelay[ch].write(in[ch], n);
            preDelay[ch].read(x[ch], n, n + preDelayFrames);
        }

        for (int j = 0; j < Lines; ++j) {
            const float a = j & 2 ? -0.3f : 0.3f;
            const float g = j & 1 ? -0.6f : 0.6f;
            const float *src = x[j & 1];
            float *dst = y[j];
            comb[j].read(u, n);
            allpass[j].read(v, n);
            for (int i = 0; i < n; ++i) {
                w[i] = u[i] + a * src[i] - g * v[i];
                dst[i] = g * w[i] + v[i];
            }
            allpass[j].write(w, n);
        }

        for (int s = 1; s < Lines; s *= 2) {
            for (int j = 0; j < Lines; ++j) {
                if (j & s) {
                    continue;
                }
                float *p = y[j];
                float *q = y[j + s];
                for (int i = 0; i < n; ++i) {
                    const float a = p[i];
                    const float b = q[i];
                    p[i] = a + b;
                    q[i] = a - b;
                }
            }
        }

        for (int i = 0; i < n; ++i) {
            out0[i] = 0.37f * (y[1][i] + y[2][i]);
            out1[i] = 0.37f * (y[1][i] - y[2][i]);
        }

        for (int h = 0; h < 2; ++h) {
            float(*z)[4] = hist[h];
            float *r0 = y[h * 4], *r1 = y[h * 4 + 1], *r2 = y[h * 4 + 2], *r3 = y[h * 4 + 3];
            float f[Block][4];
            float lp[4], hf[4];
            memcpy(lp, shelf[h], sizeof(lp));
            memcpy(hf, damp[h], sizeof(hf));
            for (int i = 0; i < n; ++i) {
                z[i + 2][0] = r0[i];
                z[i + 2][1] = r1[i];
                z[i + 2][2] = r2[i];
                z[i + 2][3] = r3[i];
            }
            for (int i = 0; i < n; ++i) {
                for (int k = 0; k < 4; ++k) {
                    lp[k] = shelfIn * (z[i + 1][k] + z[i][k]) + shelfPole * lp[k];
                    hf[k] = pole[h][k] * hf[k] + gain[h][k] * (z[i + 1][k] + low[h][k] * lp[k]);
                    f[i][k] = 0.353553385f * hf[k] + 1e-20f;
                }
            }
            for (int i = 0; i < n; ++i) {
                r0[i] = f[i][0];
                r1[i] = f[i][1];
                r2[i] = f[i][2];
                r3[i] = f[i][3];
            }
            memcpy(shelf[h], lp, sizeof(lp));
            memcpy(damp[h], hf, sizeof(hf));
            memmove(z[0], z[n], 2 * sizeof(z[0]));
            for (int k = 0; k < 4; ++k) {
                comb[h * 4 + k].write(y[h * 4 + k], n);
            }
        }
    }

  public:
    ZitaReverb() {
        ui.addVerticalSlider("pre_del", &param[PreDel], 20.f, 0.f, 200.f, 1.f);
        ui.addVerticalSlider("lf_fc", &param[LfFc], 200.f, 30.f, 1200.f, 1.f);
        ui.addVerticalSlider("low_rt60", &param[LowRt60], 1.f, 0.1f, 3.f, 0.1f);
        ui.addVerticalSlider("mid_rt60", &param[MidRt60], 1.f, 0.1f, 3.f, 0.1f);
        ui.addVerticalSlider("hf_damp", &param[HfDamp], 6000.f, 1200.f, 23520.f, 1.f);
    }

    void init(double sr) {
        static constexpr float total[Lines] = {0.153129f, 0.210389f, 0.127837f, 0.256891f, 0.174713f, 0.192303f, 0.125f, 0.219991f};
        static constexpr float diffuse[Lines] = {0.020346f, 0.024421f, 0.031604f, 0.027333f, 0.022904f, 0.029291f, 0.013458f, 0.019123f};
        sampleRate = std::min(192000.f, std::max(1.f, static_cast<float>(sr)));
        for (auto &d : preDelay) {
            d.init(MaxPreDelay + Block);
        }
        for (int j = 0; j < Lines; ++j) {
            const float len = std::floor(total[j] * sampleRate + 0.5f);
            const float ap = std::floor(diffuse[j] * sampleRate + 0.5f);
            decayTime[j] = -6.90775537f * len / sampleRate;
            allpass[j].init(std::max<int>(Block, ap));
            comb[j].init(std::max<int>(Block, len - ap));
        }
        memset(shelf, 0, sizeof(shelf));
        memset(damp, 0, sizeof(damp));
        memset(hist, 0, sizeof(hist));
        std::fill(applied, applied + NumParams, -1.f);
    }

    void processBlock(float **in, float **out, int count) {
        updateCoeffs();
        for (int i = 0; i < count; i += Block) {
            const float *src[2] = {in[0] + i, in[1] + i};
            process(src, out[0] + i, out[1] + i, std::min<int>(Block, count - i));
        }
    }

    APIUI &getUi() {
        return ui;
    }
};
