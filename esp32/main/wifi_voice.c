// MeowKit 語音 Wi-Fi（CONFIG_MEOWKIT_WIFI_VOICE）：wifi.list / wifi.scan / wifi.switch / wifi.forget。
// 只能切換「已儲存」的網路：密碼從裝置裡的 wifi_known 取，不經過雲端；新增有密碼的網路請用觸控設定頁。
// 切換交給 Link 的 keeper（同觸控頁 muse_settings_set_wifi）：指定的連不上，它會自己改找附近其他已儲存網路。
// Muse 指令跑在 PSRAM stack 的 task 上，不能碰 flash（NVS）：切換／忘記延後 2 秒由 esp_timer 執行，
// 也讓「正在切換」的回覆先送出去再斷線。
#include "sdkconfig.h"
#if CONFIG_MEOWKIT_WIFI_VOICE

#include "wifi_voice.h"

#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "muse_settings.h"
#include "muse_wifi.h"
#include "noise_control.h"
#include "wifi_known.h"

static const char *TAG = "wifi_voice";

#define DEFER_US (2 * 1000 * 1000)

static esp_timer_handle_t s_timer;
static char s_target[MUSE_SSID_MAX + 1];
static bool s_forget;   /* true：忘記；false：切換 */

static cJSON *ok(cJSON *p)
{
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "ok", true);
    cJSON_AddItemToObject(r, "payload", p ? p : cJSON_CreateObject());
    return r;
}

static cJSON *err(const char *code, const char *msg)
{
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "ok", false);
    cJSON *e = cJSON_AddObjectToObject(r, "error");
    cJSON_AddStringToObject(e, "code", code);
    cJSON_AddStringToObject(e, "message", msg);
    return r;
}

/* esp_timer task（內部 RAM stack）：可以讀 NVS */
static void deferred(void *arg)
{
    (void)arg;
    if (s_forget) {
        ESP_LOGI(TAG, "forgetting %s", s_target);
        muse_wifi_forget(s_target);
        return;
    }
    wifi_known_list_t *list = heap_caps_calloc(1, sizeof(*list), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!list) return;
    int n = wifi_known_load(list);
    for (int i = 0; i < n; i++) {
        if (!strcmp(list->nets[i].ssid, s_target)) {
            ESP_LOGI(TAG, "switching to %s", s_target);
            muse_settings_set_wifi(s_target, list->nets[i].password);
            break;
        }
    }
    wifi_known_wipe(list);   /* 清掉記憶體裡的密碼 */
    free(list);
}

static bool defer(const char *ssid, bool forget)
{
    if (!s_timer) {
        const esp_timer_create_args_t a = { .callback = deferred, .name = "wifi_voice" };
        if (esp_timer_create(&a, &s_timer) != ESP_OK) return false;
    }
    esp_timer_stop(s_timer);
    strlcpy(s_target, ssid, sizeof(s_target));
    s_forget = forget;
    return esp_timer_start_once(s_timer, DEFER_US) == ESP_OK;
}

static bool is_saved(const char *ssid)
{
    muse_wifi_saved_t saved[MUSE_WIFI_SAVED_MAX];
    int n = muse_wifi_saved(saved, MUSE_WIFI_SAVED_MAX);
    for (int i = 0; i < n; i++) {
        if (!strcmp(saved[i].ssid, ssid)) return true;
    }
    return false;
}

static cJSON *cmd_list(void)
{
    muse_wifi_status_t st;
    muse_wifi_status(&st);
    muse_wifi_saved_t saved[MUSE_WIFI_SAVED_MAX];
    int n = muse_wifi_saved(saved, MUSE_WIFI_SAVED_MAX);
    cJSON *p = cJSON_CreateObject();
    bool on = st.state == MUSE_WIFI_CONNECTED;
    cJSON_AddStringToObject(p, "connected", on ? st.ssid : "");
    if (on) cJSON_AddNumberToObject(p, "rssi", st.rssi);
    cJSON *arr = cJSON_AddArrayToObject(p, "saved");
    for (int i = 0; i < n; i++) cJSON_AddItemToArray(arr, cJSON_CreateString(saved[i].ssid));
    return ok(p);
}

static const char *ssid_param(const cJSON *params)
{
    const cJSON *j = cJSON_GetObjectItem(params, "ssid");
    return cJSON_IsString(j) && j->valuestring[0] ? j->valuestring : NULL;
}

/* 名稱不完全一樣時（語音辨識大小寫、空白）找最接近的已存網路 */
static const char *match_saved(const char *want, char *out, size_t cap)
{
    muse_wifi_saved_t saved[MUSE_WIFI_SAVED_MAX];
    int n = muse_wifi_saved(saved, MUSE_WIFI_SAVED_MAX);
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < n; i++) {
            bool hit = pass == 0 ? !strcmp(saved[i].ssid, want) : !strcasecmp(saved[i].ssid, want);
            if (hit) {
                strlcpy(out, saved[i].ssid, cap);
                return out;
            }
        }
    }
    return NULL;
}

static cJSON *cmd_switch(const cJSON *params, bool forget)
{
    const char *want = ssid_param(params);
    char ssid[MUSE_SSID_MAX + 1];
    if (!want) return err("invalid_params", "ssid is required");
    if (!match_saved(want, ssid, sizeof(ssid))) {
        return err("not_saved", "not a saved network; see wifi.list. New networks with a password "
                                "must be added on the device's touch Settings > Wi-Fi");
    }
    muse_wifi_status_t st;
    muse_wifi_status(&st);
    if (!forget && st.state == MUSE_WIFI_CONNECTED && !strcmp(st.ssid, ssid)) {
        cJSON *p = cJSON_CreateObject();
        cJSON_AddStringToObject(p, "already_connected", ssid);
        return ok(p);
    }
    if (!defer(ssid, forget)) return err("busy", "try again");
    cJSON *p = cJSON_CreateObject();
    cJSON_AddStringToObject(p, forget ? "forgetting" : "switching_to", ssid);
    cJSON_AddStringToObject(p, "note", forget ? "forgotten in 2 s; if it is the current network the device reconnects to another saved one"
                                              : "in 2 s the device leaves the current network; the session drops for a few seconds. "
                                                "If it can't join, it goes back to a nearby saved network on its own");
    return ok(p);
}

// ---- wifi.scan：要等掃描完成，放自己的 task（PSRAM stack，只碰 RAM） ----

typedef struct {
    char request_id[64];
    uint64_t gen;
} job_t;
static QueueHandle_t s_jobs;

static void scan_worker(void *arg)
{
    (void)arg;
    static muse_wifi_ap_t aps[16];
    for (job_t job;;) {
        if (xQueueReceive(s_jobs, &job, portMAX_DELAY) != pdTRUE) continue;
        uint32_t gen0 = 0, gen = 0;
        muse_wifi_scan_results(aps, 0, &gen0);
        muse_wifi_scan();
        for (int i = 0; i < 80 && (muse_wifi_scanning() || (muse_wifi_scan_results(aps, 0, &gen), gen == gen0)); i++) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        int n = muse_wifi_scan_results(aps, 16, &gen);
        cJSON *p = cJSON_CreateObject();
        cJSON *arr = cJSON_AddArrayToObject(p, "networks");
        for (int i = 0; i < n; i++) {
            cJSON *e = cJSON_CreateObject();
            cJSON_AddStringToObject(e, "ssid", aps[i].ssid);
            cJSON_AddNumberToObject(e, "rssi", aps[i].rssi);
            cJSON_AddBoolToObject(e, "secure", aps[i].secure);
            cJSON_AddBoolToObject(e, "saved", is_saved(aps[i].ssid));
            cJSON_AddItemToArray(arr, e);
        }
        noise_ctrl_send_command_result(job.gen, job.request_id, ok(p));
    }
}

static cJSON *cmd_scan(const char *request_id, uint64_t gen)
{
    if (!s_jobs) {
        s_jobs = xQueueCreate(1, sizeof(job_t));
        if (!s_jobs || xTaskCreatePinnedToCoreWithCaps(scan_worker, "wifi_scan", 3072, NULL, 4, NULL, tskNO_AFFINITY,
                                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
            return err("out_of_memory", "failed to start the scan task");
        }
    }
    job_t job = { .gen = gen };
    if (!request_id || strlen(request_id) >= sizeof(job.request_id)) return err("invalid_params", "bad request id");
    strcpy(job.request_id, request_id);
    if (xQueueSend(s_jobs, &job, 0) != pdTRUE) return err("busy", "a scan is already running");
    cJSON *a = cJSON_CreateObject();
    cJSON_AddBoolToObject(a, "_async", true);
    return a;
}

// ---- 對外 ----

bool wifi_voice_handles(const char *command)
{
    return command && (!strcmp(command, "wifi.list") || !strcmp(command, "wifi.scan") ||
                       !strcmp(command, "wifi.switch") || !strcmp(command, "wifi.forget"));
}

cJSON *wifi_voice_handle(const char *command, const cJSON *params, const char *request_id, uint64_t gen)
{
    if (!strcmp(command, "wifi.list")) return cmd_list();
    if (!strcmp(command, "wifi.scan")) return cmd_scan(request_id, gen);
    if (!strcmp(command, "wifi.switch")) return cmd_switch(params, false);
    return cmd_switch(params, true);
}

static void add(cJSON *commands, const char *name, const char *desc, bool needs_ssid, int timeout_ms)
{
    cJSON *c = cJSON_CreateObject();
    cJSON_AddStringToObject(c, "description", desc);
    cJSON *req = cJSON_CreateObject();
    if (needs_ssid) {
        cJSON *s = cJSON_CreateObject();
        cJSON_AddStringToObject(s, "type", "string");
        cJSON_AddStringToObject(s, "description", "Network name, as wifi.list gives it");
        cJSON_AddItemToObject(req, "ssid", s);
    }
    cJSON_AddItemToObject(c, "required", req);
    cJSON_AddItemToObject(c, "optional", cJSON_CreateObject());
    if (timeout_ms) cJSON_AddNumberToObject(c, "timeout_ms", timeout_ms);
    cJSON_AddItemToObject(commands, name, c);
}

void wifi_voice_register(cJSON *commands)
{
    add(commands, "wifi.list", "List the device's saved Wi-Fi networks and which one it is connected to.", false, 0);
    add(commands, "wifi.scan", "Scan for nearby Wi-Fi networks: name, signal (rssi), secured, and whether saved.",
        false, 15000);
    add(commands, "wifi.switch",
        "Switch the device to another SAVED Wi-Fi network (passwords stay on the device). Confirm with the "
        "user first: the session drops for a few seconds while it changes. New networks with a password "
        "can't be added by voice; tell the user to use the touch Settings > Wi-Fi.",
        true, 0);
    add(commands, "wifi.forget", "Forget a saved Wi-Fi network. Confirm with the user first.", true, 0);
}

#endif  // CONFIG_MEOWKIT_WIFI_VOICE
