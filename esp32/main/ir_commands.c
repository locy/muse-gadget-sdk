// MeowKit 紅外線（CONFIG_MEOWKIT_IR）：給 Muse 的 ir.learn / ir.send / ir.list / ir.delete。
// TX＝GPIO7（38 kHz 載波）、RX＝GPIO5（一體化接收頭，低電位＝有訊號），腳位照原廠 src/bsp/config.h。
// 學到的訊號存 microSD /sdcard/muse/ir/<name>.ir：uint16 微秒，mark/space 交錯，從 mark 開始。
// 指令在自己的 task 跑（learn 要等人按遙控器），結果經 noise_ctrl_send_command_result 回覆，同 ble_commands.c。
// ponytail: 不解碼協定，原樣錄放；冷氣等長訊號也適用。要顯示品牌／按鍵碼再加 decoder。
#include "sdkconfig.h"
#if CONFIG_MEOWKIT_IR

#include "ir_commands.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "driver/rmt_rx.h"
#include "driver/rmt_tx.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "noise_control.h"

static const char *TAG = "ir";

#define IR_TX_GPIO 7
#define IR_RX_GPIO 5
#define IR_RES_HZ 1000000          // 1 tick = 1 µs
#define IR_MAX_SYMBOLS 1024        // 一個 frame 最多 2048 個 mark/space
#define IR_DIR "/sdcard/muse/ir"
#define IR_NAME_MAX 32

static rmt_channel_handle_t s_tx, s_rx;
static rmt_encoder_handle_t s_copy;
static QueueHandle_t s_rx_done;

typedef struct {
    char command[16];
    char request_id[64];
    uint64_t session_generation;
    cJSON *params;
} job_t;
static QueueHandle_t s_jobs;

static cJSON *err(const char *code, const char *message) {
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "ok", false);
    cJSON *e = cJSON_AddObjectToObject(r, "error");
    cJSON_AddStringToObject(e, "code", code);
    cJSON_AddStringToObject(e, "message", message);
    return r;
}

static cJSON *ok(cJSON *payload) {
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "ok", true);
    cJSON_AddItemToObject(r, "payload", payload ? payload : cJSON_CreateObject());
    return r;
}

static bool name_ok(const char *n) {
    size_t len = n ? strlen(n) : 0;
    if (!len || len > IR_NAME_MAX) return false;
    for (const char *c = n; *c; c++) {
        if (!(isalnum((unsigned char)*c) || *c == '_' || *c == '-')) return false;
    }
    return true;
}

static void path_of(char *out, size_t cap, const char *name) {
    snprintf(out, cap, IR_DIR "/%s.ir", name);
}

static bool IRAM_ATTR on_rx_done(rmt_channel_handle_t ch, const rmt_rx_done_event_data_t *ev, void *ctx) {
    BaseType_t woke = pdFALSE;
    size_t n = ev->num_symbols;
    xQueueSendFromISR(s_rx_done, &n, &woke);
    return woke == pdTRUE;
}

static esp_err_t ir_init(void) {
    if (s_tx) return ESP_OK;
    const rmt_tx_channel_config_t tx_cfg = {
        .gpio_num = IR_TX_GPIO,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = IR_RES_HZ,
        .mem_block_symbols = 64,
        .trans_queue_depth = 2,
    };
    esp_err_t e = rmt_new_tx_channel(&tx_cfg, &s_tx);
    if (e != ESP_OK) return e;
    const rmt_carrier_config_t carrier = { .frequency_hz = 38000, .duty_cycle = 0.33f };
    if ((e = rmt_apply_carrier(s_tx, &carrier)) != ESP_OK) return e;
    const rmt_copy_encoder_config_t enc = {};
    if ((e = rmt_new_copy_encoder(&enc, &s_copy)) != ESP_OK) return e;
    if ((e = rmt_enable(s_tx)) != ESP_OK) return e;

    const rmt_rx_channel_config_t rx_cfg = {
        .gpio_num = IR_RX_GPIO,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = IR_RES_HZ,
        .mem_block_symbols = IR_MAX_SYMBOLS,
        .flags.with_dma = 1,       // 長訊號（冷氣）超過 RMT 內建 RAM
    };
    if ((e = rmt_new_rx_channel(&rx_cfg, &s_rx)) != ESP_OK) return e;
    s_rx_done = xQueueCreate(1, sizeof(size_t));
    if (!s_rx_done) return ESP_ERR_NO_MEM;
    const rmt_rx_event_callbacks_t cbs = { .on_recv_done = on_rx_done };
    if ((e = rmt_rx_register_event_callbacks(s_rx, &cbs, NULL)) != ESP_OK) return e;
    return rmt_enable(s_rx);
}

// ---- ir.learn ----------------------------------------------------------------

static cJSON *cmd_learn(const cJSON *params) {
    const cJSON *jn = cJSON_GetObjectItem(params, "name");
    const char *name = cJSON_IsString(jn) ? jn->valuestring : NULL;
    if (!name_ok(name)) return err("invalid_params", "name: 1-32 of [A-Za-z0-9_-]");
    const cJSON *jt = cJSON_GetObjectItem(params, "timeout_s");
    int timeout_s = cJSON_IsNumber(jt) ? jt->valueint : 10;
    if (timeout_s < 1 || timeout_s > 30) timeout_s = 10;

    rmt_symbol_word_t *sym = heap_caps_malloc(IR_MAX_SYMBOLS * sizeof(*sym), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!sym) return err("out_of_memory", "no DMA memory for the receive buffer");
    const rmt_receive_config_t rcfg = {
        .signal_range_min_ns = 1250,          // 比這短的是雜訊
        .signal_range_max_ns = 12 * 1000 * 1000,   // 靜默 12 ms 視為 frame 結束
    };
    xQueueReset(s_rx_done);
    if (rmt_receive(s_rx, sym, IR_MAX_SYMBOLS * sizeof(*sym), &rcfg) != ESP_OK) {
        heap_caps_free(sym);
        return err("hardware", "rmt_receive failed");
    }
    ESP_LOGI(TAG, "learn '%s': point the remote at the device and press (%d s)", name, timeout_s);
    size_t n = 0;
    if (xQueueReceive(s_rx_done, &n, pdMS_TO_TICKS(timeout_s * 1000)) != pdTRUE || n < 4) {
        // 逾時：停掉接收（disable 會中止進行中的 receive）再重新 enable
        rmt_disable(s_rx);
        rmt_enable(s_rx);
        heap_caps_free(sym);
        return err("timeout", "no IR signal received; press a remote button closer to the device");
    }

    // 接收頭是反相的：level 0 = mark（有載波）。存成 mark/space 交錯的微秒數
    uint16_t *d = malloc(n * 2 * sizeof(uint16_t));
    size_t cnt = 0;
    for (size_t i = 0; d && i < n; i++) {
        if (sym[i].duration0) d[cnt++] = sym[i].duration0;
        if (sym[i].duration1) d[cnt++] = sym[i].duration1;
    }
    heap_caps_free(sym);
    if (!d) return err("out_of_memory", "out of memory");

    mkdir("/sdcard/muse", 0775);
    mkdir(IR_DIR, 0775);
    char path[80], tmp[84];
    path_of(path, sizeof(path), name);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *fp = fopen(tmp, "wb");
    bool saved = fp && fwrite(d, sizeof(uint16_t), cnt, fp) == cnt;
    if (fp) saved = (fclose(fp) == 0) && saved;
    if (saved) {
        remove(path);   // FAT 的 rename 不覆蓋
        saved = rename(tmp, path) == 0;
    } else {
        remove(tmp);
    }
    uint32_t total = 0;
    for (size_t i = 0; i < cnt; i++) total += d[i];
    free(d);
    if (!saved) return err("storage", "could not save to microSD");
    ESP_LOGI(TAG, "learned '%s': %u edges, %lu us", name, (unsigned)cnt, (unsigned long)total);
    cJSON *p = cJSON_CreateObject();
    cJSON_AddStringToObject(p, "name", name);
    cJSON_AddNumberToObject(p, "edges", cnt);
    cJSON_AddNumberToObject(p, "duration_us", total);
    return ok(p);
}

// ---- ir.send -----------------------------------------------------------------

static esp_err_t transmit(const uint16_t *d, size_t cnt, int repeat) {
    size_t nsym = (cnt + 1) / 2;
    rmt_symbol_word_t *sym = calloc(nsym, sizeof(*sym));
    if (!sym) return ESP_ERR_NO_MEM;
    for (size_t i = 0; i < nsym; i++) {
        sym[i].level0 = 1;   // mark：載波開
        sym[i].duration0 = d[2 * i];
        sym[i].level1 = 0;
        sym[i].duration1 = 2 * i + 1 < cnt ? d[2 * i + 1] : 100;
    }
    const rmt_transmit_config_t tcfg = { .loop_count = 0 };
    esp_err_t e = ESP_OK;
    for (int r = 0; r <= repeat && e == ESP_OK; r++) {
        e = rmt_transmit(s_tx, s_copy, sym, nsym * sizeof(*sym), &tcfg);
        if (e == ESP_OK) e = rmt_tx_wait_all_done(s_tx, 1000);
        if (r < repeat) vTaskDelay(pdMS_TO_TICKS(40));
    }
    free(sym);
    return e;
}

// NEC：9 ms＋4.5 ms 引導，32 bit LSB first（address, ~address, command, ~command），562 µs 單位
static size_t nec_build(uint16_t *d, unsigned addr, unsigned cmd) {
    size_t n = 0;
    d[n++] = 9000;
    d[n++] = 4500;
    uint32_t bits = (addr & 0xFF) | ((~addr & 0xFF) << 8) | ((cmd & 0xFF) << 16) | ((~cmd & 0xFFu) << 24);
    if (addr > 0xFF) bits = (addr & 0xFFFF) | ((cmd & 0xFF) << 16) | ((~cmd & 0xFFu) << 24);   // extended NEC
    for (int i = 0; i < 32; i++) {
        d[n++] = 562;
        d[n++] = (bits >> i) & 1 ? 1687 : 562;
    }
    d[n++] = 562;
    return n;
}

static cJSON *cmd_send(const cJSON *params) {
    const cJSON *jr = cJSON_GetObjectItem(params, "repeat");
    int repeat = cJSON_IsNumber(jr) ? jr->valueint : 0;
    if (repeat < 0 || repeat > 5) repeat = 0;
    const cJSON *jn = cJSON_GetObjectItem(params, "name");
    const cJSON *jnec = cJSON_GetObjectItem(params, "nec");

    if (cJSON_IsObject(jnec)) {
        const cJSON *a = cJSON_GetObjectItem(jnec, "address"), *c = cJSON_GetObjectItem(jnec, "command");
        if (!cJSON_IsNumber(a) || !cJSON_IsNumber(c)) return err("invalid_params", "nec needs address and command numbers");
        uint16_t d[70];
        size_t n = nec_build(d, (unsigned)a->valueint, (unsigned)c->valueint);
        if (transmit(d, n, repeat) != ESP_OK) return err("hardware", "transmit failed");
        cJSON *p = cJSON_CreateObject();
        cJSON_AddStringToObject(p, "sent", "nec");
        return ok(p);
    }
    const char *name = cJSON_IsString(jn) ? jn->valuestring : NULL;
    if (!name_ok(name)) return err("invalid_params", "give name (a learned signal) or nec {address, command}");
    char path[80];
    path_of(path, sizeof(path), name);
    FILE *fp = fopen(path, "rb");
    if (!fp) return err("not_found", "no learned signal with that name; see ir.list");
    struct stat st;
    uint16_t *d = NULL;
    size_t cnt = 0;
    if (fstat(fileno(fp), &st) == 0 && st.st_size >= 4 && st.st_size <= IR_MAX_SYMBOLS * 4) {
        d = malloc(st.st_size);
        cnt = d ? fread(d, sizeof(uint16_t), st.st_size / 2, fp) : 0;
    }
    fclose(fp);
    if (!d || !cnt) {
        free(d);
        return err("storage", "could not read the learned signal");
    }
    esp_err_t e = transmit(d, cnt, repeat);
    free(d);
    if (e != ESP_OK) return err("hardware", "transmit failed");
    cJSON *p = cJSON_CreateObject();
    cJSON_AddStringToObject(p, "sent", name);
    cJSON_AddNumberToObject(p, "edges", cnt);
    return ok(p);
}

// ---- ir.list / ir.delete -------------------------------------------------------

static cJSON *cmd_list(void) {
    cJSON *names = cJSON_CreateArray();
    DIR *dir = opendir(IR_DIR);
    for (struct dirent *e; dir && (e = readdir(dir));) {
        size_t len = strlen(e->d_name);
        if (len > 3 && !strcasecmp(e->d_name + len - 3, ".ir")) {
            char n[IR_NAME_MAX + 1];
            snprintf(n, sizeof(n), "%.*s", (int)(len - 3), e->d_name);
            cJSON_AddItemToArray(names, cJSON_CreateString(n));
        }
    }
    if (dir) closedir(dir);
    cJSON *p = cJSON_CreateObject();
    cJSON_AddItemToObject(p, "names", names);
    return ok(p);
}

static cJSON *cmd_delete(const cJSON *params) {
    const cJSON *jn = cJSON_GetObjectItem(params, "name");
    const char *name = cJSON_IsString(jn) ? jn->valuestring : NULL;
    if (!name_ok(name)) return err("invalid_params", "name: 1-32 of [A-Za-z0-9_-]");
    char path[80];
    path_of(path, sizeof(path), name);
    if (remove(path) != 0) return err("not_found", "no learned signal with that name");
    cJSON *p = cJSON_CreateObject();
    cJSON_AddStringToObject(p, "deleted", name);
    return ok(p);
}

static cJSON *run(const char *command, const cJSON *params) {
    if (ir_init() != ESP_OK) return err("hardware", "IR init failed");
    if (!strcmp(command, "ir.learn")) return cmd_learn(params);
    if (!strcmp(command, "ir.send")) return cmd_send(params);
    if (!strcmp(command, "ir.list")) return cmd_list();
    if (!strcmp(command, "ir.delete")) return cmd_delete(params);
    return err("unsupported", "unknown IR command");
}

static void worker(void *arg) {
    (void)arg;
    for (job_t *job;;) {
        if (xQueueReceive(s_jobs, &job, portMAX_DELAY) != pdTRUE) continue;
        cJSON *result = run(job->command, job->params);
        if (job->request_id[0]) {
            noise_ctrl_send_command_result(job->session_generation, job->request_id, result);
        } else {
            cJSON_Delete(result);   /* 本機觸發（計時器）：沒有人等結果 */
        }
        cJSON_Delete(job->params);
        free(job);
    }
}

// ---- registration / dispatch -------------------------------------------------

bool ir_commands_handles(const char *command) {
    return command && (!strcmp(command, "ir.learn") || !strcmp(command, "ir.send")
                       || !strcmp(command, "ir.list") || !strcmp(command, "ir.delete"));
}

static cJSON *param(const char *type, const char *desc) {
    cJSON *p = cJSON_CreateObject();
    cJSON_AddStringToObject(p, "type", type);
    cJSON_AddStringToObject(p, "description", desc);
    return p;
}

static void add(cJSON *commands, const char *name, const char *desc, cJSON *req, cJSON *opt, int timeout_ms) {
    cJSON *c = cJSON_CreateObject();
    cJSON_AddStringToObject(c, "description", desc);
    cJSON_AddItemToObject(c, "required", req ? req : cJSON_CreateObject());
    cJSON_AddItemToObject(c, "optional", opt ? opt : cJSON_CreateObject());
    if (timeout_ms) cJSON_AddNumberToObject(c, "timeout_ms", timeout_ms);
    cJSON_AddItemToObject(commands, name, c);
}

void ir_commands_register(cJSON *commands) {
    cJSON *req = cJSON_CreateObject();
    cJSON_AddItemToObject(req, "name", param("string", "Name to save it under, 1-32 of A-Z a-z 0-9 _ -, e.g. tv_power"));
    cJSON *opt = cJSON_CreateObject();
    cJSON_AddItemToObject(opt, "timeout_s", param("integer", "Seconds to wait for the remote, 1-30 (default 10)"));
    add(commands, "ir.learn",
        "Learn an infrared remote button: the device listens until the user points the remote "
        "at it and presses the button once, then saves the raw signal under name. "
        "Tell the user to press the button before calling.",
        req, opt, 40000);

    opt = cJSON_CreateObject();
    cJSON_AddItemToObject(opt, "name", param("string", "A learned signal (see ir.list)"));
    cJSON_AddItemToObject(opt, "nec", param("object", "Or an NEC code: {\"address\": 0-65535, \"command\": 0-255}"));
    cJSON_AddItemToObject(opt, "repeat", param("integer", "Extra repeats, 0-5 (default 0)"));
    add(commands, "ir.send", "Send an infrared remote signal: a learned one by name, or an NEC code.",
        NULL, opt, 10000);

    add(commands, "ir.list", "List the learned infrared signals by name.", NULL, NULL, 0);

    req = cJSON_CreateObject();
    cJSON_AddItemToObject(req, "name", param("string", "A learned signal"));
    add(commands, "ir.delete", "Delete a learned infrared signal.", req, NULL, 0);
}

bool ir_commands_send_local(const char *name)
{
    cJSON *params = cJSON_CreateObject();
    cJSON_AddStringToObject(params, "name", name);
    cJSON *r = ir_commands_handle("ir.send", params, "", 0);
    bool ok = r && cJSON_IsTrue(cJSON_GetObjectItem(r, "_async"));
    cJSON_Delete(r);
    cJSON_Delete(params);
    return ok;
}

cJSON *ir_commands_handle(const char *command, const cJSON *params, const char *request_id,
                          uint64_t session_generation) {
    if (!request_id || strlen(request_id) >= sizeof(((job_t *)0)->request_id)) {
        return err("invalid_params", "request_id is invalid");
    }
    if (!s_jobs) {
        s_jobs = xQueueCreate(2, sizeof(job_t *));
        // 內部 RAM 的 stack：會碰 SD（FAT）與 RMT
        // stack 放 PSRAM（只碰 RMT 與 microSD 的 FAT，不碰內部 flash）：用過一次後省 4 KB 內部 RAM
        if (!s_jobs || xTaskCreatePinnedToCoreWithCaps(worker, "ir_cmd", 4096, NULL, 4, NULL, tskNO_AFFINITY,
                                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
            if (s_jobs) vQueueDelete(s_jobs);
            s_jobs = NULL;
            return err("out_of_memory", "failed to start the IR command task");
        }
    }
    job_t *job = calloc(1, sizeof(*job));
    if (!job) return err("out_of_memory", "out of memory");
    strncpy(job->command, command, sizeof(job->command) - 1);
    strncpy(job->request_id, request_id, sizeof(job->request_id) - 1);
    job->session_generation = session_generation;
    job->params = params ? cJSON_Duplicate(params, 1) : NULL;
    if ((params && !job->params) || xQueueSend(s_jobs, &job, 0) != pdTRUE) {
        cJSON_Delete(job->params);
        free(job);
        return err("busy", "an IR command is already running; try again");
    }
    cJSON *async = cJSON_CreateObject();
    cJSON_AddBoolToObject(async, "_async", true);
    return async;
}

#endif  // CONFIG_MEOWKIT_IR
