// ⚠️ 未經實體硬體測試：MeowKit 的 NFC 是選配擴充模組（ST25R3916-AQWT），開發機沒有安裝，
//    只驗證過「晶片不在時回報錯誤、不當機」。預設關閉（CONFIG_MEOWKIT_NFC=n）。
// ⚠️ NOT TESTED ON HARDWARE: the NFC board is an optional add-on that the development unit lacks.
//    Only the "chip absent" path was exercised. Off by default (CONFIG_MEOWKIT_NFC=n).
#pragma once
// MeowKit NFC 讀卡指令（CONFIG_MEOWKIT_NFC）：nfc.scan，介面同 ir_commands.h
#include <stdbool.h>
#include <stdint.h>
#include "cJSON.h"
#ifdef __cplusplus
extern "C" {
#endif
// 開機時呼叫一次：建 worker task（PSRAM stack），等板子 I2C 就緒後印 IC_IDENTITY
void nfc_commands_start(void);
void nfc_commands_register(cJSON *commands);
bool nfc_commands_handles(const char *command);
cJSON *nfc_commands_handle(const char *command, const cJSON *params, const char *request_id,
                           uint64_t session_generation);
// 序列埠 console：">nfc" 或 ">nfc=<秒>"，結果印成 "@nfc {json}"。不是這個指令回 false
bool nfc_commands_console(const char *line);
#ifdef __cplusplus
}
#endif
