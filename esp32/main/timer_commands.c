// MeowKit 計時器／鬧鐘（CONFIG_MEOWKIT_TIMER）：Muse 指令 timer.set / timer.list / timer.cancel。
// 時間到：畫面顯示、用自架 TTS 唸出提醒（meowkit_say），可選發一個學過的紅外線訊號（ir_commands_send_local）。
// 存 /sdcard/muse/timers.txt（每行「id 到期 UNIX 秒 紅外線名或- 標籤」），重開機讀回；過期太久（>10 分）的丟掉。
// 時間來源是系統時鐘（開機由 PCF8563 設定），還沒有有效時間就不觸發。
#include "sdkconfig.h"
#if CONFIG_MEOWKIT_TIMER

#include "timer_commands.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "ir_commands.h"
#include "meowkit_tts.h"
#include "meowkit_status.h"
#include "muse_clock.h"
#include "muse_state.h"
#if CONFIG_MEOWKIT_SAY_SERVER
#include "say_server.h"
#endif

static const char *TAG = "timer";

#define MAX_TIMERS 8
#define LABEL_MAX 63
#define IR_NAME_MAX 32
#define PATH "/sdcard/muse/timers.txt"
#define TIME_VALID 1767225600   /* 2026-01-01 */
#define STALE_S 600

typedef struct {
    uint32_t id;
    time_t due;
    char ir[IR_NAME_MAX + 1];   /* 空＝不發紅外線 */
    char label[LABEL_MAX + 1];
} mk_timer_t;

static mk_timer_t s_t[MAX_TIMERS];
static int s_n;
static uint32_t s_next_id = 1;
static SemaphoreHandle_t s_lock;

static void save_locked(void)
{
    FILE *f = fopen(PATH ".tmp", "w");
    if (!f) return;
    bool ok = true;
    for (int i = 0; i < s_n && ok; i++) {
        ok = fprintf(f, "%lu %lld %s %s\n", (unsigned long)s_t[i].id, (long long)s_t[i].due,
                     s_t[i].ir[0] ? s_t[i].ir : "-", s_t[i].label) > 0;
    }
    ok = fclose(f) == 0 && ok;
    remove(PATH);   /* FAT 的 rename 不覆蓋 */
    if (!ok || rename(PATH ".tmp", PATH) != 0) ESP_LOGW(TAG, "timers not saved");
}

static void load(void)
{
    FILE *f = fopen(PATH, "r");
    if (!f) return;
    char line[160];
    time_t now = time(NULL);
    while (s_n < MAX_TIMERS && fgets(line, sizeof(line), f)) {
        mk_timer_t t = { 0 };
        unsigned long id;
        long long due;
        int used = 0;
        if (sscanf(line, "%lu %lld %32s %n", &id, &due, t.ir, &used) < 3 || !used) continue;
        t.id = (uint32_t)id;
        t.due = (time_t)due;
        if (!strcmp(t.ir, "-")) t.ir[0] = '\0';
        strlcpy(t.label, line + used, sizeof(t.label));
        t.label[strcspn(t.label, "\r\n")] = '\0';
        if (now >= TIME_VALID && now - t.due > STALE_S) continue;   /* 關機期間錯過太久的就算了 */
        s_t[s_n++] = t;
        if (t.id >= s_next_id) s_next_id = t.id + 1;
    }
    fclose(f);
    ESP_LOGI(TAG, "%d timer(s) loaded", s_n);
}

static void fire(const mk_timer_t *t)
{
    char say[LABEL_MAX + 32];
    snprintf(say, sizeof(say), "時間到：%s", t->label);
    ESP_LOGI(TAG, "fire #%lu %s%s%s", (unsigned long)t->id, t->label, t->ir[0] ? " + IR " : "", t->ir);
    muse_state_set_caption("⏰ %s", t->label);
    muse_state_poke();
    meowkit_say(say);
    if (t->ir[0]) ir_commands_send_local(t->ir);
}

static void task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(10000));   /* SD、時鐘、Wi-Fi 先就緒 */
#if CONFIG_MEOWKIT_SAY_SERVER
    say_server_start();   /* 網路已起來；順便在這裡開，省一個 task */
#endif
    meowkit_status_start();   /* 畫面右上角：區網／外網／語音離線 */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    load();
    xSemaphoreGive(s_lock);
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        time_t now = time(NULL);
        if (now < TIME_VALID) continue;
        mk_timer_t due[MAX_TIMERS];
        int nd = 0;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        for (int i = 0; i < s_n;) {
            if (s_t[i].due <= now) {
                due[nd++] = s_t[i];
                s_t[i] = s_t[--s_n];
            } else {
                i++;
            }
        }
        if (nd) save_locked();
        xSemaphoreGive(s_lock);
        for (int i = 0; i < nd; i++) fire(&due[i]);
    }
}

void timer_commands_start(void)
{
    s_lock = xSemaphoreCreateMutex();
    // stack 放 PSRAM：只碰 RAM 與 microSD（FAT 在 SD 上，不是內部 flash）
    if (!s_lock || xTaskCreatePinnedToCoreWithCaps(task, "mk_timer", 4096, NULL, 3, NULL, tskNO_AFFINITY,
                                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGE(TAG, "start failed");
    }
}

// ---- Muse 指令 ----

static cJSON *res(bool ok, cJSON *payload, const char *code, const char *msg)
{
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "ok", ok);
    if (ok) {
        cJSON_AddItemToObject(r, "payload", payload ? payload : cJSON_CreateObject());
    } else {
        cJSON *e = cJSON_AddObjectToObject(r, "error");
        cJSON_AddStringToObject(e, "code", code);
        cJSON_AddStringToObject(e, "message", msg);
    }
    return r;
}

/* "HH:MM"（裝置本地時間）→ 下一次出現的 UNIX 秒；格式錯回 0 */
static time_t next_at(const char *hhmm, time_t now)
{
    int h, m;
    if (sscanf(hhmm, "%d:%d", &h, &m) != 2 || h < 0 || h > 23 || m < 0 || m > 59) return 0;
    int64_t ms;
    int16_t off;
    uint8_t fl;
    muse_clock_get(&ms, &off, &fl);
    if (!off) off = 8 * 60;   /* 手機沒設時區：同 RTC 預設 +8 */
    time_t local = now + off * 60;
    time_t midnight = local - local % 86400;
    time_t t = midnight + h * 3600 + m * 60;
    if (t <= local) t += 86400;
    return t - off * 60;
}

static cJSON *item(const mk_timer_t *t, time_t now)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "id", t->id);
    cJSON_AddStringToObject(o, "label", t->label);
    cJSON_AddNumberToObject(o, "in_seconds", (double)(t->due - now));
    if (t->ir[0]) cJSON_AddStringToObject(o, "ir", t->ir);
    return o;
}

static cJSON *cmd_set(const cJSON *params)
{
    time_t now = time(NULL);
    if (now < TIME_VALID) return res(false, NULL, "no_clock", "the device doesn't know the time yet");
    const cJSON *sec = cJSON_GetObjectItem(params, "seconds"), *min = cJSON_GetObjectItem(params, "minutes");
    const cJSON *at = cJSON_GetObjectItem(params, "at"), *lb = cJSON_GetObjectItem(params, "label");
    const cJSON *ir = cJSON_GetObjectItem(params, "ir");
    time_t due = 0;
    if (cJSON_IsString(at)) {
        due = next_at(at->valuestring, now);
    } else {
        double s = (cJSON_IsNumber(sec) ? sec->valuedouble : 0) + (cJSON_IsNumber(min) ? min->valuedouble * 60 : 0);
        if (s >= 1 && s <= 7 * 86400) due = now + (time_t)s;
    }
    if (!due) return res(false, NULL, "invalid_params", "give minutes/seconds (up to 7 days) or at \"HH:MM\"");
    mk_timer_t t = { .due = due };
    strlcpy(t.label, cJSON_IsString(lb) && lb->valuestring[0] ? lb->valuestring : "計時", sizeof(t.label));
    for (char *c = t.label; *c; c++) {
        if (*c == '\n' || *c == '\r') *c = ' ';
    }
    if (cJSON_IsString(ir) && ir->valuestring[0]) strlcpy(t.ir, ir->valuestring, sizeof(t.ir));
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_n >= MAX_TIMERS) {
        xSemaphoreGive(s_lock);
        return res(false, NULL, "full", "8 timers already set; cancel one first");
    }
    t.id = s_next_id++;
    s_t[s_n++] = t;
    save_locked();
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "set #%lu in %lld s: %s", (unsigned long)t.id, (long long)(due - now), t.label);
    return res(true, item(&t, now), NULL, NULL);
}

static cJSON *cmd_list(void)
{
    time_t now = time(NULL);
    cJSON *p = cJSON_CreateObject();
    cJSON *arr = cJSON_AddArrayToObject(p, "timers");
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < s_n; i++) cJSON_AddItemToArray(arr, item(&s_t[i], now));
    xSemaphoreGive(s_lock);
    return res(true, p, NULL, NULL);
}

static cJSON *cmd_cancel(const cJSON *params)
{
    const cJSON *id = cJSON_GetObjectItem(params, "id"), *all = cJSON_GetObjectItem(params, "all");
    int removed = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < s_n;) {
        if (cJSON_IsTrue(all) || (cJSON_IsNumber(id) && s_t[i].id == (uint32_t)id->valueint)) {
            s_t[i] = s_t[--s_n];
            removed++;
        } else {
            i++;
        }
    }
    if (removed) save_locked();
    xSemaphoreGive(s_lock);
    if (!removed) return res(false, NULL, "not_found", "no such timer; see timer.list");
    cJSON *p = cJSON_CreateObject();
    cJSON_AddNumberToObject(p, "cancelled", removed);
    return res(true, p, NULL, NULL);
}

bool timer_commands_handles(const char *command)
{
    return command && (!strcmp(command, "timer.set") || !strcmp(command, "timer.list") ||
                       !strcmp(command, "timer.cancel"));
}

cJSON *timer_commands_handle(const char *command, const cJSON *params)
{
    if (!s_lock) return res(false, NULL, "unavailable", "timers not started");
    if (!strcmp(command, "timer.set")) return cmd_set(params);
    if (!strcmp(command, "timer.list")) return cmd_list();
    return cmd_cancel(params);
}

static cJSON *typed(const char *type, const char *desc)
{
    cJSON *p = cJSON_CreateObject();
    cJSON_AddStringToObject(p, "type", type);
    cJSON_AddStringToObject(p, "description", desc);
    return p;
}

static void add(cJSON *commands, const char *name, const char *desc, cJSON *opt)
{
    cJSON *c = cJSON_CreateObject();
    cJSON_AddStringToObject(c, "description", desc);
    cJSON_AddItemToObject(c, "required", cJSON_CreateObject());
    cJSON_AddItemToObject(c, "optional", opt ? opt : cJSON_CreateObject());
    cJSON_AddItemToObject(commands, name, c);
}

void timer_commands_register(cJSON *commands)
{
    cJSON *opt = cJSON_CreateObject();
    cJSON_AddItemToObject(opt, "minutes", typed("number", "Minutes from now"));
    cJSON_AddItemToObject(opt, "seconds", typed("number", "Seconds from now (added to minutes)"));
    cJSON_AddItemToObject(opt, "at", typed("string", "Instead: a time of day \"HH:MM\" (24 h, device local time), the next one"));
    cJSON_AddItemToObject(opt, "label", typed("string", "What to say when it goes off, in the user's language"));
    cJSON_AddItemToObject(opt, "ir", typed("string", "Also send this learned infrared signal (see ir.list), e.g. to turn the AC off"));
    add(commands, "timer.set",
        "Set a timer or alarm on the device. When it goes off the device shows and speaks the label, and "
        "can send a learned infrared signal. Kept across restarts. Up to 8.", opt);
    add(commands, "timer.list", "List the device's timers with seconds left.", NULL);
    opt = cJSON_CreateObject();
    cJSON_AddItemToObject(opt, "id", typed("integer", "Timer id from timer.list"));
    cJSON_AddItemToObject(opt, "all", typed("boolean", "Cancel every timer"));
    add(commands, "timer.cancel", "Cancel a timer by id, or all of them.", opt);
}

#endif  // CONFIG_MEOWKIT_TIMER
