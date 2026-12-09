// ⚠️ 未經實體硬體測試：MeowKit 的 NFC 是選配擴充模組（ST25R3916-AQWT），開發機沒有安裝，
//    只驗證過「晶片不在時回報錯誤、不當機」。預設關閉（CONFIG_MEOWKIT_NFC=n）。
// ⚠️ NOT TESTED ON HARDWARE: the NFC board is an optional add-on that the development unit lacks.
//    Only the "chip absent" path was exercised. Off by default (CONFIG_MEOWKIT_NFC=n).
// ST25R3916 NFC-A 讀卡驅動（精簡版）。介面見 st25r3916.h。
// 暫存器位址、指令碼與 NFC-A 106 kbps 的類比設定值抽取自 ST RFAL
// （rfal_rfst25r3916*.cpp、rfal_rfst25r3916_analogConfigTbl.h 的 ST25R3916 段落），
// 流程照原廠 app_10/nfc_reader.cpp；只做讀卡器，不支援 NFC-B/F/V、卡片模擬與 P2P。
//
// I2C 協定（同 SPI 模式的第一個 byte）：
//   暫存器寫 [reg][val...]、讀 [reg|0x40] 後 repeated start 讀回；
//   Space B 暫存器前面先送 0xFB；測試暫存器前面先送 0xFC；
//   FIFO 寫 [0x80][data...]、讀 [0x9F]；直接指令 [0xC0|cmd]。
// 所有 I2C 收發都經過內部 RAM 的靜態緩衝區（呼叫端 task 的 stack 在 PSRAM）。
#include "sdkconfig.h"
#if CONFIG_MEOWKIT_NFC

#include "st25r3916.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "nfc";

#define ST25_ADDR 0x50
#define ST25_I2C_HZ 400000
#define ST25_I2C_HZ_SLOW 100000
#define I2C_TIMEOUT_MS 50

// 暫存器位址旗標：Space B 與測試暫存器（實際位址都 <= 0x3F）
#define SPACE_B 0x40
#define TEST_REG 0x80

// ---- 暫存器（Space A） ----
#define R_IO_CONF1 0x00
#define R_IO_CONF2 0x01
#define R_OP_CONTROL 0x02
#define R_MODE 0x03
#define R_BIT_RATE 0x04
#define R_ISO14443A 0x05
#define R_PASSIVE_TARGET 0x08
#define R_AUX 0x0A
#define R_RX_CONF1 0x0B
#define R_RX_CONF2 0x0C
#define R_RX_CONF3 0x0D
#define R_RX_CONF4 0x0E
#define R_MASK_RX_TIMER 0x0F
#define R_NRT1 0x10
#define R_NRT2 0x11
#define R_TIMER_EMV 0x12
#define R_IRQ_MASK_MAIN 0x16
#define R_IRQ_MAIN 0x1A
#define R_FIFO_STATUS1 0x1E
#define R_NUM_TX_BYTES1 0x22
#define R_NUM_TX_BYTES2 0x23
#define R_AD_RESULT 0x25
#define R_ANT_TUNE_A 0x26
#define R_ANT_TUNE_B 0x27
#define R_TX_DRIVER 0x28
#define R_PT_MOD 0x29
#define R_FIELD_THR_ACTV 0x2A
#define R_FIELD_THR_DEACTV 0x2B
#define R_REGULATOR_CONTROL 0x2C
#define R_AUX_DISPLAY 0x31
#define R_IC_IDENTITY 0x3F
// ---- Space B ----
#define R_EMD_SUP_CONF (SPACE_B | 0x05)
#define R_CORR_CONF1 (SPACE_B | 0x0C)
#define R_CORR_CONF2 (SPACE_B | 0x0D)
#define R_AUX_MOD (SPACE_B | 0x28)
#define R_RES_AM_MOD (SPACE_B | 0x2A)
#define R_OVERSHOOT1 (SPACE_B | 0x30)
#define R_OVERSHOOT2 (SPACE_B | 0x31)
#define R_UNDERSHOOT1 (SPACE_B | 0x32)
#define R_UNDERSHOOT2 (SPACE_B | 0x33)

// ---- 位元 ----
#define OP_EN 0x80
#define OP_RX_EN 0x40
#define OP_TX_EN 0x08
#define OP_WU 0x04
#define OP_EN_FD_MASK 0x03
#define OP_EN_FD_AUTO 0x03
#define IO2_SUP3V 0x80
#define IO2_AAT_EN 0x20
#define IO2_IO_DRV_LVL 0x04
#define MODE_OM_ISO14443A 0x08
#define ISO_NO_TX_PAR 0x80
#define ISO_NO_RX_PAR 0x40
#define ISO_NFC_F0 0x20
#define ISO_ANTCL 0x01
#define AUX_NO_CRC_RX 0x80
#define AUX_DISPLAY_OSC_OK 0x10
#define TIMER_EMV_MRT_STEP 0x08
#define TIMER_EMV_NRT_EMV 0x02
#define TIMER_EMV_NRT_STEP 0x01
#define REG_CTRL_REG_S 0x80
#define REG_CTRL_MPSV_MASK 0x07
#define IC_TYPE_MASK 0xF8
#define IC_TYPE_ST25R3916 0x28   // 5 << 3；3916B 是 0x30

// ---- 直接指令 ----
#define CMD_SET_DEFAULT 0xC1
#define CMD_STOP 0xC2
#define CMD_TX_WITH_CRC 0xC4
#define CMD_TX_WITHOUT_CRC 0xC5
#define CMD_TX_REQA 0xC6
#define CMD_TX_WUPA 0xC7
#define CMD_RESET_RXGAIN 0xD5
#define CMD_ADJUST_REGULATORS 0xD6
#define CMD_MEASURE_VDD 0xDF
#define CMD_SPACE_B 0xFB
#define CMD_TEST_ACCESS 0xFC
#define FIFO_LOAD 0x80
#define FIFO_READ 0x9F
#define READ_MODE 0x40

// ---- IRQ（IRQ_MAIN..IRQ_TARGET 四個暫存器串成 32 bit） ----
#define IRQ_OSC 0x00000080u
#define IRQ_RXS 0x00000020u
#define IRQ_RXE 0x00000010u
#define IRQ_TXE 0x00000008u
#define IRQ_COL 0x00000004u
#define IRQ_DCT 0x00008000u
#define IRQ_NRE 0x00004000u
#define IRQ_CRC 0x00800000u
#define IRQ_PAR 0x00400000u
#define IRQ_ERR2 0x00200000u
#define IRQ_ERR1 0x00100000u

// NRT（no-response timer）以 64/fc 為單位：1 ms ≈ 212
#define NRT_1MS 212u
#define NRT_ANTICOL (1 * NRT_1MS)
#define NRT_T2T (5 * NRT_1MS)
// MRT：FDT(listen) 1172/fc 扣 RFAL 的調整值後約 14 × 64/fc
#define MRT_NFCA 14

#define TRY(x)                          \
    do {                                \
        esp_err_t e_ = (x);             \
        if (e_ != ESP_OK) return e_;    \
    } while (0)

static i2c_master_dev_handle_t s_dev;
static uint32_t s_irq;   // 已讀到但還沒被取走的 IRQ（讀 IRQ 暫存器會清掉，所以要累積）
static uint8_t s_tx[40], s_rx[40];
static uint8_t s_t2t_cache[16];
static int s_t2t_cache_page = -1;

// ---------------------------------------------------------------------------
// I2C 基本存取

static size_t addr_prefix(uint16_t reg, uint8_t mode) {
    size_t i = 0;
    if (reg & TEST_REG) s_tx[i++] = CMD_TEST_ACCESS;
    else if (reg & SPACE_B) s_tx[i++] = CMD_SPACE_B;
    s_tx[i++] = (uint8_t)((reg & 0x3F) | mode);
    return i;
}

static esp_err_t reg_read(uint16_t reg, uint8_t *out, size_t n) {
    if (!s_dev || n > sizeof(s_rx)) return ESP_ERR_INVALID_STATE;
    size_t i = addr_prefix(reg, READ_MODE);
    TRY(i2c_master_transmit_receive(s_dev, s_tx, i, s_rx, n, I2C_TIMEOUT_MS));
    memcpy(out, s_rx, n);
    return ESP_OK;
}

static esp_err_t reg_write_n(uint16_t reg, const uint8_t *val, size_t n) {
    if (!s_dev || n + 2 > sizeof(s_tx)) return ESP_ERR_INVALID_STATE;
    size_t i = addr_prefix(reg, 0);
    memcpy(s_tx + i, val, n);
    return i2c_master_transmit(s_dev, s_tx, i + n, I2C_TIMEOUT_MS);
}

static esp_err_t reg_write(uint16_t reg, uint8_t val) {
    return reg_write_n(reg, &val, 1);
}

static esp_err_t reg_change(uint16_t reg, uint8_t mask, uint8_t val) {
    uint8_t cur = 0;
    if (mask != 0xFF) TRY(reg_read(reg, &cur, 1));
    uint8_t next = (uint8_t)((cur & ~mask) | (val & mask));
    if (mask != 0xFF && next == cur) return ESP_OK;
    return reg_write(reg, next);
}

static esp_err_t cmd(uint8_t c) {
    if (!s_dev) return ESP_ERR_INVALID_STATE;
    s_tx[0] = c;
    return i2c_master_transmit(s_dev, s_tx, 1, I2C_TIMEOUT_MS);
}

static esp_err_t fifo_write(const uint8_t *data, size_t n) {
    if (!s_dev || n + 1 > sizeof(s_tx)) return ESP_ERR_INVALID_SIZE;
    s_tx[0] = FIFO_LOAD;
    memcpy(s_tx + 1, data, n);
    return i2c_master_transmit(s_dev, s_tx, n + 1, I2C_TIMEOUT_MS);
}

// FIFO 一次 transaction 讀完（中途放開 bus 會打斷晶片的讀指標）
static esp_err_t fifo_read(uint8_t *out, size_t n) {
    if (!s_dev || n > sizeof(s_rx)) return ESP_ERR_INVALID_SIZE;
    s_tx[0] = FIFO_READ;
    TRY(i2c_master_transmit_receive(s_dev, s_tx, 1, s_rx, n, I2C_TIMEOUT_MS));
    memcpy(out, s_rx, n);
    return ESP_OK;
}

// ---------------------------------------------------------------------------
// IRQ 輪詢（板上 IRQ 腳沒接）

static esp_err_t irq_poll(void) {
    uint8_t b[4];
    TRY(reg_read(R_IRQ_MAIN, b, sizeof(b)));
    s_irq |= (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
    return ESP_OK;
}

static void irq_clear(void) {
    (void)irq_poll();
    s_irq = 0;
}

// 取走 mask 中已發生的 IRQ（只讀一次，不等）
static uint32_t irq_take(uint32_t mask) {
    (void)irq_poll();
    uint32_t hit = s_irq & mask;
    s_irq &= ~mask;
    return hit;
}

// 等 mask 中任一個 IRQ；逾時或 I2C 錯誤回 0
static uint32_t irq_wait(uint32_t mask, int timeout_ms) {
    const int64_t end = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    for (;;) {
        if (irq_poll() != ESP_OK) return 0;
        uint32_t hit = s_irq & mask;
        if (hit) {
            s_irq &= ~mask;
            return hit;
        }
        if (esp_timer_get_time() >= end) return 0;
        vTaskDelay(1);
    }
}

// 執行會回 DCT（direct command terminated）的指令並等它結束
static esp_err_t cmd_wait_dct(uint8_t c, int timeout_ms) {
    (void)irq_take(IRQ_DCT);
    TRY(cmd(c));
    // RFAL 也不檢查這個逾時：結果暫存器照讀
    (void)irq_wait(IRQ_DCT, timeout_ms);
    return ESP_OK;
}

// ---------------------------------------------------------------------------
// 類比設定（抽自 RFAL analogConfigTbl 的 ST25R3916 段落，只取 NFC-A 106 kbps poll）

typedef struct {
    uint8_t reg;   // 含 SPACE_B／TEST_REG 旗標
    uint8_t mask;
    uint8_t val;
} st25_cfg_t;

// 晶片初始化（CHIP_INIT）
static const st25_cfg_t k_chip_init[] = {
    { R_IO_CONF1, 0x07, 0x07 },              // 關 MCU_CLK 輸出
    { R_IO_CONF2, IO2_AAT_EN, 0x00 },        // AAT 腳沒接
    { R_TX_DRIVER, 0x0F, 0x00 },             // RFO 驅動阻抗（主動 TX）
    { R_RES_AM_MOD, 0xFF, 0x80 },            // 最小 non-overlap
    { R_FIELD_THR_ACTV, 0x70, 0x10 },        // 外部場啟動門檻 trg 105 mV
    { R_FIELD_THR_ACTV, 0x0F, 0x03 },        // rfe 205 mV
    { R_FIELD_THR_DEACTV, 0x70, 0x00 },      // 解除門檻 trg 75 mV
    { R_FIELD_THR_DEACTV, 0x0F, 0x02 },      // rfe 150 mV
    { R_AUX_MOD, 0x20, 0x00 },               // 關外部負載調變
    { R_AUX_MOD, 0x10, 0x10 },               // 用內部負載調變
    { R_PASSIVE_TARGET, 0xF0, 0x50 },        // FDT 對齊 bit grid
    { R_PT_MOD, 0xFF, 0x5F },                // 調變狀態 RFO 阻抗
    { R_EMD_SUP_CONF, 0x40, 0x40 },          // rx_start_emv
    { R_ANT_TUNE_A, 0xFF, 0x82 },
    { R_ANT_TUNE_B, 0xFF, 0x82 },
    { TEST_REG | 0x04, 0x10, 0x10 },         // 關晶片內部過熱保護（RFAL 同）
};

// 所有 poll 模式共用（CHIP_POLL_COMMON）
static const st25_cfg_t k_poll_common[] = {
    { R_MODE, 0x04, 0x04 },                  // AM 調變
    { R_TX_DRIVER, 0xF0, 0x70 },             // 調變深度 12%（原版 3916 的編碼）
    { R_AUX_MOD, 0x88, 0x00 },               // AM 經 regulator
    { R_ANT_TUNE_A, 0xFF, 0x82 },
    { R_ANT_TUNE_B, 0xFF, 0x82 },
    { R_OVERSHOOT1, 0xFF, 0x00 },
    { R_OVERSHOOT2, 0xFF, 0x00 },
    { R_UNDERSHOOT1, 0xFF, 0x00 },
    { R_UNDERSHOOT2, 0xFF, 0x00 },
};

// NFC-A：RX 共用、TX 106、RX 106
static const st25_cfg_t k_nfca_106[] = {
    { R_AUX, 0x04, 0x00 },                   // correlator 接收器
    { R_MODE, 0x04, 0x00 },                  // TX 106：OOK
    { R_OVERSHOOT1, 0xFF, 0x40 },
    { R_OVERSHOOT2, 0xFF, 0x03 },
    { R_UNDERSHOOT1, 0xFF, 0x40 },
    { R_UNDERSHOOT2, 0xFF, 0x03 },
    { R_RX_CONF1, 0xFF, 0x08 },
    { R_RX_CONF2, 0xFF, 0x2D },
    { R_RX_CONF3, 0xFF, 0x00 },
    { R_RX_CONF4, 0xFF, 0x00 },
    { R_CORR_CONF1, 0xFF, 0x51 },
    { R_CORR_CONF2, 0xFF, 0x00 },
};

static esp_err_t test_change(uint8_t reg, uint8_t mask, uint8_t val) {
    uint8_t cur;
    TRY(reg_read(TEST_REG | reg, &cur, 1));
    uint8_t next = (uint8_t)((cur & ~mask) | (val & mask));
    return next == cur ? ESP_OK : reg_write(TEST_REG | reg, next);
}

static esp_err_t apply(const st25_cfg_t *t, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (t[i].reg & TEST_REG) TRY(test_change(t[i].reg & 0x3F, t[i].mask, t[i].val));
        else TRY(reg_change(t[i].reg, t[i].mask, t[i].val));
    }
    return ESP_OK;
}
#define APPLY(t) apply((t), sizeof(t) / sizeof((t)[0]))

// ---------------------------------------------------------------------------
// 初始化

static esp_err_t add_device(uint32_t hz) {
    i2c_master_bus_handle_t bus = meowkit_i2c_bus();
    if (!bus) return ESP_ERR_INVALID_STATE;
    const i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = ST25_ADDR,
        .scl_speed_hz = hz,
    };
    return i2c_master_bus_add_device(bus, &cfg, &s_dev);
}

esp_err_t st25_probe(uint8_t *id) {
    static bool s_slow;   // 400 kHz 讀不到就改 100 kHz（原廠 bus 用 100 kHz）
    if (!s_dev) TRY(add_device(s_slow ? ST25_I2C_HZ_SLOW : ST25_I2C_HZ));
    esp_err_t e = reg_read(R_IC_IDENTITY, id, 1);
    if (e != ESP_OK && !s_slow) {
        s_slow = true;
        (void)i2c_master_bus_rm_device(s_dev);
        s_dev = NULL;
        TRY(add_device(ST25_I2C_HZ_SLOW));
        e = reg_read(R_IC_IDENTITY, id, 1);
        if (e == ESP_OK) ESP_LOGW(TAG, "ST25R3916 only answers at 100 kHz");
    }
    return e;
}

void st25_scan_bus(char *out, size_t cap) {
    i2c_master_bus_handle_t bus = meowkit_i2c_bus();
    size_t n = 0;
    out[0] = 0;
    if (!bus) return;
    for (uint16_t a = 0x08; a < 0x78 && n + 6 < cap; a++) {
        if (i2c_master_probe(bus, a, 20) == ESP_OK) n += (size_t)snprintf(out + n, cap - n, " 0x%02X", a);
    }
}

static esp_err_t measure_vdd(uint16_t *mv) {
    uint8_t r;
    TRY(reg_change(R_REGULATOR_CONTROL, REG_CTRL_MPSV_MASK, 0x00));   // 量 VDD
    TRY(cmd_wait_dct(CMD_MEASURE_VDD, 2));
    TRY(reg_read(R_AD_RESULT, &r, 1));
    *mv = (uint16_t)(r * 23u + (r * 4u + 5u) / 10u);   // 每階 23.4 mV
    return ESP_OK;
}

static esp_err_t init_once(uint16_t *vdd_mv) {
    uint8_t id;
    TRY(reg_read(R_IC_IDENTITY, &id, 1));
    if ((id & IC_TYPE_MASK) != IC_TYPE_ST25R3916) return ESP_ERR_NOT_SUPPORTED;
    // 暖開機：停掉殘留的 TX/RX（板子沒有 reset 腳）
    TRY(cmd(CMD_STOP));
    TRY(reg_change(R_OP_CONTROL, OP_TX_EN | OP_RX_EN | OP_WU, 0));
    vTaskDelay(pdMS_TO_TICKS(2));

    TRY(cmd(CMD_SET_DEFAULT));
    TRY(reg_read(R_IC_IDENTITY, &id, 1));
    if ((id & IC_TYPE_MASK) != IC_TYPE_ST25R3916) return ESP_ERR_NOT_SUPPORTED;
    // IRQ 全部 unmask：IRQ 腳沒接，只是讓狀態位一定會被鎖存，再由 irq_poll 讀
    static const uint8_t no_mask[4] = { 0, 0, 0, 0 };
    TRY(reg_write_n(R_IRQ_MASK_MAIN, no_mask, sizeof(no_mask)));
    irq_clear();

    // 振盪器（27.12 MHz）
    TRY(reg_change(R_OP_CONTROL, OP_EN, OP_EN));
    (void)irq_wait(IRQ_OSC, 10);
    uint8_t aux;
    TRY(reg_read(R_AUX_DISPLAY, &aux, 1));
    if (!(aux & AUX_DISPLAY_OSC_OK)) return ESP_ERR_TIMEOUT;

    uint16_t mv = 0;
    TRY(measure_vdd(&mv));
    TRY(reg_change(R_IO_CONF2, IO2_SUP3V, mv < 3600 ? IO2_SUP3V : 0));
    TRY(reg_change(R_OP_CONTROL, OP_TX_EN | OP_RX_EN, 0));

    TRY(APPLY(k_chip_init));
    TRY(reg_change(R_OP_CONTROL, OP_EN_FD_MASK, OP_EN_FD_AUTO));   // 外部場偵測：自動
    // 穩壓器：reg_s 1→0 後讓晶片自己調
    TRY(reg_change(R_REGULATOR_CONTROL, REG_CTRL_REG_S, REG_CTRL_REG_S));
    TRY(reg_change(R_REGULATOR_CONTROL, REG_CTRL_REG_S, 0));
    TRY(cmd_wait_dct(CMD_ADJUST_REGULATORS, 6));

    // 板子設定（原廠 configureSt25r3916Board）：AAT 關、3.3 V、IO 驅動加強；IO_CONF1 低 3 bit = 7
    TRY(reg_change(R_IO_CONF2, IO2_AAT_EN | IO2_SUP3V | IO2_IO_DRV_LVL, IO2_SUP3V | IO2_IO_DRV_LVL));
    TRY(reg_change(R_IO_CONF1, 0x07, 0x07));
    irq_clear();
    if (vdd_mv) *vdd_mv = mv;
    return ESP_OK;
}

esp_err_t st25_init(uint16_t *vdd_mv) {
    uint8_t id;
    (void)st25_probe(&id);   // 只為了掛上 I2C 裝置；讀不到交給下面重試
    if (!s_dev) return ESP_ERR_INVALID_STATE;
    esp_err_t e = ESP_FAIL;
    vTaskDelay(pdMS_TO_TICKS(50));   // 原廠：上電／切換後先等 50 ms
    for (int attempt = 0; attempt < 5; attempt++) {
        e = init_once(vdd_mv);
        if (e == ESP_OK || e == ESP_ERR_NOT_SUPPORTED) break;
        st25_power_down();
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (e != ESP_OK) ESP_LOGW(TAG, "init failed: %s", esp_err_to_name(e));
    return e;
}

esp_err_t st25_field_on(void) {
    TRY(reg_change(R_OP_CONTROL, OP_WU, 0));
    TRY(reg_write(R_MODE, MODE_OM_ISO14443A));
    TRY(reg_write(R_BIT_RATE, 0x00));   // TX/RX 106 kbps
    TRY(APPLY(k_poll_common));
    TRY(APPLY(k_nfca_106));
    TRY(reg_change(R_TIMER_EMV, TIMER_EMV_MRT_STEP, 0));   // MRT 以 64/fc 計
    TRY(reg_write(R_MASK_RX_TIMER, MRT_NFCA));
    TRY(reg_change(R_OP_CONTROL, OP_TX_EN | OP_RX_EN, OP_TX_EN | OP_RX_EN));
    vTaskDelay(pdMS_TO_TICKS(5));   // NFC-A guard time：開場後至少 5 ms 才能送 WUPA
    return ESP_OK;
}

void st25_field_off(void) {
    if (!s_dev) return;
    (void)cmd(CMD_STOP);
    (void)reg_change(R_OP_CONTROL, OP_TX_EN | OP_RX_EN, 0);
}

void st25_power_down(void) {
    if (!s_dev) return;
    (void)cmd(CMD_STOP);
    (void)reg_change(R_OP_CONTROL, OP_EN | OP_RX_EN | OP_TX_EN | OP_WU | OP_EN_FD_MASK, 0);
}

// ---------------------------------------------------------------------------
// 收發

typedef enum {
    TX_CRC,        // 自動加 CRC_A
    TX_NO_CRC,
    TX_WUPA,       // 7-bit short frame
} tx_kind_t;

// tx_kind 決定送法；rx_crc=true 時由晶片檢查 CRC，回傳資料不含 CRC。
// 錯誤：ST25_ERR_NO_CARD（沒回應）、ST25_ERR_COLLISION、ST25_ERR_PROTOCOL，或 I2C 錯誤
static esp_err_t txrx(tx_kind_t kind, const uint8_t *tx, size_t tx_len, uint8_t *rx, size_t cap,
                      size_t *rx_len, bool rx_crc, bool anticol, uint32_t nrt, bool allow_col) {
    *rx_len = 0;
    TRY(cmd(CMD_STOP));
    TRY(cmd(CMD_RESET_RXGAIN));
    TRY(reg_change(R_ISO14443A, ISO_NO_TX_PAR | ISO_NO_RX_PAR | ISO_NFC_F0 | ISO_ANTCL, anticol ? ISO_ANTCL : 0));
    TRY(reg_change(R_AUX, AUX_NO_CRC_RX, rx_crc ? 0 : AUX_NO_CRC_RX));
    TRY(reg_change(R_TIMER_EMV, TIMER_EMV_NRT_EMV | TIMER_EMV_NRT_STEP, 0));   // NRT 以 64/fc 計
    TRY(reg_write(R_NRT1, (uint8_t)(nrt >> 8)));
    TRY(reg_write(R_NRT2, (uint8_t)nrt));
    irq_clear();

    if (kind == TX_WUPA) {
        TRY(reg_write(R_NUM_TX_BYTES2, 0));   // 不清會被當成 parity error（RFAL 註記）
        TRY(cmd(CMD_TX_WUPA));
    } else {
        const uint16_t bits = (uint16_t)(tx_len * 8);
        TRY(reg_write(R_NUM_TX_BYTES2, (uint8_t)bits));
        TRY(reg_write(R_NUM_TX_BYTES1, (uint8_t)(bits >> 8)));
        TRY(fifo_write(tx, tx_len));
        TRY(cmd(kind == TX_CRC ? CMD_TX_WITH_CRC : CMD_TX_WITHOUT_CRC));
    }
    if (!irq_wait(IRQ_TXE, 20)) return ST25_ERR_PROTOCOL;
    // NRT 在 TX 結束時由晶片自動起跑
    const uint32_t r = irq_wait(IRQ_RXS | IRQ_NRE, (int)(nrt / NRT_1MS) + 20);
    if (!(r & IRQ_RXS)) return ST25_ERR_NO_CARD;
    if (!irq_wait(IRQ_RXE, 50)) return ST25_ERR_PROTOCOL;   // 勘誤 2.1.2：偶有 RXS 沒 RXE
    const uint32_t errs = irq_take(IRQ_CRC | IRQ_PAR | IRQ_ERR1 | IRQ_ERR2 | IRQ_COL);

    uint8_t st[2];
    TRY(reg_read(R_FIFO_STATUS1, st, sizeof(st)));
    size_t n = st[0] | (size_t)((st[1] >> 6) & 0x03) << 8;
    const uint8_t last_bits = (st[1] >> 1) & 0x07;
    if ((errs & IRQ_COL) && !allow_col) return ST25_ERR_COLLISION;
    if (errs & (IRQ_CRC | IRQ_PAR | IRQ_ERR1 | IRQ_ERR2)) return ST25_ERR_PROTOCOL;
    if (last_bits) return ST25_ERR_PROTOCOL;   // 不完整 byte，例如 4-bit NAK
    if (n > sizeof(s_rx) || n > cap + (rx_crc ? 2 : 0)) return ST25_ERR_PROTOCOL;
    static uint8_t frame[sizeof(s_rx)];
    if (n) TRY(fifo_read(frame, n));
    if (rx_crc) {
        if (n < 2) return ST25_ERR_PROTOCOL;
        n -= 2;   // 晶片已檢查過，CRC 仍留在 FIFO
    }
    memcpy(rx, frame, n);
    *rx_len = n;
    return ESP_OK;
}

esp_err_t st25_nfca_activate(st25_nfca_t *out) {
    memset(out, 0, sizeof(*out));
    s_t2t_cache_page = -1;
    uint8_t rx[18];
    size_t n;
    // WUPA：連已 HALT 的卡也叫醒；多張卡的 ATQA 碰撞不算錯
    TRY(txrx(TX_WUPA, NULL, 0, rx, 2, &n, false, false, NRT_ANTICOL, true));
    if (n != 2) return ST25_ERR_PROTOCOL;
    memcpy(out->atqa, rx, 2);
    if ((rx[0] & 0x1F) == 0) return ST25_ERR_PROTOCOL;   // 沒有 bit frame anticollision：Topaz（T1T）不支援

    for (int level = 0; level < 3; level++) {
        const uint8_t sel = (uint8_t)(0x93 + 2 * level);
        // 防碰撞：SEL + NVB 0x20，收 4 byte UID + BCC
        uint8_t ac[2] = { sel, 0x20 };
        TRY(reg_change(R_CORR_CONF1, 0x40, 0x00));   // 碰撞偵測門檻與資料不同（RFAL ANTICOL 設定）
        esp_err_t e = txrx(TX_NO_CRC, ac, sizeof(ac), rx, 5, &n, false, true, NRT_ANTICOL, false);
        TRY(reg_write(R_CORR_CONF1, 0x51));          // 還原 RX 106 設定
        TRY(e);
        if (n != 5 || (rx[0] ^ rx[1] ^ rx[2] ^ rx[3]) != rx[4]) return ST25_ERR_PROTOCOL;

        // SELECT：SEL + NVB 0x70 + UID(4) + BCC + CRC，收 SAK
        uint8_t sreq[7] = { sel, 0x70, rx[0], rx[1], rx[2], rx[3], rx[4] };
        uint8_t uid_part[4];
        memcpy(uid_part, rx, 4);
        uint8_t sak;
        TRY(txrx(TX_CRC, sreq, sizeof(sreq), &sak, 1, &n, true, false, NRT_ANTICOL, false));
        if (n != 1) return ST25_ERR_PROTOCOL;
        if (sak & 0x04) {   // UID 未完：第一個 byte 是 cascade tag 0x88
            if (uid_part[0] != 0x88 || out->uid_len + 3 > sizeof(out->uid)) return ST25_ERR_PROTOCOL;
            memcpy(out->uid + out->uid_len, uid_part + 1, 3);
            out->uid_len += 3;
            continue;
        }
        memcpy(out->uid + out->uid_len, uid_part, 4);
        out->uid_len += 4;
        out->sak = sak;
        return ESP_OK;
    }
    return ST25_ERR_PROTOCOL;
}

// ---------------------------------------------------------------------------
// Type 2 Tag 與 NDEF

esp_err_t st25_t2t_read(uint8_t page, uint8_t out[16]) {
    const uint8_t req[2] = { 0x30, page };
    size_t n;
    TRY(txrx(TX_CRC, req, sizeof(req), out, 16, &n, true, false, NRT_T2T, false));
    return n == 16 ? ESP_OK : ST25_ERR_PROTOCOL;
}

// data area（page 4 起）第 off 個 byte；一次 READ 拿 4 個 page 做快取
static esp_err_t t2t_byte(size_t off, uint8_t *b) {
    const size_t page = 4 + off / 4;
    if (page > 0xFF) return ST25_ERR_PROTOCOL;
    if (s_t2t_cache_page < 0 || page < (size_t)s_t2t_cache_page || page >= (size_t)s_t2t_cache_page + 4) {
        TRY(st25_t2t_read((uint8_t)page, s_t2t_cache));
        s_t2t_cache_page = (int)page;
    }
    *b = s_t2t_cache[(page - (size_t)s_t2t_cache_page) * 4 + off % 4];
    return ESP_OK;
}

esp_err_t st25_t2t_read_ndef(uint8_t *buf, size_t cap, size_t *msg_len) {
    *msg_len = 0;
    s_t2t_cache_page = -1;
    uint8_t cc[16];
    TRY(st25_t2t_read(3, cc));   // Capability Container：E1 ver size access
    if (cc[0] != 0xE1) return ST25_ERR_NO_NDEF;
    const size_t area = (size_t)cc[2] * 8;
    size_t off = 0;
    while (off < area) {
        uint8_t t, l;
        TRY(t2t_byte(off++, &t));
        if (t == 0x00) continue;              // NULL TLV
        if (t == 0xFE) break;                 // Terminator
        TRY(t2t_byte(off++, &l));
        size_t len = l;
        if (l == 0xFF) {                      // 3-byte 長度
            uint8_t hi, lo;
            TRY(t2t_byte(off++, &hi));
            TRY(t2t_byte(off++, &lo));
            len = ((size_t)hi << 8) | lo;
        }
        if (t == 0x03) {                      // NDEF Message TLV
            if (len == 0) return ST25_ERR_NO_NDEF;
            if (len > cap || off + len > area) return ESP_ERR_INVALID_SIZE;
            for (size_t i = 0; i < len; i++) TRY(t2t_byte(off + i, &buf[i]));
            *msg_len = len;
            return ESP_OK;
        }
        off += len;                           // Lock／Memory control 等其他 TLV
    }
    return ST25_ERR_NO_NDEF;
}

// NFC Forum URI RTD 前綴表
static const char *const k_uri_prefix[] = {
    "", "http://www.", "https://www.", "http://", "https://", "tel:", "mailto:",
    "ftp://anonymous:anonymous@", "ftp://ftp.", "ftps://", "sftp://", "smb://", "nfs://",
    "ftp://", "dav://", "news:", "telnet://", "imap:", "rtsp://", "urn:", "pop:", "sip:",
    "sips:", "tftp:", "btspp://", "btl2cap://", "btgoep://", "tcpobex://", "irdaobex://",
    "file://", "urn:epc:id:", "urn:epc:tag:", "urn:epc:pat:", "urn:epc:raw:", "urn:epc:",
    "urn:nfc:",
};

int st25_ndef_parse(const uint8_t *msg, size_t len, st25_ndef_cb cb, void *ctx) {
    size_t p = 0;
    int count = 0;
    while (p < len) {
        const uint8_t h = msg[p++];
        if (p >= len) return -1;
        const size_t type_len = msg[p++];
        size_t pay_len;
        if (h & 0x10) {   // SR：1-byte payload 長度
            if (p + 1 > len) return -1;
            pay_len = msg[p++];
        } else {
            if (p + 4 > len) return -1;
            pay_len = ((size_t)msg[p] << 24) | ((size_t)msg[p + 1] << 16) | ((size_t)msg[p + 2] << 8) | msg[p + 3];
            p += 4;
        }
        size_t id_len = 0;
        if (h & 0x08) {   // IL
            if (p + 1 > len) return -1;
            id_len = msg[p++];
        }
        if (type_len > len - p || id_len > len - p - type_len || pay_len > len - p - type_len - id_len) return -1;
        const uint8_t *type = msg + p;
        const uint8_t *pay = type + type_len + id_len;
        p += type_len + id_len + pay_len;
        count++;

        if ((h & 0x07) == 0x01 && type_len == 1 && pay_len >= 1 && cb) {   // TNF Well-known
            if (type[0] == 'T') {
                const uint8_t status = pay[0];
                const size_t lang_len = status & 0x3F;
                if (!(status & 0x80) && 1 + lang_len <= pay_len) {   // UTF-16 不處理
                    char lang[8] = { 0 };
                    memcpy(lang, pay + 1, lang_len < sizeof(lang) - 1 ? lang_len : sizeof(lang) - 1);
                    cb('T', lang, (const char *)pay + 1 + lang_len, pay_len - 1 - lang_len, ctx);
                }
            } else if (type[0] == 'U') {
                const char *prefix = pay[0] < sizeof(k_uri_prefix) / sizeof(k_uri_prefix[0]) ? k_uri_prefix[pay[0]] : "";
                const size_t pre = strlen(prefix);
                char *uri = malloc(pre + pay_len);
                if (uri) {
                    memcpy(uri, prefix, pre);
                    memcpy(uri + pre, pay + 1, pay_len - 1);
                    cb('U', "", uri, pre + pay_len - 1, ctx);
                    free(uri);
                }
            }
        }
        if (h & 0x40) break;   // ME：最後一筆
    }
    return count;
}

#endif  // CONFIG_MEOWKIT_NFC
