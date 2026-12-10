/*
 * MeowKit 語音回覆（CONFIG_MEOWKIT_TTS）：把 Muse 的文字回覆 POST 到自架 TTS
 * （tools/meowkit-tts/tts_server.py，EdgeTTS），收回 MP3 串流給 muse_chat_session 解碼播放。
 * 下載在自己的 task（stack 在 PSRAM，不碰 flash），經 stream buffer 交給 session task。
 */
#include "sdkconfig.h"
#if CONFIG_MEOWKIT_TTS

#include "meowkit_tts.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "muse_chat.h"
#include "muse_voice.h"

static const char *TAG = "meowkit_tts";

#define SB_SIZE (16 * 1024)
#define CHUNK 1024

typedef enum { REQ_BEGIN, REQ_SAY, REQ_FINISH } req_kind_t;

typedef struct {
    req_kind_t kind;
    char *text;   /* REQ_SAY */
    uint32_t job;
} req_t;

static QueueHandle_t s_req;
static StreamBufferHandle_t s_sb;
static atomic_uint s_job;      /* 最新的工作；換號＝前一個作廢 */
static atomic_uint s_active;   /* task 已清空 buffer、正在寫的工作 */
static atomic_bool s_done, s_failed;
static size_t s_total;   /* task 專用：這則已收到的 MP3 位元組 */

/* 上一則回覆的 MP3（重播用），PSRAM，讀端（session task）寫、重播時複製一份 */
#define REPLAY_MAX (256 * 1024)   /* 48 kbps 約 40 秒；PSRAM */
static uint8_t *s_replay;
static size_t s_replay_len;
static uint32_t s_replay_job;
static portMUX_TYPE s_replay_mux = portMUX_INITIALIZER_UNLOCKED;

static void replay_keep(uint32_t job, const uint8_t *data, size_t n)
{
    if (!s_replay) s_replay = heap_caps_malloc(REPLAY_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_replay) return;
    portENTER_CRITICAL(&s_replay_mux);
    if (job != s_replay_job) {   /* 新的一則：重來 */
        s_replay_job = job;
        s_replay_len = 0;
    }
    if (s_replay_len + n <= REPLAY_MAX) {
        memcpy(s_replay + s_replay_len, data, n);
        s_replay_len += n;
    }
    portEXIT_CRITICAL(&s_replay_mux);
}

/* ---- 連線：先區網（HTTP，快），連不到改公開網址（HTTPS，IDF 憑證包驗證）；
 * 區網失敗記 5 分鐘，期間直接走公開，不每次等逾時。都帶 Bearer token ---- */
#define LAN_RETRY_US (5LL * 60 * 1000000)
static int64_t s_lan_down_until;
static bool s_public;
static int s_link;   /* 0 未知、1 區網、2 公開、-1 都連不到 */

bool meowkit_tts_public(void)
{
    return s_public;
}

int meowkit_tts_link(void)
{
    return s_link;
}

/* 把設定的 .../tts 換成 .../<path> */
static void url_for(char *out, size_t cap, const char *configured, const char *path)
{
    strlcpy(out, configured, cap);
    char *slash = strrchr(out, '/');
    if (slash && slash > strstr(out, "//") + 1) {
        strlcpy(slash, path, cap - (slash - out));
    }
}

esp_http_client_handle_t meowkit_tts_open(const char *path, esp_http_client_method_t method, int body_len,
                                          int timeout_ms)
{
    const char *bases[2] = { CONFIG_MEOWKIT_TTS_URL, CONFIG_MEOWKIT_TTS_URL_PUBLIC };
    int64_t now = esp_timer_get_time();
    for (int i = (now < s_lan_down_until && bases[1][0]) ? 1 : 0; i < 2; i++) {
        if (!bases[i][0]) continue;
        char url[192];
        url_for(url, sizeof(url), bases[i], path);
        esp_http_client_config_t cfg = {
            .url = url,
            .method = method,
            .timeout_ms = i == 0 && bases[1][0] ? 3000 : timeout_ms,   /* 區網：3 秒連不上就換公開 */
            .buffer_size = CHUNK,
            .crt_bundle_attach = i == 1 ? esp_crt_bundle_attach : NULL,
        };
        esp_http_client_handle_t c = esp_http_client_init(&cfg);
        if (!c) return NULL;
        if (CONFIG_MEOWKIT_TTS_TOKEN[0]) {
            char auth[112];
            snprintf(auth, sizeof(auth), "Bearer %s", CONFIG_MEOWKIT_TTS_TOKEN);
            esp_http_client_set_header(c, "Authorization", auth);
        }
        if (body_len >= 0) esp_http_client_set_header(c, "Content-Type", "text/plain; charset=utf-8");
        if (esp_http_client_open(c, body_len > 0 ? body_len : 0) == ESP_OK) {
            esp_http_client_set_timeout_ms(c, timeout_ms);
            if (s_public != (i == 1)) ESP_LOGI(TAG, "TTS server: %s", i == 1 ? "public HTTPS" : "LAN");
            s_public = i == 1;
            s_link = i == 1 ? 2 : 1;
            if (i == 0) s_lan_down_until = 0;
            return c;
        }
        esp_http_client_cleanup(c);
        if (i == 0) s_lan_down_until = now + LAN_RETRY_US;
    }
    s_link = -1;
    return NULL;
}

static bool fetch(const req_t *r, uint8_t *buf)
{
    size_t len = strlen(r->text);
    esp_http_client_handle_t c = meowkit_tts_open("/tts", HTTP_METHOD_POST, (int)len, 15000);
    if (!c) {
        ESP_LOGW(TAG, "TTS server unreachable");
        return false;
    }
    bool ok = false;
    if (esp_http_client_write(c, r->text, len) != (int)len) {
        ESP_LOGW(TAG, "POST /tts failed");
        goto out;
    }
    esp_http_client_fetch_headers(c);
    int status = esp_http_client_get_status_code(c);
    if (status != 200) {
        ESP_LOGW(TAG, "HTTP %d", status);
        goto out;
    }
    size_t total = 0;
    for (;;) {
        int n = esp_http_client_read(c, (char *)buf, CHUNK);
        if (n < 0) {
            ESP_LOGW(TAG, "read failed after %u bytes", (unsigned)total);
            goto out;
        }
        if (n == 0) {
            break;
        }
        for (int off = 0; off < n;) {
            if (atomic_load(&s_job) != r->job) {
                goto out;   /* 作廢：新回覆或 turn 結束 */
            }
            off += xStreamBufferSend(s_sb, buf + off, n - off, pdMS_TO_TICKS(100));
        }
        total += n;
    }
    ok = total > 0;
    s_total += total;
    ESP_LOGI(TAG, "%u bytes of text -> %u bytes MP3", (unsigned)len, (unsigned)total);
out:
    esp_http_client_cleanup(c);
    return ok;
}

static void task(void *arg)
{
    (void)arg;
    uint8_t *buf = heap_caps_malloc(CHUNK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    for (req_t r;;) {
        if (xQueueReceive(s_req, &r, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (atomic_load(&s_job) == r.job && buf) {
            if (r.kind == REQ_BEGIN) {
                atomic_store(&s_done, false);
                atomic_store(&s_failed, false);
                s_total = 0;
                xStreamBufferReset(s_sb);   /* 讀端在 s_active 換號前不讀，reset 不會撞上 */
                atomic_store(&s_active, r.job);
            } else if (r.kind == REQ_SAY && atomic_load(&s_active) == r.job) {
                fetch(&r, buf);   /* 單段失敗就跳過，其餘照唸 */
            } else if (r.kind == REQ_FINISH && atomic_load(&s_active) == r.job) {
                atomic_store(&s_failed, s_total == 0);
                atomic_store(&s_done, true);
            }
        }
        free(r.text);
    }
}

static bool post(req_kind_t kind, const char *text, size_t len)
{
    req_t r = { .kind = kind, .job = atomic_load(&s_job) };
    if (text && !(r.text = strndup(text, len))) {
        return false;
    }
    if (xQueueSend(s_req, &r, 0) != pdTRUE) {
        free(r.text);
        return false;
    }
    return true;
}

bool meowkit_tts_begin(void)
{
    if (!CONFIG_MEOWKIT_TTS_URL[0]) {
        return false;
    }
    if (!s_req) {
        s_req = xQueueCreate(24, sizeof(req_t));
        s_sb = xStreamBufferCreateWithCaps(SB_SIZE, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_req || !s_sb ||
            xTaskCreatePinnedToCoreWithCaps(task, "meowkit_tts", 6144, NULL, 4, NULL, tskNO_AFFINITY,
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
            ESP_LOGE(TAG, "init failed");
            return false;   /* ponytail: 失敗就留著半初始化狀態，下次照樣回 false，改顯示文字 */
        }
    }
    atomic_fetch_add(&s_job, 1);
    return post(REQ_BEGIN, NULL, 0);
}

bool meowkit_tts_say(const char *text, size_t len)
{
    return s_req && len && post(REQ_SAY, text, len);
}

bool meowkit_tts_finish(void)
{
    return s_req && post(REQ_FINISH, NULL, 0);
}

bool meowkit_tts_start(const char *text)
{
    return text && text[0] && meowkit_tts_begin() && meowkit_tts_say(text, strlen(text)) && meowkit_tts_finish();
}

void meowkit_tts_cancel(void)
{
    if (s_req) {
        atomic_fetch_add(&s_job, 1);
    }
}

size_t meowkit_tts_read(uint8_t *buf, size_t max, meowkit_tts_state_t *state)
{
    *state = MEOWKIT_TTS_RUNNING;
    if (!s_req || atomic_load(&s_active) != atomic_load(&s_job)) {
        return 0;
    }
    bool done = atomic_load(&s_done);   /* 先讀 done 再收：done 之前的資料一定都已進 buffer */
    size_t n = xStreamBufferReceive(s_sb, buf, max, 0);
    if (n) replay_keep(atomic_load(&s_job), buf, n);
    if (!n && done) {
        *state = atomic_load(&s_failed) ? MEOWKIT_TTS_FAILED : MEOWKIT_TTS_ENDED;
    }
    return n;
}

/* ---- 本機唸出：對話以外的時間（計時器、/say、重播）讓裝置開口 ---- */

/* 把整段 MP3（PSRAM，接手所有權）交給 voice task 的 MP3 播放路徑 */
static void play_mp3(uint8_t *mp3, size_t len)
{
    muse_hatch_mp3_source(mp3, len);
    muse_voice_request_mp3test();
}

bool meowkit_replay_last(void)
{
    uint8_t *copy = NULL;
    size_t len = 0;
    portENTER_CRITICAL(&s_replay_mux);
    len = s_replay_len;
    portEXIT_CRITICAL(&s_replay_mux);
    if (!len || !(copy = heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT))) return false;
    portENTER_CRITICAL(&s_replay_mux);
    len = len < s_replay_len ? len : s_replay_len;
    memcpy(copy, s_replay, len);
    portEXIT_CRITICAL(&s_replay_mux);
    ESP_LOGI(TAG, "replaying the last reply (%u bytes MP3)", (unsigned)len);
    play_mp3(copy, len);
    return true;
}

#define SAY_MAX (256 * 1024)
static QueueHandle_t s_say_q;

/* 整段下載（PSRAM），完成才播；ponytail: 不串流，唸長文會等比較久 */
static void say_task(void *arg)
{
    (void)arg;
    for (char *text;;) {
        if (xQueueReceive(s_say_q, &text, portMAX_DELAY) != pdTRUE) continue;
        uint8_t *buf = heap_caps_malloc(SAY_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        size_t len = 0;
        size_t tl = strlen(text);
        esp_http_client_handle_t c = buf ? meowkit_tts_open("/tts", HTTP_METHOD_POST, (int)tl, 15000) : NULL;
        if (c) {
            if (esp_http_client_write(c, text, tl) == (int)tl) {
                esp_http_client_fetch_headers(c);
                if (esp_http_client_get_status_code(c) == 200) {
                    for (int n; len < SAY_MAX && (n = esp_http_client_read(c, (char *)buf + len, SAY_MAX - len)) > 0;) {
                        len += n;
                    }
                }
            }
            esp_http_client_cleanup(c);
        }
        if (len) {
            ESP_LOGI(TAG, "say: %u bytes of text -> %u bytes MP3", (unsigned)tl, (unsigned)len);
            /* 「重播上一則」＝最後唸的那則。UINT32_MAX 不是對話工作號，下一則對話會從頭覆蓋 */
            portENTER_CRITICAL(&s_replay_mux);
            s_replay_len = 0;
            portEXIT_CRITICAL(&s_replay_mux);
            replay_keep(UINT32_MAX, buf, len);
            play_mp3(buf, len);   /* 交出所有權 */
        } else {
            ESP_LOGW(TAG, "say failed");
            free(buf);
        }
        free(text);
    }
}

bool meowkit_say(const char *text)
{
    if (!CONFIG_MEOWKIT_TTS_URL[0] || !text || !text[0]) return false;
    if (!s_say_q) {
        s_say_q = xQueueCreate(4, sizeof(char *));
        if (!s_say_q || xTaskCreatePinnedToCoreWithCaps(say_task, "meowkit_say", 6144, NULL, 4, NULL, tskNO_AFFINITY,
                                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
            ESP_LOGE(TAG, "say init failed");
            return false;
        }
    }
    char *copy = strdup(text);
    if (!copy || xQueueSend(s_say_q, &copy, 0) != pdTRUE) {
        free(copy);
        return false;
    }
    return true;
}

#endif  // CONFIG_MEOWKIT_TTS
