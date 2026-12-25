#ifndef FOCOM_MOUSE_QUEUE_H
#define FOCOM_MOUSE_QUEUE_H

#include <stdint.h>

/* Positions are absolute in the game's reference space. The caller serializes
 * access. Motion may coalesce between button transitions, never across them. */
typedef struct {
    int32_t x, y, wheel;
    unsigned buttons;
    int transition;
} focom_mouse_point;

enum { FOCOM_MOUSE_CAPACITY = 32, FOCOM_WHEEL_STEP = 120 };
typedef struct {
    focom_mouse_point points[FOCOM_MOUSE_CAPACITY];
    unsigned head, count;
    int32_t x, y;
    unsigned buttons;
    int confirming;
    unsigned latched_buttons;
    int32_t wheel_remainder;
} focom_mouse_queue;

static inline void focom_mouse_cancel(focom_mouse_queue* q) {
    q->head = q->count = q->buttons = 0;
    /* A confirmation already owed to the guest must survive focus loss. */
    q->wheel_remainder = 0;
}

static inline void focom_mouse_append(focom_mouse_queue* q, focom_mouse_point point) {
    unsigned next = (q->head + q->count) % FOCOM_MOUSE_CAPACITY;
    unsigned last = (next + FOCOM_MOUSE_CAPACITY - 1) % FOCOM_MOUSE_CAPACITY;
    if (q->count == FOCOM_MOUSE_CAPACITY ||
        (q->count && !point.transition && !q->points[last].transition)) {
        /* On overflow always preserve the newest button state. */
        point.wheel += q->points[last].wheel;
        q->points[last] = point;
    } else {
        q->points[next] = point;
        ++q->count;
    }
}

static inline void focom_mouse_push(focom_mouse_queue* q, int32_t x, int32_t y,
                                    int32_t wheel, unsigned buttons) {
    focom_mouse_point last = {q->x, q->y, 0, q->buttons, 0};
    if (q->count) last = q->points[(q->head + q->count - 1) % FOCOM_MOUSE_CAPACITY];
    int moved = x != last.x || y != last.y;
    /* The guest divides each poll by DIPROP_GRANULARITY using integer
     * division. Carry high-resolution wheel fractions across polls. */
    int64_t total = (int64_t)wheel + q->wheel_remainder;
    q->wheel_remainder = (int32_t)(total % FOCOM_WHEEL_STEP);
    wheel = (int32_t)(total - q->wheel_remainder);
    if (moved && (last.buttons & ~buttons)) {
        /* The release message may carry the last part of the drag. */
        focom_mouse_append(q, (focom_mouse_point){x, y, 0, last.buttons, 0});
    }
    if (moved || wheel || buttons != last.buttons)
        focom_mouse_append(q, (focom_mouse_point){x, y, wheel, buttons, buttons != last.buttons});
}

/* sub_006794F0 always reads at least twice. At 006795F2 it compares
 * every subsequent sample with the FIRST button state. A transition
 * between those reads can trap the guest in the loop holding mach_lock.
 * Even an idle or button-only sample therefore needs its own confirmation. */
static inline focom_mouse_point focom_mouse_poll(focom_mouse_queue* q,
                                                const focom_mouse_point* replay) {
    if (q->confirming) {
        q->confirming = 0;
        return (focom_mouse_point){0, 0, 0, q->latched_buttons, 0};
    }
    focom_mouse_point result = {0, 0, 0, q->buttons, 0};
    if (replay) {
        result = *replay;
    } else if (q->count) {
        result = q->points[q->head];
        q->head = (q->head + 1) % FOCOM_MOUSE_CAPACITY;
        --q->count;
        int32_t x = result.x, y = result.y;
        result.x -= q->x;
        result.y -= q->y;
        q->x = x;
        q->y = y;
        q->buttons = result.buttons;
    }
    q->latched_buttons = result.buttons;
    q->confirming = 1;
    return result;
}

#endif
