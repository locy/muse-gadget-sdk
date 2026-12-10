/*
 * MeowKit-S3：ESP32-S3 N16R8，2.0" 320x240 ST7789（SPI，CS／RST 在 PCA9557 上），
 * ES8311 喇叭（功放 NS4150B 由 PCA9557 IO3 開關）、ES7210 麥克風、AXP173 電源。
 * 按鍵：A＝GPIO6（說話）、搖桿上 GPIO12／下 GPIO18（選單）；B＝GPIO4 由
 * components/meowkit_dualboot 處理（長按切回 ota_0）。
 *
 * 腳位與初始化照 xiaozhi-esp32 main/boards/meowkit-s3（已在實機驗證），
 * 版面照 board_vn_s3_183.c。螢幕走 LovyanGFX（components/meowkit_lgfx）：
 * IDF 內建 esp_lcd_st7789 在這塊板背光亮但全黑。
 * ponytail: 觸控（FT6336）、電量（AXP173 ADC）先不接，有需要再加。
 */
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "driver/ledc.h"
#include "esp_check.h"
#include "esp_codec_dev_defaults.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_log.h"
#include "esp_lv_adapter.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "muse_audio.h"
#include "muse_board.h"
#include "muse_audio_dma.h"
#include "muse_mem.h"

#if CONFIG_MUSE_CJK_FONT_SD
#include "driver/sdmmc_host.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include <stdio.h>
#include <sys/stat.h>
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include <sys/time.h>
#include <time.h>
#include "led_strip.h"
#include "muse_state.h"
#include "muse_clock.h"
#include "muse_settings.h"
#include "muse_ui.h"
#include "muse_voice.h"

/* Muse 的字幕／標籤以 LV_FONT_DECLARE(muse_font_cjk_16)（extern const）引用這個字型，
 * 並在第一次用到時「複製」整個 struct。這裡定義成可寫的，在 display_start 尾端
 * （LVGL 已 init、UI 尚未建）從 SD 填進來。
 * ponytail: const／非 const 宣告不一致是刻意的：其他 TU 只透過 extern 讀，不會被常數折疊。 */
lv_font_t muse_font_cjk_16;

#define SD_CLK GPIO_NUM_47
#define SD_CMD GPIO_NUM_48
#define SD_D0 GPIO_NUM_21
/* 先找 Noto 20px 4bpp（平滑），沒有再用 Unifont 16px 點陣 */
static const char *const s_cjk_paths[] = { "/sdcard/muse/noto20.bin", "/sdcard/muse/cjk16.bin" };
#endif

/* components/meowkit_lgfx（C++，WHOLE_ARCHIVE 連入） */
esp_err_t meowkit_lgfx_new(esp_lcd_panel_handle_t *panel, esp_lcd_panel_io_handle_t *io);
void meowkit_lgfx_sleep(bool sleep);
void meowkit_lgfx_splash(const char *text);

static const char *TAG = "board";

#define LCD_H_RES 320
#define LCD_V_RES 240
#define LCD_BL GPIO_NUM_42      /* 低電位亮 */
#define DRAW_BUF_LINES 16

#define I2C_SDA GPIO_NUM_1      /* AXP173、PCA9557、ES8311、ES7210、FT6336 */
#define I2C_SCL GPIO_NUM_2
#define AXP173_ADDR 0x34
#define PCA9557_ADDR 0x19
#define ES7210_ADDR 0x82        /* 8-bit 寫法，同 xiaozhi */

#define IOEXP_LCD_RST 0
#define IOEXP_LCD_CS 1          /* 低電位選取 */
#define IOEXP_PA_EN 3           /* 高電位開功放 */
#define IOEXP_TOUCH_RST 6

#define I2S_MCLK GPIO_NUM_15
#define I2S_BCLK GPIO_NUM_14
#define I2S_WS GPIO_NUM_13
#define I2S_DOUT GPIO_NUM_16
#define I2S_DIN GPIO_NUM_3

#define TALK_GPIO GPIO_NUM_6    /* A */
#define UP_GPIO GPIO_NUM_12     /* 搖桿上：音量 +10% */
#define DOWN_GPIO GPIO_NUM_18   /* 搖桿下：音量 -10% */
#define LEFT_GPIO GPIO_NUM_17   /* 搖桿左 */
#define RIGHT_GPIO GPIO_NUM_8   /* 搖桿右 */
#define B_GPIO GPIO_NUM_4       /* B：短按＝aux（觸控板子上是螢幕開關）；長按 3 秒由 meowkit_dualboot 切回 FeralCat */
#define B_TAP_US 1000000        /* 放開前按住不到 1 秒才算短按 */
#define FT6336_ADDR 0x38        /* 觸控 */
#define PCF8563_ADDR 0x51       /* RTC：跟原廠／FeralCat 一樣存本地時間 */
#define RTC_DEFAULT_OFFSET_MIN (8 * 60)   /* 手機沒設時區時：Asia/Taipei */
#define LED_GPIO GPIO_NUM_38    /* WS2812B-2020 單顆 */
#define RTC_SAVE_US (3600LL * 1000000)
#define TIME_VALID 1767225600   /* 2026-01-01：比這早＝還沒對時 */

static i2c_master_bus_handle_t s_i2c;
static i2c_master_dev_handle_t s_axp, s_pca;
static uint8_t s_pca_out;
static esp_lcd_panel_io_handle_t s_io;
static esp_lcd_panel_handle_t s_panel;
static muse_gpio_button_t s_talk, s_up, s_down, s_left, s_right, s_b;
static int64_t s_b_down_us;
static i2c_master_dev_handle_t s_tp, s_rtc;
static led_strip_handle_t s_led;
static int s_led_mode = -1;
static void rtc_load(void);
void meowkit_joystick_side(int dir) __attribute__((weak));

static esp_err_t reg_write(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t val)
{
    const uint8_t buf[2] = { reg, val };
    return i2c_master_transmit(dev, buf, sizeof(buf), 100);
}

static esp_err_t reg_read(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t *val)
{
    return i2c_master_transmit_receive(dev, &reg, 1, val, 1, 100);
}

static esp_err_t pca_set(int bit, int level)
{
    s_pca_out = (s_pca_out & ~(1u << bit)) | ((level ? 1u : 0u) << bit);
    return reg_write(s_pca, 0x01, s_pca_out);
}

static esp_err_t add_dev(uint8_t addr, i2c_master_dev_handle_t *out)
{
    const i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = addr,
        .scl_speed_hz = 400000,
    };
    return i2c_master_bus_add_device(s_i2c, &cfg, out);
}

/* AXP173：DCDC1／LDO2／LDO3／LDO4 供整板，要最先開。全設 3.3V。 */
static esp_err_t axp173_init(void)
{
    ESP_RETURN_ON_ERROR(add_dev(AXP173_ADDR, &s_axp), TAG, "axp173");
    uint8_t v;
    ESP_RETURN_ON_ERROR(reg_read(s_axp, 0x26, &v), TAG, "axp173 read");
    ESP_RETURN_ON_ERROR(reg_write(s_axp, 0x26, (v & 0x80) | 104), TAG, "DCDC1");
    ESP_RETURN_ON_ERROR(reg_read(s_axp, 0x27, &v), TAG, "axp173 read");
    ESP_RETURN_ON_ERROR(reg_write(s_axp, 0x27, (v & 0x80) | 104), TAG, "LDO4");
    ESP_RETURN_ON_ERROR(reg_write(s_axp, 0x28, 0xFF), TAG, "LDO2/3");
    ESP_RETURN_ON_ERROR(reg_read(s_axp, 0x12, &v), TAG, "axp173 read");
    ESP_RETURN_ON_ERROR(reg_write(s_axp, 0x12, v | 0x0F), TAG, "power on");
    /* ADC：電池電壓（bit7）、電池電流（bit6），read_power 要用 */
    ESP_RETURN_ON_ERROR(reg_read(s_axp, 0x82, &v), TAG, "axp173 read");
    ESP_RETURN_ON_ERROR(reg_write(s_axp, 0x82, v | 0xC0), TAG, "ADC");
    vTaskDelay(pdMS_TO_TICKS(20));
    return ESP_OK;
}

/* PCA9557：CS 高、RST 低、功放關 → 放開 RST → 等面板 → 選取 LCD */
static esp_err_t pca9557_init(void)
{
    ESP_RETURN_ON_ERROR(add_dev(PCA9557_ADDR, &s_pca), TAG, "pca9557");
    s_pca_out = 1u << IOEXP_LCD_CS;
    ESP_RETURN_ON_ERROR(reg_write(s_pca, 0x01, s_pca_out), TAG, "pca out");
    const uint8_t outputs = (1u << IOEXP_LCD_RST) | (1u << IOEXP_LCD_CS) | (1u << IOEXP_PA_EN) | (1u << IOEXP_TOUCH_RST);
    ESP_RETURN_ON_ERROR(reg_write(s_pca, 0x03, (uint8_t)~outputs), TAG, "pca dir");
    vTaskDelay(pdMS_TO_TICKS(20));
    ESP_RETURN_ON_ERROR(pca_set(IOEXP_LCD_RST, 1), TAG, "lcd rst");
    ESP_RETURN_ON_ERROR(pca_set(IOEXP_TOUCH_RST, 1), TAG, "touch rst");
    vTaskDelay(pdMS_TO_TICKS(120));
    return pca_set(IOEXP_LCD_CS, 0);
}

static esp_err_t init(void)
{
    const i2c_master_bus_config_t i2c_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = I2C_SDA,
        .scl_io_num = I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&i2c_cfg, &s_i2c), TAG, "i2c");
    ESP_RETURN_ON_ERROR(axp173_init(), TAG, "pmu");
    ESP_RETURN_ON_ERROR(pca9557_init(), TAG, "io expander");
    /* FT6336：RST 已由 pca9557_init 放開；關自動休眠（原廠 touch.hpp）。失敗只是沒有觸控 */
    if (add_dev(FT6336_ADDR, &s_tp) != ESP_OK || reg_write(s_tp, 0xFE, 0x07) != ESP_OK) {
        ESP_LOGW(TAG, "FT6336 touch not responding");
    }
    rtc_load();
    ESP_RETURN_ON_ERROR(muse_gpio_button_init(&s_talk, TALK_GPIO), TAG, "talk button");
    ESP_RETURN_ON_ERROR(muse_gpio_button_init(&s_up, UP_GPIO), TAG, "joystick up");
    ESP_RETURN_ON_ERROR(muse_gpio_button_init(&s_down, DOWN_GPIO), TAG, "joystick down");
    ESP_RETURN_ON_ERROR(muse_gpio_button_init(&s_left, LEFT_GPIO), TAG, "joystick left");
    ESP_RETURN_ON_ERROR(muse_gpio_button_init(&s_right, RIGHT_GPIO), TAG, "joystick right");
    return muse_gpio_button_init(&s_b, B_GPIO);
}

/* ---- PCF8563：跟原廠／FeralCat 一樣存本地時間。開機時 Muse 時鐘還沒對時就由它設定；
 * 之後每小時把 Muse 時鐘（手機同步的時間與時區）寫回 ---- */
static int from_bcd(uint8_t v) { return (v >> 4) * 10 + (v & 0x0F); }
static uint8_t to_bcd(int v) { return (uint8_t)((v / 10) << 4 | v % 10); }

/* Muse 的 UTC 偏移（分鐘）；手機沒設過（0）就當台灣 +8。
 * ponytail: 真的在 UTC+0 的使用者會被當成 +8，要支援再加旗標 */
static int16_t clock_offset_min(void)
{
    int64_t ms;
    int16_t off;
    uint8_t fl;
    muse_clock_get(&ms, &off, &fl);
    return off ? off : RTC_DEFAULT_OFFSET_MIN;
}

static void rtc_load(void)
{
    uint8_t reg = 0x02, b[7];
    if (add_dev(PCF8563_ADDR, &s_rtc) != ESP_OK
        || i2c_master_transmit_receive(s_rtc, &reg, 1, b, sizeof(b), 50) != ESP_OK) {
        ESP_LOGW(TAG, "PCF8563 RTC not responding");
        s_rtc = NULL;
        return;
    }
    if (b[0] & 0x80) {   /* VL：掉過電，時間不可信 */
        ESP_LOGW(TAG, "RTC lost power; set the time from the Muse app");
        return;
    }
    struct tm t = {
        .tm_sec = from_bcd(b[0] & 0x7F), .tm_min = from_bcd(b[1] & 0x7F), .tm_hour = from_bcd(b[2] & 0x3F),
        .tm_mday = from_bcd(b[3] & 0x3F), .tm_mon = from_bcd(b[5] & 0x1F) - 1, .tm_year = from_bcd(b[6]) + 100,
    };
    struct tm probe;
    if (muse_clock_local(&probe)) {
        return;   /* 軟體重開：Muse 時鐘還有效，不用 RTC 覆蓋 */
    }
    int16_t off = clock_offset_min();
    time_t utc = mktime(&t) - off * 60;   /* 開機時尚未設 TZ，mktime 當 UTC 算 */
    if (utc < TIME_VALID) {
        return;
    }
    muse_clock_set((int64_t)utc * 1000, true, off, false, 0, false);
    ESP_LOGI(TAG, "clock from RTC: %04d-%02d-%02d %02d:%02d:%02d (UTC%+d min)", t.tm_year + 1900, t.tm_mon + 1,
             t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec, off);
}

/* 把 Muse 時鐘的本地時間寫進 RTC（序列埠 >clock= 設完時間後也會呼叫） */
void meowkit_rtc_save_now(void)
{
    struct tm t;
    if (!s_rtc || !muse_clock_local(&t)) {
        return;
    }
    uint8_t b[8] = { 0x02, to_bcd(t.tm_sec), to_bcd(t.tm_min), to_bcd(t.tm_hour), to_bcd(t.tm_mday),
                     (uint8_t)t.tm_wday, to_bcd(t.tm_mon + 1), to_bcd(t.tm_year % 100) };
    if (i2c_master_transmit(s_rtc, b, sizeof(b), 50) == ESP_OK) {
        ESP_LOGI(TAG, "RTC set to %04d-%02d-%02d %02d:%02d:%02d", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
                 t.tm_hour, t.tm_min, t.tm_sec);
    }
}

static void rtc_save_hourly(void)
{
    static int64_t s_next_us = 600LL * 1000000;   /* 開機 10 分鐘後第一次 */
    int64_t now_us = esp_timer_get_time();
    if (now_us >= s_next_us) {
        s_next_us = now_us + RTC_SAVE_US;
        meowkit_rtc_save_now();
    }
}

/* ---- WS2812：跟著 Muse 狀態亮燈；第一次要亮才建立 RMT 通道 ---- */
static void led_update(void)
{
    muse_mode_t m = muse_state_mode(NULL);
    if ((int)m == s_led_mode) {
        return;
    }
    static const uint8_t kRgb[MUSE_MODE_COUNT][3] = {
        [MUSE_MODE_LISTENING] = { 0, 24, 0 },    /* 綠：聽取中 */
        [MUSE_MODE_THINKING] = { 0, 0, 28 },     /* 藍：思考中 */
        [MUSE_MODE_SPEAKING] = { 0, 14, 18 },    /* 青：說話中 */
        [MUSE_MODE_ERROR] = { 28, 0, 0 },        /* 紅：錯誤 */
    };
    const uint8_t *c = (unsigned)m < MUSE_MODE_COUNT ? kRgb[m] : kRgb[MUSE_MODE_IDLE];
    bool on = c[0] || c[1] || c[2];
    if (!s_led && on) {
        const led_strip_config_t sc = {
            .strip_gpio_num = LED_GPIO, .max_leds = 1, .led_model = LED_MODEL_WS2812,
            .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB,
        };
        const led_strip_rmt_config_t rc = { .clk_src = RMT_CLK_SRC_DEFAULT, .resolution_hz = 10 * 1000 * 1000 };
        if (led_strip_new_rmt_device(&sc, &rc, &s_led) != ESP_OK) {
            s_led = NULL;
            s_led_mode = m;   /* 失敗就不再試 */
            return;
        }
    }
    s_led_mode = m;
    if (!s_led) {
        return;
    }
    if (on) {
        led_strip_set_pixel(s_led, 0, c[0], c[1], c[2]);
        led_strip_refresh(s_led);
    } else {
        led_strip_clear(s_led);
    }
}

/* FT6336 → LVGL。面板原生直向 240x320，畫面橫放：XY 對調、X 反向（原廠 CTP_HORIZON） */
static void touch_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    uint8_t reg = 0x02, b[5];
    data->state = LV_INDEV_STATE_RELEASED;
    if (!s_tp || i2c_master_transmit_receive(s_tp, &reg, 1, b, sizeof(b), 50) != ESP_OK || !(b[0] & 0x0F)) {
        return;
    }
    int raw_x = ((b[1] & 0x0F) << 8) | b[2];
    int raw_y = ((b[3] & 0x0F) << 8) | b[4];
    int x = LCD_H_RES - raw_y, y = raw_x;
    data->point.x = x < 0 ? 0 : x >= LCD_H_RES ? LCD_H_RES - 1 : x;
    data->point.y = y < 0 ? 0 : y >= LCD_V_RES ? LCD_V_RES - 1 : y;
    data->state = LV_INDEV_STATE_PRESSED;
}

#if CONFIG_MUSE_CJK_FONT_SD
static esp_err_t sd_mount(void)
{
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = SDMMC_FREQ_DEFAULT;
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 1;
    slot.clk = SD_CLK;
    slot.cmd = SD_CMD;
    slot.d0 = SD_D0;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
    const esp_vfs_fat_sdmmc_mount_config_t mount = {
        .format_if_mount_failed = false,   /* 絕不格式化使用者的卡 */
        .max_files = 4,
        .allocation_unit_size = 16 * 1024,
    };
    sdmmc_card_t *card;
    return esp_vfs_fat_sdmmc_mount("/sdcard", &host, &slot, &mount, &card);
}

/* 整檔讀進 PSRAM 再建字型（lv_binfont 逐塊讀 SD 要 14 秒，整檔讀約 1 秒）。
 * 失敗就退回 unscii（中文顯示成方塊，但不會當）。 */
static lv_font_t *cjk_font_read(const char *path)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        return NULL;
    }
    lv_font_t *font = NULL;
    struct stat st;
    uint8_t *buf = NULL;
    if (fstat(fileno(fp), &st) == 0 && st.st_size > 0) {
        buf = heap_caps_malloc(st.st_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (buf && fread(buf, 1, st.st_size, fp) == (size_t)st.st_size
        && esp_lv_adapter_lock(-1) == ESP_OK) {
        font = lv_binfont_create_from_buffer(buf, st.st_size);   /* 會複製成自己的結構 */
        esp_lv_adapter_unlock();
    }
    fclose(fp);
    heap_caps_free(buf);
    return font;
}

static void cjk_font_load(void)
{
    /* 熱重開後 SD 偶發 ESP_ERR_TIMEOUT（slot clk 設不進去），隔一下再試通常就好；失敗的掛載會自行清理。
     * ponytail: 最多 3 次、各隔 300 ms，最壞多拖 0.6 秒 */
    esp_err_t err = ESP_FAIL;
    for (int try = 0; try < 3 && err != ESP_OK; try++) {
        if (try) {
            ESP_LOGW(TAG, "microSD mount retry %d (%s)", try, esp_err_to_name(err));
            vTaskDelay(pdMS_TO_TICKS(300));
        }
        err = sd_mount();
    }
    lv_font_t *f = NULL;
    const char *path = NULL;
    if (err == ESP_OK) {
        for (size_t i = 0; !f && i < sizeof(s_cjk_paths) / sizeof(s_cjk_paths[0]); i++) {
            path = s_cjk_paths[i];
            f = cjk_font_read(path);
        }
    } else {
        ESP_LOGW(TAG, "microSD mount failed: %s", esp_err_to_name(err));
    }
    if (f) {
        muse_font_cjk_16 = *f;
        ESP_LOGI(TAG, "CJK font loaded from %s (line height %d)", path, (int)f->line_height);
    } else {
        muse_font_cjk_16 = lv_font_unscii_16;
        ESP_LOGW(TAG, "CJK font not loaded; captions show CJK as boxes");
    }
}
#endif

static lv_display_t *display_start(lv_indev_t **touch)
{
    (void)touch;
    const ledc_timer_config_t bl_timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = 20000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    const ledc_channel_config_t bl_ch = {
        .gpio_num = LCD_BL,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .timer_sel = LEDC_TIMER_0,
        .duty = 0,
        .flags.output_invert = 1,   /* 低電位亮：duty 0 = 暗 */
    };
    if (ledc_timer_config(&bl_timer) != ESP_OK || ledc_channel_config(&bl_ch) != ESP_OK) {
        return NULL;
    }
    if (meowkit_lgfx_new(&s_panel, &s_io) != ESP_OK) {
        return NULL;
    }
    /* 一開機就亮螢幕給提示，LVGL 第一幀會蓋掉 */
    meowkit_lgfx_splash("Muse starting...");
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 1023 * 80 / 100);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);

    esp_lv_adapter_config_t adapter_cfg = ESP_LV_ADAPTER_DEFAULT_CONFIG();
    adapter_cfg.task_core_id = MUSE_UI_CORE;
    adapter_cfg.task_priority = MUSE_UI_PRIORITY;
    if (esp_lv_adapter_init(&adapter_cfg) != ESP_OK) {
        return NULL;
    }
#if CONFIG_MUSE_CJK_FONT_SD
    /* lv_init 之後、LVGL task 開始畫之前：字型要在 UI 建立前備妥，且不跟 LVGL 搶螢幕 */
    meowkit_lgfx_splash("Loading font...");
    cjk_font_load();
#endif
    const esp_lv_adapter_display_config_t disp_cfg = {
        .panel = s_panel,
        .panel_io = s_io,
        .profile = {
            .interface = ESP_LV_ADAPTER_PANEL_IF_OTHER,
            .rotation = ESP_LV_ADAPTER_ROTATE_0,
            .hor_res = LCD_H_RES,
            .ver_res = LCD_V_RES,
            .buffer_height = DRAW_BUF_LINES,
            .use_psram = false,
            .require_double_buffer = true,
        },
        .tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE,
    };
    lv_display_t *disp = esp_lv_adapter_register_display(&disp_cfg);
    if (!disp || esp_lv_adapter_start() != ESP_OK) {
        return NULL;
    }
    *touch = NULL;
    if (s_tp && esp_lv_adapter_lock(-1) == ESP_OK) {
        lv_indev_t *indev = lv_indev_create();
        lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
        lv_indev_set_display(indev, disp);
        lv_indev_set_read_cb(indev, touch_read_cb);
        esp_lv_adapter_unlock();
        *touch = indev;
    }
    return disp;
}

static bool display_lock(int timeout_ms)
{
    return esp_lv_adapter_lock(timeout_ms) == ESP_OK;
}

static void set_brightness(int pct)
{
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, pct * 1023 / 100);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

static void panel_sleep(bool sleep)
{
    meowkit_lgfx_sleep(sleep);
}

/* ES8311 出、ES7210 入，同一組雙工 I2S，MCLK 在 GPIO15 */
static esp_err_t audio_init(esp_codec_dev_handle_t *spk, esp_codec_dev_handle_t *mic)
{
    i2s_chan_handle_t tx, rx;
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    /* 3 × 160 frames（每方向 30 ms），不用 ESP-IDF 預設的 6 × 240：codec 的 DMA 需求由約 12.5 KB 降到約 4 KB，
     * 內部 RAM 很緊的這塊板子開機才不會 "audio unavailable"，也少常駐 8 KB 給 Muse 連線（muse_audio_dma.h）。
     * ponytail: 緩衝變淺，播放時 CPU 被擋超過 30 ms 會爆音；有爆音再調回 4 × 240。 */
    chan_cfg.dma_desc_num = MUSE_AUDIO_DMA_LIVE_DESC;
    chan_cfg.dma_frame_num = MUSE_AUDIO_DMA_LIVE_FRAMES;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &tx, &rx), TAG, "i2s channel");
    const i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(MUSE_AUDIO_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_MCLK,
            .bclk = I2S_BCLK,
            .ws = I2S_WS,
            .dout = I2S_DOUT,
            .din = I2S_DIN,
        },
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(tx, &std_cfg), TAG, "i2s tx");
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(rx, &std_cfg), TAG, "i2s rx");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(tx), TAG, "i2s tx on");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(rx), TAG, "i2s rx on");

    audio_codec_i2s_cfg_t i2s_cfg = { .port = I2S_NUM_0, .rx_handle = rx, .tx_handle = tx };
    const audio_codec_data_if_t *data_if = audio_codec_new_i2s_data(&i2s_cfg);
    audio_codec_i2c_cfg_t dac_i2c = { .port = I2C_NUM_0, .addr = ES8311_CODEC_DEFAULT_ADDR, .bus_handle = s_i2c };
    audio_codec_i2c_cfg_t adc_i2c = { .port = I2C_NUM_0, .addr = ES7210_ADDR, .bus_handle = s_i2c };
    const audio_codec_ctrl_if_t *dac_ctrl = audio_codec_new_i2c_ctrl(&dac_i2c);
    const audio_codec_ctrl_if_t *adc_ctrl = audio_codec_new_i2c_ctrl(&adc_i2c);
    const audio_codec_gpio_if_t *gpio_if = audio_codec_new_gpio();
    ESP_RETURN_ON_FALSE(data_if && dac_ctrl && adc_ctrl && gpio_if, ESP_ERR_NO_MEM, TAG, "codec interfaces");

    es8311_codec_cfg_t dac_cfg = {
        .ctrl_if = dac_ctrl,
        .gpio_if = gpio_if,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC,
        .pa_pin = -1,               /* 功放在 PCA9557，由 audio_power 開關 */
        .use_mclk = true,
        .hw_gain = { .pa_voltage = 5.0, .codec_dac_voltage = 3.3 },
    };
    const audio_codec_if_t *dac = es8311_codec_new(&dac_cfg);
    ESP_RETURN_ON_FALSE(dac, ESP_FAIL, TAG, "ES8311 not responding");
    es7210_codec_cfg_t adc_cfg = {
        .ctrl_if = adc_ctrl,
        .mic_selected = ES7210_SEL_MIC1 | ES7210_SEL_MIC2,
    };
    const audio_codec_if_t *adc = es7210_codec_new(&adc_cfg);
    ESP_RETURN_ON_FALSE(adc, ESP_FAIL, TAG, "ES7210 not responding");

    esp_codec_dev_cfg_t out_cfg = { .dev_type = ESP_CODEC_DEV_TYPE_OUT, .codec_if = dac, .data_if = data_if };
    esp_codec_dev_cfg_t in_cfg = { .dev_type = ESP_CODEC_DEV_TYPE_IN, .codec_if = adc, .data_if = data_if };
    *spk = esp_codec_dev_new(&out_cfg);
    *mic = esp_codec_dev_new(&in_cfg);
    /* muse_audio 開機時直接 open codec，只有休眠喚醒（open_locked）才呼叫 audio_power(true)；
     * 插 USB 不會休眠，所以功放在這裡先開，否則語音回覆有在播卻沒聲音 */
    pca_set(IOEXP_PA_EN, 1);
    return *spk && *mic ? ESP_OK : ESP_FAIL;
}

static void audio_power(bool on)
{
    if (pca_set(IOEXP_PA_EN, on) != ESP_OK) {
        ESP_LOGW(TAG, "PA %s failed", on ? "on" : "off");
    }
}

static unsigned poll_buttons(void)
{
    led_update();
    unsigned ev = muse_gpio_button_poll(&s_talk);
    /* 觸控板子用觸控設定頁、沒有按鍵選單：搖桿上／下改成調音量（同 xiaozhi），每格 10% */
    int step = (muse_gpio_button_poll(&s_up) & MUSE_BTN_TALK_PRESS ? 10 : 0)
             - (muse_gpio_button_poll(&s_down) & MUSE_BTN_TALK_PRESS ? 10 : 0);
    if (step) {
        int v = muse_settings_volume() + step;
        v = v < 0 ? 0 : v > 100 ? 100 : v;
        muse_settings_set_volume(v);   /* 存 NVS 並通知 muse_audio 套用 */
        /* 往上推就開喇叭（同原廠滑動調音量），否則開關關著時怎麼推都沒聲音 */
        if (step > 0 && !muse_settings_speaker_on()) muse_settings_set_speaker_on(true);
        muse_ui_show_volume_hint(v);
        muse_voice_request_chirp();
    }
    /* 搖桿左／右：main/imu_commands.c 在畫面顯示角度／方位（沒編進來就照送方向鍵） */
    if (muse_gpio_button_poll(&s_left) & MUSE_BTN_TALK_PRESS) {
        if (meowkit_joystick_side) meowkit_joystick_side(-1); else ev |= MUSE_BTN_LEFT;
        muse_state_poke();
    }
    if (muse_gpio_button_poll(&s_right) & MUSE_BTN_TALK_PRESS) {
        if (meowkit_joystick_side) meowkit_joystick_side(1); else ev |= MUSE_BTN_RIGHT;
        muse_state_poke();
    }
    unsigned b = muse_gpio_button_poll(&s_b);
    int64_t now = esp_timer_get_time();
    if (b & MUSE_BTN_TALK_PRESS) {
        s_b_down_us = now;
    }
    if ((b & MUSE_BTN_TALK_RELEASE) && s_b_down_us && now - s_b_down_us < B_TAP_US) {
        ev |= MUSE_BTN_AUX_PRESS | MUSE_BTN_AUX_RELEASE;   /* 短按：放開時一次送出 */
    }
    if (b & MUSE_BTN_TALK_RELEASE) {
        s_b_down_us = 0;
    }
    return ev;
}

/* SAFE 模式：背光關（低電位亮，所以拉高） */
static void safe_display_off(void)
{
    muse_board_pin_hold(LCD_BL, 1);
}

static bool safe_key(void)
{
    return muse_gpio_safe_key(TALK_GPIO, true);
}

/* AXP173 電池／USB 狀態，暫存器照原廠 src/bsp/power/AXP173.cpp。
 * ponytail: 電量用電壓分段估算（同原廠 getBatLevel），充電中電壓偏高會高估；要準再用庫侖計 0xB0-0xB7 */
static int battery_pct_from_mv(int mv)
{
    static const int kMv[] = { 3200, 3500, 3700, 3900, 4100, 4200 };
    static const int kPct[] = { 0, 20, 40, 70, 90, 100 };
    if (mv <= kMv[0]) {
        return 0;
    }
    for (int i = 1; i < 6; i++) {
        if (mv <= kMv[i]) {
            return kPct[i - 1] + (mv - kMv[i - 1]) * (kPct[i] - kPct[i - 1]) / (kMv[i] - kMv[i - 1]);
        }
    }
    return 100;
}

static esp_err_t read_power(muse_power_t *out)
{
    uint8_t st, chg, hi, lo;
    ESP_RETURN_ON_ERROR(reg_read(s_axp, 0x00, &st), TAG, "axp status");
    ESP_RETURN_ON_ERROR(reg_read(s_axp, 0x01, &chg), TAG, "axp charge");
    bool battery = chg & 0x20;                 /* REG01 bit5：電池存在 */
    out->usb = st & 0xA0;                      /* REG00 bit7 ACIN／bit5 VBUS */
    out->charging = battery && (chg & 0x40);   /* REG01 bit6：充電中 */
    out->charge_done = false;
    out->battery_pct = -1;
    out->battery_mv = 0;
    if (battery && reg_read(s_axp, 0x78, &hi) == ESP_OK && reg_read(s_axp, 0x79, &lo) == ESP_OK) {
        out->battery_mv = ((hi << 4) | (lo & 0x0F)) * 11 / 10;   /* 12 bit，1.1 mV/LSB */
        out->battery_pct = battery_pct_from_mv(out->battery_mv);
    }
    rtc_save_hourly();   /* read_power 本來就定期被呼叫，順便 */
    static uint16_t s_last = 0xFFFF;   /* USB／充電／電池有變化才印，電量每 10% 印一次 */
    uint16_t key = (st & 0xA0) | (chg & 0x60) | (out->battery_pct / 10 & 0x0F) << 8;
    if (key != s_last) {
        s_last = key;
        ESP_LOGI(TAG, "power: REG00 0x%02x REG01 0x%02x, usb %d, charging %d, battery %d mV %d%%",
                 st, chg, out->usb, out->charging, out->battery_mv, out->battery_pct);
    }
    return ESP_OK;
}

static esp_err_t power_off(void)
{
    uint8_t v;
    ESP_RETURN_ON_ERROR(reg_read(s_axp, 0x32, &v), TAG, "axp read");
    ESP_RETURN_ON_ERROR(reg_write(s_axp, 0x32, v | 0x80), TAG, "power off");   /* REG32 bit7：關機 */
    vTaskDelay(pdMS_TO_TICKS(1000));
    return ESP_FAIL;   /* 插著 USB 時 AXP173 不會斷電 */
}

static const muse_board_t s_board = {
    .name = "MeowKit-S3",
    .width = LCD_H_RES,
    .height = LCD_V_RES,
    .round = false,
    .touch = true,
    .diagonal_in = 2.0f,
    .talk_button = "A",
    .aux_button = "B",
    .wake_button = "A",
    .talk_hint = { LV_ALIGN_BOTTOM_LEFT, 8, -8 },
    .aux_hint = { LV_ALIGN_BOTTOM_RIGHT, -8, -8 },
    .frame_ms = 40,
    .init = init,
    .display_start = display_start,
    .display_lock = display_lock,
    .display_unlock = esp_lv_adapter_unlock,
    .set_brightness = set_brightness,
    .safe_display_off = safe_display_off,
    .panel_sleep = panel_sleep,
    .audio_init = audio_init,
    .i2s_dma_desc = MUSE_AUDIO_DMA_LIVE_DESC,   /* audio_init 建的 channel，同上 */
    .i2s_dma_frames = MUSE_AUDIO_DMA_LIVE_FRAMES,
    .audio_power = audio_power,
    .mic_slot = 0,
    .poll_buttons = poll_buttons,
    .safe_key = safe_key,
    .read_power = read_power,
    .charged = MUSE_CHARGED_PERCENT,   /* AXP173 沒有充飽旗標，用百分比 */
    .power_off = power_off,
    .power_off_battery_only = true,
    .battery_shutdown_mv = 3300,
};

/* 給 main/ 其他 I2C 裝置共用同一條 bus；init 前回 NULL */
i2c_master_bus_handle_t meowkit_i2c_bus(void);
i2c_master_bus_handle_t meowkit_i2c_bus(void)
{
    return s_i2c;
}

/* >audio 診斷：讀 PCA9557 輸出／方向、ES8311 主要暫存器（電源、DAC 靜音 0x31、音量 0x32） */
void meowkit_audio_diag(void);
void meowkit_audio_diag(void)
{
    uint8_t out = 0, dir = 0;
    esp_err_t e1 = reg_read(s_pca, 0x01, &out), e2 = reg_read(s_pca, 0x03, &dir);
    printf("@audio pca out=0x%02x dir=0x%02x (cache 0x%02x) pa=%d err=%d/%d\n", out, dir, s_pca_out,
           (out >> IOEXP_PA_EN) & 1, e1, e2);
    i2c_master_dev_handle_t es;
    if (add_dev(ES8311_CODEC_DEFAULT_ADDR >> 1, &es) != ESP_OK) return;
    static const uint8_t regs[] = { 0x00, 0x01, 0x02, 0x09, 0x0A, 0x0D, 0x0E, 0x12, 0x13, 0x14, 0x31, 0x32, 0x37, 0xFD };
    printf("@audio es8311");
    for (size_t i = 0; i < sizeof(regs); i++) {
        uint8_t v = 0;
        printf(" %02x=%s%02x", regs[i], reg_read(es, regs[i], &v) == ESP_OK ? "" : "!", v);
    }
    printf("\n");
    i2c_master_bus_rm_device(es);
}

const muse_board_t *muse_board_get(void)
{
    return &s_board;
}
