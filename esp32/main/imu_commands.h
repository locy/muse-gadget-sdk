#pragma once
// MeowKit 六軸指令（CONFIG_MEOWKIT_IMU）：motion.read，介面同 ir_commands.h
#include <stdbool.h>
#include <stdint.h>
#include "cJSON.h"
#ifdef __cplusplus
extern "C" {
#endif
void imu_commands_register(cJSON *commands);
bool imu_commands_handles(const char *command);
cJSON *imu_commands_handle(const char *command, const cJSON *params, const char *request_id,
                           uint64_t session_generation);
/* 開機呼叫：六軸常駐（翻面靜音、搖一搖重播） */
void imu_commands_start(void);
/* 序列埠 >imu；不是這個指令回 false */
bool imu_console_command(const char *line);
#ifdef __cplusplus
}
#endif
