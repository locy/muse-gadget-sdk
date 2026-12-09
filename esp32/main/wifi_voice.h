#pragma once
// MeowKit 語音 Wi-Fi（CONFIG_MEOWKIT_WIFI_VOICE）：wifi.list / scan / switch / forget
#include <stdbool.h>
#include <stdint.h>
#include "cJSON.h"
#ifdef __cplusplus
extern "C" {
#endif
void wifi_voice_register(cJSON *commands);
bool wifi_voice_handles(const char *command);
cJSON *wifi_voice_handle(const char *command, const cJSON *params, const char *request_id, uint64_t gen);
#ifdef __cplusplus
}
#endif
