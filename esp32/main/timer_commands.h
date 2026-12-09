#pragma once
// MeowKit 計時器（CONFIG_MEOWKIT_TIMER）：timer.set / timer.list / timer.cancel
#include <stdbool.h>
#include "cJSON.h"
#ifdef __cplusplus
extern "C" {
#endif
void timer_commands_start(void);
void timer_commands_register(cJSON *commands);
bool timer_commands_handles(const char *command);
cJSON *timer_commands_handle(const char *command, const cJSON *params);
#ifdef __cplusplus
}
#endif
