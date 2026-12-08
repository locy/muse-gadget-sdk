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
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"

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

static bool fetch(const req_t *r, uint8_t *buf)
{
    esp_http_client_config_t cfg = {
        .url = CONFIG_MEOWKIT_TTS_URL,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 15000,
        .buffer_size = CHUNK,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        return false;
    }
    bool ok = false;
    size_t len = strlen(r->text);
    esp_http_client_set_header(c, "Content-Type", "text/plain; charset=utf-8");
    if (esp_http_client_open(c, len) != ESP_OK || esp_http_client_write(c, r->text, len) != (int)len) {
        ESP_LOGW(TAG, "POST %s failed", CONFIG_MEOWKIT_TTS_URL);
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
    if (!n && done) {
        *state = atomic_load(&s_failed) ? MEOWKIT_TTS_FAILED : MEOWKIT_TTS_ENDED;
    }
    return n;
}

#endif  // CONFIG_MEOWKIT_TTS
