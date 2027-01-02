/*
 * screen.c
 *
 * cairo drawing (and a little ioctl)
 */

#include <assert.h>
#include <cairo-ft.h>
#include <cairo.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <vector>

#include "args.h"
#include "event_types.h"
#include "events.h"
#include "hardware/io.h"
#include "hardware/screen.h"
#include "hardware/screen/ssd1322.h"
#include "hardware/screen_cache.h"
#include "screen.h"
#include "screen_results.h"

#define NUM_FONTS SCREEN_NUM_FONTS
#define NUM_OPS 29

static char font_path[NUM_FONTS][32];

static float c[16] = {0, 0.066666666666667, 0.13333333333333, 0.2, 0.26666666666667, 0.33333333333333,
                      0.4, 0.46666666666667, 0.53333333333333, 0.6, 0.66666666666667, 0.73333333333333,
                      0.8, 0.86666666666667, 0.93333333333333, 1};

static cairo_operator_t ops[NUM_OPS] = {
    CAIRO_OPERATOR_OVER,
    CAIRO_OPERATOR_XOR,
    CAIRO_OPERATOR_ADD,
    CAIRO_OPERATOR_MULTIPLY,
    CAIRO_OPERATOR_SCREEN,
    CAIRO_OPERATOR_OVERLAY,
    CAIRO_OPERATOR_DARKEN,
    CAIRO_OPERATOR_LIGHTEN,
    CAIRO_OPERATOR_COLOR_DODGE,
    CAIRO_OPERATOR_COLOR_BURN,
    CAIRO_OPERATOR_HARD_LIGHT,
    CAIRO_OPERATOR_SOFT_LIGHT,
    CAIRO_OPERATOR_DIFFERENCE,
    CAIRO_OPERATOR_EXCLUSION,
    CAIRO_OPERATOR_CLEAR,
    CAIRO_OPERATOR_SOURCE,
    CAIRO_OPERATOR_IN,
    CAIRO_OPERATOR_OUT,
    CAIRO_OPERATOR_ATOP,
    CAIRO_OPERATOR_DEST,
    CAIRO_OPERATOR_DEST_OVER,
    CAIRO_OPERATOR_DEST_IN,
    CAIRO_OPERATOR_DEST_OUT,
    CAIRO_OPERATOR_DEST_ATOP,
    CAIRO_OPERATOR_SATURATE,
    CAIRO_OPERATOR_HSL_HUE,
    CAIRO_OPERATOR_HSL_SATURATION,
    CAIRO_OPERATOR_HSL_COLOR,
    CAIRO_OPERATOR_HSL_LUMINOSITY};

static cairo_surface_t *surface;
static cairo_surface_t *image;
static cairo_t *cr;
static cairo_t *cr_primary;
static bool surface_may_have_color = false;

static cairo_font_face_t *ct[NUM_FONTS];
static FT_Library value;
static FT_Error status;
static FT_Face face[NUM_FONTS];

static void init_font_faces(void);
static void set_aa(cairo_t *c, int s);

using namespace screen_cache;

typedef struct {
    style_t style;
    int level;
    int face;
    double size;
    int op;
    double tx, ty;
    bool plain;
} settings_t;

static settings_t now;
static settings_t applied;
static std::vector<settings_t> saved;
static size_t saved_in_cairo = 0;

static uint32_t *pixels;
static bool pixels_drawn = false;
static bool cairo_drawn = false;
static bool blank = false;

static std::vector<path_op_t> path;
static bool path_open = false;
static bool path_drawable = false;
static int at_x, at_y;

static cairo_pattern_t *level_patterns[16];
static uint32_t level_pixels[16];
static teacher_t teacher;
static letters_t letters;
static shapes_t shapes;
static soft_t soft;

static inline bool on_display(void) {
    return cr == cr_primary;
}

static uint32_t color_byte(double v) {
    const uint32_t i = (uint32_t)(v * 65536);
    return (i - (i >> 16)) >> 8;
}

static void path_reset(void) {
    path.clear();
    path_open = false;
    path_drawable = false;
}

static void apply(const settings_t &now) {
    if (applied.level != now.level) {
        if (now.level >= 0) {
            cairo_set_source(cr_primary, level_patterns[now.level]);
        } else {
            cairo_set_source_surface(cr_primary, surface, 0, 0);
        }
    }
    if (applied.tx != now.tx || applied.ty != now.ty) {
        cairo_identity_matrix(cr_primary);
        cairo_translate(cr_primary, now.tx, now.ty);
    }
    if (applied.face != now.face) {
        cairo_set_font_face(cr_primary, ct[now.face]);
    }
    if (applied.size != now.size) {
        cairo_set_font_size(cr_primary, now.size);
    }
    if (applied.style.aa != now.style.aa) {
        set_aa(cr_primary, now.style.aa);
    }
    if (applied.style.line_width != now.style.line_width) {
        cairo_set_line_width(cr_primary, now.style.line_width);
    }
    if (applied.style.cap != now.style.cap) {
        cairo_set_line_cap(cr_primary, (cairo_line_cap_t)now.style.cap);
    }
    if (applied.style.join != now.style.join) {
        cairo_set_line_join(cr_primary, (cairo_line_join_t)now.style.join);
    }
    if (applied.style.miter != now.style.miter) {
        cairo_set_miter_limit(cr_primary, now.style.miter);
    }
    if (applied.op != now.op) {
        cairo_set_operator(cr_primary, (cairo_operator_t)now.op);
    }
    applied = now;
}

static void use_cairo(void) {
    if (!on_display()) {
        return;
    }
    if (pixels_drawn) {
        cairo_surface_mark_dirty(surface);
        pixels_drawn = false;
    }
    if (blank && now.op != CAIRO_OPERATOR_OVER) {
        cairo_surface_flush(surface);
        if (std::all_of(pixels, pixels + W * H, [](uint32_t p) { return p == 0; })) {
            applied.op = CAIRO_OPERATOR_CLEAR;
            cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
            cairo_paint(cr);
        }
        blank = false;
    }
    cairo_drawn = true;
    apply(now);
    if (!path.empty()) {
        replay(cr, path);
        path.clear();
        path_open = true;
    }
}

static uint32_t *use_pixels(void) {
    if (cairo_drawn) {
        cairo_surface_flush(surface);
        cairo_drawn = false;
    }
    pixels_drawn = true;
    return pixels;
}

static inline bool settled(void) {
    return !path_open && now.plain && now.level >= 0 && cairo_status(cr) == CAIRO_STATUS_SUCCESS;
}

static inline bool sane(double v) {
    uint64_t bits;
    memcpy(&bits, &v, sizeof(bits));
    return ((uint32_t)(bits >> 52) & 0x7ff) < 1023 + 16;
}

static bool keep(const path_op_t &o) {
    if (!on_display()) {
        return false;
    }
    const bool move = o.type == 'm' || o.type == 'M';
    if (path_open || path.size() >= 256 || (path.empty() && o.type < 'a') || !sane(o.a[0]) || !sane(o.a[1]) ||
        !sane(o.a[2]) || !sane(o.a[3]) || !sane(o.a[4]) || !sane(o.a[5])) {
        use_cairo();
        path_open = true;
        path_drawable = path_drawable || !move;
        return false;
    }
    if (!move) {
        path_drawable = true;
    } else if (!path_drawable) {
        if (o.type == 'm') {
            path.clear();
            at_x = to_fixed(o.a[0] + now.tx);
            at_y = to_fixed(o.a[1] + now.ty);
        } else {
            at_x += to_fixed(o.a[0]);
            at_y += to_fixed(o.a[1]);
        }
    }
    path.push_back(o);
    return true;
}

struct box_t {
    int x0, y0, x1, y1;
};

static box_t box(int xa, int ya, int xb, int yb) {
    const auto edge = [](int v, int max) { return std::min(std::max((v + 127) >> 8, 0), max); };
    return {edge(std::min(xa, xb), W), edge(std::min(ya, yb), H), edge(std::max(xa, xb), W), edge(std::max(ya, yb), H)};
}

struct blend_t {
    int op, level;
    uint32_t result[257];
};

static const uint32_t *blend_table(int op, int level) {
    static std::vector<blend_t> tables;
    for (const blend_t &t : tables) {
        if (t.op == op && t.level == level) {
            return t.result;
        }
    }
    if (tables.size() >= 64) {
        tables.clear();
    }
    tables.push_back({op, level, {}});
    uint32_t *result = tables.back().result;
    for (uint32_t i = 0; i < 256; ++i) {
        result[i] = 0xff000000u | i * 0x010101u;
    }
    cairo_surface_t *row = cairo_image_surface_create_for_data((uint8_t *)result, CAIRO_FORMAT_ARGB32, 257, 1, 257 * 4);
    cairo_t *c = cairo_create(row);
    cairo_set_antialias(c, CAIRO_ANTIALIAS_NONE);
    cairo_set_source(c, level_patterns[level]);
    cairo_set_operator(c, (cairo_operator_t)op);
    cairo_rectangle(c, 0, 0, 257, 1);
    cairo_fill(c);
    cairo_surface_flush(row);
    cairo_destroy(c);
    cairo_surface_destroy(row);
    return result;
}

static inline bool replaces(void) {
    return now.op == CAIRO_OPERATOR_OVER || now.op == CAIRO_OPERATOR_SOURCE;
}

static inline bool blends(void) {
    return now.op != CAIRO_OPERATOR_CLEAR && now.op != CAIRO_OPERATOR_IN && now.op != CAIRO_OPERATOR_OUT &&
           now.op != CAIRO_OPERATOR_DEST_IN && now.op != CAIRO_OPERATOR_DEST_ATOP;
}

static bool blend_box(const box_t &b) {
    uint32_t *data = use_pixels();
    for (int y = b.y0; y < b.y1; ++y) {
        for (int x = b.x0; x < b.x1; ++x) {
            const uint32_t p = data[y * W + x];
            if (p != 0 && p != (0xff000000u | (p & 0xff) * 0x010101u)) {
                return false;
            }
        }
    }
    const uint32_t *result = blend_table(now.op, now.level);
    for (int y = b.y0; y < b.y1; ++y) {
        for (int x = b.x0; x < b.x1; ++x) {
            uint32_t &p = data[y * W + x];
            p = result[p == 0 ? 256 : p & 0xff];
        }
    }
    return true;
}

static void fill_box(const box_t &b) {
    if (b.x0 < b.x1) {
        const uint32_t color = level_pixels[now.level];
        uint32_t *row = use_pixels() + b.y0 * W + b.x0;
        for (int y = b.y0; y < b.y1; ++y, row += W) {
            *row = color;
            if (b.x1 - b.x0 > 1) {
                std::fill_n(row + 1, b.x1 - b.x0 - 1, color);
            }
        }
    }
}

static bool fill_rects(void) {
    if (path.empty() || !settled() || (!replaces() && (path.size() > 1 || !blends()))) {
        return false;
    }
    for (const path_op_t &o : path) {
        const bool simple = path.size() == 1 || (o.a[2] > 0 && o.a[3] > 0);
        if (o.type != 'm' && !o.whole && (o.type != 'r' || now.style.aa || !simple)) {
            return false;
        }
    }
    for (const path_op_t &o : path) {
        if (o.type != 'r') {
            continue;
        }
        const int x = to_fixed(o.a[0] + now.tx), y = to_fixed(o.a[1] + now.ty);
        const box_t b = box(x, y, x + to_fixed(o.a[2]), y + to_fixed(o.a[3]));
        if (replaces()) {
            fill_box(b);
        } else if (!blend_box(b)) {
            return false;
        }
    }
    return true;
}

static bool square_strokes(void) {
    return now.style.cap != CAIRO_LINE_CAP_ROUND && now.style.join == CAIRO_LINE_JOIN_MITER && now.style.miter >= 1.5 &&
           now.style.line_width >= 0.25;
}

static bool stroke_rects(void) {
    if (path.empty() || now.style.aa || !settled() || !square_strokes() || !replaces()) {
        return false;
    }
    for (const path_op_t &o : path) {
        if (o.type != 'm' && (o.type != 'r' || to_fixed(o.a[2]) <= 0 || to_fixed(o.a[3]) <= 0)) {
            return false;
        }
    }
    const int half = to_fixed(now.style.line_width * 0.5);
    for (const path_op_t &o : path) {
        if (o.type != 'r') {
            continue;
        }
        const int x = to_fixed(o.a[0] + now.tx), y = to_fixed(o.a[1] + now.ty), w = to_fixed(o.a[2]), h = to_fixed(o.a[3]);
        const box_t out = box(x - half, y - half, x + w + half, y + h + half);
        if (w <= 2 * half || h <= 2 * half) {
            fill_box(out);
            continue;
        }
        const box_t in = box(x + half, y + half, x + w - half, y + h - half);
        fill_box({out.x0, out.y0, out.x1, in.y0});
        fill_box({out.x0, in.y0, in.x0, in.y1});
        fill_box({in.x1, in.y0, out.x1, in.y1});
        fill_box({out.x0, in.y1, out.x1, out.y1});
    }
    return true;
}

static bool stroke_line(void) {
    if (path.size() != 2 || now.style.aa || !settled() || (path[0].type | 0x20) != 'm' || (path[1].type | 0x20) != 'l' ||
        !square_strokes()) {
        return false;
    }
    int xa = at_x, ya = at_y;
    int xb = to_fixed(path[1].a[0] + (path[1].type == 'l' ? now.tx : 0)) + (path[1].type == 'l' ? 0 : xa);
    int yb = to_fixed(path[1].a[1] + (path[1].type == 'l' ? now.ty : 0)) + (path[1].type == 'l' ? 0 : ya);
    if ((xa == xb) == (ya == yb)) {
        return false;
    }
    const int half = to_fixed(now.style.line_width * 0.5);
    const int cap = now.style.cap == CAIRO_LINE_CAP_SQUARE ? half : 0;
    if (xa == xb) {
        if (ya > yb) {
            std::swap(ya, yb);
        }
        ya -= cap;
        yb += cap;
        xa -= half;
        xb += half;
    } else {
        if (xa > xb) {
            std::swap(xa, xb);
        }
        xa -= cap;
        xb += cap;
        ya -= half;
        yb += half;
    }
    const box_t b = box(xa, ya, xb, yb);
    if (replaces()) {
        fill_box(b);
        return true;
    }
    return blends() && blend_box(b);
}

static bool soft_frame(bool stroke, frame_t &f) {
    const path_op_t &o = path.back();
    if (!now.style.aa || path.size() > 2 || (path.size() == 2 && (path[0].type | 0x20) != 'm') ||
        (stroke && !square_strokes())) {
        return false;
    }
    const int half = to_fixed(now.style.line_width * 0.5);
    if (o.type == 'r') {
        const int x = to_fixed(o.a[0] + now.tx), y = to_fixed(o.a[1] + now.ty), w = to_fixed(o.a[2]), h = to_fixed(o.a[3]);
        if (w <= 0 || h <= 0) {
            return false;
        }
        f.outer = {x, y, x + w, y + h};
        f.inner = {0, 0, 0, 0};
        if (stroke) {
            f.outer = {x - half, y - half, x + w + half, y + h + half};
            if (w > 2 * half && h > 2 * half) {
                f.inner = {x + half, y + half, x + w - half, y + h - half};
            }
        }
        return true;
    }
    if (!stroke || path.size() != 2 || (o.type | 0x20) != 'l') {
        return false;
    }
    const int xa = at_x, ya = at_y;
    const int xb = o.type == 'l' ? to_fixed(o.a[0] + now.tx) : xa + to_fixed(o.a[0]);
    const int yb = o.type == 'l' ? to_fixed(o.a[1] + now.ty) : ya + to_fixed(o.a[1]);
    if ((xa == xb) == (ya == yb)) {
        return false;
    }
    const int cap = now.style.cap == CAIRO_LINE_CAP_SQUARE ? half : 0;
    const int dx = xa == xb ? half : cap, dy = xa == xb ? cap : half;
    f.outer = {std::min(xa, xb) - dx, std::min(ya, yb) - dy, std::max(xa, xb) + dx, std::max(ya, yb) + dy};
    f.inner = {0, 0, 0, 0};
    return true;
}

static void set_style(cairo_t *c, bool stroke) {
    cairo_set_antialias(c, now.style.aa ? CAIRO_ANTIALIAS_DEFAULT : CAIRO_ANTIALIAS_NONE);
    cairo_set_line_width(c, now.style.line_width);
    cairo_set_line_cap(c, (cairo_line_cap_t)now.style.cap);
    cairo_set_line_join(c, (cairo_line_join_t)now.style.join);
    cairo_set_miter_limit(c, now.style.miter);
}

static bool draw_soft(bool stroke) {
    frame_t f;
    if (!soft_frame(stroke, f)) {
        return false;
    }
    return soft.draw(f, teacher, use_pixels(), level_pixels[now.level], [&](cairo_t *c) {
        set_style(c, stroke);
        cairo_translate(c, now.tx, now.ty);
        replay(c, path);
        if (stroke) {
            cairo_stroke(c);
        } else {
            cairo_fill(c);
        }
        cairo_identity_matrix(c);
    });
}

static bool draw_shape(bool stroke) {
    if (now.op != CAIRO_OPERATOR_OVER || !settled()) {
        return false;
    }
    return path.empty() || draw_soft(stroke) ||
           shapes.draw(path, stroke, now.style, (int)now.tx, (int)now.ty, teacher, use_pixels(), level_pixels[now.level]);
}

static void set_text(cairo_t *c) {
    cairo_set_font_face(c, ct[now.face]);
    cairo_set_font_size(c, now.size);
    set_aa(c, now.style.aa);
}

static bool draw_text(const char *s, double shift) {
    if (!on_display() || path_drawable || *s == 0 || !settled() || now.op != CAIRO_OPERATOR_OVER) {
        return false;
    }
    int x = (int)now.tx * 256, y = (int)now.ty * 256;
    if (!path.empty()) {
        x = at_x;
        y = at_y;
    } else if (shift != 0) {
        return false;
    }
    layout_t layout;
    font_t *font = letters.find(now.face, now.size, now.style.aa, (y & 0xff) << 8 | (x & 0xff));
    if (!font || !letters.measure(font, s, layout, teacher, set_text)) {
        return false;
    }
    if (shift != 0) {
        x += to_fixed(layout.width * shift);
        font = letters.find(now.face, now.size, now.style.aa, (y & 0xff) << 8 | (x & 0xff));
        if (!font || !letters.measure(font, s, layout, teacher, set_text)) {
            return false;
        }
    }
    const bool inside = layout.inside(x >> 8, y >> 8);
    if (font->phase != 0 && !inside) {
        return false;
    }
    int &checked = font->checked[inside ? 0 : 1];
    if (checked < font_t::CHECKS) {
        if (checked == font_t::NEVER) {
            return false;
        }
        double cx = 0, cy = 0, width = 0;
        set_text(teacher.cr);
        const bool same = teacher.same(
            [&](cairo_t *c) {
                cairo_text_extents_t e;
                cairo_text_extents(c, s, &e);
                width = e.width;
                cairo_move_to(c, x / 256.0, y / 256.0);
                cairo_show_text(c, s);
                cairo_get_current_point(c, &cx, &cy);
            },
            [&](uint32_t *data, uint32_t color) { letters_t::draw(font, s, x >> 8, y >> 8, data, color); });
        if (!same || to_fixed(cx) != x + layout.advance * 256 || to_fixed(cy) != y || !layout.same_width(width)) {
            checked = font_t::NEVER;
            return false;
        }
        ++checked;
    }
    letters_t::draw(font, s, x >> 8, y >> 8, use_pixels(), level_pixels[now.level]);
    at_x = x + layout.advance * 256;
    at_y = y;
    path.clear();
    path.push_back({'m', false, {at_x / 256.0 - now.tx, at_y / 256.0 - now.ty}});
    return true;
}

static void path_simplify(void) {
    if (!on_display() || path_drawable || !path_open || !now.plain ||
        cairo_status(cr) != CAIRO_STATUS_SUCCESS || !cairo_has_current_point(cr)) {
        return;
    }
    double x, y;
    cairo_get_current_point(cr, &x, &y);
    cairo_new_path(cr);
    path_open = false;
    path.push_back({'m', false, {x, y}});
    at_x = to_fixed(x + now.tx);
    at_y = to_fixed(y + now.ty);
}

//---------------------------------------
//--- extern function definitions

void screen_init(void) {
    surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 128, 64);
    cr = cr_primary = cairo_create(surface);
    pixels = (uint32_t *)cairo_image_surface_get_data(surface);

    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

    cairo_font_options_t *font_options = cairo_font_options_create();
    cairo_font_options_set_antialias(font_options, CAIRO_ANTIALIAS_SUBPIXEL);
    cairo_set_font_options(cr, font_options);
    cairo_font_options_destroy(font_options);

    init_font_faces();

    // default font
    cairo_set_font_face(cr, ct[0]);
    cairo_set_font_size(cr, 8.0);

    // config buffer
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_surface(cr, surface, 0, 0);

    for (int z = 0; z < 16; ++z) {
        level_patterns[z] = cairo_pattern_create_rgb(c[z], c[z], c[z]);
        level_pixels[z] = 0xFF000000 | color_byte(c[z]) * 0x010101;
    }
    teacher.init();
    now = {style_t(), -1, 0, 8.0, CAIRO_OPERATOR_SOURCE, 0, 0, true};
    applied = now;
}

//-----------------
//-- screen commands

static inline bool whole(double v) {
    return (double)(int)v == v;
}

static void path_move(double tx, double ty) {
    if (path_open || path_drawable) {
        use_cairo();
    } else if (!path.empty()) {
        path.clear();
        path.push_back({'m', false, {at_x / 256.0 - tx, at_y / 256.0 - ty}});
    }
}

static void text_drawn(void) {
    if (on_display()) {
        path_open = true;
        path_simplify();
    }
}

static void text_shifted(const char *s, double shift) {
    if (draw_text(s, shift)) {
        return;
    }
    use_cairo();
    cairo_text_extents_t extents;
    cairo_text_extents(cr, s, &extents);
    cairo_rel_move_to(cr, extents.width * shift, 0);
    cairo_show_text(cr, s);
    text_drawn();
}

void screen_text_right(const char *s) {
    text_shifted(s, -1);
}

void screen_text_center(const char *s) {
    text_shifted(s, -0.5);
}

void screen_text_trim(char *s, double w) {
    use_cairo();
    cairo_text_extents_t extents;
    int n = strlen(s);
    do {
        s[n--] = '\0';
        cairo_text_extents(cr, s, &extents);
        if (n <= 0) {
            path_simplify();
            return;
        }
    } while (extents.width > w);
    cairo_show_text(cr, s);
    text_drawn();
}

void screen_current_point() {
    double x, y;
    use_cairo();
    cairo_get_current_point(cr, &x, &y);
    path_simplify();
    union screen_results_data *results = screen_results_data_new(SCREEN_RESULTS_CURRENT_POINT);
    results->current_point.x = x;
    results->current_point.y = y;
    screen_results_post(results);
}

//-------------------------------------------------------
//-- static function definitions

void init_font_faces(void) {

    status = FT_Init_FreeType(&value);
    if (status != 0) {
        fprintf(stderr, "ERROR (screen) freetype init\n");
        return;
    }

    int font_idx = 0;
    strcpy(font_path[font_idx++], "norns.ttf");
    strcpy(font_path[font_idx++], "liquid.ttf");
    strcpy(font_path[font_idx++], "Roboto-Thin.ttf");
    strcpy(font_path[font_idx++], "Roboto-Light.ttf");
    strcpy(font_path[font_idx++], "Roboto-Regular.ttf");
    strcpy(font_path[font_idx++], "Roboto-Medium.ttf");
    strcpy(font_path[font_idx++], "Roboto-Bold.ttf");
    strcpy(font_path[font_idx++], "Roboto-Black.ttf");
    strcpy(font_path[font_idx++], "Roboto-ThinItalic.ttf");
    strcpy(font_path[font_idx++], "Roboto-LightItalic.ttf");
    strcpy(font_path[font_idx++], "Roboto-Italic.ttf");
    strcpy(font_path[font_idx++], "Roboto-MediumItalic.ttf");
    strcpy(font_path[font_idx++], "Roboto-BoldItalic.ttf");
    strcpy(font_path[font_idx++], "Roboto-BlackItalic.ttf");
    strcpy(font_path[font_idx++], "VeraBd.ttf");
    strcpy(font_path[font_idx++], "VeraBI.ttf");
    strcpy(font_path[font_idx++], "VeraIt.ttf");
    strcpy(font_path[font_idx++], "VeraMoBd.ttf");
    strcpy(font_path[font_idx++], "VeraMoBI.ttf");
    strcpy(font_path[font_idx++], "VeraMoIt.ttf");
    strcpy(font_path[font_idx++], "VeraMono.ttf");
    strcpy(font_path[font_idx++], "VeraSeBd.ttf");
    strcpy(font_path[font_idx++], "VeraSe.ttf");
    strcpy(font_path[font_idx++], "Vera.ttf");
    //------------------
    // bitmap fonts
    strcpy(font_path[font_idx++], "bmp/tom-thumb.bdf");
    strcpy(font_path[font_idx++], "bmp/creep.bdf");
    strcpy(font_path[font_idx++], "bmp/ctrld-fixed-10b.bdf");
    strcpy(font_path[font_idx++], "bmp/ctrld-fixed-10r.bdf");
    strcpy(font_path[font_idx++], "bmp/ctrld-fixed-13b.bdf");
    strcpy(font_path[font_idx++], "bmp/ctrld-fixed-13b-i.bdf");
    strcpy(font_path[font_idx++], "bmp/ctrld-fixed-13r.bdf");
    strcpy(font_path[font_idx++], "bmp/ctrld-fixed-13r-i.bdf");
    strcpy(font_path[font_idx++], "bmp/ctrld-fixed-16b.bdf");
    strcpy(font_path[font_idx++], "bmp/ctrld-fixed-16b-i.bdf");
    strcpy(font_path[font_idx++], "bmp/ctrld-fixed-16r.bdf");
    strcpy(font_path[font_idx++], "bmp/ctrld-fixed-16r-i.bdf");
    strcpy(font_path[font_idx++], "bmp/scientifica-11.bdf");
    strcpy(font_path[font_idx++], "bmp/scientificaBold-11.bdf");
    strcpy(font_path[font_idx++], "bmp/scientificaItalic-11.bdf");
    strcpy(font_path[font_idx++], "bmp/ter-u12b.bdf");
    strcpy(font_path[font_idx++], "bmp/ter-u12n.bdf");
    strcpy(font_path[font_idx++], "bmp/ter-u14b.bdf");
    strcpy(font_path[font_idx++], "bmp/ter-u14n.bdf");
    strcpy(font_path[font_idx++], "bmp/ter-u14v.bdf");
    strcpy(font_path[font_idx++], "bmp/ter-u16b.bdf");
    strcpy(font_path[font_idx++], "bmp/ter-u16n.bdf");
    strcpy(font_path[font_idx++], "bmp/ter-u16v.bdf");
    strcpy(font_path[font_idx++], "bmp/ter-u18b.bdf");
    strcpy(font_path[font_idx++], "bmp/ter-u18n.bdf");
    strcpy(font_path[font_idx++], "bmp/ter-u20b.bdf");
    strcpy(font_path[font_idx++], "bmp/ter-u20n.bdf");
    strcpy(font_path[font_idx++], "bmp/ter-u22b.bdf");
    strcpy(font_path[font_idx++], "bmp/ter-u22n.bdf");
    strcpy(font_path[font_idx++], "bmp/ter-u24b.bdf");
    strcpy(font_path[font_idx++], "bmp/ter-u24n.bdf");
    strcpy(font_path[font_idx++], "bmp/ter-u28b.bdf");
    strcpy(font_path[font_idx++], "bmp/ter-u28n.bdf");
    strcpy(font_path[font_idx++], "bmp/ter-u32b.bdf");
    strcpy(font_path[font_idx++], "bmp/ter-u32n.bdf");
    strcpy(font_path[font_idx++], "bmp/unscii-16-full.pcf");
    strcpy(font_path[font_idx++], "bmp/unscii-16.pcf");
    strcpy(font_path[font_idx++], "bmp/unscii-8-alt.pcf");
    strcpy(font_path[font_idx++], "bmp/unscii-8-fantasy.pcf");
    strcpy(font_path[font_idx++], "bmp/unscii-8-mcr.pcf");
    strcpy(font_path[font_idx++], "bmp/unscii-8.pcf");
    strcpy(font_path[font_idx++], "bmp/unscii-8-tall.pcf");
    strcpy(font_path[font_idx++], "bmp/unscii-8-thin.pcf");
    //------------------
    // not specifically bitmap but added to the tail of the font list to avoid breaking changes
    strcpy(font_path[font_idx++], "Particle.ttf");
    strcpy(font_path[font_idx++], "norns.ttf"); // alias 04B_03__.TTF to norns.ttf
    assert(font_idx == NUM_FONTS);

#if 0 // is this really necessary?
    fprintf(stderr, "fonts: \n");
    for (int i = 0; i < NUM_FONTS; ++i) {
        fprintf(stderr, "  %d: %s\n", i, font_path[i]);
    }
#endif

    int path_bytes = 512;
    char *path = (char *)malloc(path_bytes);
    for (int i = 0; i < NUM_FONTS; i++) {
        status = snprintf(path, path_bytes, "%s/norns/resources/%s", getenv("HOME"), font_path[i]);
        if (status > path_bytes) {
            fprintf(stderr, "ERROR (screen) font path too long: %s\n", path);
        }

        status = FT_New_Face(value, path, 0, &face[i]);
        if (status != 0) {
            fprintf(stderr, "ERROR (screen) couldn't load font: %s\n", path);
        } else {
            ct[i] = cairo_ft_font_face_create_for_ft_face(face[i], 0);
        }
    }
    free(path);

    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

    cairo_font_options_t *font_options = cairo_font_options_create();
    cairo_font_options_set_antialias(font_options, CAIRO_ANTIALIAS_GRAY);
    cairo_set_font_options(cr, font_options);
    cairo_font_options_destroy(font_options);

    // default font
    cairo_set_font_face(cr, ct[0]);
    cairo_set_font_size(cr, 8.0);

    fprintf(stderr, "font setup OK.\n");
#ifdef NORNS_DESKTOP
    matron_io_t *io;
    TAILQ_FOREACH(io, &io_queue, entries) {
        if (io->ops->type != IO_SCREEN)
            continue;
        matron_fb_t *fb = (matron_fb_t *)io;
        screen_ops_t *fb_ops = (screen_ops_t *)io->ops;
        fb_ops->bind(fb, surface);
    }
#endif
}

void screen_deinit(void) {
    cairo_destroy(cr);
    cairo_surface_destroy(surface);
}

void screen_update(void) {
    if (pixels_drawn) {
        cairo_surface_mark_dirty(surface);
        pixels_drawn = false;
    }
    shapes.next_frame();

#ifdef NORNS_DESKTOP
    matron_io_t *io;
    TAILQ_FOREACH(io, &io_queue, entries) {
        if (io->ops->type != IO_SCREEN)
            continue;
        matron_fb_t *fb = (matron_fb_t *)io;
        screen_ops_t *fb_ops = (screen_ops_t *)io->ops;
        fb_ops->paint(fb);
    }
    return;
#endif

    cairo_surface_flush(surface);
    ssd1322_update(surface, surface_may_have_color);
}

static bool same_settings(const settings_t &a, const settings_t &b) {
    return a.style.aa == b.style.aa && a.style.line_width == b.style.line_width && a.style.cap == b.style.cap &&
           a.style.join == b.style.join && a.style.miter == b.style.miter && a.level == b.level && a.face == b.face &&
           a.size == b.size && a.op == b.op && a.tx == b.tx && a.ty == b.ty && a.plain == b.plain;
}

static bool same_path_op(const path_op_t &a, const path_op_t &b) {
    return a.type == b.type && a.whole == b.whole && std::equal(a.a, a.a + 6, b.a);
}

bool screen_settled(void) {
    static settings_t last;
    static std::vector<settings_t> last_saved;
    static std::vector<path_op_t> last_path;
    static int last_x, last_y;
    const bool simple = on_display() && !path_open && now.plain && saved_in_cairo == 0 && path.size() <= 4 &&
                        saved.size() <= 4 && cairo_status(cr) == CAIRO_STATUS_SUCCESS;
    const bool same = simple && last_x == at_x && last_y == at_y && same_settings(now, last) &&
                      saved.size() == last_saved.size() && path.size() == last_path.size() &&
                      std::equal(saved.begin(), saved.end(), last_saved.begin(), same_settings) &&
                      std::equal(path.begin(), path.end(), last_path.begin(), same_path_op);
    last = now;
    last_x = at_x;
    last_y = at_y;
    if (simple) {
        last_saved = saved;
        last_path = path;
    } else {
        last_path.assign(5, {'x', false, {}});
    }
    return same;
}

void screen_present(void) {
#ifndef NORNS_DESKTOP
    ssd1322_present();
#endif
}

void screen_set_refresh(bool wanted) {
#ifndef NORNS_DESKTOP
    ssd1322_set_refresh(wanted);
#endif
}

void screen_save(void) {
    if (on_display()) {
        saved.push_back(now);
    } else {
        cairo_save(cr);
    }
}

void screen_restore(void) {
    if (!on_display()) {
        cairo_restore(cr);
        return;
    }
    if (saved.empty()) {
        return;
    }
    const settings_t &last = saved.back();
    if (saved.size() == saved_in_cairo) {
        use_cairo();
        cairo_restore(cr);
        --saved_in_cairo;
        applied = last;
    } else if (last.tx != now.tx || last.ty != now.ty) {
        path_move(last.tx, last.ty);
    }
    now = last;
    saved.pop_back();
    path_simplify();
}

void screen_font_face(int i) {
    if ((i >= 0) && (i < NUM_FONTS)) {
        if (on_display()) {
            now.face = i;
        } else {
            cairo_set_font_face(cr, ct[i]);
        }
    }
}

void screen_font_size(double z) {
    if (on_display()) {
        now.size = z;
    } else {
        cairo_set_font_size(cr, z);
    }
}

void set_aa(cairo_t *c, int s) {
    cairo_font_options_t *font_options = cairo_font_options_create();
    if (s == 0) {
        cairo_set_antialias(c, CAIRO_ANTIALIAS_NONE);
        cairo_font_options_set_antialias(font_options, CAIRO_ANTIALIAS_NONE);
    } else {
        cairo_set_antialias(c, CAIRO_ANTIALIAS_DEFAULT);
        cairo_font_options_set_antialias(font_options, CAIRO_ANTIALIAS_GRAY);
    }
    cairo_set_font_options(c, font_options);
    cairo_font_options_destroy(font_options);
}

void screen_aa(int s) {
    if (on_display()) {
        now.style.aa = s != 0;
    } else {
        set_aa(cr, s);
    }
}

void screen_brightness(int v) {
    if (v < 0) {
        v = 0;
    }
    if (v > 15) {
        v = 15;
    }

    // True range of pre-charge voltage, AKA "brightness" is 0-31.
    // Below 16 is too dark for the lowest screen levels, so the range
    // is limited and offset.
    v += 16;

    ssd1322_set_brightness((uint8_t)v);
}

void screen_contrast(int c) {
    if (c < 0) {
        c = 0;
    }
    if (c > 255) {
        c = 255;
    }
    ssd1322_set_contrast((uint8_t)c);
}

void screen_gamma(double g) {
    if (g < 0.0) {
        g = 0;
    }

    ssd1322_set_gamma(g);
}

void screen_invert(int inverted) {
    ssd1322_set_display_mode((inverted != 0) ? SSD1322_DISPLAY_MODE_INVERT : SSD1322_DISPLAY_MODE_NORMAL);
}

void screen_level(int z) {
    z = z < 0 ? 0 : (z > 15 ? 15 : z);
    if (on_display()) {
        now.level = z;
    } else {
        cairo_set_source(cr, level_patterns[z]);
    }
}

void screen_line_width(double w) {
    if (on_display()) {
        now.style.line_width = w;
    } else {
        cairo_set_line_width(cr, w);
    }
}

void screen_line_cap(const char *style) {
    cairo_line_cap_t cap = CAIRO_LINE_CAP_BUTT;
    if (strcmp(style, "round") == 0) {
        cap = CAIRO_LINE_CAP_ROUND;
    } else if (strcmp(style, "square") == 0) {
        cap = CAIRO_LINE_CAP_SQUARE;
    }
    if (on_display()) {
        now.style.cap = cap;
    } else {
        cairo_set_line_cap(cr, cap);
    }
}

void screen_line_join(const char *style) {
    cairo_line_join_t join = CAIRO_LINE_JOIN_MITER;
    if (strcmp(style, "round") == 0) {
        join = CAIRO_LINE_JOIN_ROUND;
    } else if (strcmp(style, "bevel") == 0) {
        join = CAIRO_LINE_JOIN_BEVEL;
    }
    if (on_display()) {
        now.style.join = join;
    } else {
        cairo_set_line_join(cr, join);
    }
}

void screen_miter_limit(double limit) {
    if (on_display()) {
        now.style.miter = limit;
    } else {
        cairo_set_miter_limit(cr, limit);
    }
}

void screen_move(double x, double y) {
    if (!keep({'m', false, {x, y}})) {
        cairo_move_to(cr, x, y);
    }
}

void screen_line(double x, double y) {
    if (!keep({'l', false, {x, y}})) {
        cairo_line_to(cr, x, y);
    }
}

void screen_line_rel(double x, double y) {
    if (!keep({'L', false, {x, y}})) {
        cairo_rel_line_to(cr, x, y);
    }
}

void screen_move_rel(double x, double y) {
    if (!keep({'M', false, {x, y}})) {
        cairo_rel_move_to(cr, x, y);
    }
}

void screen_curve(double x1, double y1, double x2, double y2, double x3, double y3) {
    if (!keep({'c', false, {x1, y1, x2, y2, x3, y3}})) {
        cairo_curve_to(cr, x1, y1, x2, y2, x3, y3);
    }
}

void screen_curve_rel(double dx1, double dy1, double dx2, double dy2, double dx3, double dy3) {
    if (!keep({'C', false, {dx1, dy1, dx2, dy2, dx3, dy3}})) {
        cairo_rel_curve_to(cr, dx1, dy1, dx2, dy2, dx3, dy3);
    }
}

void screen_arc(double x, double y, double r, double a1, double a2) {
    if (!keep({'a', false, {x, y, r, a1, a2}})) {
        cairo_arc(cr, x, y, r, a1, a2);
    }
}

void screen_rect(double x, double y, double w, double h) {
    if (!keep({'r', w > 0 && h > 0 && whole(x) && whole(y) && whole(w) && whole(h), {x, y, w, h}})) {
        cairo_rectangle(cr, x, y, w, h);
    }
}

void screen_close_path(void) {
    if (on_display() && path.empty() && !path_open) {
        return;
    }
    if (!keep({'z', false, {}})) {
        cairo_close_path(cr);
    }
}

void screen_stroke(void) {
    if (!on_display()) {
        cairo_stroke(cr);
        return;
    }
    if (!stroke_line() && !stroke_rects() && !draw_shape(true)) {
        use_cairo();
        cairo_stroke(cr);
    }
    path_reset();
}

void screen_fill(void) {
    if (!on_display()) {
        cairo_fill(cr);
        return;
    }
    if (!fill_rects() && !draw_shape(false)) {
        use_cairo();
        cairo_fill(cr);
    }
    path_reset();
}

void screen_text(const char *s) {
    if (!draw_text(s, 0)) {
        use_cairo();
        cairo_show_text(cr, s);
        text_drawn();
    }
}

void screen_clear(void) {
    if (on_display()) {
        if (cairo_status(cr) == CAIRO_STATUS_SUCCESS) {
            clear(use_pixels());
            blank = true;
        }
        now.op = CAIRO_OPERATOR_OVER;
    } else {
        cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
        cairo_paint(cr);
        cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    }
    surface_may_have_color = false;
}

void screen_text_extents(const char *s) {
    if (on_display()) {
        apply(now);
    }
    cairo_text_extents_t extents;
    cairo_text_extents(cr, s, &extents);
    union screen_results_data *results = screen_results_data_new(SCREEN_RESULTS_TEXT_EXTENTS);
    results->text_extents.x_bearing = extents.x_bearing;
    results->text_extents.y_bearing = extents.y_bearing;
    results->text_extents.width = extents.width;
    results->text_extents.height = extents.height;
    results->text_extents.x_advance = extents.x_advance;
    results->text_extents.y_advance = extents.y_advance;
    screen_results_post(results);
}

extern void screen_export_png(const char *s) {
    if (pixels_drawn) {
        cairo_surface_mark_dirty(surface);
        pixels_drawn = false;
    }
    cairo_surface_write_to_png(surface, s);
}

extern void screen_export_screenshot(const char *s) {
    static cairo_surface_t *png;
    static cairo_t *temp; // for bg fill
    // width = 640 (128*4 pixels with 64 pixel black border)
    // hieght = 384 (64*4 pixels plus border)
    png = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 640, 384);
    temp = cairo_create(png);
    // fill
    cairo_set_source_rgb(temp, 0, 0, 0);
    cairo_rectangle(temp, 0, 0, 640, 384);
    cairo_fill(temp);
    cairo_surface_flush(surface);
    // copy big pixles
    uint32_t *src = (uint32_t *)cairo_image_surface_get_data(surface);
    uint32_t *dst = (uint32_t *)cairo_image_surface_get_data(png);
    if (!src || !dst)
        return;
    dst += 64 + 640 * 64;
    for (int y = 0; y < 64; y++) {
        for (int x = 0; x < 128; x++) {
            // FIXME: needs some sort of gamma correction?
            uint32_t p = *src++ | 0xFF000000; // FF for alpha
            for (int xx = 0; xx < 4; xx++) {
                *(dst + 1920) = p;
                *(dst + 1280) = p;
                *(dst + 640) = p;
                *dst++ = p;
            }
        }
        dst += 640 * 4 - 128 * 4;
    }
    // cleanup
    cairo_destroy(temp);
    cairo_surface_write_to_png(png, s);
    cairo_surface_destroy((cairo_surface_t *)png);
}

void screen_display_png(const char *filename, double x, double y) {
    int img_w, img_h;

    image = cairo_image_surface_create_from_png(filename);

    if (cairo_surface_status(image)) {
        fprintf(stderr, "display_png: %s\n", cairo_status_to_string(cairo_surface_status(image)));
        return;
    }

    surface_may_have_color = true;

    img_w = cairo_image_surface_get_width(image);
    img_h = cairo_image_surface_get_height(image);

    use_cairo();
    cairo_save(cr);
    cairo_set_source_surface(cr, image, x, y);
    cairo_rectangle(cr, x, y, img_w, img_h);
    cairo_fill(cr);
    if (on_display()) {
        path_reset();
    }
    cairo_surface_destroy(image);
    cairo_restore(cr);
}

void screen_peek(int x, int y, int w, int h) {
    w = (w <= (128 - x)) ? w : (128 - x);
    h = (h <= (64 - y)) ? h : (64 - y);
    char *buf = (char *)malloc(w * h);
    if (!buf) {
        return;
    }
    uint32_t *data = use_pixels();
    if (!data) {
        fprintf(stderr, "ERROR: screen_peek: no data\n");
        free(buf);
        return;
    }
    char *p = buf;
    for (int j = y; j < y + h; j++) {
        for (int i = x; i < x + w; i++) {
            *p = data[j * 128 + i] & 0xF;
            p++;
        }
    }
    union screen_results_data *results = screen_results_data_new(SCREEN_RESULTS_PEEK);
    results->peek.w = w;
    results->peek.h = h;
    results->peek.buf = buf;
    screen_results_post(results);
}

void screen_poke(int x, int y, int w, int h, unsigned char *buf) {
    w = (w <= (128 - x)) ? w : (128 - x);
    h = (h <= (64 - y)) ? h : (64 - y);
    // NB: peek/poke do not actually access the CR,
    // but we do want to avoid torn values
    uint32_t *data = use_pixels();
    if (!data) {
        return;
    }
    uint8_t *p = buf;
    uint32_t pixel;
    for (int j = y; j < y + h; j++) {
        for (int i = x; i < x + w; i++) {
            pixel = *p;
            pixel = pixel | (pixel << 4);
            data[j * 128 + i] = pixel | (pixel << 8) | (pixel << 16) | (pixel << 24);
            p++;
        }
    }
}

static void transform(double x, double y, double angle) {
    use_cairo();
    if (saved_in_cairo < saved.size()) {
        for (; saved_in_cairo < saved.size(); ++saved_in_cairo) {
            apply(saved[saved_in_cairo]);
            cairo_save(cr);
        }
        apply(now);
    }
    if (angle != 0) {
        cairo_rotate(cr, angle);
    } else {
        cairo_translate(cr, x, y);
    }
    cairo_matrix_t m;
    cairo_get_matrix(cr, &m);
    now.tx = m.x0;
    now.ty = m.y0;
    now.plain = m.xx == 1 && m.yy == 1 && m.xy == 0 && m.yx == 0 && sane(m.x0) && sane(m.y0) && whole(m.x0) && whole(m.y0);
    applied = now;
    path_simplify();
}

void screen_rotate(double r) {
    if (on_display()) {
        transform(0, 0, r);
    } else {
        cairo_rotate(cr, r);
    }
}

void screen_translate(double x, double y) {
    if (!on_display()) {
        cairo_translate(cr, x, y);
    } else if (now.plain && sane(x) && sane(y) && whole(x) && whole(y) && sane(now.tx + x) && sane(now.ty + y)) {
        path_move(now.tx + x, now.ty + y);
        now.tx += x;
        now.ty += y;
    } else {
        transform(x, y, 0);
    }
}

void screen_set_operator(int i) {
    if (0 <= i && i < NUM_OPS) {
        if (on_display()) {
            now.op = ops[i];
        } else {
            cairo_set_operator(cr, ops[i]);
        }
    }
}

screen_surface_t *screen_surface_new(double width, double height) {
    int w = (int)floor(width);
    int h = (int)floor(height);
    cairo_format_t format = CAIRO_FORMAT_ARGB32;
    cairo_surface_t *image = cairo_image_surface_create(format, w, h);
    cairo_status_t status = cairo_surface_status(image);
    if (status == CAIRO_STATUS_SUCCESS) {
        return (screen_surface_t *)image;
    }
    fprintf(stderr, "surface_new: %s (%d)\n", cairo_status_to_string(status), status);
    return NULL;
}

screen_surface_t *screen_surface_load_png(const char *filename) {
    cairo_surface_t *image = cairo_image_surface_create_from_png(filename);
    if (cairo_surface_status(image)) {
        fprintf(stderr, "load_png: %s\n", cairo_status_to_string(cairo_surface_status(image)));
        return NULL;
    }
    return (screen_surface_t *)image;
}

void screen_surface_free(screen_surface_t *s) {
    cairo_surface_destroy((cairo_surface_t *)s);
}

void screen_surface_get_extents(screen_surface_t *s) {
    union screen_results_data *results = screen_results_data_new(SCREEN_RESULTS_SURFACE_GET_EXTENTS);
    cairo_surface_t *image = (cairo_surface_t *)s;

    results->surface_get_extents.extents.width = cairo_image_surface_get_width(image);
    results->surface_get_extents.extents.height = cairo_image_surface_get_height(image);
    screen_results_post(results);
}

void screen_surface_display(screen_surface_t *s, double x, double y) {
    cairo_surface_t *image = (cairo_surface_t *)s;

    surface_may_have_color = true;

    int width = cairo_image_surface_get_width(image);
    int height = cairo_image_surface_get_height(image);

    use_cairo();
    cairo_save(cr);
    cairo_set_source_surface(cr, image, x, y);
    cairo_rectangle(cr, x, y, width, height);
    cairo_fill(cr);
    if (on_display()) {
        path_reset();
    }
    cairo_restore(cr);
}

void screen_surface_display_region(screen_surface_t *s,
                                   double left, double top, double width, double height,
                                   double x, double y) {
    cairo_surface_t *image = (cairo_surface_t *)s;
    use_cairo();
    cairo_save(cr);
    cairo_set_source_surface(cr, image, -left + x, -top + y);
    cairo_rectangle(cr, x, y, width, height);
    cairo_fill(cr);
    if (on_display()) {
        path_reset();
    }
    cairo_restore(cr);
}

void screen_context_new(screen_surface_t *target) {
    union screen_results_data *results = screen_results_data_new(SCREEN_RESULTS_CONTEXT_NEW);
    cairo_surface_t *image = (cairo_surface_t *)target;
    // NOTE: cairo_create increases the ref count on image which avoids a double
    // free and allows the image and context to be freed in any order
    cairo_t *context = cairo_create(image);
    cairo_status_t status = cairo_status(context);
    if (status != CAIRO_STATUS_SUCCESS) {
        fprintf(stderr, "context_new: %s (%d)\n", cairo_status_to_string(status), status);
        context = NULL;
    }

    results->context_new.context = (screen_context_t *)context;
    screen_results_post(results);
}

void screen_context_free(screen_context_t *context) {
    cairo_destroy((cairo_t *)context);
}

void screen_context_get_current() {
    union screen_results_data *results = screen_results_data_new(SCREEN_RESULTS_CONTEXT_GET_CURRENT);
    results->context_get_current.context = (screen_context_t *)cr;
    screen_results_post(results);
}

inline static void _screen_context_set(cairo_t *cr_incoming) {
    // return early if attempting to assign the same context
    if (cr_incoming == cr) {
        return;
    }

    // manage ref count for contexts which aren't the primary context
    if (cr_incoming != cr_primary) {
        cairo_reference(cr_incoming);
    }

    // decrement ref count on current context if it is not the primary
    if (cr != cr_primary) {
        cairo_destroy(cr);
    }

    cr = cr_incoming;
}

void screen_context_set(const screen_context_t *context) {
    _screen_context_set((cairo_t *)context);
}

void screen_context_set_primary(void) {
    _screen_context_set(cr_primary);
}

const screen_context_t *screen_context_get_primary(void) {
    return (const screen_context_t *)cr_primary;
}