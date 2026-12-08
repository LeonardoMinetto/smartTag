#include "remote_config.h"
#include "mpu6050_impact.h"

#include <stdio.h>
#include <string.h>
#include <math.h>

#include "nvs.h"
#include "esp_log.h"
#include "cJSON.h"

#define TAG "REMOTE_CONFIG"

#define CONFIG_NAMESPACE "tag_config"
#define CONFIG_KEY       "settings"

#define CONFIG_VERSION_MAX 80

#define CONFIG_MIN_THRESHOLD 10.0
#define CONFIG_MAX_THRESHOLD 100.0

typedef struct {

    double f64_threshold;

    char ac_version[CONFIG_VERSION_MAX + 1];

} RemoteConfig_t;

static RemoteConfig_t s_st_current;

static bool s_b_ready = false;


static bool prv_Config_IsValid(
    const RemoteConfig_t *p_st_config)
{
    if (p_st_config == NULL) {
        return false;
    }

    if (!isfinite(p_st_config->f64_threshold) ||
        p_st_config->f64_threshold < CONFIG_MIN_THRESHOLD ||
        p_st_config->f64_threshold > CONFIG_MAX_THRESHOLD) {

        return false;
    }

    size_t sz_length = strnlen(
        p_st_config->ac_version,
        sizeof(p_st_config->ac_version)
    );

    if (sz_length == 0 ||
        sz_length > CONFIG_VERSION_MAX) {

        return false;
    }

    const char *p_c_allowed =
        "abcdefghijklmnopqrstuvwxyz"
        "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
        "0123456789_-";

    return strspn(
        p_st_config->ac_version,
        p_c_allowed
    ) == sz_length;
}


static esp_err_t prv_Config_Save(
    const RemoteConfig_t *p_st_config)
{
    nvs_handle_t h_nvs;

    esp_err_t s32_err = nvs_open(
        CONFIG_NAMESPACE,
        NVS_READWRITE,
        &h_nvs
    );

    if (s32_err != ESP_OK) {
        return s32_err;
    }

    s32_err = nvs_set_blob(
        h_nvs,
        CONFIG_KEY,
        p_st_config,
        sizeof(*p_st_config)
    );

    if (s32_err == ESP_OK) {

        s32_err = nvs_commit(h_nvs);
    }

    nvs_close(h_nvs);

    return s32_err;
}


double RemoteConfig_Load(double f64_default)
{
    memset(&s_st_current, 0, sizeof(s_st_current));

    s_st_current.f64_threshold = f64_default;

    nvs_handle_t h_nvs;

    esp_err_t s32_err = nvs_open(
        CONFIG_NAMESPACE,
        NVS_READONLY,
        &h_nvs
    );

    if (s32_err == ESP_OK) {

        RemoteConfig_t st_saved = {0};

        size_t sz_size = sizeof(st_saved);

        s32_err = nvs_get_blob(
            h_nvs,
            CONFIG_KEY,
            &st_saved,
            &sz_size
        );

        nvs_close(h_nvs);

        if (s32_err == ESP_OK &&
            sz_size == sizeof(st_saved) &&
            prv_Config_IsValid(&st_saved)) {

            s_st_current = st_saved;

            ESP_LOGI(TAG,
                     "Limite recuperado da NVS: %.2f m/s2",
                     s_st_current.f64_threshold);

            return s_st_current.f64_threshold;
        }
    }

    ESP_LOGW(TAG,
             "Usando limite padrao: %.2f m/s2",
             f64_default);

    return f64_default;
}

void RemoteConfig_SetReady(bool b_ready)
{
    s_b_ready = b_ready;
}


static bool prv_Config_Parse(
    const char *p_c_payload,
    RemoteConfig_t *p_st_config)
{
    cJSON *p_st_json = cJSON_ParseWithOpts(
        p_c_payload,
        NULL,
        1
    );

    if (!cJSON_IsObject(p_st_json)) {

        cJSON_Delete(p_st_json);

        return false;
    }

    cJSON *p_st_version =
        cJSON_GetObjectItemCaseSensitive(
            p_st_json,
            "version"
        );

    cJSON *p_st_threshold =
        cJSON_GetObjectItemCaseSensitive(
            p_st_json,
            "impact_threshold_mps2"
        );

    bool b_valid = false;

    if (cJSON_IsString(p_st_version) &&
        p_st_version->valuestring != NULL &&
        cJSON_IsNumber(p_st_threshold)) {

        size_t sz_length =
            strlen(p_st_version->valuestring);

        if (sz_length <= CONFIG_VERSION_MAX) {

            memset(p_st_config, 0,
                   sizeof(*p_st_config));

            memcpy(
                p_st_config->ac_version,
                p_st_version->valuestring,
                sz_length + 1
            );

            p_st_config->f64_threshold =
                p_st_threshold->valuedouble;

            b_valid =
                prv_Config_IsValid(p_st_config);
        }
    }

    cJSON_Delete(p_st_json);

    return b_valid;
}


bool RemoteConfig_Process(
    const char *p_c_payload,
    char *p_c_ack,
    size_t sz_ack)
{
    if (!s_b_ready ||
        p_c_payload == NULL ||
        p_c_ack == NULL ||
        sz_ack == 0) {

        ESP_LOGW(TAG, "Configuracao indisponivel");

        return false;
    }

    RemoteConfig_t st_new = {0};

    if (!prv_Config_Parse(p_c_payload, &st_new)) {

        ESP_LOGW(TAG, "Configuracao invalida");

        return false;
    }

    bool b_same_version =
        strcmp(
            st_new.ac_version,
            s_st_current.ac_version
        ) == 0;

    if (b_same_version) {

        // Uma mesma versão não pode possuir outro limite
        if (st_new.f64_threshold !=
            s_st_current.f64_threshold) {

            return false;
        }

        ESP_LOGI(TAG, "Configuracao ja aplicada");

    } else {

        // Salva antes de confirmar a aplicação
        esp_err_t s32_err = prv_Config_Save(&st_new);

        if (s32_err != ESP_OK) {

            ESP_LOGE(TAG,
                     "Falha ao salvar NVS: %s",
                     esp_err_to_name(s32_err));

            return false;
        }

        // Atualiza o detector de impactos
        s32_err = MPU6050_ImpactSetThreshold(
            st_new.f64_threshold
        );

        if (s32_err != ESP_OK) {
            return false;
        }

        s_st_current = st_new;

        ESP_LOGI(TAG,
                 "Configuracao aplicada: %.2f m/s2",
                 s_st_current.f64_threshold);
    }

    // Formata a confirmação para o backend
    int s32_written = snprintf(
        p_c_ack,
        sz_ack,
        "{"
        "\"version\":\"%s\","
        "\"impact_threshold_mps2\":%.17g,"
        "\"status\":\"applied\""
        "}",
        s_st_current.ac_version,
        s_st_current.f64_threshold
    );

    return s32_written > 0 &&
           (size_t)s32_written < sz_ack;
}
