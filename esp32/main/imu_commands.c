// MeowKit 六軸（CONFIG_MEOWKIT_IMU）：Muse 指令 motion.read，序列埠 >imu。
// BMI270 在 I2C 0x68，共用板子的 bus（meowkit_i2c_bus）；Espressif bmi270_sensor 負責載入 Bosch 初始化韌體。
// 第一次讀才建立 sensor 並開加速度＋計步，之後一直開著（耗電約 0.2 mA）。
// ponytail: 軸向先照晶片座標；裝上殼的實際方向對好後再改 to_screen()。磁力計 BMM150（BMI270 aux）尚未接。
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
#include "noise_control.h"

static const char *TAG = "imu";

#define BMI270_ADDR 0x68
#define G_PER_LSB (2.0f / 32768.0f)   /* ±2 g */

i2c_master_bus_handle_t meowkit_i2c_bus(void);

static bmi270_handle_t s_imu;
static SemaphoreHandle_t s_lock;

static bool imu_up(void)
{
    if (s_imu) {
        return true;
    }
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
    const uint8_t on[] = { BMI2_ACCEL, BMI2_STEP_COUNTER };
    if (r == BMI2_OK) r = bmi270_sensor_enable(on, sizeof(on), s_imu);
    if (r != BMI2_OK) {
        ESP_LOGW(TAG, "BMI270 config failed (%d)", r);
    }
    vTaskDelay(pdMS_TO_TICKS(60));   /* 第一筆資料 */
    ESP_LOGI(TAG, "BMI270 ready");
    return true;
}

static const char *orientation(float x, float y, float z)
{
    float ax = fabsf(x), ay = fabsf(y), az = fabsf(z);
    if (az >= ax && az >= ay) return z > 0 ? "face_up" : "face_down";
    if (ay >= ax) return y > 0 ? "upright" : "upside_down";
    return x > 0 ? "on_right_side" : "on_left_side";
}

/* 讀一次；失敗回 NULL */
static cJSON *read_motion(void)
{
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    if (!s_lock || xSemaphoreTake(s_lock, pdMS_TO_TICKS(2000)) != pdTRUE) return NULL;
    cJSON *p = NULL;
    struct bmi2_sens_data d = { 0 };
    struct bmi2_feat_sensor_data steps = { .type = BMI2_STEP_COUNTER };
    if (imu_up() && bmi2_get_sensor_data(&d, s_imu) == BMI2_OK) {
        float x = d.acc.x * G_PER_LSB, y = d.acc.y * G_PER_LSB, z = d.acc.z * G_PER_LSB;
        float pitch = atan2f(-x, sqrtf(y * y + z * z)) * 180.0f / (float)M_PI;
        float roll = atan2f(y, z) * 180.0f / (float)M_PI;
        p = cJSON_CreateObject();
        cJSON *acc = cJSON_AddObjectToObject(p, "accel_g");
        cJSON_AddNumberToObject(acc, "x", lroundf(x * 100) / 100.0);
        cJSON_AddNumberToObject(acc, "y", lroundf(y * 100) / 100.0);
        cJSON_AddNumberToObject(acc, "z", lroundf(z * 100) / 100.0);
        cJSON_AddNumberToObject(p, "pitch_deg", roundf(pitch));
        cJSON_AddNumberToObject(p, "roll_deg", roundf(roll));
        cJSON_AddStringToObject(p, "orientation", orientation(x, y, z));
        if (bmi270_get_feature_data(&steps, 1, s_imu) == BMI2_OK) {
            cJSON_AddNumberToObject(p, "steps", steps.sens_data.step_counter_output);
        }
    }
    xSemaphoreGive(s_lock);
    return p;
}

// ---- Muse 指令（非同步：第一次要上傳約 8 KB 初始化韌體） ----

typedef struct {
    char request_id[64];
    uint64_t session_generation;
} job_t;
static QueueHandle_t s_jobs;

static cJSON *result(cJSON *payload)
{
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "ok", payload != NULL);
    if (payload) {
        cJSON_AddItemToObject(r, "payload", payload);
    } else {
        cJSON *e = cJSON_AddObjectToObject(r, "error");
        cJSON_AddStringToObject(e, "code", "hardware");
        cJSON_AddStringToObject(e, "message", "motion sensor (BMI270) not responding");
    }
    return r;
}

static void worker(void *arg)
{
    (void)arg;
    for (job_t job;;) {
        if (xQueueReceive(s_jobs, &job, portMAX_DELAY) != pdTRUE) continue;
        cJSON *p = read_motion();
        if (job.request_id[0]) {
            noise_ctrl_send_command_result(job.session_generation, job.request_id, result(p));
            continue;
        }
        char *txt = p ? cJSON_PrintUnformatted(p) : NULL;   /* 序列埠 >imu */
        printf("@imu %s\n", txt ? txt : "{\"ok\":false}");
        free(txt);
        cJSON_Delete(p);
    }
}

static bool worker_up(void)
{
    if (s_jobs) return true;
    s_jobs = xQueueCreate(2, sizeof(job_t));
    // stack 放 PSRAM：這個 task 不寫 flash
    if (!s_jobs || xTaskCreatePinnedToCoreWithCaps(worker, "imu_cmd", 4096, NULL, 4, NULL, tskNO_AFFINITY,
                                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        if (s_jobs) vQueueDelete(s_jobs);
        s_jobs = NULL;
        return false;
    }
    return true;
}

bool imu_commands_handles(const char *command)
{
    return command && !strcmp(command, "motion.read");
}

void imu_commands_register(cJSON *commands)
{
    cJSON *c = cJSON_CreateObject();
    cJSON_AddStringToObject(c, "description",
                            "Read the device's motion sensor: acceleration in g, pitch and roll in degrees, "
                            "how it is lying (face_up, face_down, upright, upside_down, on_left_side, "
                            "on_right_side) and the step count since the sensor started.");
    cJSON_AddItemToObject(c, "required", cJSON_CreateObject());
    cJSON_AddItemToObject(c, "optional", cJSON_CreateObject());
    cJSON_AddNumberToObject(c, "timeout_ms", 10000);
    cJSON_AddItemToObject(commands, "motion.read", c);
}

cJSON *imu_commands_handle(const char *command, const cJSON *params, const char *request_id,
                           uint64_t session_generation)
{
    (void)command;
    (void)params;
    job_t job = { .session_generation = session_generation };
    if (!request_id || strlen(request_id) >= sizeof(job.request_id)) {
        cJSON *r = result(NULL);
        return r;
    }
    strcpy(job.request_id, request_id);
    if (!worker_up() || xQueueSend(s_jobs, &job, 0) != pdTRUE) {
        return result(NULL);
    }
    cJSON *async = cJSON_CreateObject();
    cJSON_AddBoolToObject(async, "_async", true);
    return async;
}

bool imu_console_command(const char *line)
{
    if (strcmp(line, "imu") != 0) return false;
    job_t job = { 0 };   /* request_id 空＝印到序列埠 */
    if (!worker_up() || xQueueSend(s_jobs, &job, 0) != pdTRUE) printf("@imu {\"ok\":false}\n");
    return true;
}

#endif  // CONFIG_MEOWKIT_IMU
