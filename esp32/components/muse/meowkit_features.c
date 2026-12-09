// MeowKit 功能開關（CONFIG_MEOWKIT_TIMER 一起編）：要用再開，省內部 RAM。
// 存 /sdcard/muse/features.txt（每行 name=0/1），Muse 指令 device.features、序列埠 >features / >feature=name:0|1，
// 改了立刻生效（各模組在用到時讀 mk_feature()）。
// 內部 RAM 實測（2026-12，開機穩定後）：say_direct 常駐約 2.7 KB；長輪詢連線約 2.9 KB（已改短輪詢）；gestures 約 0.25 KB。
#include "sdkconfig.h"
#if CONFIG_MEOWKIT_TIMER

#include "meowkit_features.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"

static const char *TAG = "features";

#define PATH "/sdcard/muse/features.txt"

typedef struct {
    const char *name;
    bool on;
    const char *desc;
} feature_t;

static feature_t s_f[] = {
    { "say_poll", true, "Speak messages pushed to the TTS server's POST /say (checks every 5 s; ~0 KB RAM)" },
    { "say_direct", false, "Device's own POST :8080/say for the same LAN (~2.7 KB internal RAM while on)" },
    { "gestures", true, "Face-down mute and shake to replay the last reply (~0.25 KB)" },
};
#define N (sizeof(s_f) / sizeof(s_f[0]))
static bool s_loaded;
static void (*s_apply)(const char *name, bool on);

static feature_t *find(const char *name)
{
    for (size_t i = 0; i < N; i++) {
        if (!strcmp(s_f[i].name, name)) return &s_f[i];
    }
    return NULL;
}

static void load(void)
{
    if (s_loaded) return;
    FILE *f = fopen(PATH, "r");
    if (!f) return;   /* SD 還沒掛上或沒有檔：用預設，下次再試 */
    s_loaded = true;
    char line[64], name[32];
    int v;
    while (fgets(line, sizeof(line), f)) {
        feature_t *ft;
        if (sscanf(line, "%31[^=]=%d", name, &v) == 2 && (ft = find(name))) ft->on = v != 0;
    }
    fclose(f);
}

static void save(void)
{
    FILE *f = fopen(PATH ".tmp", "w");
    if (!f) return;
    bool ok = true;
    for (size_t i = 0; i < N && ok; i++) ok = fprintf(f, "%s=%d\n", s_f[i].name, s_f[i].on) > 0;
    ok = fclose(f) == 0 && ok;
    remove(PATH);   /* FAT 的 rename 不覆蓋 */
    if (!ok || rename(PATH ".tmp", PATH) != 0) ESP_LOGW(TAG, "not saved");
    s_loaded = true;
}

bool mk_feature(const char *name)
{
    load();
    feature_t *f = find(name);
    return f && f->on;
}

void mk_feature_on_change(void (*apply)(const char *name, bool on))
{
    s_apply = apply;
}

bool mk_feature_set(const char *name, bool on)
{
    load();
    feature_t *f = find(name);
    if (!f) return false;
    if (f->on != on) {
        f->on = on;
        save();
        ESP_LOGI(TAG, "%s %s", name, on ? "on" : "off");
        if (s_apply) s_apply(name, on);
    }
    return true;
}

int mk_feature_count(void)
{
    return (int)N;
}

const char *mk_feature_name(int i)
{
    return i >= 0 && i < (int)N ? s_f[i].name : NULL;
}

const char *mk_feature_label(int i)
{
    /* 設定頁用的短名（設定頁字型只有拉丁字） */
    static const char *const labels[] = { "Push from server", "Push direct :8080", "Flip mute & shake" };
    return i >= 0 && i < (int)N ? labels[i] : NULL;
}

static cJSON *list(void)
{
    cJSON *p = cJSON_CreateObject();
    for (size_t i = 0; i < N; i++) cJSON_AddBoolToObject(p, s_f[i].name, mk_feature(s_f[i].name));
    return p;
}

cJSON *mk_features_command(const cJSON *params)
{
    const cJSON *name = cJSON_GetObjectItem(params, "name"), *on = cJSON_GetObjectItem(params, "on");
    cJSON *r = cJSON_CreateObject();
    if (cJSON_IsString(name)) {
        if (!cJSON_IsBool(on) || !mk_feature_set(name->valuestring, cJSON_IsTrue(on))) {
            cJSON_AddBoolToObject(r, "ok", false);
            cJSON *e = cJSON_AddObjectToObject(r, "error");
            cJSON_AddStringToObject(e, "code", "invalid_params");
            cJSON_AddStringToObject(e, "message", "unknown feature, or on is not true/false");
            return r;
        }
    }
    cJSON_AddBoolToObject(r, "ok", true);
    cJSON_AddItemToObject(r, "payload", list());
    return r;
}

void mk_features_register(cJSON *commands)
{
    char desc[512] = "List or switch the device's optional features (each takes effect at once, kept on the microSD): ";
    for (size_t i = 0; i < N; i++) {
        strlcat(desc, s_f[i].name, sizeof(desc));
        strlcat(desc, " - ", sizeof(desc));
        strlcat(desc, s_f[i].desc, sizeof(desc));
        strlcat(desc, i + 1 < N ? "; " : ".", sizeof(desc));
    }
    cJSON *c = cJSON_CreateObject();
    cJSON_AddStringToObject(c, "description", desc);
    cJSON_AddItemToObject(c, "required", cJSON_CreateObject());
    cJSON *opt = cJSON_CreateObject();
    cJSON *n = cJSON_AddObjectToObject(opt, "name");
    cJSON_AddStringToObject(n, "type", "string");
    cJSON_AddStringToObject(n, "description", "Feature to switch; leave out to just list");
    cJSON *o = cJSON_AddObjectToObject(opt, "on");
    cJSON_AddStringToObject(o, "type", "boolean");
    cJSON_AddItemToObject(c, "optional", opt);
    cJSON_AddItemToObject(commands, "device.features", c);
}

bool mk_features_console(const char *line)
{
    if (!strcmp(line, "features")) {
        cJSON *l = list();
        char *s = cJSON_PrintUnformatted(l);
        printf("@features %s\n", s ? s : "{}");
        free(s);
        cJSON_Delete(l);
        return true;
    }
    if (strncmp(line, "feature=", 8)) return false;
    char name[32];
    int v;
    bool ok = sscanf(line + 8, "%31[^:]:%d", name, &v) == 2 && mk_feature_set(name, v != 0);
    printf("@feature %s\n", ok ? "ok" : "error");
    return true;
}

#endif  // CONFIG_MEOWKIT_TIMER
