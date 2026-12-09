// MeowKit 區網推播（CONFIG_MEOWKIT_SAY_SERVER）：讓別的程式叫掌機開口，例如 Claude Code hook 跑完任務。
//   POST /say      Authorization: Bearer <CONFIG_MEOWKIT_SAY_TOKEN>，本文＝要唸的 UTF-8 純文字（≤ 1000 bytes）
//                  → 202 {"success":true}；畫面顯示並用自架 TTS 唸出（meowkit_say）
//   GET  /version  → {"version":"..."}
// token 沒設就不開 server。只在 Wi-Fi 區網可達；請搭配路由器把裝置 IP 固定。
// 另外每 5 秒向自架 TTS 服務問一次 GET /say/poll?wait=0（同一個 token）：裝置在 NAT 後面、別人連不進來時，
// 推播送到 TTS 服務的 POST /say 也會被裝置取走唸出。
// 兩者都是功能開關（meowkit_features.c）：say_direct 預設關（常駐約 2.7 KB 內部 RAM），say_poll 預設開。
// ponytail: 不用長輪詢——一直掛著的連線要約 2.9 KB 內部 RAM，換來的只是少等最多 5 秒
#include "sdkconfig.h"
#if CONFIG_MEOWKIT_SAY_SERVER

#include "say_server.h"

#include <string.h>

#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_http_server.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "meowkit_features.h"
#include "meowkit_tts.h"
#include "muse_state.h"
#include "mbedtls/constant_time.h"

static const char *TAG = "say";

#define SAY_MAX 1000

static esp_err_t send_json(httpd_req_t *req, const char *status, const char *body)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, body);
}

static esp_err_t fail(httpd_req_t *req, const char *status, const char *code, const char *msg)
{
    char body[200];
    snprintf(body, sizeof(body), "{\"success\":false,\"error\":{\"code\":\"%s\",\"message\":\"%s\"}}", code, msg);
    return send_json(req, status, body);
}

static bool authorized(httpd_req_t *req)
{
    char got[96] = { 0 };
    static const char prefix[] = "Bearer ";
    const char *want = CONFIG_MEOWKIT_SAY_TOKEN;
    if (httpd_req_get_hdr_value_str(req, "Authorization", got, sizeof(got)) != ESP_OK ||
        strncmp(got, prefix, sizeof(prefix) - 1) != 0) {
        return false;
    }
    const char *tok = got + sizeof(prefix) - 1;
    size_t n = strlen(want);
    return strlen(tok) == n && mbedtls_ct_memcmp(tok, want, n) == 0;   /* 固定時間比較 */
}

static esp_err_t on_say(httpd_req_t *req)
{
    if (!authorized(req)) {
        return fail(req, "401 Unauthorized", "unauthorized", "missing or wrong bearer token");
    }
    if (req->content_len == 0 || req->content_len > SAY_MAX) {
        return fail(req, "422 Unprocessable Entity", "invalid_text", "text must be 1-1000 bytes");
    }
    char *text = heap_caps_calloc(1, req->content_len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!text) return fail(req, "500 Internal Server Error", "out_of_memory", "out of memory");
    size_t got = 0;
    while (got < req->content_len) {
        int r = httpd_req_recv(req, text + got, req->content_len - got);
        if (r <= 0) {
            free(text);
            return fail(req, "400 Bad Request", "read_failed", "could not read the body");
        }
        got += r;
    }
    ESP_LOGI(TAG, "say %u bytes", (unsigned)got);
    bool queued = meowkit_say(text);
    if (queued) {
        muse_state_set_caption("%s", text);
        muse_state_poke();
    }
    free(text);
    if (!queued) return fail(req, "503 Service Unavailable", "busy", "speech queue full or TTS not configured");
    return send_json(req, "202 Accepted", "{\"success\":true}");
}

static esp_err_t on_version(httpd_req_t *req)
{
    char body[96];
    snprintf(body, sizeof(body), "{\"version\":\"%s\"}", esp_app_get_description()->version);
    return send_json(req, "200 OK", body);
}

/* ---- 長輪詢自架 TTS 服務的 /say/poll ---- */
static void speak(const char *text)
{
    muse_state_set_caption("%s", text);
    muse_state_poke();
    meowkit_say(text);
}

static void poll_task(void *arg)
{
    (void)arg;
    char url[160], auth[112], *body = heap_caps_malloc(SAY_MAX + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    /* CONFIG_MEOWKIT_TTS_URL 是 .../tts，換成 .../say/poll */
    strlcpy(url, CONFIG_MEOWKIT_TTS_URL, sizeof(url));
    char *slash = strrchr(url, '/');
    if (!body || !slash) {
        vTaskDelete(NULL);
        return;
    }
    strlcpy(slash, "/say/poll?wait=0", sizeof(url) - (slash - url));
    snprintf(auth, sizeof(auth), "Bearer %s", CONFIG_MEOWKIT_SAY_TOKEN);
    for (;; vTaskDelay(pdMS_TO_TICKS(5000))) {
        if (!mk_feature("say_poll")) continue;
        esp_http_client_config_t cfg = { .url = url, .timeout_ms = 8000 };
        esp_http_client_handle_t c = esp_http_client_init(&cfg);
        bool ok = false;
        if (c) {
            esp_http_client_set_header(c, "Authorization", auth);
            if (esp_http_client_open(c, 0) == ESP_OK) {
                int64_t len = esp_http_client_fetch_headers(c);
                int status = esp_http_client_get_status_code(c);
                ok = status == 200 || status == 204;
                if (status == 200 && len > 0 && len <= SAY_MAX) {
                    int n = esp_http_client_read_response(c, body, (int)len);
                    if (n > 0) {
                        body[n] = '\0';
                        ESP_LOGI(TAG, "say from server: %d bytes", n);
                        speak(body);
                    }
                } else if (status == 401) {
                    ESP_LOGW(TAG, "say poll: token rejected by the server");
                    ok = false;
                }
            }
            esp_http_client_cleanup(c);
        }
        if (!ok) vTaskDelay(pdMS_TO_TICKS(25000));   /* 伺服器沒開或網路斷：慢一點再試 */
    }
}

static httpd_handle_t s_httpd;

static void direct(bool on)
{
    if (!on) {
        if (s_httpd) {
            httpd_stop(s_httpd);
            s_httpd = NULL;
            ESP_LOGI(TAG, "/say server off");
        }
        return;
    }
    if (s_httpd) return;
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = CONFIG_MEOWKIT_SAY_PORT;
    cfg.ctrl_port = CONFIG_MEOWKIT_SAY_PORT + 1;
    cfg.max_open_sockets = 2;
    cfg.stack_size = 5120;
    cfg.task_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;   /* 不碰 flash，省內部 RAM */
    httpd_handle_t h = NULL;
    if (httpd_start(&h, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "httpd start failed");
        return;
    }
    const httpd_uri_t say = { .uri = "/say", .method = HTTP_POST, .handler = on_say };
    const httpd_uri_t ver = { .uri = "/version", .method = HTTP_GET, .handler = on_version };
    httpd_register_uri_handler(h, &say);
    httpd_register_uri_handler(h, &ver);
    s_httpd = h;
    ESP_LOGI(TAG, "/say server on port %d", CONFIG_MEOWKIT_SAY_PORT);
}

static void on_feature(const char *name, bool on)
{
    if (!strcmp(name, "say_direct")) direct(on);
}

void say_server_start(void)
{
    if (!CONFIG_MEOWKIT_SAY_TOKEN[0]) {
        ESP_LOGI(TAG, "no token configured: /say off");
        return;
    }
    mk_feature_on_change(on_feature);
    direct(mk_feature("say_direct"));
    if (CONFIG_MEOWKIT_TTS_URL[0] &&
        xTaskCreatePinnedToCoreWithCaps(poll_task, "say_poll", 5120, NULL, 3, NULL, tskNO_AFFINITY,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGW(TAG, "say poll task failed");
    }
}

#endif  // CONFIG_MEOWKIT_SAY_SERVER
