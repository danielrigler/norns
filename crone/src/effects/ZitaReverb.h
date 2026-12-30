#pragma once

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#include "faust/gui/APIUI.h"

class ZitaReverb {
  private:
    static constexpr int Lines = 8;
    static constexpr int Block = 128;
    static constexpr int MaxPreDelay = 8192;
    static constexpr float Silence = 1e-8f;

    typedef float Vec __attribute__((vector_size(16)));
    typedef float VecU __attribute__((vector_size(16), aligned(4)));
    typedef int Idx __attribute__((vector_size(16)));

    struct Ring {
        std::vector<float> buf;
        int len = 0;
        int pos = 0;

        void init(int n) {
            len = n;
            pos = 0;
            buf.assign(n + Block, 0.f);
        }

        float *open(int n) {
            if (pos + n > len) {
                memcpy(&buf[len], &buf[0], (pos + n - len) * sizeof(float));
            }
            return &buf[pos];
        }

        void close(int n) {
            pos += n;
            if (pos >= len) {
                pos -= len;
                memcpy(&buf[0], &buf[len], pos * sizeof(float));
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

    std::vector<float> preDelay[2];
    int prePos = 0;
    int preDelayFrames = 0;
    Ring comb[Lines];
    Ring allpass[Lines];
    float decayTime[Lines];

    float shelfIn = 1.f, shelfPole = 0.f;
    VecU pole[2], gain[2], low[2];
    VecU shelf[2], damp[2], last[2][2];

    int quietFrames = 0;
    int longestPath = 0;

    void updateCoeffs() {
        if (memcmp(param, applied, sizeof(param)) == 0) {
            return;
        }
        memcpy(applied, param, sizeof(param));
        preDelayFrames = static_cast<int>(std::min<float>(MaxPreDelay, std::max(0.f, 0.001f * sampleRate * param[PreDel])));
        const float cosw = std::cos(6.28318548f / sampleRate * param[HfDamp]);
        const float t = 1.f / std::tan(3.14159274f / sampleRate * param[LfFc]);
        const float before = shelfIn;
        shelfIn = 1.f / (t + 1.f);
        shelfPole = (t - 1.f) / (t + 1.f);
        for (int j = 0; j < Lines; ++j) {
            const float g = std::exp(decayTime[j] / param[MidRt60]);
            const float q = (1.f - cosw * g * g) / (1.f - g * g);
            const float r = std::sqrt(std::max(0.f, q * q - 1.f));
            pole[j / 4][j % 4] = q - r;
            gain[j / 4][j % 4] = 0.353553385f * g * (r + (1.f - q));
            low[j / 4][j % 4] = shelfIn * (std::exp(decayTime[j] / param[LowRt60]) / g - 1.f);
        }
        for (VecU &s : shelf) {
            s *= before / shelfIn;
        }
    }

    static void transpose(Vec &a, Vec &b, Vec &c, Vec &d) {
        const Vec e = __builtin_shuffle(a, c, Idx{0, 4, 1, 5});
        const Vec f = __builtin_shuffle(a, c, Idx{2, 6, 3, 7});
        const Vec g = __builtin_shuffle(b, d, Idx{0, 4, 1, 5});
        const Vec h = __builtin_shuffle(b, d, Idx{2, 6, 3, 7});
        a = __builtin_shuffle(e, g, Idx{0, 4, 1, 5});
        b = __builtin_shuffle(e, g, Idx{2, 6, 3, 7});
        c = __builtin_shuffle(f, h, Idx{0, 4, 1, 5});
        d = __builtin_shuffle(f, h, Idx{2, 6, 3, 7});
    }

    static Vec load(const float *p) {
        return *reinterpret_cast<const VecU *>(p);
    }

    static void store(float *p, Vec x) {
        *reinterpret_cast<VecU *>(p) = x;
    }

    struct Quad {
        float *comb[4];
        float *allpass[4];
        float mix[4][Block];
    };

    static void diffuse(const Quad &q, const float *const x[2], int i, Vec y[4]) {
        const Vec a = load(x[0] + i) + 1e-20f;
        const Vec b = load(x[1] + i) + 1e-20f;
        const Vec v0 = load(q.allpass[0] + i), v1 = load(q.allpass[1] + i);
        const Vec v2 = load(q.allpass[2] + i), v3 = load(q.allpass[3] + i);
        const Vec w0 = load(q.comb[0] + i) + 0.3f * a - 0.6f * v0;
        const Vec w1 = load(q.comb[1] + i) + 0.3f * b + 0.6f * v1;
        const Vec w2 = load(q.comb[2] + i) - 0.3f * a - 0.6f * v2;
        const Vec w3 = load(q.comb[3] + i) - 0.3f * b + 0.6f * v3;
        store(q.allpass[0] + i, w0);
        store(q.allpass[1] + i, w1);
        store(q.allpass[2] + i, w2);
        store(q.allpass[3] + i, w3);
        const Vec y0 = v0 + 0.6f * w0, y1 = v1 - 0.6f * w1;
        const Vec y2 = v2 + 0.6f * w2, y3 = v3 - 0.6f * w3;
        const Vec s0 = y0 + y1, s1 = y0 - y1, s2 = y2 + y3, s3 = y2 - y3;
        y[0] = s0 + s2;
        y[1] = s1 + s3;
        y[2] = s0 - s2;
        y[3] = s1 - s3;
    }

    void filter(Quad &q, int h, int n) {
        Vec lp = shelf[h], hf = damp[h], z1 = last[h][0], z2 = last[h][1];
        const Vec sp = shelfPole + Vec{}, lo = low[h], po = pole[h], ga = gain[h];
        for (int i = 0; i < n; i += 4) {
            Vec y[4], f[4];
            for (int k = 0; k < 4; ++k) {
                y[k] = load(q.mix[k] + i);
            }
            transpose(y[0], y[1], y[2], y[3]);
            for (int k = 0; k < 4; ++k) {
                lp = z1 + z2 + sp * lp;
                hf = po * hf + ga * (z1 + lo * lp);
                f[k] = hf;
                z2 = z1;
                z1 = y[k];
            }
            transpose(f[0], f[1], f[2], f[3]);
            for (int k = 0; k < 4; ++k) {
                store(q.comb[k] + i, f[k]);
            }
        }
        shelf[h] = lp;
        damp[h] = hf;
        last[h][0] = z1;
        last[h][1] = z2;
    }

    void process(const float *const in[2], float *out0, float *out1, int n) {
        const float *x[2];
        const int size = MaxPreDelay + Block;
        const int from = (prePos - preDelayFrames + size) % size;
        for (int ch = 0; ch < 2; ++ch) {
            float *buf = preDelay[ch].data();
            const int a = std::min(n, size - prePos);
            memcpy(buf + prePos, in[ch], a * sizeof(float));
            memcpy(buf, in[ch] + a, (n - a) * sizeof(float));
            if (from + n > size) {
                memcpy(buf + size, buf, (from + n - size) * sizeof(float));
            }
            x[ch] = buf + from;
        }
        prePos = (prePos + n) % size;

        Quad quad[2];
        for (int j = 0; j < Lines; ++j) {
            quad[j / 4].comb[j % 4] = comb[j].open(n);
            quad[j / 4].allpass[j % 4] = allpass[j].open(n);
        }
        for (int i = 0; i < n; i += 4) {
            Vec y[4];
            diffuse(quad[0], x, i, y);
            for (int k = 0; k < 4; ++k) {
                store(quad[0].mix[k] + i, y[k]);
            }
        }
        for (int i = 0; i < n; i += 4) {
            Vec y[4], a[4];
            diffuse(quad[1], x, i, y);
            for (int k = 0; k < 4; ++k) {
                const Vec p = load(quad[0].mix[k] + i);
                a[k] = p + y[k];
                store(quad[0].mix[k] + i, a[k]);
                store(quad[1].mix[k] + i, p - y[k]);
            }
            store(out0 + i, 0.37f * (a[1] + a[2]));
            store(out1 + i, 0.37f * (a[1] - a[2]));
        }
        filter(quad[0], 0, n);
        filter(quad[1], 1, n);
        for (int j = 0; j < Lines; ++j) {
            comb[j].close(n);
            allpass[j].close(n);
        }
    }

    static float peak(const float *x, int n) {
        float m = 0.f;
        for (int i = 0; i < n; ++i) {
            m = std::max(m, std::fabs(x[i]));
        }
        return m;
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
            d.assign(MaxPreDelay + 2 * Block, 0.f);
        }
        prePos = 0;
        longestPath = MaxPreDelay + Block;
        for (int j = 0; j < Lines; ++j) {
            const float len = std::floor(total[j] * sampleRate + 0.5f);
            const float ap = std::floor(diffuse[j] * sampleRate + 0.5f);
            decayTime[j] = -6.90775537f * len / sampleRate;
            allpass[j].init(std::max<int>(Block, ap));
            comb[j].init(std::max<int>(Block, len - ap));
            longestPath = std::max<int>(longestPath, MaxPreDelay + Block + len);
        }
        memset(shelf, 0, sizeof(shelf));
        memset(damp, 0, sizeof(damp));
        memset(last, 0, sizeof(last));
        std::fill(applied, applied + NumParams, -1.f);
        quietFrames = longestPath;
    }

    bool sleeping() const {
        return quietFrames >= longestPath;
    }

    void processBlock(float **in, float **out, int count, bool silent) {
        if (silent && sleeping()) {
            return;
        }
        updateCoeffs();
        for (int i = 0; i < count; i += Block) {
            const float *src[2] = {in[0] + i, in[1] + i};
            process(src, out[0] + i, out[1] + i, std::min<int>(Block, count - i));
        }
        quietFrames = silent && std::max(peak(out[0], count), peak(out[1], count)) < Silence ? quietFrames + count : 0;
    }

    APIUI &getUi() {
        return ui;
    }
};
