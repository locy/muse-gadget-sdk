/*
 * MeowKit-S3 螢幕：LovyanGFX Panel_ST7789，參數照原廠 src/bsp/porting/display.hpp
 * （xiaozhi-esp32 main/boards/meowkit-s3 已驗證）。包成 esp_lcd 介面給 esp_lv_adapter 用。
 */
#include "meowkit_lgfx.h"

#include <cstddef>

#include "esp_lcd_panel_interface.h"
#include "esp_lcd_panel_io_interface.h"
#include "esp_log.h"
#include <LovyanGFX.hpp>

static const char *TAG = "meowkit_lgfx";

namespace {

class MeowKitLgfx : public lgfx::LGFX_Device {
    lgfx::Panel_ST7789 panel_;
    lgfx::Bus_SPI bus_;

public:
    MeowKitLgfx()
    {
        auto b = bus_.config();
        b.spi_host = SPI2_HOST;
        b.spi_mode = 0;
        b.freq_write = 80000000;
        b.freq_read = 16000000;
        b.spi_3wire = false;
        b.use_lock = true;
        b.dma_channel = SPI_DMA_CH_AUTO;
        b.pin_sclk = 41;
        b.pin_mosi = 40;
        b.pin_miso = -1;
        b.pin_dc = 39;
        bus_.config(b);
        panel_.setBus(&bus_);

        auto p = panel_.config();
        p.pin_cs = -1;      // PCA9557 IO1
        p.pin_rst = -1;     // PCA9557 IO0
        p.pin_busy = -1;
        p.panel_width = 240;
        p.panel_height = 320;
        p.offset_x = 0;
        p.offset_y = 0;
        p.offset_rotation = 3;  // rotation 0 = 橫向 320x240
        p.dummy_read_pixel = 8;
        p.dummy_read_bits = 1;
        p.readable = false;
        p.invert = true;
        p.rgb_order = false;
        p.dlen_16bit = false;
        p.bus_shared = false;
        panel_.config(p);
        setPanel(&panel_);
    }
};

// 送像素是同步的：pushImage 回來就送完，直接通知 LVGL
struct Adapter {
    esp_lcd_panel_t panel = {};
    esp_lcd_panel_io_t io = {};
    MeowKitLgfx lcd;
    esp_lcd_panel_io_color_trans_done_cb_t done_cb = nullptr;
    void *done_ctx = nullptr;
};

Adapter *s_ad;

esp_err_t ok_panel(esp_lcd_panel_t *) { return ESP_OK; }

}  // namespace

extern "C" esp_err_t meowkit_lgfx_new(esp_lcd_panel_handle_t *panel, esp_lcd_panel_io_handle_t *io)
{
    if (!s_ad) {
        s_ad = new Adapter();
        if (!s_ad->lcd.init()) {
            ESP_LOGE(TAG, "LovyanGFX init failed");
            return ESP_FAIL;
        }
        s_ad->lcd.setRotation(0);
        s_ad->lcd.fillScreen(TFT_BLACK);

        esp_lcd_panel_t &p = s_ad->panel;
        p.reset = ok_panel;
        p.init = ok_panel;
        p.del = ok_panel;
        p.draw_bitmap = [](esp_lcd_panel_t *, int x1, int y1, int x2, int y2, const void *data) {
            // esp_lv_adapter 已 swap bytes：大端 RGB565 = swap565_t
            s_ad->lcd.pushImage(x1, y1, x2 - x1, y2 - y1, static_cast<const lgfx::swap565_t *>(data));
            if (s_ad->done_cb) {
                s_ad->done_cb(&s_ad->io, nullptr, s_ad->done_ctx);
            }
            return ESP_OK;
        };
        // 方向由 offset_rotation 固定
        p.mirror = [](esp_lcd_panel_t *, bool, bool) { return ESP_OK; };
        p.swap_xy = [](esp_lcd_panel_t *, bool) { return ESP_OK; };
        p.set_gap = [](esp_lcd_panel_t *, int, int) { return ESP_OK; };
        p.invert_color = [](esp_lcd_panel_t *, bool) { return ESP_OK; };
        p.disp_on_off = [](esp_lcd_panel_t *, bool) { return ESP_OK; };
        p.disp_sleep = [](esp_lcd_panel_t *, bool sleep) {
            meowkit_lgfx_sleep(sleep);
            return ESP_OK;
        };

        esp_lcd_panel_io_t &i = s_ad->io;
        i.tx_param = [](esp_lcd_panel_io_t *, int, const void *, size_t) { return ESP_OK; };
        i.tx_color = [](esp_lcd_panel_io_t *, int, const void *, size_t) { return ESP_OK; };
        i.del = [](esp_lcd_panel_io_t *) { return ESP_OK; };
        i.register_event_callbacks = [](esp_lcd_panel_io_t *, const esp_lcd_panel_io_callbacks_t *cbs, void *ctx) {
            s_ad->done_cb = cbs->on_color_trans_done;
            s_ad->done_ctx = ctx;
            return ESP_OK;
        };
    }
    *panel = &s_ad->panel;
    *io = &s_ad->io;
    return ESP_OK;
}

extern "C" void meowkit_lgfx_splash(const char *text)
{
    if (!s_ad) {
        return;
    }
    auto &l = s_ad->lcd;
    l.fillScreen(TFT_BLACK);
    l.setTextColor(TFT_WHITE, TFT_BLACK);
    l.setTextDatum(lgfx::middle_center);
    l.setFont(&fonts::FreeSans12pt7b);
    l.drawString(text, l.width() / 2, l.height() / 2);
}

extern "C" void meowkit_lgfx_sleep(bool sleep)
{
    if (s_ad) {
        sleep ? s_ad->lcd.sleep() : s_ad->lcd.wakeup();
    }
}
