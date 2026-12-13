#ifndef BUZZER_FSM_H
#define BUZZER_FSM_H

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    BUZZER_FSM_IDLE,
    BUZZER_FSM_BEEPING,
    BUZZER_FSM_FAULT, /* LOW or timer quiescence not yet confirmed */
} buzzer_fsm_state_t;

typedef enum {
    BUZZER_PATTERN_NONE,
    BUZZER_PATTERN_NORMAL,
    BUZZER_PATTERN_LOW_BATTERY,
    BUZZER_PATTERN_WARNING,
    BUZZER_PATTERN_ERROR,
} buzzer_pattern_t;

typedef struct {
    bool enabled;
    uint16_t threshold_mv;
    uint16_t low_delay_s;
    uint16_t button_ms;
    uint16_t low_ms;
    uint16_t combined_ms;
    uint16_t error_on_ms;
    uint16_t error_off_ms;
    uint8_t error_repeats;
} buzzer_fsm_config_t;

/* Short, nonblocking primitives. Only the owner calls these. */
typedef struct {
    bool (*prepare)(void *owner);
    void (*lock)(void);
    void (*unlock)(void);
    int64_t (*now)(void);
    bool (*level)(bool high);
    bool (*arm)(uint64_t delay_us);
    bool (*stop)(void);
    bool (*armed)(void);
} buzzer_io_t;

typedef struct {
    const buzzer_io_t *io;
    buzzer_fsm_state_t state;
    buzzer_pattern_t pattern;
    uint32_t operation_id;
    bool phase_on;
    uint8_t repeats_left;
    uint16_t on_ms;
    uint16_t off_ms;
    int64_t phase_deadline_us;
    int64_t last_end_us;
} buzzer_fsm_t;

bool buzzer_fsm_init(buzzer_fsm_t *fsm, const buzzer_io_t *io);
buzzer_fsm_state_t buzzer_fsm_state(const buzzer_fsm_t *fsm);
bool buzzer_try_play(buzzer_fsm_t *fsm, const buzzer_fsm_config_t *config,
                     buzzer_pattern_t pattern, int64_t source_us);
void buzzer_timer_elapsed(buzzer_fsm_t *fsm);
void buzzer_check_deadline(buzzer_fsm_t *fsm);

#endif
