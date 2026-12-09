// ⚠️ 未經實體硬體測試：MeowKit 的 NFC 是選配擴充模組（ST25R3916-AQWT），開發機沒有安裝，
//    只驗證過「晶片不在時回報錯誤、不當機」。預設關閉（CONFIG_MEOWKIT_NFC=n）。
// ⚠️ NOT TESTED ON HARDWARE: the NFC board is an optional add-on that the development unit lacks.
//    Only the "chip absent" path was exercised. Off by default (CONFIG_MEOWKIT_NFC=n).
#pragma once
// MeowKit-S3 的 ST25R3916（原版，非 3916B）NFC 讀卡驅動：只做 NFC-A 106 kbps 讀卡器。
// I2C 0x50 掛在板子的共用 bus（board_meowkit_s3.c 的 meowkit_i2c_bus()）；IRQ 腳沒接，輪詢 IRQ 暫存器。
// 暫存器值參考 ST RFAL（ST SLA0052），只抽取用到的設定，非整包移植。
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "driver/i2c_master.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// 由 components/muse/boards/board_meowkit_s3.c 提供；板子尚未初始化時回 NULL
i2c_master_bus_handle_t meowkit_i2c_bus(void);

// 驅動自己的錯誤碼（其餘是 I2C 驅動回的 esp_err_t）
#define ST25_ERR_NO_CARD 0x7A01     // 沒有卡片回應
#define ST25_ERR_COLLISION 0x7A02   // 多張卡碰撞
#define ST25_ERR_PROTOCOL 0x7A03    // CRC／parity／framing 錯誤或回應格式不對（卡片移動中常見）
#define ST25_ERR_NO_NDEF 0x7A04     // 不是 NDEF 格式或沒有 NDEF message

typedef struct {
    uint8_t uid[10];
    uint8_t uid_len;    // 4、7 或 10
    uint8_t atqa[2];    // 收到的順序（LSB 先）
    uint8_t sak;
} st25_nfca_t;

// 加入 I2C 裝置並讀 IC_IDENTITY（不改晶片狀態以外的設定）。id 為原始暫存器值
esp_err_t st25_probe(uint8_t *id);
// 除錯：列出 bus 上有回應的 7-bit 位址（" 0x19 0x34 ..."）
void st25_scan_bus(char *out, size_t cap);
// 完整初始化：停止殘留 TX/RX、SET_DEFAULT、振盪器、量 VDD、類比設定、穩壓器、板子 IO 設定。
// 原廠流程：最多重試 5 次。vdd_mv 可為 NULL
esp_err_t st25_init(uint16_t *vdd_mv);
// 切到 NFC-A 106 kbps 輪詢模式並開 RF 場（含 5 ms guard time）
esp_err_t st25_field_on(void);
// 關 RF 場（TX/RX off）
void st25_field_off(void);
// 關場並關振盪器（低功耗）
void st25_power_down(void);

// WUPA → 防碰撞 cascade 1-3 → SELECT。沒卡回 ST25_ERR_NO_CARD；多張卡碰撞回 ST25_ERR_COLLISION
esp_err_t st25_nfca_activate(st25_nfca_t *out);
// Type 2（NTAG/Ultralight）READ 0x30：從 page 起讀 16 bytes
esp_err_t st25_t2t_read(uint8_t page, uint8_t out[16]);
// 從 page 4 起找 TLV 0x03，把 NDEF message 讀進 buf。沒有 NDEF 回 ST25_ERR_NO_NDEF
esp_err_t st25_t2t_read_ndef(uint8_t *buf, size_t cap, size_t *msg_len);

// NDEF record 回呼：kind='T'（文字，lang 為語言碼）或 'U'（URI，已補前綴）；text 不保證以 0 結尾
typedef void (*st25_ndef_cb)(char kind, const char *lang, const char *text, size_t len, void *ctx);
// 解析 NDEF message，只回報 Well-known 'T' 與 'U'；回傳解析到的 record 總數，格式錯誤回 -1
int st25_ndef_parse(const uint8_t *msg, size_t len, st25_ndef_cb cb, void *ctx);

#ifdef __cplusplus
}
#endif
