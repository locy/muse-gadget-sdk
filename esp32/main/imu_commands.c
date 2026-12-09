// MeowKit 六軸＋指南針（CONFIG_MEOWKIT_IMU）：Muse 指令 motion.read / compass.read，
// 序列埠 >imu / >compass，搖桿左＝畫面顯示角度、右＝顯示方位。
// BMI270 在 I2C 0x68（共用板子的 bus，meowkit_i2c_bus）；BMM150 掛在 BMI270 的 AUX（0x10）。
// 第一次用才建立 sensor（上傳約 8 KB Bosch 初始化韌體），之後加速度＋計步＋磁力計一直開著。
// 座標一律轉成「螢幕座標」：x 往右、y 往上、z 朝向看螢幕的人。
#include "sdkconfig.h"
#if CONFIG_MEOWKIT_IMU

#include "imu_commands.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bmi270_api.h"
#include "driver/i2c_master.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "meowkit_features.h"
#include "meowkit_tts.h"
#include "muse_audio.h"
#include "muse_settings.h"
#include "muse_state.h"
#include "noise_control.h"

static const char *TAG = "imu";

#define BMI270_ADDR 0x68
#define BMM150_AUX_ADDR 0x10
#define G_PER_LSB (2.0f / 32768.0f)   /* ±2 g */
#define DEG (180.0f / (float)M_PI)

/* 晶片座標 → 螢幕座標。ponytail: 依實測（螢幕朝上平放讀到 z≈-1g）先設為繞 x 轉 180°；
 * 用搖桿左確認：平放應顯示「面朝上、俯仰 0 翻滾 0」，不對就改這兩組號誌 */
static const int8_t kAccSign[3] = { 1, -1, -1 };
static const int8_t kMagSign[3] = { 1, -1, -1 };   /* BMM150 假設與 BMI270 同向 */

i2c_master_bus_handle_t meowkit_i2c_bus(void);

static bmi270_handle_t s_imu;
static bool s_mag_ok;
static SemaphoreHandle_t s_lock;

/* ---- BMM150 出廠校正參數（Bosch bmm150.c 的 trim 與補償公式） ---- */
static struct {
    int8_t x1, y1, x2, y2, xy2;
    uint8_t xy1;
    int16_t z2, z3, z4;
    uint16_t z1, xyz1;
} s_trim;
/* 硬鐵校正：校正模式 15 秒內記下各軸極值，中心即偏移；存 SD 卡，開機讀回 */
#define CAL_PATH "/sdcard/muse/compass.cal"
#define CAL_SECONDS 15
static float s_off[3];
static bool s_cal;

static void cal_load(void)
{
    FILE *f = fopen(CAL_PATH, "r");
    if (!f) return;
    s_cal = fscanf(f, "%f %f %f", &s_off[0], &s_off[1], &s_off[2]) == 3;
    fclose(f);
    if (s_cal) ESP_LOGI(TAG, "compass calibration loaded");
}

static void cal_save(void)
{
    FILE *f = fopen(CAL_PATH ".tmp", "w");
    if (!f) return;
    bool ok = fprintf(f, "%.2f %.2f %.2f\n", s_off[0], s_off[1], s_off[2]) > 0;
    ok = fclose(f) == 0 && ok;
    remove(CAL_PATH);   /* FAT 的 rename 不覆蓋 */
    if (!ok || rename(CAL_PATH ".tmp", CAL_PATH) != 0) ESP_LOGW(TAG, "compass calibration not saved");
}

static bool imu_up(void);
static int8_t aux_rd(uint8_t reg, uint8_t *d, uint16_t n) { return bmi270_aux_read(s_imu, reg, d, n); }
static int8_t aux_wr(uint8_t reg, uint8_t v) { return bmi270_aux_write(s_imu, reg, &v, 1); }

static bool bmm150_up(void)
{
    bmi270_aux_config_t cfg = {
        .aux_en = BMI2_ENABLE, .manual_en = BMI2_ENABLE, .man_rd_burst = BMI2_AUX_READ_LEN_3,
        .aux_rd_burst = BMI2_AUX_READ_LEN_3, .odr = BMI2_AUX_ODR_25HZ, .i2c_device_addr = BMM150_AUX_ADDR,
        .read_addr = 0x42,
    };
    uint8_t id = 0, t1[4], t2[10];
    if (bmi270_aux_set_config(s_imu, &cfg) != BMI2_OK || aux_wr(0x4B, 0x01) != BMI2_OK) {   /* power on */
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(5));
    if (aux_rd(0x40, &id, 1) != BMI2_OK || id != 0x32) {
        ESP_LOGW(TAG, "BMM150 not found on BMI270 AUX (id 0x%02x)", id);
        return false;
    }
    if (aux_rd(0x5D, t1, 2) != BMI2_OK || aux_rd(0x62, t2, 10) != BMI2_OK) return false;
    uint8_t t3[2];
    if (aux_rd(0x70, t3, 2) != BMI2_OK) return false;
    s_trim.x1 = (int8_t)t1[0];
    s_trim.y1 = (int8_t)t1[1];
    s_trim.z4 = (int16_t)(t2[1] << 8 | t2[0]);   /* 0x62 */
    s_trim.x2 = (int8_t)t2[2];                   /* 0x64 */
    s_trim.y2 = (int8_t)t2[3];                   /* 0x65 */
    s_trim.z2 = (int16_t)(t2[7] << 8 | t2[6]);   /* 0x68 */
    s_trim.z1 = (uint16_t)(t2[9] << 8 | t2[8]);  /* 0x6A */
    uint8_t t4[4];
    if (aux_rd(0x6C, t4, 4) != BMI2_OK) return false;
    s_trim.xyz1 = (uint16_t)((t4[1] & 0x7F) << 8 | t4[0]);
    s_trim.z3 = (int16_t)(t4[3] << 8 | t4[2]);
    s_trim.xy2 = (int8_t)t3[0];
    s_trim.xy1 = t3[1];
    /* 一般精度（XY 9 次、Z 15 次平均），normal mode 10 Hz */
    aux_wr(0x51, 0x04);
    aux_wr(0x52, 0x0E);
    aux_wr(0x4C, 0x00);
    cal_load();
    ESP_LOGI(TAG, "BMM150 ready");
    return true;
}

static float comp_xy(int16_t raw, uint16_t rhall, int8_t d1, int8_t d2)
{
    if (raw == -4096 || !s_trim.xyz1) return NAN;
    float r = rhall ? (float)rhall : (float)s_trim.xyz1;
    float v = (float)s_trim.xyz1 * 16384.0f / r - 16384.0f;
    float a = (float)s_trim.xy2 * (v * v / 268435456.0f) + v * (float)s_trim.xy1 / 16384.0f;
    float b = ((float)d2 + 160.0f) * (a + 256.0f) * raw;
    return (b / 8192.0f + (float)d1 * 8.0f) / 16.0f;
}

static float comp_z(int16_t raw, uint16_t rhall)
{
    if (raw == -16384 || !s_trim.z2 || !s_trim.z1 || !s_trim.xyz1 || !rhall) return NAN;
    float z0 = (float)raw - (float)s_trim.z4;
    float z1 = (float)rhall - (float)s_trim.xyz1;
    float z4 = (float)s_trim.z2 + (float)s_trim.z1 * (float)rhall / 32768.0f;
    return ((z0 * 131072.0f - (float)s_trim.z3 * z1) / (z4 * 4.0f)) / 16.0f;
}

/* µT，螢幕座標；raw 為 true 時不扣硬鐵偏移（校正模式用） */
static bool read_mag_raw(float m[3], bool raw_only);

static bool read_mag(float m[3], bool *calibrated)
{
    if (!read_mag_raw(m, false)) return false;
    *calibrated = s_cal;
    return true;
}

static bool read_mag_raw(float m[3], bool raw_only)
{
    uint8_t d[8];
    if (!s_mag_ok || aux_rd(0x42, d, 8) != BMI2_OK) return false;
    int16_t x = (int16_t)(d[1] << 8 | d[0]) >> 3, y = (int16_t)(d[3] << 8 | d[2]) >> 3;
    int16_t z = (int16_t)(d[5] << 8 | d[4]) >> 1;
    uint16_t rhall = (uint16_t)(d[7] << 8 | d[6]) >> 2;
    float raw[3] = { comp_xy(x, rhall, s_trim.x1, s_trim.x2), comp_xy(y, rhall, s_trim.y1, s_trim.y2),
                     comp_z(z, rhall) };
    for (int i = 0; i < 3; i++) {
        if (isnan(raw[i])) return false;
        m[i] = raw[i] * kMagSign[i] - (raw_only || !s_cal ? 0 : s_off[i]);
    }
    return true;
}

/* 校正模式：CAL_SECONDS 秒、10 Hz 取樣，畫面倒數；三軸都轉過（極差 > 30 µT，地磁約 45 µT）才採用 */
static bool calibrate(void)
{
    float lo[3] = { 1e9f, 1e9f, 1e9f }, hi[3] = { -1e9f, -1e9f, -1e9f }, m[3];
    if (!imu_up() || !s_mag_ok) return false;
    for (int t = 0; t < CAL_SECONDS * 10; t++) {
        if (t % 10 == 0) {
            muse_state_set_caption("指南針校正中 %d 秒\n拿著在空中轉圈、翻面", CAL_SECONDS - t / 10);
            muse_state_poke();
        }
        if (read_mag_raw(m, true)) {
            for (int i = 0; i < 3; i++) {
                if (m[i] < lo[i]) lo[i] = m[i];
                if (m[i] > hi[i]) hi[i] = m[i];
            }
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    for (int i = 0; i < 3; i++) {
        if (hi[i] - lo[i] < 30.0f) {
            ESP_LOGW(TAG, "calibration: axis %d only spread %.0f uT", i, hi[i] - lo[i]);
            muse_state_set_caption("校正不完整：請轉大一點、每一面都翻到");
            return false;
        }
    }
    for (int i = 0; i < 3; i++) s_off[i] = (hi[i] + lo[i]) / 2;
    s_cal = true;
    cal_save();
    ESP_LOGI(TAG, "compass calibrated: offset %.1f %.1f %.1f uT", s_off[0], s_off[1], s_off[2]);
    muse_state_set_caption("指南針校正完成");
    return true;
}

static bool imu_up(void)
{
    if (s_imu) return true;
    i2c_master_bus_handle_t bus = meowkit_i2c_bus();
    if (!bus || bmi270_sensor_create_from_master_bus_with_address(bus, BMI270_ADDR, &s_imu, NULL,
                                                                  BMI2_GYRO_CROSS_SENS_ENABLE) != ESP_OK) {
        ESP_LOGW(TAG, "BMI270 init failed");
        s_imu = NULL;
        return false;
    }
    struct bmi2_sens_config cfg = { .type = BMI2_ACCEL };
    int8_t r = bmi270_get_sensor_config(&cfg, 1, s_imu);
    if (r == BMI2_OK) {
        cfg.cfg.acc.odr = BMI2_ACC_ODR_25HZ;
        cfg.cfg.acc.range = BMI2_ACC_RANGE_2G;
        cfg.cfg.acc.bwp = BMI2_ACC_NORMAL_AVG4;
        cfg.cfg.acc.filter_perf = BMI2_POWER_OPT_MODE;
        r = bmi270_set_sensor_config(&cfg, 1, s_imu);
    }
    const uint8_t on[] = { BMI2_ACCEL, BMI2_STEP_COUNTER, BMI2_AUX };
    if (r == BMI2_OK) r = bmi270_sensor_enable(on, sizeof(on), s_imu);
    if (r != BMI2_OK) ESP_LOGW(TAG, "BMI270 config failed (%d)", r);
    s_mag_ok = bmm150_up();
    vTaskDelay(pdMS_TO_TICKS(60));   /* 第一筆資料 */
    ESP_LOGI(TAG, "BMI270 ready");
    return true;
}

static bool read_acc(float a[3])
{
    struct bmi2_sens_data d = { 0 };
    if (bmi2_get_sensor_data(&d, s_imu) != BMI2_OK) return false;
    a[0] = kAccSign[0] * d.acc.x * G_PER_LSB;
    a[1] = kAccSign[1] * d.acc.y * G_PER_LSB;
    a[2] = kAccSign[2] * d.acc.z * G_PER_LSB;
    return true;
}

static const char *orientation(const float a[3])
{
    float ax = fabsf(a[0]), ay = fabsf(a[1]), az = fabsf(a[2]);
    if (az >= ax && az >= ay) return a[2] > 0 ? "face_up" : "face_down";
    if (ay >= ax) return a[1] > 0 ? "upright" : "upside_down";
    return a[0] > 0 ? "on_left_side" : "on_right_side";   /* 重力反作用朝 +x＝左側著地 */
}

static const char *orientation_zh(const char *o)
{
    static const char *const map[][2] = {
        { "face_up", "面朝上" }, { "face_down", "面朝下" }, { "upright", "直立" },
        { "upside_down", "倒立" }, { "on_left_side", "左側躺" }, { "on_right_side", "右側躺" },
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (!strcmp(o, map[i][0])) return map[i][1];
    }
    return o;
}

/* 螢幕「上方」所指的方位，0＝北、順時針。用重力把磁場投影到水平面：E = M×U、N = U×E */
static float heading_deg(const float a[3], const float m[3])
{
    float e[3] = { m[1] * a[2] - m[2] * a[1], m[2] * a[0] - m[0] * a[2], m[0] * a[1] - m[1] * a[0] };
    float n[3] = { a[1] * e[2] - a[2] * e[1], a[2] * e[0] - a[0] * e[2], a[0] * e[1] - a[1] * e[0] };
    /* 平放時用螢幕上方 (0,1,0)；直立時（螢幕面向人）改用螢幕背後 (0,0,-1)＝人面對的方向 */
    bool flat = fabsf(a[2]) > fabsf(a[1]);
    float fe = flat ? e[1] : -e[2], fn = flat ? n[1] : -n[2];
    float h = atan2f(fe, fn) * DEG;
    return h < 0 ? h + 360.0f : h;
}

static const char *compass_point(float h)
{
    static const char *const pts[] = { "北", "東北", "東", "東南", "南", "西南", "西", "西北" };
    return pts[(int)((h + 22.5f) / 45.0f) % 8];
}

static void add_num(cJSON *o, const char *k, float v, int scale)
{
    cJSON_AddNumberToObject(o, k, lroundf(v * scale) / (double)scale);
}

/* motion：一次讀加速度＋步數；compass：方位。失敗回 NULL */
static cJSON *read_motion(void)
{
    cJSON *p = NULL;
    float a[3];
    struct bmi2_feat_sensor_data steps = { .type = BMI2_STEP_COUNTER };
    if (imu_up() && read_acc(a)) {
        p = cJSON_CreateObject();
        cJSON *acc = cJSON_AddObjectToObject(p, "accel_g");
        add_num(acc, "x", a[0], 100);
        add_num(acc, "y", a[1], 100);
        add_num(acc, "z", a[2], 100);
        add_num(p, "pitch_deg", atan2f(a[1], a[2]) * DEG, 1);   /* 螢幕上緣抬起為正 */
        add_num(p, "roll_deg", atan2f(a[0], sqrtf(a[1] * a[1] + a[2] * a[2])) * DEG, 1);   /* 右緣抬起為正 */
        cJSON_AddStringToObject(p, "orientation", orientation(a));
        if (bmi270_get_feature_data(&steps, 1, s_imu) == BMI2_OK) {
            cJSON_AddNumberToObject(p, "steps", steps.sens_data.step_counter_output);
        }
    }
    return p;
}

static cJSON *read_compass(void)
{
    float a[3], m[3];
    bool cal = false;
    if (!imu_up() || !read_acc(a) || !read_mag(m, &cal)) return NULL;
    float h = heading_deg(a, m);
    cJSON *p = cJSON_CreateObject();
    add_num(p, "heading_deg", h, 1);
    cJSON_AddStringToObject(p, "direction", compass_point(h));
    cJSON_AddBoolToObject(p, "calibrated", cal);
    cJSON *f = cJSON_AddObjectToObject(p, "field_ut");
    add_num(f, "x", m[0], 10);
    add_num(f, "y", m[1], 10);
    add_num(f, "z", m[2], 10);
    return p;
}

// ---- 工作 task（第一次要上傳初始化韌體，不在呼叫端做） ----

typedef enum { JOB_MOTION, JOB_COMPASS, JOB_CALIBRATE, JOB_SHOW_MOTION, JOB_SHOW_COMPASS, JOB_START } job_kind_t;

typedef struct {
    job_kind_t kind;
    char request_id[64];   /* 空：序列埠或畫面 */
    uint64_t session_generation;
} job_t;
static QueueHandle_t s_jobs;

static cJSON *result(cJSON *payload, const char *what)
{
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "ok", payload != NULL);
    if (payload) {
        cJSON_AddItemToObject(r, "payload", payload);
    } else {
        cJSON *e = cJSON_AddObjectToObject(r, "error");
        cJSON_AddStringToObject(e, "code", "hardware");
        cJSON_AddStringToObject(e, "message", what);
    }
    return r;
}

static void show(job_kind_t kind)
{
    if (kind == JOB_SHOW_MOTION) {
        cJSON *p = read_motion();
        if (!p) {
            muse_state_set_caption("六軸感測器沒有回應");
        } else {
            muse_state_set_caption("%s\n俯仰 %d°  翻滾 %d°", orientation_zh(cJSON_GetObjectItem(p, "orientation")->valuestring),
                                   cJSON_GetObjectItem(p, "pitch_deg")->valueint,
                                   cJSON_GetObjectItem(p, "roll_deg")->valueint);
        }
        cJSON_Delete(p);
        return;
    }
    if (imu_up() && s_mag_ok && !s_cal) {
        calibrate();   /* 還沒校正過：直接進校正模式 */
        return;
    }
    cJSON *p = read_compass();
    if (!p) {
        muse_state_set_caption("指南針沒有回應");
    } else {
        muse_state_set_caption("方位 %d° %s%s", cJSON_GetObjectItem(p, "heading_deg")->valueint,
                               cJSON_GetObjectItem(p, "direction")->valuestring,
                               cJSON_IsTrue(cJSON_GetObjectItem(p, "calibrated")) ? "" : "\n（未校正：拿著轉一圈）");
    }
    cJSON_Delete(p);
}

/* ---- 常駐手勢（10 Hz）：翻面靜音、搖一搖重播上一則回覆 ---- */
static bool s_monitor;

static void monitor_tick(void)
{
    static int64_t s_down_since, s_up_since, s_win, s_last_shake;
    static bool s_muted;
    static int s_hits;
    float a[3];
    if (!s_imu || (!s_muted && !mk_feature("gestures")) || !read_acc(a)) return;   /* 靜音中關掉也要能恢復 */
    int64_t now = esp_timer_get_time();
    if (a[2] < -0.8f) {   /* 螢幕朝下 */
        s_up_since = 0;
        if (!s_down_since) s_down_since = now;
        if (!s_muted && now - s_down_since > 1500000) {
            s_muted = true;
            muse_audio_set_volume(0);   /* 只改當下音量，不存設定 */
            ESP_LOGI(TAG, "face down: muted");
        }
    } else {
        s_down_since = 0;
        if (s_muted) {
            if (!s_up_since) s_up_since = now;
            if (now - s_up_since > 500000) {
                s_muted = false;
                muse_audio_set_volume(muse_settings_volume());
                muse_state_set_caption("取消靜音");
                ESP_LOGI(TAG, "face up: volume back");
            }
        }
    }
    /* 搖一搖：1 秒內 3 次超過 1.7 g（量程 ±2 g，走路約 1.2 g） */
    float g = sqrtf(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
    if (g > 1.7f && !s_muted) {
        if (now - s_win > 1000000) {
            s_win = now;
            s_hits = 0;
        }
        if (++s_hits >= 3 && now - s_last_shake > 3000000) {
            s_last_shake = now;
            s_hits = 0;
            ESP_LOGI(TAG, "shake: replay");
            muse_state_set_caption(meowkit_replay_last() ? "重播上一則回覆" : "還沒有可以重播的回覆");
            muse_state_poke();
        }
    }
}

static void worker(void *arg)
{
    (void)arg;
    for (job_t job;;) {
        if (xQueueReceive(s_jobs, &job, s_monitor ? pdMS_TO_TICKS(100) : portMAX_DELAY) != pdTRUE) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            monitor_tick();
            xSemaphoreGive(s_lock);
            continue;
        }
        if (job.kind == JOB_START) {
            vTaskDelay(pdMS_TO_TICKS(8000));   /* 等開機的 I2C、畫面、Wi-Fi 先就緒 */
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_monitor = imu_up();
            xSemaphoreGive(s_lock);
            continue;
        }
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (job.kind == JOB_SHOW_MOTION || job.kind == JOB_SHOW_COMPASS) {
            show(job.kind);
            xSemaphoreGive(s_lock);
            continue;
        }
        bool compass = job.kind == JOB_COMPASS || job.kind == JOB_CALIBRATE;
        cJSON *p;
        if (job.kind == JOB_CALIBRATE) {
            p = calibrate() ? read_compass() : NULL;
        } else {
            p = compass ? read_compass() : read_motion();
        }
        xSemaphoreGive(s_lock);
        if (job.request_id[0]) {
            noise_ctrl_send_command_result(job.session_generation, job.request_id,
                                           result(p, job.kind == JOB_CALIBRATE
                                                         ? "calibration incomplete: turn it more, every side"
                                                     : compass ? "compass (BMM150) not responding"
                                                               : "motion sensor (BMI270) not responding"));
            continue;
        }
        char *txt = p ? cJSON_PrintUnformatted(p) : NULL;   /* 序列埠 */
        printf("@%s %s\n", compass ? "compass" : "imu", txt ? txt : "{\"ok\":false}");
        free(txt);
        cJSON_Delete(p);
    }
}

static bool post(job_kind_t kind, const char *request_id, uint64_t gen)
{
    if (!s_jobs) {
        s_lock = xSemaphoreCreateMutex();
        s_jobs = xQueueCreate(3, sizeof(job_t));
        // stack 放 PSRAM：這個 task 不寫 flash
        if (!s_lock || !s_jobs ||
            xTaskCreatePinnedToCoreWithCaps(worker, "imu_cmd", 4096, NULL, 4, NULL, tskNO_AFFINITY,
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
            ESP_LOGE(TAG, "worker start failed");
            return false;   /* ponytail: 半初始化就放著，之後每次都回失敗 */
        }
    }
    job_t job = { .kind = kind, .session_generation = gen };
    if (request_id) strlcpy(job.request_id, request_id, sizeof(job.request_id));
    return xQueueSend(s_jobs, &job, 0) == pdTRUE;
}

// ---- 對外 ----

bool imu_commands_handles(const char *command)
{
    return command && (!strcmp(command, "motion.read") || !strcmp(command, "compass.read") ||
                       !strcmp(command, "compass.calibrate"));
}

static void add(cJSON *commands, const char *name, const char *desc, int timeout_ms)
{
    cJSON *c = cJSON_CreateObject();
    cJSON_AddStringToObject(c, "description", desc);
    cJSON_AddItemToObject(c, "required", cJSON_CreateObject());
    cJSON_AddItemToObject(c, "optional", cJSON_CreateObject());
    cJSON_AddNumberToObject(c, "timeout_ms", timeout_ms);
    cJSON_AddItemToObject(commands, name, c);
}

void imu_commands_register(cJSON *commands)
{
    add(commands, "motion.read",
        "Read the device's motion sensor: acceleration in g, pitch (top edge up is positive) and roll "
        "(right edge up is positive) in degrees, how it is lying (face_up, face_down, upright, "
        "upside_down, on_left_side, on_right_side) and the step count since the sensor started.", 10000);
    add(commands, "compass.read",
        "Read the compass: heading in degrees clockwise from magnetic north that the top of the screen "
        "points to (or, held upright facing the user, the direction the user faces), the compass "
        "point in Chinese, and whether it is calibrated. If not calibrated, use compass.calibrate.", 10000);
    add(commands, "compass.calibrate",
        "Calibrate the compass: for 15 seconds the user must turn the device around in the air, "
        "flipping it over every side (the screen counts down). Tell the user to do so before calling. "
        "Returns the heading afterwards, or an error if it wasn't turned enough. Saved on the microSD.",
        30000);
}

cJSON *imu_commands_handle(const char *command, const cJSON *params, const char *request_id,
                           uint64_t session_generation)
{
    (void)params;
    job_kind_t kind = !strcmp(command, "compass.calibrate") ? JOB_CALIBRATE
                      : !strcmp(command, "compass.read")    ? JOB_COMPASS
                                                            : JOB_MOTION;
    if (!request_id || strlen(request_id) >= sizeof(((job_t *)0)->request_id) ||
        !post(kind, request_id, session_generation)) {
        return result(NULL, "sensor busy or unavailable");
    }
    cJSON *async = cJSON_CreateObject();
    cJSON_AddBoolToObject(async, "_async", true);
    return async;
}

bool imu_console_command(const char *line)
{
    if (!strcmp(line, "imu")) return post(JOB_MOTION, NULL, 0) || printf("@imu {\"ok\":false}\n");
    if (!strcmp(line, "compass")) return post(JOB_COMPASS, NULL, 0) || printf("@compass {\"ok\":false}\n");
    if (!strcmp(line, "compass.cal")) return post(JOB_CALIBRATE, NULL, 0) || printf("@compass {\"ok\":false}\n");
    return false;
}

/* 開機呼叫：BMI270 常駐，開翻面靜音與搖一搖重播 */
void imu_commands_start(void)
{
    post(JOB_START, NULL, 0);
}

/* 板子的搖桿左右（board_meowkit_s3.c 以 weak 符號呼叫）：-1 左＝角度、1 右＝方位 */
void meowkit_joystick_side(int dir)
{
    post(dir < 0 ? JOB_SHOW_MOTION : JOB_SHOW_COMPASS, NULL, 0);
}

#endif  // CONFIG_MEOWKIT_IMU
