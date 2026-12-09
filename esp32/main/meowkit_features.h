#pragma once
// MeowKit 功能開關：say_poll / say_direct / gestures，存 microSD，立刻生效
#include <stdbool.h>
#include "cJSON.h"
#ifdef __cplusplus
extern "C" {
#endif
bool mk_feature(const char *name);
/* 開關改變時呼叫（say_server 用來開關 :8080） */
void mk_feature_on_change(void (*apply)(const char *name, bool on));
void mk_features_register(cJSON *commands);
cJSON *mk_features_command(const cJSON *params);
bool mk_features_console(const char *line);
#ifdef __cplusplus
}
#endif
