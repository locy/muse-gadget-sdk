#pragma once
#include "esp_err.h"
#include "esp_lcd_types.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* LovyanGFX 的 ST7789（MeowKit 參數）包成 esp_lcd panel／panel_io，橫向 320x240。
 * 呼叫前 CS 必須已拉低、RST 已放開（PCA9557 處理）。 */
esp_err_t meowkit_lgfx_new(esp_lcd_panel_handle_t *panel, esp_lcd_panel_io_handle_t *io);
void meowkit_lgfx_sleep(bool sleep);

#ifdef __cplusplus
}
#endif
