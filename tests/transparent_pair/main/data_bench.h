#pragma once
#include "willos/runtime/runtime.h"
extern const will_apply_entry_t kernel_data_methods[1];
/* Console app task only; actions are posted to the single runtime owner.
 * Return false for unrecognized commands. No direct user-page access. */
bool kernel_data_command(will_runtime_t *rt,unsigned id,const char *cmd);
