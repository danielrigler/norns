#include <assert.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <algorithm>
#include <atomic>
#include <string>
#include <unordered_map>
#include <vector>

#include "event_types.h"
#include "screen.h"
#include "screen_events.h"
#include "screen_events_pr.h"
#include "screen_results.h"

#define SCREEN_Q_SIZE 16384
#define SCREEN_Q_MASK (SCREEN_Q_SIZE - 1)
#define SCREEN_Q_WAKE 64
#define SCREEN_BATCH_SIZE 64
#define SCREEN_Q_FULL (SCREEN_Q_SIZE - 2 * SCREEN_Q_WAKE)

static struct screen_event_data screen_q[SCREEN_Q_SIZE];
static int screen_q_wr = 0;
static int screen_q_rd = 0;
static bool screen_q_ready = false;
static bool screen_q_busy = false;
static int screen_q_next = 0;
static int screen_q_unpublished = 0;

#define FRAME_MAX 4096
static struct {
    int start = 0;
    int length = 0;
    int last_start = 0;
    int last_length = 0;
    bool same = false;
    bool cleared = false;
    bool plain = true;
    bool repeats = false;
    bool held = false;
} frame;
static std::atomic<int> settled_at{-1};

struct text_state {
    int face = -1;
    int aa = -1;
    double size = NAN;
    bool known = true;
};
struct text_size {
    int width;
    int height;
};

static text_state text_now;
static std::vector<text_state> text_saved;
static std::unordered_map<std::string, text_size> text_sizes;
#define TEXT_SIZES_MAX 512

#define PRESENT_MS 8
#define LATEST_MS 12
static int64_t waiting_since = 0;
static thread_local int64_t update_time = 0;

static int64_t now_ms() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000 + 1;
}

static void text_state_forget();
static void *screen_event_loop(void *);

static void handle_screen_event(struct screen_event_data *ev);

static pthread_t screen_event_thread;
static pthread_mutex_t screen_q_lock;
static pthread_cond_t screen_q_nonempty;
static pthread_cond_t screen_q_idle = PTHREAD_COND_INITIALIZER;

// clear out the Q, then populate it with a visible white flash
// call with the Q locked
static void screen_events_emergency_clear();

void screen_events_init() {
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&screen_q_nonempty, &attr);
    pthread_condattr_destroy(&attr);
    if (pthread_create(&screen_event_thread, NULL, screen_event_loop, 0)) {
        fprintf(stderr, "SCREEN: error creating thread\n");
    }
}

enum { SETS, DRAWS, ONCE };

struct event_info {
    uint8_t words;
    uint8_t kind;
    bool text;
    bool owns;
    bool flushes;
};

static constexpr event_info info_of(int type) {
    switch (type) {
    case SCREEN_EVENT_SAVE:
    case SCREEN_EVENT_RESTORE:
    case SCREEN_EVENT_CLOSE_PATH:
    case SCREEN_EVENT_CLEAR:
        return {0, SETS, false, false, false};
    case SCREEN_EVENT_PRESENT:
        return {0, SETS, false, false, true};
    case SCREEN_EVENT_UPDATE:
        return {0, DRAWS, false, false, true};
    case SCREEN_EVENT_FONT_FACE:
    case SCREEN_EVENT_AA:
    case SCREEN_EVENT_LEVEL:
    case SCREEN_EVENT_SET_OPERATOR:
        return {1, SETS, false, false, false};
    case SCREEN_EVENT_FONT_SIZE:
    case SCREEN_EVENT_LINE_WIDTH:
    case SCREEN_EVENT_MITER_LIMIT:
    case SCREEN_EVENT_ROTATE:
        return {2, SETS, false, false, false};
    case SCREEN_EVENT_MOVE:
    case SCREEN_EVENT_LINE:
    case SCREEN_EVENT_MOVE_REL:
    case SCREEN_EVENT_LINE_REL:
    case SCREEN_EVENT_TRANSLATE:
        return {4, SETS, false, false, false};
    case SCREEN_EVENT_RECT:
        return {8, SETS, false, false, false};
    case SCREEN_EVENT_ARC:
        return {10, SETS, false, false, false};
    case SCREEN_EVENT_CURVE:
    case SCREEN_EVENT_CURVE_REL:
        return {12, SETS, false, false, false};
    case SCREEN_EVENT_LINE_CAP:
    case SCREEN_EVENT_LINE_JOIN:
        return {0, SETS, true, true, false};
    case SCREEN_EVENT_STROKE:
    case SCREEN_EVENT_FILL:
        return {0, DRAWS, false, false, false};
    case SCREEN_EVENT_TEXT:
    case SCREEN_EVENT_TEXT_RIGHT:
    case SCREEN_EVENT_TEXT_CENTER:
        return {0, DRAWS, true, true, false};
    case SCREEN_EVENT_DISPLAY_SURFACE:
        return {4, DRAWS, false, false, false};
    case SCREEN_EVENT_DISPLAY_SURFACE_REGION:
        return {12, DRAWS, false, false, false};
    case SCREEN_EVENT_TEXT_TRIM:
    case SCREEN_EVENT_DISPLAY_PNG:
    case SCREEN_EVENT_POKE:
        return {0, ONCE, false, true, false};
    case SCREEN_EVENT_SURFACE_FREE:
    case SCREEN_EVENT_CONTEXT_FREE:
    case SCREEN_EVENT_CONTEXT_SET:
    case SCREEN_EVENT_CONTEXT_SET_PRIMARY:
        return {0, ONCE, false, false, false};
    case SCREEN_EVENT_TEXT_EXTENTS:
    case SCREEN_EVENT_EXPORT_PNG:
        return {0, ONCE, true, true, true};
    default:
        return {0, ONCE, false, false, true};
    }
}

struct event_infos {
    event_info of[SCREEN_EVENT_PRESENT + 1];

    constexpr event_infos() : of{} {
        for (int i = 0; i <= SCREEN_EVENT_PRESENT; ++i) {
            of[i] = info_of(i);
        }
    }
};
static constexpr event_infos infos;

static inline const char *text_of(const struct screen_event_data &ev) {
    return ev.buf ? (const char *)ev.buf : ev.payload.text;
}

static bool equal_events(const struct screen_event_data &a, const struct screen_event_data &b) {
    if (a.type != b.type) {
        return false;
    }
    const event_info &info = infos.of[a.type];
    if (info.kind == ONCE) {
        return false;
    }
    if (info.text) {
        return strcmp(text_of(a), text_of(b)) == 0;
    }
    if (a.buf != b.buf) {
        return false;
    }
    for (int i = 0; i < info.words; ++i) {
        if (a.payload.words[i] != b.payload.words[i]) {
            return false;
        }
    }
    return true;
}

static void screen_event_release(struct screen_event_data *ev) {
    if (ev->buf != NULL && infos.of[ev->type].owns) {
        free(ev->buf);
    }
    ev->buf = NULL;
}

static inline struct screen_event_data *screen_event_new(int type) {
    struct screen_event_data *ev = &screen_q[screen_q_next];
    if (ev->buf != NULL) {
        screen_event_release(ev);
    }
    ev->type = type;
    return ev;
}

static void frame_begin(void) {
    frame.start = screen_q_next;
    frame.length = 0;
    frame.same = frame.last_length > 0 && frame.last_length <= FRAME_MAX;
    frame.cleared = false;
    frame.plain = true;
}

static void screen_events_publish(void) {
    screen_q_unpublished = 0;
    pthread_mutex_lock(&screen_q_lock);
    screen_q_wr = screen_q_next;
    if (((screen_q_wr - screen_q_rd) & SCREEN_Q_MASK) >= SCREEN_Q_FULL) {
        // TODO: post some kind of error to lua?
        fprintf(stderr, "warning: screen event Q full! \n");
        screen_events_emergency_clear();
    }
    if (!screen_q_ready) {
        screen_q_ready = true;
        pthread_cond_signal(&screen_q_nonempty);
    }
    pthread_mutex_unlock(&screen_q_lock);
}

static void screen_event_push(struct screen_event_data *ev) {
    const event_info &info = infos.of[ev->type];
    const int type = ev->type;
    const int i = frame.length++;
    if (i == 0) {
        frame.held = frame.repeats && settled_at.load(std::memory_order_acquire) == frame.start;
    }
    if (frame.same) {
        frame.same = i < frame.last_length && equal_events(*ev, screen_q[(frame.last_start + i) & SCREEN_Q_MASK]);
    }
    if (type == SCREEN_EVENT_CLEAR) {
        frame.cleared = true;
    } else if (info.kind != SETS && !frame.cleared) {
        frame.plain = false;
    }
    screen_q_next = (screen_q_next + 1) & SCREEN_Q_MASK;
    ++screen_q_unpublished;
    if (frame.held) {
        if (frame.same && (type != SCREEN_EVENT_UPDATE ||
                           screen_q[(frame.last_start + i + 1) & SCREEN_Q_MASK].type == SCREEN_EVENT_PRESENT)) {
            if (type == SCREEN_EVENT_PRESENT) {
                screen_q_next = frame.start;
                screen_q_unpublished = 0;
                frame_begin();
            }
            return;
        }
        frame.held = false;
        screen_events_publish();
    } else if (screen_q_unpublished >= SCREEN_Q_WAKE || info.flushes) {
        screen_events_publish();
    }
    if (type == SCREEN_EVENT_PRESENT) {
        frame.repeats = frame.same && frame.cleared && frame.plain;
        frame.last_start = frame.start;
        frame.last_length = frame.length;
        frame_begin();
    }
}

void *screen_event_loop(void *x) {
    (void)x;
    int n = 0;
    while (1) {
        pthread_mutex_lock(&screen_q_lock);
        if (screen_q_busy) {
            screen_q_rd = (screen_q_rd + n) & SCREEN_Q_MASK;
            screen_q_ready = screen_q_rd != screen_q_wr;
            screen_q_busy = false;
            pthread_cond_signal(&screen_q_idle);
        }
        while (!screen_q_ready) {
            if (!waiting_since) {
                pthread_cond_wait(&screen_q_nonempty, &screen_q_lock);
                continue;
            }
            const int64_t until = waiting_since + LATEST_MS;
            const struct timespec ts = {(time_t)(until / 1000), (long)(until % 1000) * 1000000};
            if (pthread_cond_timedwait(&screen_q_nonempty, &screen_q_lock, &ts) == ETIMEDOUT) {
                waiting_since = 0;
                screen_present();
            }
        }
        const int first = screen_q_rd;
        n = std::min((screen_q_wr - first) & SCREEN_Q_MASK, SCREEN_BATCH_SIZE);
        screen_q_busy = true;
        pthread_mutex_unlock(&screen_q_lock);
        for (int i = 0; i < n; ++i) {
            const int at = (first + i) & SCREEN_Q_MASK;
            handle_screen_event(&screen_q[at]);
            if (screen_q[at].type == SCREEN_EVENT_PRESENT) {
                settled_at.store(screen_settled() ? (at + 1) & SCREEN_Q_MASK : -1, std::memory_order_release);
            }
        }
    }
}

void handle_screen_event(struct screen_event_data *ev) {
    assert(ev->type != SCREEN_EVENT_NONE);
    switch (ev->type) {
    case SCREEN_EVENT_UPDATE:
        screen_update();
        if (!waiting_since) {
            waiting_since = now_ms();
        } else if (now_ms() - waiting_since >= LATEST_MS) {
            waiting_since = 0;
            screen_present();
        }
        break;
    case SCREEN_EVENT_PRESENT:
        waiting_since = 0;
        screen_present();
        break;
    case SCREEN_EVENT_SAVE:
        screen_save();
        break;
    case SCREEN_EVENT_RESTORE:
        screen_restore();
        break;
    case SCREEN_EVENT_FONT_FACE:
        screen_font_face(ev->payload.i.i1);
        break;
    case SCREEN_EVENT_FONT_SIZE:
        screen_font_size(ev->payload.d.d1);
        break;
    case SCREEN_EVENT_AA:
        screen_aa(ev->payload.i.i1);
        break;
    case SCREEN_EVENT_LEVEL:
        screen_level(ev->payload.i.i1);
        break;
    case SCREEN_EVENT_LINE_WIDTH:
        screen_line_width(ev->payload.d.d1);
        break;
    case SCREEN_EVENT_LINE_CAP:
        screen_line_cap(text_of(*ev));
        break;
    case SCREEN_EVENT_LINE_JOIN:
        screen_line_join(text_of(*ev));
        break;
    case SCREEN_EVENT_MITER_LIMIT:
        screen_miter_limit(ev->payload.d.d1);
        break;
    case SCREEN_EVENT_MOVE:
        screen_move(ev->payload.d.d1, ev->payload.d.d2);
        break;
    case SCREEN_EVENT_LINE:
        screen_line(ev->payload.d.d1, ev->payload.d.d2);
        break;
    case SCREEN_EVENT_MOVE_REL:
        screen_move_rel(ev->payload.d.d1, ev->payload.d.d2);
        break;
    case SCREEN_EVENT_LINE_REL:
        screen_line_rel(ev->payload.d.d1, ev->payload.d.d2);
        break;
    case SCREEN_EVENT_CURVE:
        screen_curve(ev->payload.d.d1, ev->payload.d.d2, ev->payload.d.d3, ev->payload.d.d4, ev->payload.d.d5,
                     ev->payload.d.d6);
        break;
    case SCREEN_EVENT_CURVE_REL:
        screen_curve_rel(ev->payload.d.d1, ev->payload.d.d2, ev->payload.d.d3, ev->payload.d.d4, ev->payload.d.d5,
                         ev->payload.d.d6);
        break;
    case SCREEN_EVENT_ARC:
        screen_arc(ev->payload.d.d1, ev->payload.d.d2, ev->payload.d.d3, ev->payload.d.d4, ev->payload.d.d5);
        break;
    case SCREEN_EVENT_RECT:
        screen_rect(ev->payload.d.d1, ev->payload.d.d2, ev->payload.d.d3, ev->payload.d.d4);
        break;
    case SCREEN_EVENT_STROKE:
        screen_stroke();
        break;
    case SCREEN_EVENT_FILL:
        screen_fill();
        break;
    case SCREEN_EVENT_TEXT:
        screen_text(text_of(*ev));
        break;
    case SCREEN_EVENT_TEXT_RIGHT:
        screen_text_right(text_of(*ev));
        break;
    case SCREEN_EVENT_TEXT_CENTER:
        screen_text_center(text_of(*ev));
        break;
    case SCREEN_EVENT_TEXT_EXTENTS:
        screen_text_extents(text_of(*ev));
        break;
    case SCREEN_EVENT_TEXT_TRIM:
        screen_text_trim(&std::string((const char *)ev->buf)[0], ev->payload.d.d1);
        break;
    case SCREEN_EVENT_CLEAR:
        screen_clear();
        break;
    case SCREEN_EVENT_CLOSE_PATH:
        screen_close_path();
        break;
    case SCREEN_EVENT_EXPORT_PNG:
        screen_export_png(text_of(*ev));
        break;
    case SCREEN_EVENT_DISPLAY_PNG:
        screen_display_png((const char *)ev->buf, ev->payload.bd.d1, ev->payload.bd.d2);
        break;
    case SCREEN_EVENT_DISPLAY_SURFACE:
        screen_surface_display((screen_surface_t *)ev->buf, ev->payload.d.d1, ev->payload.d.d2);
        break;
    case SCREEN_EVENT_DISPLAY_SURFACE_REGION:
        screen_surface_display_region((screen_surface_t *)ev->buf, ev->payload.d.d1, ev->payload.d.d2, ev->payload.d.d3, ev->payload.d.d4, ev->payload.d.d5, ev->payload.d.d6);
        break;
    case SCREEN_EVENT_SURFACE_FREE:
        screen_surface_free((screen_surface_t *)ev->buf);
        break;
    case SCREEN_EVENT_SURFACE_GET_EXTENTS:
        screen_surface_get_extents((screen_surface_t *)ev->buf);
        break;
    case SCREEN_EVENT_CONTEXT_FREE:
        screen_context_free((screen_context_t *)ev->buf);
        break;
    case SCREEN_EVENT_CONTEXT_NEW:
        screen_context_new((screen_surface_t *)ev->buf);
        break;
    case SCREEN_EVENT_CONTEXT_GET_CURRENT:
        screen_context_get_current();
        break;
    case SCREEN_EVENT_CONTEXT_SET:
        screen_context_set((screen_context_t *)ev->buf);
        break;
    case SCREEN_EVENT_CONTEXT_SET_PRIMARY:
        screen_context_set_primary();
        break;
    case SCREEN_EVENT_ROTATE:
        screen_rotate(ev->payload.d.d1);
        break;
    case SCREEN_EVENT_TRANSLATE:
        screen_translate(ev->payload.d.d1, ev->payload.d.d2);
        break;
    case SCREEN_EVENT_SET_OPERATOR:
        screen_set_operator(ev->payload.i.i1);
        break;
    case SCREEN_EVENT_POKE:
        screen_poke(ev->payload.bi.i1, ev->payload.bi.i2, ev->payload.bi.i3, ev->payload.bi.i4, (unsigned char *)ev->buf);
        break;
    case SCREEN_EVENT_PEEK:
        screen_peek(ev->payload.bi.i1, ev->payload.bi.i2, ev->payload.bi.i3, ev->payload.bi.i4);
        break;
    case SCREEN_EVENT_CURRENT_POINT:
        screen_current_point();
        break;
    case SCREEN_EVENT_GAMMA:
        screen_gamma(ev->payload.d.d1);
        break;
    case SCREEN_EVENT_BRIGHTNESS:
        screen_brightness(ev->payload.i.i1);
        break;
    case SCREEN_EVENT_CONTRAST:
        screen_contrast(ev->payload.i.i1);
        break;
    case SCREEN_EVENT_INVERT:
        screen_invert(ev->payload.i.i1);
        break;
    default:;
        ;
    }
}

//--------------------
//-- these functions allocate buffer memory as needed

// helper for null-terminated string arguments
static inline void screen_event_copy_string(struct screen_event_data *ev, const char *s) {
    const size_t nb = strlen(s) + 1;
    if (nb <= sizeof(ev->payload.text) && infos.of[ev->type].text) {
        memcpy(ev->payload.text, s, nb);
        return;
    }
    ev->buf = malloc(nb);
    memcpy(ev->buf, s, nb);
}

void screen_event_update(void) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_UPDATE);
    screen_event_push(ev);
    if (!update_time) {
        update_time = now_ms();
    }
}

void screen_event_present(bool (*busy)(void)) {
    if (!update_time || (busy && busy() && now_ms() - update_time < PRESENT_MS)) {
        return;
    }
    update_time = 0;
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_PRESENT);
    screen_event_push(ev);
}

void text_state_forget() {
    text_now.known = false;
    text_saved.clear();
}

void screen_event_save(void) {
    text_saved.push_back(text_now);
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_SAVE);
    screen_event_push(ev);
}

void screen_event_restore(void) {
    if (text_saved.empty()) {
        text_state_forget();
    } else {
        text_now = text_saved.back();
        text_saved.pop_back();
    }
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_RESTORE);
    screen_event_push(ev);
}

void screen_event_font_face(int i) {
    if (i >= 0 && i < SCREEN_NUM_FONTS) {
        text_now.face = i;
    }
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_FONT_FACE);
    ev->payload.i.i1 = i;
    screen_event_push(ev);
}

void screen_event_font_size(double z) {
    text_now.size = z;
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_FONT_SIZE);
    ev->payload.d.d1 = z;
    screen_event_push(ev);
}

void screen_event_aa(int z) {
    text_now.aa = z != 0;
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_AA);
    ev->payload.i.i1 = z;
    screen_event_push(ev);
}

void screen_event_level(int z) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_LEVEL);
    ev->payload.i.i1 = z;
    screen_event_push(ev);
}

void screen_event_line_width(double w) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_LINE_WIDTH);
    ev->payload.d.d1 = w;
    screen_event_push(ev);
}

void screen_event_line_cap(const char *s) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_LINE_CAP);
    screen_event_copy_string(ev, s);
    screen_event_push(ev);
}

void screen_event_line_join(const char *s) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_LINE_JOIN);
    screen_event_copy_string(ev, s);
    screen_event_push(ev);
}

void screen_event_miter_limit(double limit) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_MITER_LIMIT);
    ev->payload.d.d1 = limit;
    screen_event_push(ev);
}

void screen_event_move(double x, double y) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_MOVE);
    ev->payload.d.d1 = x;
    ev->payload.d.d2 = y;
    screen_event_push(ev);
}

void screen_event_line(double x, double y) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_LINE);
    ev->payload.d.d1 = x;
    ev->payload.d.d2 = y;
    screen_event_push(ev);
}

void screen_event_move_rel(double x, double y) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_MOVE_REL);
    ev->payload.d.d1 = x;
    ev->payload.d.d2 = y;
    screen_event_push(ev);
}

void screen_event_line_rel(double x, double y) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_LINE_REL);
    ev->payload.d.d1 = x;
    ev->payload.d.d2 = y;
    screen_event_push(ev);
}

void screen_event_curve(double x1, double y1, double x2, double y2, double x3, double y3) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_CURVE);
    ev->payload.d.d1 = x1;
    ev->payload.d.d2 = y1;
    ev->payload.d.d3 = x2;
    ev->payload.d.d4 = y2;
    ev->payload.d.d5 = x3;
    ev->payload.d.d6 = y3;
    screen_event_push(ev);
}

void screen_event_curve_rel(double dx1, double dy1, double dx2, double dy2, double dx3, double dy3) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_CURVE_REL);
    ev->payload.d.d1 = dx1;
    ev->payload.d.d2 = dy1;
    ev->payload.d.d3 = dx2;
    ev->payload.d.d4 = dy2;
    ev->payload.d.d5 = dx3;
    ev->payload.d.d6 = dy3;
    screen_event_push(ev);
}

void screen_event_arc(double x, double y, double r, double a1, double a2) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_ARC);
    ev->payload.d.d1 = x;
    ev->payload.d.d2 = y;
    ev->payload.d.d3 = r;
    ev->payload.d.d4 = a1;
    ev->payload.d.d5 = a2;
    screen_event_push(ev);
}

void screen_event_rect(double x, double y, double w, double h) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_RECT);
    ev->payload.d.d1 = x;
    ev->payload.d.d2 = y;
    ev->payload.d.d3 = w;
    ev->payload.d.d4 = h;
    screen_event_push(ev);
}

void screen_event_stroke(void) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_STROKE);
    screen_event_push(ev);
}

void screen_event_fill(void) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_FILL);
    screen_event_push(ev);
}

void screen_event_text(const char *s) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_TEXT);
    screen_event_copy_string(ev, s);
    screen_event_push(ev);
}

void screen_event_text_right(const char *s) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_TEXT_RIGHT);
    screen_event_copy_string(ev, s);
    screen_event_push(ev);
}

void screen_event_text_center(const char *s) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_TEXT_CENTER);
    screen_event_copy_string(ev, s);
    screen_event_push(ev);
}

void screen_event_text_extents(const char *s) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_TEXT_EXTENTS);
    screen_event_copy_string(ev, s);
    screen_event_push(ev);
}

void screen_event_get_text_size(const char *s, int *width, int *height) {
    std::string key;
    if (text_now.known) {
        key.append((const char *)&text_now.face, sizeof(text_now.face));
        key.append((const char *)&text_now.aa, sizeof(text_now.aa));
        key.append((const char *)&text_now.size, sizeof(text_now.size));
        key.append(s);
        const auto known = text_sizes.find(key);
        if (known != text_sizes.end()) {
            *width = known->second.width;
            *height = known->second.height;
            return;
        }
    }
    screen_event_text_extents(s);
    screen_results_wait();
    const union screen_results_data *data = screen_results_get();
    *width = (int)data->text_extents.width;
    *height = (int)data->text_extents.height;
    screen_results_free();
    if (text_now.known) {
        if (text_sizes.size() >= TEXT_SIZES_MAX) {
            text_sizes.clear();
        }
        text_sizes[key] = {*width, *height};
    }
}

void screen_event_text_trim(const char *s, double w) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_TEXT_TRIM);
    screen_event_copy_string(ev, s);
    ev->payload.d.d1 = w;
    screen_event_push(ev);
}

void screen_event_clear(void) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_CLEAR);
    screen_event_push(ev);
}

void screen_event_close_path(void) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_CLOSE_PATH);
    screen_event_push(ev);
}

void screen_event_export_png(const char *s) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_EXPORT_PNG);
    screen_event_copy_string(ev, s);
    screen_event_push(ev);
}

void screen_event_display_png(const char *s, double x, double y) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_DISPLAY_PNG);
    screen_event_copy_string(ev, s);
    ev->payload.bd.d1 = x;
    ev->payload.bd.d2 = y;
    screen_event_push(ev);
}

void screen_event_display_surface(void *surface, double x, double y) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_DISPLAY_SURFACE);
    ev->buf = surface;
    ev->payload.d.d1 = x;
    ev->payload.d.d2 = y;
    screen_event_push(ev);
}

void screen_event_display_surface_region(void *surface, double left, double top, double width, double height, double x, double y) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_DISPLAY_SURFACE_REGION);
    ev->buf = surface;
    ev->payload.d.d1 = left;
    ev->payload.d.d2 = top;
    ev->payload.d.d3 = width;
    ev->payload.d.d4 = height;
    ev->payload.d.d5 = x;
    ev->payload.d.d6 = y;
    screen_event_push(ev);
}

void screen_event_surface_free(void *surface) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_SURFACE_FREE);
    ev->buf = surface;
    screen_event_push(ev);
}

void screen_event_surface_get_extents(void *surface) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_SURFACE_GET_EXTENTS);
    ev->buf = surface;
    screen_event_push(ev);
}

void screen_event_context_free(void *screen_context) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_CONTEXT_FREE);
    ev->buf = screen_context;
    screen_event_push(ev);
}

void screen_event_context_new(void *target) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_CONTEXT_NEW);
    ev->buf = target;
    screen_event_push(ev);
}

void screen_event_context_get_current(void) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_CONTEXT_GET_CURRENT);
    screen_event_push(ev);
}

void screen_event_context_set(void *screen_context) {
    text_state_forget();
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_CONTEXT_SET);
    ev->buf = screen_context;
    screen_event_push(ev);
}

void screen_event_context_set_primary(void) {
    text_state_forget();
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_CONTEXT_SET_PRIMARY);
    screen_event_push(ev);
}

void screen_event_peek(int x, int y, int w, int h) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_PEEK);
    ev->payload.bi.i1 = x;
    ev->payload.bi.i2 = y;
    ev->payload.bi.i3 = w;
    ev->payload.bi.i4 = h;
    screen_event_push(ev);
}

void screen_event_poke(int x, int y, int w, int h, unsigned char *buf) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_POKE);
    size_t nb = w * h;
    ev->payload.bd.nb = nb;
    ev->buf = malloc(nb);
    memcpy(ev->buf, buf, nb);
    ev->payload.bi.i1 = x;
    ev->payload.bi.i2 = y;
    ev->payload.bi.i3 = w;
    ev->payload.bi.i4 = h;
    screen_event_push(ev);
}

void screen_event_rotate(double r) {
    text_now.known = false;
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_ROTATE);
    ev->payload.d.d1 = r;
    screen_event_push(ev);
}

void screen_event_translate(double x, double y) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_TRANSLATE);
    ev->payload.d.d1 = x;
    ev->payload.d.d2 = y;
    screen_event_push(ev);
}

void screen_event_set_operator(int i) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_SET_OPERATOR);
    ev->payload.i.i1 = i;
    screen_event_push(ev);
}

void screen_event_current_point() {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_CURRENT_POINT);
    screen_event_push(ev);
}

void screen_event_gamma(double g) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_GAMMA);
    ev->payload.d.d1 = g;
    screen_event_push(ev);
}

void screen_event_brightness(int b) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_BRIGHTNESS);
    ev->payload.i.i1 = b;
    screen_event_push(ev);
}

void screen_event_contrast(int c) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_CONTRAST);
    ev->payload.i.i1 = c;
    screen_event_push(ev);
}

void screen_event_invert(int i) {
    struct screen_event_data *ev = screen_event_new(SCREEN_EVENT_INVERT);
    ev->payload.i.i1 = i;
    screen_event_push(ev);
}

// assumption: Q is locked
void screen_events_emergency_clear() {
    while (screen_q_busy) {
        pthread_cond_wait(&screen_q_idle, &screen_q_lock);
    }
    for (struct screen_event_data &ev : screen_q) {
        screen_event_release(&ev);
    }
    screen_q[0].type = SCREEN_EVENT_CLEAR;
    screen_q[1].type = SCREEN_EVENT_LEVEL;
    screen_q[1].payload.i.i1 = 15;
    screen_q[2].type = SCREEN_EVENT_RECT;
    screen_q[2].payload.d.d1 = 1;
    screen_q[2].payload.d.d2 = 1;
    screen_q[2].payload.d.d3 = 62;
    screen_q[2].payload.d.d4 = 126;
    screen_q[3].type = SCREEN_EVENT_UPDATE;
    screen_q[4].type = SCREEN_EVENT_UPDATE;
    screen_q[5].type = SCREEN_EVENT_UPDATE;
    screen_q[6].type = SCREEN_EVENT_UPDATE;
    screen_q[7].type = SCREEN_EVENT_UPDATE;

    screen_q_wr = 8;
    screen_q_rd = 0;
    screen_q_next = 8;
    frame.last_length = 0;
    frame.repeats = false;
    frame.held = false;
    frame_begin();
}
