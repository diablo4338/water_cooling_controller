#include "buzzer_fsm.h"

#define PHASE_GRACE_US 250000LL

/* Called with the phase lock held. Never release the sleep interlock on
 * uncertain hardware state. Recovery retries only LOW, never playback. */
static bool silence(buzzer_fsm_t *fsm) {
    const buzzer_io_t *io = fsm->io;
    bool stopped = !io->armed() || io->stop();
    if (!io->level(false) || !stopped) {
        fsm->state = BUZZER_FSM_FAULT;
        return false;
    }
    fsm->state = BUZZER_FSM_IDLE;
    fsm->pattern = BUZZER_PATTERN_NONE;
    fsm->phase_on = false;
    fsm->repeats_left = 0;
    fsm->phase_deadline_us = 0;
    fsm->last_end_us = io->now();
    return true;
}

bool buzzer_fsm_init(buzzer_fsm_t *fsm, const buzzer_io_t *io) {
    if (!fsm || !io || fsm->io) return false;
    if (io->prepare && !io->prepare(fsm)) return false;
    fsm->io = io;
    io->lock();
    bool ok = silence(fsm);
    io->unlock();
    return ok;
}

buzzer_fsm_state_t buzzer_fsm_state(const buzzer_fsm_t *fsm) {
    if (!fsm->io) return BUZZER_FSM_FAULT;
    fsm->io->lock();
    buzzer_fsm_state_t state = fsm->state;
    fsm->io->unlock();
    return state;
}

static bool start_phase(buzzer_fsm_t *fsm, bool high) {
    const buzzer_io_t *io = fsm->io;
    uint64_t delay_us = (high ? fsm->on_ms : fsm->off_ms) * 1000ULL;
    if (!delay_us) delay_us = 1000;
    fsm->phase_on = high;
    if (io->level(high)) {
        fsm->phase_deadline_us = io->now() + delay_us;
        if (io->arm(delay_us)) return true;
    }
    silence(fsm);
    return false;
}

bool buzzer_try_play(buzzer_fsm_t *fsm, const buzzer_fsm_config_t *config,
                     buzzer_pattern_t pattern, int64_t source_us) {
    const buzzer_io_t *io = fsm->io;
    if (!io || !config || !config->enabled) return false;
    uint16_t on_ms;
    uint16_t off_ms = 0;
    uint8_t repeats = 1;
    switch (pattern) {
        case BUZZER_PATTERN_NORMAL: on_ms = config->button_ms; break;
        case BUZZER_PATTERN_LOW_BATTERY: on_ms = config->combined_ms; break;
        case BUZZER_PATTERN_WARNING: on_ms = config->low_ms; break;
        case BUZZER_PATTERN_ERROR:
            on_ms = config->error_on_ms;
            off_ms = config->error_off_ms;
            repeats = config->error_repeats;
            break;
        default: return false;
    }
    if (!on_ms || !repeats) return false;

    io->lock();
    /* A queued measurement from a previous idle interval cannot start
     * playback, even when overflow delivery reorders the source events. */
    bool accepted = false;
    if (fsm->state == BUZZER_FSM_IDLE && source_us > fsm->last_end_us) {
        fsm->state = BUZZER_FSM_BEEPING;
        ++fsm->operation_id;
        fsm->pattern = pattern;
        fsm->on_ms = on_ms;
        fsm->off_ms = off_ms;
        fsm->repeats_left = repeats;
        accepted = start_phase(fsm, true);
    }
    io->unlock();
    return accepted;
}

static void advance_phase(buzzer_fsm_t *fsm) {
    if (fsm->phase_on && --fsm->repeats_left == 0) {
        silence(fsm);
    } else {
        start_phase(fsm, !fsm->phase_on);
    }
}

void buzzer_timer_elapsed(buzzer_fsm_t *fsm) {
    const buzzer_io_t *io = fsm->io;
    io->lock();
    /* One-shot expiry is a wakeup, not an instruction to advance. A stale
     * callback cannot consume a newer, still armed or unexpired phase. */
    if (fsm->state == BUZZER_FSM_BEEPING && !io->armed() &&
        io->now() >= fsm->phase_deadline_us) {
        advance_phase(fsm);
    }
    io->unlock();
}

void buzzer_check_deadline(buzzer_fsm_t *fsm) {
    const buzzer_io_t *io = fsm->io;
    if (!io) return;
    io->lock();
    if (fsm->state == BUZZER_FSM_FAULT) {
        silence(fsm);
    } else if (fsm->state == BUZZER_FSM_BEEPING &&
               io->now() >= fsm->phase_deadline_us + PHASE_GRACE_US) {
        /* Recover a missed callback without cutting short later pulses. */
        if (!io->armed() || io->stop()) advance_phase(fsm);
        else silence(fsm);
    }
    io->unlock();
}
