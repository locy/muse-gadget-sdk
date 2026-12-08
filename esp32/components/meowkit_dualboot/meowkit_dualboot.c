/*
 * MeowKit-S3 雙開機支援（Muse 在 ota_1）：
 * 1. NVS 全部導到 muse_nvs，FeralCat／xiaozhi 共用的 nvs 不讀不寫不清（同 wxm_boot_mgr.c 做法）
 * 2. B 鍵長按 → 開機分割區設回 ota_0（FeralCat）並重開
 * ponytail: B 鍵用輪詢，第一次 nvs_flash_init 時順便起 task，不另掛 app_main hook
 */
#include <stdbool.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

#if CONFIG_NVS_ENCRYPTION
#error "MeowKit mounts muse_nvs in plaintext; NVS encryption isn't supported"
#endif

#define MUSE_NVS_PART "muse_nvs"

static const char *TAG = "meowkit";

esp_err_t __real_nvs_flash_init_partition(const char *partition_label);
esp_err_t __real_nvs_open_from_partition(const char *part_name, const char *name,
                                         nvs_open_mode_t open_mode, nvs_handle_t *out_handle);

static void back_to_ota0(void)
{
    const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_APP,
                                                        ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
    if (!p) {
        ESP_LOGE(TAG, "ota_0 not found");
        return;
    }
    esp_err_t err = esp_ota_set_boot_partition(p);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set boot ota_0 failed: %s", esp_err_to_name(err));
        return;
    }
    ESP_LOGW(TAG, "B held: rebooting to ota_0");
    esp_restart();
}

static void back_key_task(void *arg)
{
    (void)arg;
    const gpio_num_t pin = (gpio_num_t)CONFIG_MEOWKIT_BACK_GPIO;
    const gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << pin,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    ESP_ERROR_CHECK_WITHOUT_ABORT(gpio_config(&cfg));
    int held_ms = 0;
    int last = -1;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(50));
        // 每輪重設輸入＋上拉：腳位若被其他模組改走也能拿回來
        gpio_input_enable(pin);
        gpio_pullup_en(pin);
        const int level = gpio_get_level(pin);
        if (level != last) {
            ESP_LOGI(TAG, "GPIO%d level=%d", pin, level);  // 診斷：B 鍵實際電位
            last = level;
        }
        held_ms = level == 0 ? held_ms + 50 : 0;  // 低電位 = 按下
        if (held_ms >= CONFIG_MEOWKIT_BACK_HOLD_MS) {
            back_to_ota0();
            held_ms = 0;
        }
    }
}

static void start_back_key_once(void)
{
    static bool started;
    if (started) {
        return;
    }
    started = true;
    if (xTaskCreate(back_key_task, "meowkit_back", 2560, NULL, 2, NULL) != pdPASS) {
        ESP_LOGE(TAG, "back key task create failed");
        return;
    }
    ESP_LOGI(TAG, "isolated %s active; hold GPIO%d %d ms to return to ota_0",
             MUSE_NVS_PART, CONFIG_MEOWKIT_BACK_GPIO, CONFIG_MEOWKIT_BACK_HOLD_MS);
}

esp_err_t __wrap_nvs_flash_init_partition(const char *partition_label)
{
    if (!partition_label || strcmp(partition_label, NVS_DEFAULT_PART_NAME) == 0) {
        partition_label = MUSE_NVS_PART;
        start_back_key_once();
    }
    return __real_nvs_flash_init_partition(partition_label);
}

esp_err_t __wrap_nvs_flash_init(void)
{
    return __wrap_nvs_flash_init_partition(NULL);
}

esp_err_t __wrap_nvs_flash_erase(void)
{
    ESP_LOGW(TAG, "erasing %s only (shared nvs untouched)", MUSE_NVS_PART);
    return nvs_flash_erase_partition(MUSE_NVS_PART);
}

esp_err_t __wrap_nvs_open_from_partition(const char *part_name, const char *name,
                                         nvs_open_mode_t open_mode, nvs_handle_t *out_handle)
{
    if (!part_name || strcmp(part_name, NVS_DEFAULT_PART_NAME) == 0) {
        part_name = MUSE_NVS_PART;
    }
    return __real_nvs_open_from_partition(part_name, name, open_mode, out_handle);
}

esp_err_t __wrap_nvs_open(const char *name, nvs_open_mode_t open_mode, nvs_handle_t *out_handle)
{
    return __real_nvs_open_from_partition(MUSE_NVS_PART, name, open_mode, out_handle);
}
