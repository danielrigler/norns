#pragma once

// remembers how cairo draws letters and small shapes, so that drawing them
// again is a copy. everything remembered is first compared with what cairo
// draws, pixel by pixel. where they differ, cairo keeps doing the work

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

#include <cairo.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace screen_cache {

static const int W = 128;
static const int H = 64;

// to 1/256 pixels, rounded like cairo does it
static inline int to_fixed(double v) {
    const double shifted = v + 6755399441055744.0 / 256;
    int64_t bits;
    memcpy(&bits, &shifted, sizeof(bits));
    return (int)bits;
}

static inline void clear(uint32_t *data) {
#if defined(__ARM_NEON)
    const uint32x4_t zero = vdupq_n_u32(0);
    for (uint32_t *end = data + W * H; data != end; data += 16) {
        vst1q_u32(data, zero);
        vst1q_u32(data + 4, zero);
        vst1q_u32(data + 8, zero);
        vst1q_u32(data + 12, zero);
    }
#else
    memset(data, 0, W * H * sizeof(uint32_t));
#endif
}

//---------------------------------------
//--- stamps: pixel runs with a coverage

struct run_t {
    int16_t x, y;
    uint16_t n;
    uint8_t cover;
};

static inline uint32_t mul_pixel(uint32_t p, uint32_t a, uint32_t half) {
    uint32_t rb = (p & 0xff00ff) * a + half;
    uint32_t ag = ((p >> 8) & 0xff00ff) * a + half;
    rb = ((rb + ((rb >> 8) & 0xff00ff)) >> 8) & 0xff00ff;
    ag = (ag + ((ag >> 8) & 0xff00ff)) & 0xff00ff00;
    return rb | ag;
}

struct stamp_t {
    std::vector<run_t> runs;
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    uint32_t half = 0x800080;

    inline void draw_run(uint32_t *p, int n, uint32_t cover, uint32_t color) const {
        if (cover == 255) {
            do {
                *p++ = color;
            } while (--n);
            return;
        }
        const uint32_t src = mul_pixel(color, cover, half);
        const uint32_t rest = 255 - cover;
        do {
            const uint32_t d = *p;
            *p++ = d == 0 ? src : src + mul_pixel(d, rest, half);
        } while (--n);
    }

    void draw(uint32_t *data, int dx, int dy, uint32_t color) const {
        if (x0 + dx >= 0 && y0 + dy >= 0 && x1 + dx <= W && y1 + dy <= H) {
            uint32_t *origin = data + dy * W + dx;
            for (const run_t &r : runs) {
                draw_run(origin + r.y * W + r.x, r.n, r.cover, color);
            }
            return;
        }
        for (const run_t &r : runs) {
            const int y = r.y + dy;
            const int from = std::max(r.x + dx, 0);
            const int to = std::min(r.x + dx + r.n, W);
            if (y >= 0 && y < H && from < to) {
                draw_run(data + y * W + from, to - from, r.cover, color);
            }
        }
    }
};

//---------------------------------------
//--- learning from cairo

class teacher_t {
  public:
    cairo_t *cr;

    void init() {
        surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, W, H);
        cr = cairo_create(surface);
        data = (uint32_t *)cairo_image_surface_get_data(surface);
    }

    bool ok() {
        if (cairo_status(cr) == CAIRO_STATUS_SUCCESS) {
            return true;
        }
        cairo_destroy(cr);
        cr = cairo_create(surface);
        return false;
    }

    // draw something with cairo and keep it as a stamp relative to ox, oy. it
    // is between the rows from and to. false if the stamp would not look the
    // same
    template <typename Draw>
    bool learn(stamp_t &stamp, int ox, int oy, int from, int to, Draw &&draw) {
        from = std::min(std::max(from, 0), H);
        to = std::min(std::max(to, from), H);
        std::fill_n(data + from * W, (to - from) * W, 0xff000000u);
        render(0xffffffffu, draw);
        stamp.x0 = stamp.y0 = 1 << 14;
        stamp.x1 = stamp.y1 = -(1 << 14);
        int top = H, bottom = 0;
        for (int y = from; y < to; ++y) {
            const uint32_t *row = data + y * W;
            for (int x = 0; x < W;) {
                const uint8_t cover = row[x] & 0xff;
                const int start = x;
                while (++x < W && row[x] == row[start]) {
                }
                if (cover != 0) {
                    stamp.runs.push_back({(int16_t)(start - ox), (int16_t)(y - oy), (uint16_t)(x - start), cover});
                    stamp.x0 = std::min(stamp.x0, start - ox);
                    stamp.x1 = std::max(stamp.x1, x - ox);
                    top = std::min(top, y);
                    bottom = y + 1;
                }
            }
        }
        if (stamp.runs.empty()) {
            stamp.x0 = stamp.y0 = stamp.x1 = stamp.y1 = 0;
            return ok();
        }
        stamp.runs.shrink_to_fit();
        stamp.y0 = top - oy;
        stamp.y1 = bottom - oy;
        // cairo and pixman round in two ways. use a background and a color
        // that show the difference
        uint32_t color = 0xff999999u;
        const int first = top * W, size = (bottom - top) * W;
        for (int i = first; i < first + size; ++i) {
            const uint32_t cover = data[i] & 0xff;
            before[i] = noise();
            if (cover != 0 && cover != 255) {
                before[i] = telling(255 - cover, before[i]);
                color = telling_level(cover, color);
            }
        }
        std::copy_n(before + first, size, data + first);
        render(color, draw);
        for (const uint32_t half : {0x800080u, 0x7f007fu}) {
            stamp.half = half;
            std::copy_n(before + first, size, after + first);
            stamp.draw(after, ox, oy, color);
            if (memcmp(after + first, data + first, size * sizeof(uint32_t)) == 0) {
                return ok();
            }
        }
        return false;
    }

    // true if `direct` draws the same as `draw` does with cairo
    template <typename Draw, typename Direct>
    bool same(Draw &&draw, Direct &&direct) {
        const uint32_t color = ((noise() & 7) + 8) * 0x111111u | 0xff000000u;
        for (uint32_t &p : before) {
            p = noise();
        }
        std::copy_n(before, W * H, data);
        render(color, draw);
        direct(before, color);
        return memcmp(before, data, sizeof(before)) == 0 && ok();
    }

  private:
    cairo_surface_t *surface;
    uint32_t *data;
    uint32_t before[W * H];
    uint32_t after[W * H];
    uint32_t seed = 1;

    uint32_t noise() {
        seed = seed * 1664525u + 1013904223u;
        return seed ^ (seed >> 15);
    }

    // a pixel whose product with `a` depends on the way of rounding
    static uint32_t telling(uint32_t a, uint32_t other) {
        for (uint32_t d = other & 0xff, n = 0; n < 256; ++n, d = (d + 1) & 0xff) {
            const uint32_t p = d * 0x01010101u;
            if (mul_pixel(p, a, 0x800080) != mul_pixel(p, a, 0x7f007f)) {
                return p;
            }
        }
        return other;
    }

    static uint32_t telling_level(uint32_t cover, uint32_t other) {
        for (uint32_t z = 1; z < 15; ++z) {
            const uint32_t c = z * 0x111111u | 0xff000000u;
            if (mul_pixel(c, cover, 0x800080) != mul_pixel(c, cover, 0x7f007f)) {
                return c;
            }
        }
        return other;
    }

    template <typename Draw>
    void render(uint32_t color, Draw &&draw) {
        const double level = (color & 0xff) / 255.0;
        cairo_surface_mark_dirty(surface);
        cairo_set_source_rgb(cr, level, level, level);
        cairo_new_path(cr);
        draw(cr);
        cairo_new_path(cr);
        cairo_surface_flush(surface);
    }
};

//---------------------------------------
//--- letters

struct glyph_t {
    bool known = false;
    bool ok = false;
    bool ink = false;
    int advance = 0;
    double bearing = 0;
    double width = 0;
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0; // box around the pixels and what cairo takes for it
    stamp_t stamp;
};

struct font_t {
    static const char FIRST = 0x20;
    static const char LAST = 0x7e;
    static const int CHECKS = 8;
    static const int NEVER = -1;

    int face, aa, phase;
    double size;
    uint32_t used = 0;
    int checked[2] = {0, 0}; // texts compared with cairo so far, inside and at the edge
    glyph_t glyphs[LAST - FIRST + 1];
};

struct layout_t {
    int advance;        // from the first letter to the end of the text
    double width;       // like in cairo_text_extents
    int x0, y0, x1, y1; // box around the pixels

    // exact enough to end up at the same 1/256 pixels
    bool same_width(double w) const {
        return to_fixed(w) == to_fixed(width) && to_fixed(w * 0.5) == to_fixed(width * 0.5);
    }

    bool inside(int x, int y) const {
        return x0 >= x1 || (x + x0 > 0 && y + y0 > 0 && x + x1 < W && y + y1 < H);
    }
};

class letters_t {
  public:
    // the font for these settings, or null while it isn't worth it. `phase` is
    // the part of the position that is less than a pixel, y * 256 + x
    font_t *find(int face, double size, int aa, int phase) {
        if (current && current->face == face && current->size == size && current->aa == aa && current->phase == phase) {
            return current;
        }
        ++clock;
        size_t slot = 0;
        for (size_t i = 0; i < FONTS; ++i) {
            font_t *f = fonts[i].get();
            if (f && f->face == face && f->size == size && f->aa == aa && f->phase == phase) {
                f->used = clock;
                current = f;
                return f;
            }
            if (fonts[slot] && (!f || f->used < fonts[slot]->used)) {
                slot = i;
            }
        }
        // wait until the settings come back, sizes can be animated
        const uint32_t id = ((uint32_t)face * 31 + phase) * 62 + aa * 31 + (uint32_t)to_fixed(size);
        if (tried[id % TRIED].id != id) {
            tried[id % TRIED] = {id, 0};
        }
        if (++tried[id % TRIED].count < 3) {
            return nullptr;
        }
        current = nullptr;
        fonts[slot].reset(new font_t);
        font_t *f = fonts[slot].get();
        f->face = face;
        f->size = size;
        f->aa = aa;
        f->phase = phase;
        f->used = clock;
        current = f;
        return f;
    }

    // false if there is a letter that needs cairo
    template <typename Setup>
    bool measure(font_t *font, const char *s, layout_t &out, teacher_t &teacher, Setup &&setup) {
        int x = 0, edge = INT32_MIN;
        out.x0 = out.y0 = INT32_MAX;
        out.x1 = out.y1 = INT32_MIN;
        double left = 0, right = 0;
        bool ink = false;
        for (; *s; ++s) {
            if (*s < font_t::FIRST || *s > font_t::LAST) {
                return false;
            }
            glyph_t &g = font->glyphs[*s - font_t::FIRST];
            if (!g.known) {
                learn(g, *s, font->phase, teacher, setup);
            }
            if (!g.ok) {
                return false;
            }
            if (g.ink) {
                const double from = x + g.bearing, to = from + g.width;
                left = ink ? std::min(left, from) : from;
                right = ink ? std::max(right, to) : to;
                ink = true;
            }
            if (!g.stamp.runs.empty()) {
                // letters that overlap are blended in another way
                if (x + g.stamp.x0 < edge) {
                    return false;
                }
                edge = x + g.stamp.x1;
            }
            if (g.x0 < g.x1) {
                out.x0 = std::min(out.x0, x + g.x0);
                out.x1 = std::max(out.x1, x + g.x1);
                out.y0 = std::min(out.y0, g.y0);
                out.y1 = std::max(out.y1, g.y1);
            }
            x += g.advance;
        }
        out.advance = x;
        out.width = right - left;
        return true;
    }

    static void draw(const font_t *font, const char *s, int x, int y, uint32_t *data, uint32_t color) {
        for (; *s; ++s) {
            const glyph_t &g = font->glyphs[*s - font_t::FIRST];
            g.stamp.draw(data, x, y, color);
            x += g.advance;
        }
    }

  private:
    static const size_t FONTS = 24;
    static const size_t TRIED = 61;
    std::unique_ptr<font_t> fonts[FONTS];
    font_t *current = nullptr;
    uint32_t clock = 0;
    struct {
        uint32_t id;
        int count;
    } tried[TRIED] = {{0, 0}};

    template <typename Setup>
    static void learn(glyph_t &g, char c, int phase, teacher_t &teacher, Setup &&setup) {
        const char text[2] = {c, 0};
        const int ox = 40, oy = 40;
        g.known = true;
        setup(teacher.cr);
        cairo_text_extents_t e;
        cairo_text_extents(teacher.cr, text, &e);
        g.advance = (int)floor(e.x_advance + 0.5);
        g.bearing = e.x_bearing;
        g.width = e.width;
        g.ink = e.width != 0 && e.height != 0;
        g.ok = teacher.learn(g.stamp, ox, oy, 0, H, [&](cairo_t *cr) {
            cairo_move_to(cr, ox + (phase & 0xff) / 256.0, oy + (phase >> 8) / 256.0);
            cairo_show_text(cr, text);
        });
        const stamp_t &s = g.stamp;
        if (e.y_advance != 0 || !(e.x_advance >= 0 && e.x_advance < 512) || fabs(e.x_advance - g.advance) > 1e-6 ||
            (!s.runs.empty() && (s.x0 + ox == 0 || s.y0 + oy == 0 || s.x1 + ox == W || s.y1 + oy == H))) {
            g.ok = false;
            return;
        }
        g.x0 = std::min((int)floor(e.x_bearing + 1e-6), s.x0);
        g.y0 = std::min((int)floor(e.y_bearing + 1e-6), s.y0);
        g.x1 = std::max((int)ceil(e.x_bearing + e.width - 1e-6), s.x1);
        g.y1 = std::max((int)ceil(e.y_bearing + e.height - 1e-6), s.y1);
    }
};

//---------------------------------------
//--- shapes

struct path_op_t {
    char type;  // move, line, rect, arc, curve, close (z). upper case is relative
    bool whole; // a rect on whole pixels
    double a[6];
};

static void replay(cairo_t *cr, const std::vector<path_op_t> &ops) {
    for (const path_op_t &o : ops) {
        const double *a = o.a;
        switch (o.type) {
        case 'm':
            cairo_move_to(cr, a[0], a[1]);
            break;
        case 'M':
            cairo_rel_move_to(cr, a[0], a[1]);
            break;
        case 'l':
            cairo_line_to(cr, a[0], a[1]);
            break;
        case 'L':
            cairo_rel_line_to(cr, a[0], a[1]);
            break;
        case 'r':
            cairo_rectangle(cr, a[0], a[1], a[2], a[3]);
            break;
        case 'a':
            cairo_arc(cr, a[0], a[1], a[2], a[3], a[4]);
            break;
        case 'c':
            cairo_curve_to(cr, a[0], a[1], a[2], a[3], a[4], a[5]);
            break;
        case 'C':
            cairo_rel_curve_to(cr, a[0], a[1], a[2], a[3], a[4], a[5]);
            break;
        case 'z':
            cairo_close_path(cr);
            break;
        }
    }
}

struct style_t {
    int aa = 1;
    double line_width = 2;
    int cap = CAIRO_LINE_CAP_BUTT;
    int join = CAIRO_LINE_JOIN_MITER;
    double miter = 10;
};

class shapes_t {
  public:
    void next_frame() {
        ++frame;
    }

    // draws the path if it is known. learns it when it was there in two
    // frames before. false if cairo has to draw it
    bool draw(const std::vector<path_op_t> &ops, bool stroke, const style_t &style, int tx, int ty, teacher_t &teacher,
              uint32_t *data, uint32_t color) {
        int ox = 0, oy = 0;
        if (!make_key(ops, stroke, style, tx, ty, ox, oy)) {
            return false;
        }
        uint32_t h = 2166136261u;
        for (int i = 0; i < length; ++i) {
            h = (h ^ key[i]) * 0x9e3779b1u;
            h ^= h >> 15;
        }
        size_t i = h & (SLOTS - 1);
        for (; slots[i]; i = (i + 1) & (SLOTS - 1)) {
            const shape_t *s = slots[i].get();
            if (s->hash == h && (int)s->key.size() == length && memcmp(s->key.data(), key, length * sizeof(uint32_t)) == 0) {
                if (s->ok) {
                    s->stamp.draw(data, ox, oy, color);
                }
                return s->ok;
            }
        }
        seen_t &before = seen[h & (SEEN - 1)];
        if (before.hash != h) {
            before = {h, frame, 1};
            return false;
        }
        if (before.frame != frame) {
            before.frame = frame;
            ++before.frames;
        }
        if (before.frames < 3) {
            return false;
        }
        if (count >= SLOTS / 2 || runs > MAX_RUNS) {
            for (std::unique_ptr<shape_t> &s : slots) {
                s.reset();
            }
            count = 0;
            runs = 0;
            i = h & (SLOTS - 1);
        }
        slots[i].reset(new shape_t);
        shape_t *s = slots[i].get();
        ++count;
        s->hash = h;
        s->key.assign(key, key + length);
        cairo_t *cr = teacher.cr;
        cairo_set_antialias(cr, style.aa ? CAIRO_ANTIALIAS_DEFAULT : CAIRO_ANTIALIAS_NONE);
        cairo_set_line_width(cr, style.line_width);
        cairo_set_line_cap(cr, (cairo_line_cap_t)style.cap);
        cairo_set_line_join(cr, (cairo_line_join_t)style.join);
        cairo_set_miter_limit(cr, style.miter);
        cairo_identity_matrix(cr);
        cairo_translate(cr, tx, ty);
        s->ok = teacher.learn(s->stamp, ox, oy, top, bottom, [&](cairo_t *c) {
            replay(c, ops);
            if (stroke) {
                cairo_stroke(c);
            } else {
                cairo_fill(c);
            }
        });
        cairo_identity_matrix(cr);
        runs += s->stamp.runs.size();
        if (s->ok) {
            s->stamp.draw(data, ox, oy, color);
        }
        return s->ok;
    }

  private:
    struct shape_t {
        uint32_t hash;
        std::vector<uint32_t> key;
        bool ok;
        stamp_t stamp;
    };
    static const int MAX_OPS = 48;
    static const int SLOTS = 2048;
    static const int SEEN = 1024;
    static const size_t MAX_RUNS = 200000;

    std::unique_ptr<shape_t> slots[SLOTS];
    struct seen_t {
        uint32_t hash, frame, frames;
    } seen[SEEN] = {{0, 0, 0}};
    uint32_t frame = 0;
    int count = 0;
    size_t runs = 0;
    uint32_t key[MAX_OPS * 13 + 16];
    int length = 0;
    int top, bottom; // rows that the shape can touch

    void put(double v) {
        memcpy(key + length, &v, sizeof(v));
        length += 2;
    }

    // all that decides what cairo draws. shapes that stay clear of the edges
    // and whose points are all exact are kept relative to their first point
    bool make_key(const std::vector<path_op_t> &ops, bool stroke, const style_t &style, int tx, int ty, int &ox, int &oy) {
        if (ops.empty() || ops.size() > MAX_OPS) {
            return false;
        }
        length = 1;
        if (stroke) {
            put(style.line_width);
            put(style.miter);
        }
        const int start = length;
        bool straight = true, aligned = true, joins = false, line = false, tracked = true;
        int x = 0, y = 0, sx = 0, sy = 0;
        int minx = INT32_MAX, miny = INT32_MAX, maxx = INT32_MIN, maxy = INT32_MIN;
        for (const path_op_t &o : ops) {
            const double *a = o.a;
            const int px = x, py = y;
            switch (o.type) {
            case 'm':
            case 'l':
                x = to_fixed(a[0] + tx);
                y = to_fixed(a[1] + ty);
                break;
            case 'M':
            case 'L':
                x += to_fixed(a[0]);
                y += to_fixed(a[1]);
                if (!tracked) {
                    miny = INT32_MIN / 2;
                    maxy = INT32_MAX / 2;
                }
                break;
            case 'r':
                x = to_fixed(a[0] + tx);
                y = to_fixed(a[1] + ty);
                break;
            case 'z':
                key[length++] = 'z';
                aligned = aligned && (x == sx || y == sy);
                joins = true;
                tracked = tracked && straight;
                x = sx;
                y = sy;
                continue;
            default:
                straight = false;
                tracked = false;
                key[length++] = o.type;
                for (int i = 0; i < (o.type == 'a' ? 5 : 6); ++i) {
                    put(a[i]);
                }
                if (o.type == 'a') {
                    miny = std::min(miny, to_fixed(a[1] + ty - fabs(a[2])));
                    maxy = std::max(maxy, to_fixed(a[1] + ty + fabs(a[2])));
                } else {
                    miny = INT32_MIN / 2;
                    maxy = INT32_MAX / 2;
                }
                continue;
            }
            key[length++] = o.type | 0x20;
            key[length++] = x;
            key[length++] = y;
            minx = std::min(minx, x);
            maxx = std::max(maxx, x);
            miny = std::min(miny, y);
            maxy = std::max(maxy, y);
            if (o.type == 'r') {
                const int w = to_fixed(a[2]), h = to_fixed(a[3]);
                key[length++] = w;
                key[length++] = h;
                minx = std::min(minx, x + w);
                maxx = std::max(maxx, x + w);
                miny = std::min(miny, y + h);
                maxy = std::max(maxy, y + h);
                joins = true;
            }
            tracked = tracked || o.type == 'm' || o.type == 'l' || o.type == 'r';
            if (o.type == 'l' || o.type == 'L') {
                aligned = aligned && (x == px || y == py);
                joins = joins || line;
                line = true;
            } else {
                sx = x;
                sy = y;
                line = false;
            }
        }
        uint32_t head = stroke | (style.aa != 0) << 1 | style.cap << 2 | style.join << 4 | (uint32_t)ops.size() << 8;
        const bool sharp = style.join == CAIRO_LINE_JOIN_MITER && style.miter >= 2;
        const double reach = stroke ? style.line_width * std::max(1.0, style.join == CAIRO_LINE_JOIN_MITER ? style.miter * 0.5 : 1.0) : 0;
        const int margin = reach >= 0 && reach < 200 ? (int)(reach * 256) + 512 : 1 << 20;
        top = std::max(miny, -(1 << 24)) - margin;
        bottom = std::min(maxy, 1 << 24) + margin;
        top >>= 8;
        bottom = (bottom >> 8) + 1;
        if (straight && (!stroke || !joins || (aligned && sharp))) {
            if (minx >= margin && miny >= margin && maxx <= W * 256 - margin && maxy <= H * 256 - margin) {
                head |= 1 << 6;
                ox = (int)key[start + 1] >> 8;
                oy = (int)key[start + 2] >> 8;
                for (int i = start; i < length;) {
                    const uint32_t type = key[i++];
                    if (type != 'z') {
                        key[i++] -= ox * 256;
                        key[i++] -= oy * 256;
                        i += type == 'r' ? 2 : 0;
                    }
                }
            }
        }
        if (!(head & 1 << 6)) {
            key[length++] = tx;
            key[length++] = ty;
        }
        key[0] = head;
        return true;
    }
};

} // namespace screen_cache
