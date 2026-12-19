#ifndef PAIR_BUTTON_H
#define PAIR_BUTTON_H

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    PAIR_BUTTON_NONE,
    PAIR_BUTTON_WINDOW,
    PAIR_BUTTON_REPAIR,
    PAIR_BUTTON_FACTORY_RESET,
} pair_button_action_t;

typedef struct {
    bool active;
    bool releasing;
    int64_t pressed_us;
    int64_t released_us;
} pair_button_t;

/* A latched falling edge preserves short taps across sleep. Classify once,
 * using the start of the stable release on the dispatcher clock. */
static inline pair_button_action_t pair_button_step(pair_button_t *button,
        bool edge, bool down, int64_t now_us) {
    if (!button->active) {
        if (!edge && !down) return PAIR_BUTTON_NONE;
        button->active = true;
        button->pressed_us = now_us;
    }
    if (down) {
        button->releasing = false;
        return PAIR_BUTTON_NONE;
    }
    if (!button->releasing) {
        button->releasing = true;
        button->released_us = now_us;
    }
    if (now_us - button->released_us < 30000LL) return PAIR_BUTTON_NONE;

    int64_t held_us = button->released_us - button->pressed_us;
    *button = (pair_button_t){0};
    if (held_us >= 10000000LL) return PAIR_BUTTON_FACTORY_RESET;
    if (held_us >= 5000000LL) return PAIR_BUTTON_REPAIR;
    return PAIR_BUTTON_WINDOW;
}

#endif
