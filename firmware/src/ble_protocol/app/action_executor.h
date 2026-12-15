#ifndef ACTION_EXECUTOR_H
#define ACTION_EXECUTOR_H

#include <stdbool.h>
#include <stddef.h>

#include "runtime_commands.h"
#include "buzzer_fsm.h"

extern const buzzer_io_t buzzer_io;

bool action_executor_init(void);
bool action_executor_submit(const runtime_command_t *command);
bool action_executor_restoring(void);
size_t action_executor_pending(void);

#endif
