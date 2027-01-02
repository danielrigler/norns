#include <float.h>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#include "../clock.h"
#include "../events.h"

#include "clock_scheduler.h"

#define CLOCK_SCHEDULER_MIN_WAIT 0.0001
#define CLOCK_SCHEDULER_MAX_WAIT 0.005
#define CLOCK_SCHEDULER_IDLE_WAIT 1.0
#define CLOCK_SCHEDULER_MARGIN 0.000025

typedef enum {
    CLOCK_SCHEDULER_EVENT_SYNC,
    CLOCK_SCHEDULER_EVENT_SLEEP,
} clock_scheduler_event_type_t;

typedef struct {
    clock_scheduler_event_type_t type;
    bool ready;
    int thread_id;

    double sync_beat;
    double sync_beat_offset;
    double sync_clock_beat;

    double sleep_time;
    double sleep_clock_time;
} clock_scheduler_event_t;

static pthread_t clock_scheduler_tick_thread;
static volatile bool clock_scheduler_thread_stop = false;

static clock_scheduler_event_t clock_scheduler_events[NUM_CLOCK_SCHEDULER_EVENTS];
static int clock_scheduler_num_events = 0;
static pthread_mutex_t clock_scheduler_events_lock;
static int clock_scheduler_timer = -1;
static double clock_scheduler_wake_time = 0;

static void clock_scheduler_post_clock_resume_event(int thread_id, double value) {
    union event_data *ev = event_data_new(EVENT_CLOCK_RESUME);
    ev->clock_resume.thread_id = thread_id;
    ev->clock_resume.value = value;
    event_post(ev);
}

static double clock_scheduler_next_clock_beat(double clock_beat, double sync_beat, double sync_beat_offset) {
    double next_beat;

    next_beat = ceil((clock_beat + FLT_EPSILON) / sync_beat) * sync_beat;
    next_beat = next_beat + sync_beat_offset;

    while (next_beat < (clock_beat + FLT_EPSILON)) {
        next_beat += sync_beat;
    }

    return fmax(next_beat, 0);
}

#ifdef NORNS_TEST
// expose boundary math for testing only.
double clock_scheduler_test_next_clock_beat(double clock_beat, double sync_beat, double sync_beat_offset) {
    return clock_scheduler_next_clock_beat(clock_beat, sync_beat, sync_beat_offset);
}
#endif

static clock_scheduler_event_t *clock_scheduler_find_event(int thread_id) {
    int result = -1;

    for (int i = 0; i < clock_scheduler_num_events; i++) {
        if (clock_scheduler_events[i].thread_id == thread_id) {
            result = i;
            break;
        }

        // if an event for the given thread_id was not found,
        // return the index for the first available event
        if (clock_scheduler_events[i].thread_id == -1 && result < 0) {
            result = i;
        }
    }

    if (result < 0 && clock_scheduler_num_events < NUM_CLOCK_SCHEDULER_EVENTS) {
        result = clock_scheduler_num_events++;
    }

    if (result > -1) {
        return &clock_scheduler_events[result];
    }

    return NULL;
}

static void clock_scheduler_set_timer(double seconds) {
    const int64_t ns = (int64_t)(seconds * 1000000000.0) + 1;
    struct itimerspec ts = {};
    ts.it_value.tv_sec = ns / 1000000000;
    ts.it_value.tv_nsec = ns % 1000000000;
    timerfd_settime(clock_scheduler_timer, 0, &ts, NULL);
}

static double clock_scheduler_max_wait() {
    return clock_get_source() == CLOCK_SOURCE_INTERNAL ? CLOCK_SCHEDULER_IDLE_WAIT : CLOCK_SCHEDULER_MAX_WAIT;
}

static void clock_scheduler_wake_in(double clock_time, double time_left) {
    const double wait = fmax(fmin(clock_scheduler_max_wait(), time_left + CLOCK_SCHEDULER_MARGIN), CLOCK_SCHEDULER_MIN_WAIT);
    if (clock_time + wait < clock_scheduler_wake_time) {
        clock_scheduler_wake_time = clock_time + wait;
        clock_scheduler_set_timer(wait);
    }
}

static double clock_scheduler_sync_time_left(const clock_scheduler_event_t *event, double clock_beat) {
    return (event->sync_clock_beat - clock_beat) * 60.0 / clock_get_tempo();
}

static void *clock_scheduler_tick_thread_run(void *p) {
    (void)p;
    clock_scheduler_event_t *event;

    pthread_mutex_lock(&clock_scheduler_events_lock);

    while (!clock_scheduler_thread_stop) {
        const double clock_time = clock_get_system_time();
        const double clock_beat = clock_get_beats();
        double sleep_left = DBL_MAX;
        const clock_scheduler_event_t *next_sync = NULL;

        for (int i = 0; i < clock_scheduler_num_events; i++) {
            event = &clock_scheduler_events[i];

            if (!event->ready) {
                continue;
            }
            if (event->type == CLOCK_SCHEDULER_EVENT_SYNC) {
                if (clock_beat > event->sync_clock_beat) {
                    clock_scheduler_post_clock_resume_event(event->thread_id, clock_beat);
                    event->ready = false;
                } else if (next_sync == NULL || event->sync_clock_beat < next_sync->sync_clock_beat) {
                    next_sync = event;
                }
            } else {
                if (clock_time >= event->sleep_clock_time) {
                    clock_scheduler_post_clock_resume_event(event->thread_id, clock_time);
                    event->ready = false;
                } else {
                    sleep_left = fmin(sleep_left, event->sleep_clock_time - clock_time);
                }
            }
        }

        clock_scheduler_wake_time = DBL_MAX;
        if (next_sync != NULL) {
            sleep_left = fmin(sleep_left, clock_scheduler_sync_time_left(next_sync, clock_beat));
        }
        if (sleep_left != DBL_MAX) {
            clock_scheduler_wake_in(clock_time, sleep_left);
        } else {
            clock_scheduler_set_timer(CLOCK_SCHEDULER_IDLE_WAIT);
        }

        pthread_mutex_unlock(&clock_scheduler_events_lock);
        uint64_t expired;
        if (read(clock_scheduler_timer, &expired, sizeof(expired)) < 0) {
            usleep((useconds_t)(CLOCK_SCHEDULER_MIN_WAIT * 1000000));
        }
        pthread_mutex_lock(&clock_scheduler_events_lock);
    }

    pthread_mutex_unlock(&clock_scheduler_events_lock);

    return NULL;
}

void clock_scheduler_init() {
    pthread_mutex_init(&clock_scheduler_events_lock, NULL);

    if (clock_scheduler_timer < 0) {
        clock_scheduler_timer = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
    }

    for (int i = 0; i < NUM_CLOCK_SCHEDULER_EVENTS; i++) {
        clock_scheduler_events[i].ready = false;
        clock_scheduler_events[i].thread_id = -1;
    }
    clock_scheduler_num_events = 0;

    clock_scheduler_start();
}

void clock_scheduler_start() {
    pthread_attr_t attr;

    pthread_attr_init(&attr);
    pthread_create(&clock_scheduler_tick_thread, &attr, &clock_scheduler_tick_thread_run, NULL);
    pthread_setname_np(clock_scheduler_tick_thread, "clock_sched_tick");
    pthread_attr_destroy(&attr);
}

void clock_scheduler_stop() {
    pthread_mutex_lock(&clock_scheduler_events_lock);
    clock_scheduler_thread_stop = true;
    clock_scheduler_set_timer(0);
    pthread_mutex_unlock(&clock_scheduler_events_lock);
}

void clock_scheduler_wake() {
    pthread_mutex_lock(&clock_scheduler_events_lock);
    clock_scheduler_set_timer(0);
    pthread_mutex_unlock(&clock_scheduler_events_lock);
}

void clock_scheduler_join() {
    if (clock_scheduler_tick_thread) {
        pthread_join(clock_scheduler_tick_thread, NULL);
    }
    clock_scheduler_tick_thread = 0;
    clock_scheduler_thread_stop = false;
}

bool clock_scheduler_schedule_sync(int thread_id, double sync_beat, double sync_beat_offset) {
    pthread_mutex_lock(&clock_scheduler_events_lock);

    double clock_beat = clock_get_beats();
    clock_scheduler_event_t *event = clock_scheduler_find_event(thread_id);

    if (event != NULL) {
        if (event->thread_id == thread_id) {
            event->ready = true;
            event->sync_beat = sync_beat;
            event->sync_beat_offset = sync_beat_offset;

            // count from the stored sync_clock_beat when syncing the same coroutine
            if (event->type == CLOCK_SCHEDULER_EVENT_SYNC) {
                event->sync_clock_beat = clock_scheduler_next_clock_beat(event->sync_clock_beat, sync_beat, sync_beat_offset);
            } else {
                event->sync_clock_beat = clock_scheduler_next_clock_beat(clock_beat, sync_beat, sync_beat_offset);
                event->type = CLOCK_SCHEDULER_EVENT_SYNC;
            }
        } else {
            event->thread_id = thread_id;
            event->ready = true;
            event->sync_beat = sync_beat;
            event->sync_clock_beat = clock_scheduler_next_clock_beat(clock_beat, sync_beat, sync_beat_offset);
            event->type = CLOCK_SCHEDULER_EVENT_SYNC;
        }

        clock_scheduler_wake_in(clock_get_system_time(), clock_scheduler_sync_time_left(event, clock_beat));
        pthread_mutex_unlock(&clock_scheduler_events_lock);
        return true;
    }

    pthread_mutex_unlock(&clock_scheduler_events_lock);
    return false;
}

bool clock_scheduler_schedule_sleep(int thread_id, double seconds) {
    pthread_mutex_lock(&clock_scheduler_events_lock);

    double clock_time = clock_get_system_time();
    clock_scheduler_event_t *event = clock_scheduler_find_event(thread_id);

    if (event != NULL) {
        event->ready = true;
        event->thread_id = thread_id;
        event->sleep_time = seconds;
        event->sleep_clock_time = clock_time + seconds;
        event->type = CLOCK_SCHEDULER_EVENT_SLEEP;

        clock_scheduler_wake_in(clock_time, seconds);
        pthread_mutex_unlock(&clock_scheduler_events_lock);
        return true;
    }

    pthread_mutex_unlock(&clock_scheduler_events_lock);
    return false;
}

void clock_scheduler_clear(int thread_id) {
    pthread_mutex_lock(&clock_scheduler_events_lock);

    for (int i = 0; i < clock_scheduler_num_events; i++) {
        if (clock_scheduler_events[i].thread_id == thread_id) {
            clock_scheduler_events[i].ready = false;
            clock_scheduler_events[i].thread_id = -1;
        }
    }

    pthread_mutex_unlock(&clock_scheduler_events_lock);
}

void clock_scheduler_clear_all() {
    pthread_mutex_lock(&clock_scheduler_events_lock);

    for (int i = 0; i < NUM_CLOCK_SCHEDULER_EVENTS; i++) {
        clock_scheduler_events[i].ready = false;
        clock_scheduler_events[i].thread_id = -1;
    }
    clock_scheduler_num_events = 0;

    pthread_mutex_unlock(&clock_scheduler_events_lock);
}

void clock_scheduler_reschedule_sync_events() {
    clock_scheduler_event_t *event;

    pthread_mutex_lock(&clock_scheduler_events_lock);

    double clock_beat = clock_get_beats();

    for (int i = 0; i < clock_scheduler_num_events; i++) {
        event = &clock_scheduler_events[i];

        if (event->ready && event->type == CLOCK_SCHEDULER_EVENT_SYNC) {
            event->sync_clock_beat = clock_scheduler_next_clock_beat(clock_beat, event->sync_beat, event->sync_beat_offset);
        }
    }

    clock_scheduler_set_timer(0);
    pthread_mutex_unlock(&clock_scheduler_events_lock);
}

void clock_scheduler_reset_sync_events() {
    clock_scheduler_event_t *event;

    pthread_mutex_lock(&clock_scheduler_events_lock);

    for (int i = 0; i < clock_scheduler_num_events; i++) {
        event = &clock_scheduler_events[i];

        if (event->ready && event->type == CLOCK_SCHEDULER_EVENT_SYNC) {
            event->sync_clock_beat = 0;
        }
    }

    clock_scheduler_set_timer(0);
    pthread_mutex_unlock(&clock_scheduler_events_lock);
}
