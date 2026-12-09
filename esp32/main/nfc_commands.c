// ⚠️ 未經實體硬體測試：MeowKit 的 NFC 是選配擴充模組（ST25R3916-AQWT），開發機沒有安裝，
//    只驗證過「晶片不在時回報錯誤、不當機」。預設關閉（CONFIG_MEOWKIT_NFC=n）。
// ⚠️ NOT TESTED ON HARDWARE: the NFC board is an optional add-on that the development unit lacks.
//    Only the "chip absent" path was exercised. Off by default (CONFIG_MEOWKIT_NFC=n).
// MeowKit NFC（CONFIG_MEOWKIT_NFC）：給 Muse 的 nfc.scan 與序列埠的 >nfc。
// 晶片驅動見 st25r3916.c。指令在自己的 task 跑（要等人放卡），結果經
// noise_ctrl_send_command_result 回覆，同 ir_commands.c。
// 內部 RAM 很緊：task stack、job、NDEF 緩衝都放 PSRAM；這個 task 不碰 flash（不讀寫 SD／NVS）。
#include "sdkconfig.h"
#if CONFIG_MEOWKIT_NFC

#include "nfc_commands.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "noise_control.h"
#include "st25r3916.h"

static const char *TAG = "nfc";

#define NFC_TIMEOUT_DEFAULT_S 10
#define NFC_TIMEOUT_MAX_S 30
#define NFC_NDEF_MAX 1024          // NTAG216 的 data area 是 888 bytes
#define NFC_POLL_GAP_MS 150        // 沒卡時關場休息，省電也讓卡片重置
#define NFC_TASK_STACK 6144

typedef struct {
    char request_id[64];
    uint64_t session_generation;
    int timeout_s;
    bool console;   // true：結果印到序列埠，不回 Muse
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

static void hex(char *out, const uint8_t *b, size_t n) {
    static const char d[] = "0123456789ABCDEF";
    for (size_t i = 0; i < n; i++) {
        out[2 * i] = d[b[i] >> 4];
        out[2 * i + 1] = d[b[i] & 0x0F];
    }
    out[2 * n] = 0;
}

// 依 SAK 判斷卡種（NXP AN10833）；只是常見對照，不保證
static const char *card_type(uint8_t sak) {
    switch (sak) {
        case 0x00: return "NFC Forum Type 2 tag (MIFARE Ultralight / NTAG)";
        case 0x08: return "MIFARE Classic 1K (or compatible, e.g. many transit/access cards)";
        case 0x09: return "MIFARE Mini";
        case 0x18: return "MIFARE Classic 4K";
        case 0x10:
        case 0x11: return "MIFARE Plus (SL2)";
        case 0x20: return "ISO 14443-4 card (e.g. MIFARE DESFire, bank card, phone)";
        case 0x28:
        case 0x38: return "ISO 14443-4 card with MIFARE Classic emulation (e.g. SmartMX)";
        case 0x88: return "MIFARE Classic 1K (Infineon)";
        default: return (sak & 0x20) ? "ISO 14443-4 card" : "NFC-A card (unknown type)";
    }
}

static void add_record(char kind, const char *lang, const char *text, size_t len, void *ctx) {
    char *s = heap_caps_malloc(len + 1, MALLOC_CAP_SPIRAM);
    if (!s) return;
    memcpy(s, text, len);
    s[len] = 0;
    cJSON *r = cJSON_CreateObject();
    if (kind == 'T') {
        cJSON_AddStringToObject(r, "type", "text");
        cJSON_AddStringToObject(r, "lang", lang);
        cJSON_AddStringToObject(r, "text", s);
    } else {
        cJSON_AddStringToObject(r, "type", "uri");
        cJSON_AddStringToObject(r, "uri", s);
    }
    heap_caps_free(s);
    cJSON_AddItemToArray((cJSON *)ctx, r);
}

// NTAG/Ultralight：讀 NDEF，結果加到 payload
static void read_ndef(cJSON *payload) {
    uint8_t *buf = heap_caps_malloc(NFC_NDEF_MAX, MALLOC_CAP_SPIRAM);
    if (!buf) {
        cJSON_AddStringToObject(payload, "ndef_status", "out_of_memory");
        return;
    }
    size_t len = 0;
    esp_err_t e = st25_t2t_read_ndef(buf, NFC_NDEF_MAX, &len);
    if (e == ST25_ERR_NO_NDEF) {
        cJSON_AddStringToObject(payload, "ndef_status", "none");
    } else if (e == ESP_ERR_INVALID_SIZE) {
        cJSON_AddStringToObject(payload, "ndef_status", "too_large");
    } else if (e != ESP_OK) {
        cJSON_AddStringToObject(payload, "ndef_status", "read_failed");
    } else {
        cJSON *records = cJSON_CreateArray();
        int n = st25_ndef_parse(buf, len, add_record, records);
        cJSON_AddStringToObject(payload, "ndef_status", n < 0 ? "malformed" : "read");
        cJSON_AddNumberToObject(payload, "ndef_bytes", (double)len);
        cJSON_AddItemToObject(payload, "ndef", records);
    }
    heap_caps_free(buf);
}

static cJSON *scan(int timeout_s) {
    uint16_t vdd = 0;
    esp_err_t e = st25_init(&vdd);
    if (e != ESP_OK) {
        st25_power_down();
        return err("hardware", e == ESP_ERR_NOT_SUPPORTED ? "NFC chip is not an original ST25R3916"
                                                          : "NFC chip (ST25R3916, I2C 0x50) not responding");
    }
    ESP_LOGI(TAG, "scanning %d s (VDD %u mV): hold a card to the back of the device", timeout_s, vdd);
    const int64_t end = esp_timer_get_time() + (int64_t)timeout_s * 1000000;
    st25_nfca_t card;
    esp_err_t last = ST25_ERR_NO_CARD;
    bool collided = false;
    unsigned polls = 0;
    do {
        e = st25_field_on();
        if (e == ESP_OK) e = st25_nfca_activate(&card);
        polls++;
        if (e == ESP_OK) break;
        st25_field_off();
        if (e == ST25_ERR_COLLISION) collided = true;
        if (e != ST25_ERR_NO_CARD && e != ST25_ERR_COLLISION && e != ST25_ERR_PROTOCOL) break;   // I2C 故障
        last = e;
        vTaskDelay(pdMS_TO_TICKS(NFC_POLL_GAP_MS));
    } while (esp_timer_get_time() < end);

    cJSON *result;
    if (e == ESP_OK) {
        char uid[21], atqa[5], sak[3];
        const uint8_t atqa_msb[2] = { card.atqa[1], card.atqa[0] };
        hex(uid, card.uid, card.uid_len);
        hex(atqa, atqa_msb, 2);
        hex(sak, &card.sak, 1);
        cJSON *p = cJSON_CreateObject();
        cJSON_AddStringToObject(p, "uid", uid);
        cJSON_AddNumberToObject(p, "uid_bytes", card.uid_len);
        cJSON_AddStringToObject(p, "atqa", atqa);
        cJSON_AddStringToObject(p, "sak", sak);
        cJSON_AddStringToObject(p, "type", card_type(card.sak));
        if (card.sak == 0x00) read_ndef(p);
        ESP_LOGI(TAG, "card uid %s atqa %s sak %s", uid, atqa, sak);
        result = ok(p);
    } else if (e != ST25_ERR_NO_CARD && e != ST25_ERR_COLLISION && e != ST25_ERR_PROTOCOL) {
        ESP_LOGW(TAG, "I2C error while scanning: %s", esp_err_to_name(e));
        result = err("hardware", "lost contact with the NFC chip");
    } else if (collided && last == ST25_ERR_COLLISION) {
        result = err("multiple_cards", "more than one card in the field; present a single card");
    } else {
        char msg[96];
        snprintf(msg, sizeof(msg), "no card detected within %d s; ask the user to hold it flat against the back", timeout_s);
        result = err("no_card", msg);
    }
    st25_power_down();
    ESP_LOGI(TAG, "scan done after %u polls", polls);
    return result;
}

static void worker(void *arg) {
    (void)arg;
    // 板子（board_meowkit_s3.c）建好 I2C bus 才能讀 IC_IDENTITY；SAFE 模式可能永遠不會建
    for (int i = 0; i < 300 && !meowkit_i2c_bus(); i++) vTaskDelay(pdMS_TO_TICKS(100));
    // bus 建好時 AXP173 的電源可能還沒開：多等一下、多試幾次
    vTaskDelay(pdMS_TO_TICKS(500));
    uint8_t id = 0;
    esp_err_t e = ESP_ERR_INVALID_STATE;
    for (int attempt = 0; attempt < 20 && e != ESP_OK; attempt++) {
        e = st25_probe(&id);
        if (e != ESP_OK) vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (e == ESP_OK) {
        ESP_LOGI(TAG, "ST25R3916 id 0x%02X (type %u, rev %u)", id, id >> 3, id & 0x07);
        st25_power_down();   // 暖開機可能留著 RF 場（原廠韌體）：先關掉
    } else {
        char found[128];
        st25_scan_bus(found, sizeof(found));
        ESP_LOGW(TAG, "ST25R3916 not found at I2C 0x50: %s; devices on the bus:%s", esp_err_to_name(e), found);
    }

    for (job_t *job;;) {
        if (xQueueReceive(s_jobs, &job, portMAX_DELAY) != pdTRUE) continue;
        cJSON *result = scan(job->timeout_s);
        if (job->console) {
            char *s = cJSON_PrintUnformatted(result);
            printf("@nfc %s\n", s ? s : "{\"ok\":false}");
            fflush(stdout);
            cJSON_free(s);
            cJSON_Delete(result);
        } else {
            noise_ctrl_send_command_result(job->session_generation, job->request_id, result);
        }
        heap_caps_free(job);
    }
}

void nfc_commands_start(void) {
    if (s_jobs) return;
    s_jobs = xQueueCreate(2, sizeof(job_t *));
    if (!s_jobs) {
        ESP_LOGE(TAG, "no memory for the NFC job queue");
        return;
    }
    // stack 放 PSRAM：這個 task 只做 I2C／cJSON／log，不碰 flash
    if (xTaskCreatePinnedToCoreWithCaps(worker, "nfc", NFC_TASK_STACK, NULL, 3, NULL, tskNO_AFFINITY,
                                        MALLOC_CAP_SPIRAM) != pdPASS) {
        ESP_LOGE(TAG, "failed to start the NFC task");
        vQueueDelete(s_jobs);
        s_jobs = NULL;
    }
}

// 排一個 scan；失敗回錯誤碼字串（給呼叫端組錯誤訊息），成功回 NULL
static const char *enqueue(const char *request_id, uint64_t session_generation, int timeout_s, bool console) {
    if (!s_jobs) return "unavailable";
    job_t *job = heap_caps_calloc(1, sizeof(*job), MALLOC_CAP_SPIRAM);
    if (!job) return "out_of_memory";
    if (request_id) strncpy(job->request_id, request_id, sizeof(job->request_id) - 1);
    job->session_generation = session_generation;
    job->timeout_s = timeout_s < 1 ? 1 : timeout_s > NFC_TIMEOUT_MAX_S ? NFC_TIMEOUT_MAX_S : timeout_s;
    job->console = console;
    if (xQueueSend(s_jobs, &job, 0) != pdTRUE) {
        heap_caps_free(job);
        return "busy";
    }
    return NULL;
}

// ---- 登記／分派 ----------------------------------------------------------------

bool nfc_commands_handles(const char *command) {
    return command && !strcmp(command, "nfc.scan");
}

void nfc_commands_register(cJSON *commands) {
    cJSON *opt = cJSON_CreateObject();
    cJSON *t = cJSON_CreateObject();
    cJSON_AddStringToObject(t, "type", "integer");
    cJSON_AddStringToObject(t, "description", "Seconds to wait for a card, 1-30 (default 10)");
    cJSON_AddItemToObject(opt, "timeout_s", t);

    cJSON *c = cJSON_CreateObject();
    cJSON_AddStringToObject(c, "description",
        "Read an NFC card or tag with the device's NFC reader. Before calling, tell the user to hold "
        "the card flat against the back of the device (the NFC area) and keep it still; the reader "
        "waits up to timeout_s seconds. Returns the first NFC-A (ISO 14443A) card found: uid (hex), "
        "atqa, sak, a card type guess, and for NTAG/Ultralight tags any NDEF text or URI records "
        "(payload.ndef). Read-only: never writes the card. Cards of other types (FeliCa, ISO 15693) "
        "are not detected. Error no_card means nothing was presented in time.");
    cJSON_AddItemToObject(c, "required", cJSON_CreateObject());
    cJSON_AddItemToObject(c, "optional", opt);
    cJSON_AddNumberToObject(c, "timeout_ms", (NFC_TIMEOUT_MAX_S + 10) * 1000);
    cJSON_AddItemToObject(commands, "nfc.scan", c);
}

cJSON *nfc_commands_handle(const char *command, const cJSON *params, const char *request_id,
                           uint64_t session_generation) {
    (void)command;
    if (!request_id || strlen(request_id) >= sizeof(((job_t *)0)->request_id)) {
        return err("invalid_params", "request_id is invalid");
    }
    const cJSON *jt = cJSON_GetObjectItem(params, "timeout_s");
    int timeout_s = cJSON_IsNumber(jt) ? jt->valueint : NFC_TIMEOUT_DEFAULT_S;
    if (timeout_s < 1 || timeout_s > NFC_TIMEOUT_MAX_S) {
        return err("invalid_params", "timeout_s must be 1-30");
    }
    const char *why = enqueue(request_id, session_generation, timeout_s, false);
    if (why) {
        return err(why, !strcmp(why, "busy") ? "an NFC scan is already running; try again"
                                             : "the NFC reader is not available");
    }
    cJSON *async = cJSON_CreateObject();
    cJSON_AddBoolToObject(async, "_async", true);
    return async;
}

bool nfc_commands_console(const char *line) {
    int timeout_s = NFC_TIMEOUT_DEFAULT_S;
    if (!strcmp(line, "nfc")) {
        // 預設 10 秒
    } else if (!strncmp(line, "nfc=", 4)) {
        timeout_s = atoi(line + 4);
    } else {
        return false;
    }
    const char *why = enqueue(NULL, 0, timeout_s, true);
    if (why) {   // 成功時不印：結果由 worker 印成一行 @nfc {json}
        printf("@nfc {\"ok\":false,\"error\":{\"code\":\"%s\"}}\n", why);
        fflush(stdout);
    }
    return true;
}

#endif  // CONFIG_MEOWKIT_NFC
