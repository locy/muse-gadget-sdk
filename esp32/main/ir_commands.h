#pragma once
// MeowKit 紅外線指令（CONFIG_MEOWKIT_IR）：ir.learn / ir.send / ir.list / ir.delete，介面同 ble_commands.h
#include <stdbool.h>
#include <stdint.h>
#include "cJSON.h"
#ifdef __cplusplus
extern "C" {
#endif
void ir_commands_register(cJSON *commands);
/* 本機發送學過的訊號（計時器用），不回報結果 */
bool ir_commands_send_local(const char *name);
bool ir_commands_handles(const char *command);
cJSON *ir_commands_handle(const char *command, const cJSON *params, const char *request_id,
                          uint64_t session_generation);
#ifdef __cplusplus
}
#endif
