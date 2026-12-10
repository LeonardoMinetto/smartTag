#include "mqtt_telemetry.h"
#include "remote_config.h"
#include <stdio.h>
#include <stddef.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include "esp_log.h"
#include "esp_event.h"
#include "mqtt_client.h"
#include "nvs.h"
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_netif_sntp.h"

#define TAG "MQTT_TELEMETRY"

#define MQTT_JSON_BUFFER_MAX 384
#define MQTT_PENDING_IMPACT_CAPACITY 16
#define MQTT_PENDING_LOCATION_CAPACITY 8
#define MQTT_PUBLISHED_QUEUE_LENGTH 16
#define MQTT_IMPACT_MAX_ATTEMPTS 3
#define MQTT_IMPACT_RETRY_INTERVAL_MS 5000
#define MQTT_IMPACT_BACKOFF_MS 60000
#define MQTT_LOCATION_RETRY_INTERVAL_MS 60000
#define MQTT_PENDING_STORE_MAGIC 0x4D515451U
#define MQTT_PENDING_STORE_VERSION 1U
#define MQTT_PENDING_LOCATION_STORE_MAGIC 0x4D51544CU
#define MQTT_PENDING_LOCATION_STORE_VERSION 1U
#define MQTT_PENDING_STORE_NAMESPACE "mqtt_impacts"
#define MQTT_PENDING_STORE_KEY "pending"
#define MQTT_PENDING_LOCATION_STORE_KEY "locations"
#define MQTT_CONFIG_BUFFER_MAX 256
#define MQTT_GEOLOCATION_URL "https://ipwho.is/"
#define MQTT_GEOLOCATION_RESPONSE_MAX 1024
#define MQTT_GEOLOCATION_TIMEOUT_MS 5000
#define MQTT_TIME_SYNC_TIMEOUT_MS 5000
#define MQTT_MIN_VALID_EPOCH 1704067200

typedef struct {
    char ac_body[MQTT_GEOLOCATION_RESPONSE_MAX];
    size_t sz_body_length;
} Mqtt_GeolocationResponse_t;

typedef struct {
    char ac_payload[MQTT_CONFIG_BUFFER_MAX];
} Mqtt_ConfigMessage_t;

typedef struct {
    uint32_t u32_magic;
    uint16_t u16_version;
    uint16_t u16_head;
    uint16_t u16_count;
    char aac_payloads[MQTT_PENDING_IMPACT_CAPACITY][MQTT_JSON_BUFFER_MAX];
} Mqtt_PendingImpactStore_t;

typedef struct {
    uint32_t u32_magic;
    uint16_t u16_version;
    uint16_t u16_head;
    uint16_t u16_count;
    char aac_payloads[MQTT_PENDING_LOCATION_CAPACITY][MQTT_JSON_BUFFER_MAX];
} Mqtt_PendingLocationStore_t;

static QueueHandle_t s_h_telemetry_queue = NULL;
static QueueHandle_t s_h_config_queue = NULL;

static StaticQueue_t s_st_config_queue_control;

static uint8_t s_au8_config_queue_storage[
    sizeof(Mqtt_ConfigMessage_t)
];

static char s_ac_config_topic[128];
static char s_ac_config_ack_topic[128];
static QueueHandle_t s_h_published_queue = NULL;
static esp_mqtt_client_handle_t s_h_mqtt_client = NULL;
static nvs_handle_t s_h_nvs;
static Mqtt_PendingImpactStore_t s_st_pending_store;
static Mqtt_PendingLocationStore_t s_st_pending_location_store;
static Mqtt_PendingImpactStore_t s_st_pending_store_scratch;
static char s_ac_impact_topic[128];
static char s_ac_location_topic[128];
static volatile bool s_b_connected = false;
static bool s_b_initialized = false;
static bool s_b_impact_inflight;
static bool s_b_pending_acknowledged;
static bool s_b_location_inflight;
static bool s_b_location_acknowledged;
static int s_s32_impact_msg_id = -1;
static int s_s32_location_msg_id = -1;
static uint8_t s_u8_impact_attempts;
static TickType_t s_x_next_impact_attempt;
static TickType_t s_x_next_location_attempt;

static esp_err_t prv_MQTT_GeolocationHttpEvent(esp_http_client_event_t *p_st_event)
{
    if (p_st_event == NULL || p_st_event->user_data == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (p_st_event->event_id != HTTP_EVENT_ON_DATA) {
        return ESP_OK;
    }

    Mqtt_GeolocationResponse_t *p_st_response = p_st_event->user_data;
    if (p_st_event->data_len < 0 ||
        (p_st_event->data_len > 0 && p_st_event->data == NULL) ||
        (size_t)p_st_event->data_len >=
            sizeof(p_st_response->ac_body) - p_st_response->sz_body_length) {
        return ESP_ERR_INVALID_SIZE;
    }
    if (p_st_event->data_len == 0) {
        return ESP_OK;
    }

    memcpy(p_st_response->ac_body + p_st_response->sz_body_length,
           p_st_event->data, (size_t)p_st_event->data_len);
    p_st_response->sz_body_length += (size_t)p_st_event->data_len;
    p_st_response->ac_body[p_st_response->sz_body_length] = '\0';
    return ESP_OK;
}

static esp_err_t prv_MQTT_GetInternetCoordinates(
    double *p_f64_latitude_deg, double *p_f64_longitude_deg)
{
    if (p_f64_latitude_deg == NULL || p_f64_longitude_deg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (time(NULL) < MQTT_MIN_VALID_EPOCH) {
        esp_err_t s32_time_err = esp_netif_sntp_sync_wait(
            pdMS_TO_TICKS(MQTT_TIME_SYNC_TIMEOUT_MS));
        if (s32_time_err != ESP_OK || time(NULL) < MQTT_MIN_VALID_EPOCH) {
            return ESP_ERR_TIMEOUT;
        }
    }

    Mqtt_GeolocationResponse_t st_response = {0};
    esp_http_client_config_t st_http_config = {
        .url = MQTT_GEOLOCATION_URL,
        .event_handler = prv_MQTT_GeolocationHttpEvent,
        .user_data = &st_response,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = MQTT_GEOLOCATION_TIMEOUT_MS,
        .buffer_size = 512,
        .buffer_size_tx = 256,
        .disable_auto_redirect = true
    };
    esp_http_client_handle_t h_client =
        esp_http_client_init(&st_http_config);
    if (h_client == NULL) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t s32_err = esp_http_client_perform(h_client);
    int s32_status_code = esp_http_client_get_status_code(h_client);
    esp_http_client_cleanup(h_client);
    if (s32_err != ESP_OK) {
        return s32_err;
    }
    if (s32_status_code != 200) {
        ESP_LOGW(TAG, "Servico de localizacao retornou HTTP %d",
                 s32_status_code);
        return ESP_FAIL;
    }

    cJSON *p_st_response_json =
        cJSON_ParseWithOpts(st_response.ac_body, NULL, true);
    if (!cJSON_IsObject(p_st_response_json)) {
        cJSON_Delete(p_st_response_json);
        return ESP_ERR_INVALID_RESPONSE;
    }

    const cJSON *p_st_success =
        cJSON_GetObjectItemCaseSensitive(p_st_response_json, "success");
    const cJSON *p_st_latitude =
        cJSON_GetObjectItemCaseSensitive(p_st_response_json, "latitude");
    const cJSON *p_st_longitude =
        cJSON_GetObjectItemCaseSensitive(p_st_response_json, "longitude");
    bool b_valid_response =
        cJSON_IsTrue(p_st_success) &&
        cJSON_IsNumber(p_st_latitude) &&
        cJSON_IsNumber(p_st_longitude) &&
        isfinite(p_st_latitude->valuedouble) &&
        isfinite(p_st_longitude->valuedouble) &&
        p_st_latitude->valuedouble >= -90.0 &&
        p_st_latitude->valuedouble <= 90.0 &&
        p_st_longitude->valuedouble >= -180.0 &&
        p_st_longitude->valuedouble <= 180.0 &&
        !(p_st_latitude->valuedouble == 0.0 &&
          p_st_longitude->valuedouble == 0.0);
    if (b_valid_response) {
        *p_f64_latitude_deg = p_st_latitude->valuedouble;
        *p_f64_longitude_deg = p_st_longitude->valuedouble;
    }

    cJSON_Delete(p_st_response_json);
    return b_valid_response ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}

static esp_err_t prv_MQTT_CommitPendingStore(void)
{
    memset(&s_st_pending_store_scratch, 0,
           sizeof(s_st_pending_store_scratch));
    s_st_pending_store_scratch.u32_magic = s_st_pending_store.u32_magic;
    s_st_pending_store_scratch.u16_version = s_st_pending_store.u16_version;
    s_st_pending_store_scratch.u16_count = s_st_pending_store.u16_count;
    for (uint16_t u16_i = 0; u16_i < s_st_pending_store.u16_count; ++u16_i) {
        uint16_t u16_slot = (s_st_pending_store.u16_head + u16_i) %
                            MQTT_PENDING_IMPACT_CAPACITY;
        memcpy(s_st_pending_store_scratch.aac_payloads[u16_i],
               s_st_pending_store.aac_payloads[u16_slot],
               MQTT_JSON_BUFFER_MAX);
    }

    size_t sz_blob = offsetof(Mqtt_PendingImpactStore_t, aac_payloads) +
                     (size_t)s_st_pending_store.u16_count *
                         MQTT_JSON_BUFFER_MAX;
    esp_err_t s32_err = nvs_set_blob(s_h_nvs, MQTT_PENDING_STORE_KEY,
                                     &s_st_pending_store_scratch, sz_blob);
    if (s32_err != ESP_OK) return s32_err;
    return nvs_commit(s_h_nvs);
}

static esp_err_t prv_MQTT_LoadPendingStore(void)
{
    size_t sz_store = sizeof(s_st_pending_store);
    esp_err_t s32_err = nvs_get_blob(s_h_nvs, MQTT_PENDING_STORE_KEY,
                                     &s_st_pending_store, &sz_store);
    if (s32_err == ESP_ERR_NVS_NOT_FOUND) {
        memset(&s_st_pending_store, 0, sizeof(s_st_pending_store));
        s_st_pending_store.u32_magic = MQTT_PENDING_STORE_MAGIC;
        s_st_pending_store.u16_version = MQTT_PENDING_STORE_VERSION;
        return ESP_OK;
    }
    if (s32_err != ESP_OK) return s32_err;
    if (s_st_pending_store.u32_magic != MQTT_PENDING_STORE_MAGIC ||
        s_st_pending_store.u16_version != MQTT_PENDING_STORE_VERSION ||
        s_st_pending_store.u16_head >= MQTT_PENDING_IMPACT_CAPACITY ||
        s_st_pending_store.u16_count > MQTT_PENDING_IMPACT_CAPACITY) {
        return ESP_ERR_INVALID_STATE;
    }

    size_t sz_compact_store =
        offsetof(Mqtt_PendingImpactStore_t, aac_payloads) +
        (size_t)s_st_pending_store.u16_count * MQTT_JSON_BUFFER_MAX;
    bool b_legacy_layout = sz_store == sizeof(s_st_pending_store);
    if ((!b_legacy_layout && sz_store != sz_compact_store) ||
        (!b_legacy_layout && s_st_pending_store.u16_head != 0)) {
        return ESP_ERR_INVALID_STATE;
    }

    for (uint16_t u16_i = 0; u16_i < s_st_pending_store.u16_count; ++u16_i) {
        uint16_t u16_slot = (s_st_pending_store.u16_head + u16_i) %
                            MQTT_PENDING_IMPACT_CAPACITY;
        const char *p_c_end = memchr(s_st_pending_store.aac_payloads[u16_slot],
                                     '\0', MQTT_JSON_BUFFER_MAX);
        if (p_c_end == NULL || p_c_end == s_st_pending_store.aac_payloads[u16_slot]) {
            return ESP_ERR_INVALID_STATE;
        }
    }

    if (b_legacy_layout && sz_store != sz_compact_store) {
        s32_err = prv_MQTT_CommitPendingStore();
        if (s32_err != ESP_OK) {
            ESP_LOGW(TAG, "Falha ao compactar fila de impactos na NVS: %s",
                     esp_err_to_name(s32_err));
        }
    }
    return ESP_OK;
}

static esp_err_t prv_MQTT_StorePendingImpact(const char *p_c_payload)
{
    if (p_c_payload == NULL) return ESP_ERR_INVALID_ARG;
    size_t sz_payload = strlen(p_c_payload);
    if (sz_payload >= MQTT_JSON_BUFFER_MAX) return ESP_ERR_INVALID_SIZE;
    if (s_st_pending_store.u16_count >= MQTT_PENDING_IMPACT_CAPACITY) {
        return ESP_ERR_NO_MEM;
    }

    uint16_t u16_slot = (s_st_pending_store.u16_head +
                         s_st_pending_store.u16_count) % MQTT_PENDING_IMPACT_CAPACITY;
    memcpy(s_st_pending_store.aac_payloads[u16_slot], p_c_payload, sz_payload + 1);
    s_st_pending_store.u16_count++;

    esp_err_t s32_err = prv_MQTT_CommitPendingStore();
    if (s32_err != ESP_OK) {
        s_st_pending_store.u16_count--;
        s_st_pending_store.aac_payloads[u16_slot][0] = '\0';
    }
    return s32_err;
}

static esp_err_t prv_MQTT_RemovePendingImpact(void)
{
    if (s_st_pending_store.u16_count == 0) return ESP_ERR_INVALID_STATE;

    uint16_t u16_previous_head = s_st_pending_store.u16_head;
    s_st_pending_store.u16_head =
        (s_st_pending_store.u16_head + 1) % MQTT_PENDING_IMPACT_CAPACITY;
    s_st_pending_store.u16_count--;

    esp_err_t s32_err = prv_MQTT_CommitPendingStore();
    if (s32_err != ESP_OK) {
        s_st_pending_store.u16_head = u16_previous_head;
        s_st_pending_store.u16_count++;
    }
    return s32_err;
}

static esp_err_t prv_MQTT_CommitPendingLocationStore(void)
{
    memset(&s_st_pending_store_scratch, 0,
           sizeof(s_st_pending_store_scratch));
    s_st_pending_store_scratch.u32_magic =
        s_st_pending_location_store.u32_magic;
    s_st_pending_store_scratch.u16_version =
        s_st_pending_location_store.u16_version;
    s_st_pending_store_scratch.u16_count =
        s_st_pending_location_store.u16_count;
    for (uint16_t u16_i = 0;
         u16_i < s_st_pending_location_store.u16_count; ++u16_i) {
        uint16_t u16_slot =
            (s_st_pending_location_store.u16_head + u16_i) %
            MQTT_PENDING_LOCATION_CAPACITY;
        memcpy(s_st_pending_store_scratch.aac_payloads[u16_i],
               s_st_pending_location_store.aac_payloads[u16_slot],
               MQTT_JSON_BUFFER_MAX);
    }

    size_t sz_blob =
        offsetof(Mqtt_PendingImpactStore_t, aac_payloads) +
        (size_t)s_st_pending_location_store.u16_count *
            MQTT_JSON_BUFFER_MAX;
    esp_err_t s32_err = nvs_set_blob(
        s_h_nvs, MQTT_PENDING_LOCATION_STORE_KEY,
        &s_st_pending_store_scratch, sz_blob);
    if (s32_err != ESP_OK) return s32_err;
    return nvs_commit(s_h_nvs);
}

static esp_err_t prv_MQTT_LoadPendingLocationStore(void)
{
    size_t sz_store = sizeof(s_st_pending_location_store);
    esp_err_t s32_err = nvs_get_blob(
        s_h_nvs, MQTT_PENDING_LOCATION_STORE_KEY,
        &s_st_pending_location_store, &sz_store);
    if (s32_err == ESP_ERR_NVS_NOT_FOUND) {
        memset(&s_st_pending_location_store, 0,
               sizeof(s_st_pending_location_store));
        s_st_pending_location_store.u32_magic =
            MQTT_PENDING_LOCATION_STORE_MAGIC;
        s_st_pending_location_store.u16_version =
            MQTT_PENDING_LOCATION_STORE_VERSION;
        return ESP_OK;
    }
    if (s32_err != ESP_OK) return s32_err;
    if (s_st_pending_location_store.u32_magic !=
            MQTT_PENDING_LOCATION_STORE_MAGIC ||
        s_st_pending_location_store.u16_version !=
            MQTT_PENDING_LOCATION_STORE_VERSION ||
        s_st_pending_location_store.u16_head >=
            MQTT_PENDING_LOCATION_CAPACITY ||
        s_st_pending_location_store.u16_count >
            MQTT_PENDING_LOCATION_CAPACITY) {
        return ESP_ERR_INVALID_STATE;
    }

    size_t sz_compact_store =
        offsetof(Mqtt_PendingLocationStore_t, aac_payloads) +
        (size_t)s_st_pending_location_store.u16_count *
            MQTT_JSON_BUFFER_MAX;
    bool b_legacy_layout =
        sz_store == sizeof(s_st_pending_location_store);
    if ((!b_legacy_layout && sz_store != sz_compact_store) ||
        (!b_legacy_layout && s_st_pending_location_store.u16_head != 0)) {
        return ESP_ERR_INVALID_STATE;
    }

    for (uint16_t u16_i = 0;
         u16_i < s_st_pending_location_store.u16_count; ++u16_i) {
        uint16_t u16_slot =
            (s_st_pending_location_store.u16_head + u16_i) %
            MQTT_PENDING_LOCATION_CAPACITY;
        const char *p_c_end = memchr(
            s_st_pending_location_store.aac_payloads[u16_slot],
            '\0', MQTT_JSON_BUFFER_MAX);
        if (p_c_end == NULL ||
            p_c_end ==
                s_st_pending_location_store.aac_payloads[u16_slot]) {
            return ESP_ERR_INVALID_STATE;
        }
    }

    if (b_legacy_layout && sz_store != sz_compact_store) {
        s32_err = prv_MQTT_CommitPendingLocationStore();
        if (s32_err != ESP_OK) {
            ESP_LOGW(TAG,
                     "Falha ao compactar fila de localizacoes na NVS: %s",
                     esp_err_to_name(s32_err));
        }
    }
    return ESP_OK;
}

static esp_err_t prv_MQTT_StorePendingLocation(const char *p_c_payload)
{
    if (p_c_payload == NULL) return ESP_ERR_INVALID_ARG;
    size_t sz_payload = strlen(p_c_payload);
    if (sz_payload >= MQTT_JSON_BUFFER_MAX) return ESP_ERR_INVALID_SIZE;
    if (s_st_pending_location_store.u16_count >=
        MQTT_PENDING_LOCATION_CAPACITY) {
        return ESP_ERR_NO_MEM;
    }

    uint16_t u16_slot =
        (s_st_pending_location_store.u16_head +
         s_st_pending_location_store.u16_count) %
        MQTT_PENDING_LOCATION_CAPACITY;
    memcpy(s_st_pending_location_store.aac_payloads[u16_slot],
           p_c_payload, sz_payload + 1);
    s_st_pending_location_store.u16_count++;

    esp_err_t s32_err = prv_MQTT_CommitPendingLocationStore();
    if (s32_err != ESP_OK) {
        s_st_pending_location_store.u16_count--;
        s_st_pending_location_store.aac_payloads[u16_slot][0] = '\0';
    }
    return s32_err;
}

static esp_err_t prv_MQTT_RemovePendingLocation(void)
{
    if (s_st_pending_location_store.u16_count == 0) {
        return ESP_ERR_INVALID_STATE;
    }

    uint16_t u16_previous_head =
        s_st_pending_location_store.u16_head;
    s_st_pending_location_store.u16_head =
        (s_st_pending_location_store.u16_head + 1) %
        MQTT_PENDING_LOCATION_CAPACITY;
    s_st_pending_location_store.u16_count--;

    esp_err_t s32_err = prv_MQTT_CommitPendingLocationStore();
    if (s32_err != ESP_OK) {
        s_st_pending_location_store.u16_head = u16_previous_head;
        s_st_pending_location_store.u16_count++;
    }
    return s32_err;
}

static bool prv_MQTT_HasValidGpsCoordinates(const Gps_Data_t *p_st_gps)
{
    return p_st_gps != NULL &&
           isfinite(p_st_gps->f64_latitude_deg) &&
           isfinite(p_st_gps->f64_longitude_deg) &&
           p_st_gps->f64_latitude_deg >= -90.0 &&
           p_st_gps->f64_latitude_deg <= 90.0 &&
           p_st_gps->f64_longitude_deg >= -180.0 &&
           p_st_gps->f64_longitude_deg <= 180.0 &&
           !(p_st_gps->f64_latitude_deg == 0.0 &&
             p_st_gps->f64_longitude_deg == 0.0);
}

static bool prv_MQTT_IsValidJsonLocation(const cJSON *p_st_json)
{
    const cJSON *p_st_valid =
        cJSON_GetObjectItemCaseSensitive(p_st_json, "position_valid");
    const cJSON *p_st_latitude =
        cJSON_GetObjectItemCaseSensitive(p_st_json, "latitude_deg");
    const cJSON *p_st_longitude =
        cJSON_GetObjectItemCaseSensitive(p_st_json, "longitude_deg");

    return cJSON_IsTrue(p_st_valid) &&
           cJSON_IsNumber(p_st_latitude) &&
           cJSON_IsNumber(p_st_longitude) &&
           isfinite(p_st_latitude->valuedouble) &&
           isfinite(p_st_longitude->valuedouble) &&
           p_st_latitude->valuedouble >= -90.0 &&
           p_st_latitude->valuedouble <= 90.0 &&
           p_st_longitude->valuedouble >= -180.0 &&
           p_st_longitude->valuedouble <= 180.0 &&
           !(p_st_latitude->valuedouble == 0.0 &&
             p_st_longitude->valuedouble == 0.0);
}

static bool prv_MQTT_SetJsonItem(cJSON *p_st_object, const char *p_c_name,
                                 cJSON *p_st_item)
{
    if (p_st_item == NULL) return false;
    if (cJSON_GetObjectItemCaseSensitive(p_st_object, p_c_name) != NULL) {
        if (cJSON_ReplaceItemInObjectCaseSensitive(
                p_st_object, p_c_name, p_st_item)) {
            return true;
        }
        cJSON_Delete(p_st_item);
        return false;
    }
    if (cJSON_AddItemToObject(p_st_object, p_c_name, p_st_item)) {
        return true;
    }
    cJSON_Delete(p_st_item);
    return false;
}

static esp_err_t prv_MQTT_ResolveLocationPayload(
    const char *p_c_payload, char *p_c_resolved, size_t sz_resolved)
{
    if (p_c_payload == NULL || p_c_resolved == NULL ||
        sz_resolved == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    cJSON *p_st_json = cJSON_ParseWithOpts(p_c_payload, NULL, true);
    if (!cJSON_IsObject(p_st_json)) {
        cJSON_Delete(p_st_json);
        return ESP_ERR_INVALID_RESPONSE;
    }

    if (prv_MQTT_IsValidJsonLocation(p_st_json)) {
        size_t sz_payload = strlen(p_c_payload);
        if (sz_payload >= sz_resolved) {
            cJSON_Delete(p_st_json);
            return ESP_ERR_INVALID_SIZE;
        }
        memcpy(p_c_resolved, p_c_payload, sz_payload + 1);
        cJSON_Delete(p_st_json);
        return ESP_OK;
    }

    double f64_latitude;
    double f64_longitude;
    esp_err_t s32_err = prv_MQTT_GetInternetCoordinates(
        &f64_latitude, &f64_longitude);
    if (s32_err != ESP_OK) {
        cJSON_Delete(p_st_json);
        return s32_err;
    }

    bool b_updated =
        prv_MQTT_SetJsonItem(
            p_st_json, "latitude_deg", cJSON_CreateNumber(f64_latitude)) &&
        prv_MQTT_SetJsonItem(
            p_st_json, "longitude_deg", cJSON_CreateNumber(f64_longitude)) &&
        prv_MQTT_SetJsonItem(
            p_st_json, "position_valid", cJSON_CreateTrue()) &&
        prv_MQTT_SetJsonItem(
            p_st_json, "location_source", cJSON_CreateString("ip"));
    if (!b_updated ||
        !cJSON_PrintPreallocated(p_st_json, p_c_resolved,
                                 (int)sz_resolved, false)) {
        cJSON_Delete(p_st_json);
        return ESP_ERR_INVALID_SIZE;
    }

    cJSON_Delete(p_st_json);
    return ESP_OK;
}

static const char *prv_MQTT_ResolveImpactLocation(
    const char *p_c_payload, char *p_c_resolved, size_t sz_resolved)
{
    esp_err_t s32_err = prv_MQTT_ResolveLocationPayload(
        p_c_payload, p_c_resolved, sz_resolved);
    if (s32_err == ESP_OK) {
        if (strcmp(p_c_payload, p_c_resolved) != 0) {
            ESP_LOGI(TAG, "Localizacao do impacto obtida por IP");
        }
        return p_c_resolved;
    }

    ESP_LOGW(TAG, "Falha ao obter localizacao IP do impacto: %s",
             esp_err_to_name(s32_err));
    return p_c_payload;
}

static esp_err_t prv_MQTT_UpdatePendingLocation(const char *p_c_payload)
{
    if (p_c_payload == NULL ||
        s_st_pending_location_store.u16_count == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    uint16_t u16_slot = s_st_pending_location_store.u16_head;
    char ac_previous_payload[MQTT_JSON_BUFFER_MAX];
    memcpy(ac_previous_payload,
           s_st_pending_location_store.aac_payloads[u16_slot],
           sizeof(ac_previous_payload));
    size_t sz_payload = strlen(p_c_payload);
    if (sz_payload >= MQTT_JSON_BUFFER_MAX) {
        return ESP_ERR_INVALID_SIZE;
    }
    memcpy(s_st_pending_location_store.aac_payloads[u16_slot],
           p_c_payload, sz_payload + 1);

    esp_err_t s32_err = prv_MQTT_CommitPendingLocationStore();
    if (s32_err != ESP_OK) {
        memcpy(s_st_pending_location_store.aac_payloads[u16_slot],
               ac_previous_payload, sizeof(ac_previous_payload));
    }
    return s32_err;
}

static void prv_MQTT_ReceiveConfig(
    esp_mqtt_event_handle_t p_st_event)
{
    if (p_st_event == NULL ||
        s_h_config_queue == NULL) {

        return;
    }

    // Aceita somente mensagens completas e pequenas
    if (p_st_event->current_data_offset != 0 ||
        p_st_event->data_len !=
            p_st_event->total_data_len ||
        p_st_event->data_len <= 0 ||
        p_st_event->data_len >= MQTT_CONFIG_BUFFER_MAX ||
        p_st_event->topic == NULL ||
        p_st_event->data == NULL) {

        return;
    }

    // Verifica se a mensagem pertence ao tópico correto
    if (p_st_event->topic_len !=
            (int)strlen(s_ac_config_topic) ||

        strncmp(
            p_st_event->topic,
            s_ac_config_topic,
            p_st_event->topic_len
        ) != 0) {

        return;
    }

    Mqtt_ConfigMessage_t st_message = {0};

    memcpy(
        st_message.ac_payload,
        p_st_event->data,
        p_st_event->data_len
    );

    st_message.ac_payload[p_st_event->data_len] = '\0';

    // Mantém a configuração mais recente na fila
    xQueueOverwrite(
        s_h_config_queue,
        &st_message
    );
}


static void prv_MQTT_EventHandler(void *p_v_handler_args, esp_event_base_t e_base,
                                  int32_t s32_event_id, void *p_v_event_data)
{
    (void)p_v_handler_args;
    (void)e_base;

    switch ((esp_mqtt_event_id_t)s32_event_id) {
        case MQTT_EVENT_CONNECTED: {

            s_b_connected = true;

            ESP_LOGI(TAG, "Conectado ao broker MQTT");

            int s32_msg_id = esp_mqtt_client_subscribe(
                s_h_mqtt_client,
                s_ac_config_topic,
                1
            );

            if (s32_msg_id >= 0) {

                ESP_LOGI(TAG,
                        "Inscricao solicitada: %s",
                        s_ac_config_topic);

            } else {

                ESP_LOGE(TAG,
                        "Falha na inscricao de configuracao");
            }

            break;
        }
        case MQTT_EVENT_DISCONNECTED:
            s_b_connected = false;
            ESP_LOGW(TAG, "Desconectado do broker MQTT");
            break;
        case MQTT_EVENT_PUBLISHED: {
            esp_mqtt_event_handle_t p_st_event = p_v_event_data;
            if (p_st_event != NULL && s_h_published_queue != NULL &&
                xQueueSend(s_h_published_queue, &p_st_event->msg_id, 0) != pdTRUE) {
                ESP_LOGE(TAG, "Fila de confirmacoes MQTT cheia; msg_id=%d",
                         p_st_event->msg_id);
            }
            break;
        }

        case MQTT_EVENT_DATA:
            prv_MQTT_ReceiveConfig(
                (esp_mqtt_event_handle_t)p_v_event_data
            );

            break;
        default:
            break;
    }
}

static bool prv_MQTT_FormatJson(const Mqtt_TelemetryData_t *p_st_data,
                                char *p_c_out_buf, size_t sz_buf_size)
{
    if (p_st_data == NULL || p_c_out_buf == NULL || sz_buf_size == 0) {
        return false;
    }

    bool b_gps_coordinates_valid =
        p_st_data->b_gps_available &&
        prv_MQTT_HasValidGpsCoordinates(&p_st_data->st_gps);
    bool b_position_valid = b_gps_coordinates_valid;
    const char *p_c_location_source =
        b_position_valid ? "gps" : "unavailable";

    if (p_st_data->e_type == MQTT_TELEMETRY_TYPE_GPS) {
        int s32_written = snprintf(
            p_c_out_buf, sz_buf_size,
            "{"
            "\"gps_available\":%s,"
            "\"position_valid\":%s,"
            "\"latitude_deg\":%.7f,"
            "\"longitude_deg\":%.7f,"
            "\"altitude_m\":%.2f,"
            "\"speed_kmh\":%.2f,"
            "\"course_deg\":%.2f,"
            "\"satellites\":%u,"
            "\"location_source\":\"%s\""
            "}",
            p_st_data->b_gps_available ? "true" : "false",
            b_position_valid ? "true" : "false",
            b_position_valid ? p_st_data->st_gps.f64_latitude_deg : 0.0,
            b_position_valid ? p_st_data->st_gps.f64_longitude_deg : 0.0,
            p_st_data->b_gps_available ? p_st_data->st_gps.f32_altitude_m : 0.0f,
            p_st_data->b_gps_available ? p_st_data->st_gps.f32_speed_kmh : 0.0f,
            p_st_data->b_gps_available ? p_st_data->st_gps.f32_course_deg : 0.0f,
            p_st_data->b_gps_available ? (unsigned)p_st_data->st_gps.u8_satellites : 0U,
            p_c_location_source
        );
        return (s32_written > 0 && (size_t)s32_written < sz_buf_size);
    }

    if (p_st_data->e_type != MQTT_TELEMETRY_TYPE_IMPACT) {
        return false;
    }

    int s32_written = snprintf(
        p_c_out_buf, sz_buf_size,
        "{"
        "\"impact\":true,"
        "\"timestamp_us\":%lld,"
        "\"acceleration_mps2\":%.2f,"
        "\"threshold_mps2\":%.2f,"
        "\"velocity_mps\":%.2f,"
		"\"temperature_c\":%.2f,"
        "\"gps_available\":%s,"
        "\"position_valid\":%s,"
        "\"latitude_deg\":%.7f,"
        "\"longitude_deg\":%.7f,"
        "\"altitude_m\":%.2f,"
        "\"speed_kmh\":%.2f,"
        "\"course_deg\":%.2f,"
        "\"satellites\":%u,"
        "\"location_source\":\"%s\""
        "}",
        (long long)p_st_data->st_impact.s64_timestamp_us,
        p_st_data->st_impact.f32_acceleration_mps2,
        p_st_data->st_impact.f64_threshold_mps2,
        p_st_data->st_impact.f32_velocity_mps,
		p_st_data->st_impact.f32_temperature_c,
        p_st_data->b_gps_available ? "true" : "false",
		b_position_valid ? "true" : "false",
		b_position_valid ? p_st_data->st_gps.f64_latitude_deg : 0.0,
		b_position_valid ? p_st_data->st_gps.f64_longitude_deg : 0.0,
        p_st_data->b_gps_available ? p_st_data->st_gps.f32_altitude_m : 0.0f,
        p_st_data->b_gps_available ? p_st_data->st_gps.f32_speed_kmh : 0.0f,
        p_st_data->b_gps_available ? p_st_data->st_gps.f32_course_deg : 0.0f,
		p_st_data->b_gps_available ? (unsigned)p_st_data->st_gps.u8_satellites : 0U,
		p_c_location_source
    );

    return (s32_written > 0 && (size_t)s32_written < sz_buf_size);
}

static void prv_MQTT_ProcessPublishedEvents(void)
{
    int s32_msg_id;
    while (xQueueReceive(s_h_published_queue, &s32_msg_id, 0) == pdTRUE) {
        if (s_b_impact_inflight && s32_msg_id == s_s32_impact_msg_id) {
            s_b_pending_acknowledged = true;
            s_x_next_impact_attempt = xTaskGetTickCount();
        }
        if (s_b_location_inflight &&
            s32_msg_id == s_s32_location_msg_id) {
            s_b_location_acknowledged = true;
            s_x_next_location_attempt = xTaskGetTickCount();
        }
    }
}

static void prv_MQTT_ProcessPendingImpact(void)
{
    if (s_st_pending_store.u16_count == 0 ||
        (s_b_impact_inflight && !s_b_pending_acknowledged)) return;

    TickType_t x_now = xTaskGetTickCount();
    if ((int32_t)(x_now - s_x_next_impact_attempt) < 0) return;

    if (s_b_pending_acknowledged) {
        esp_err_t s32_err = prv_MQTT_RemovePendingImpact();
        if (s32_err == ESP_OK) {
            ESP_LOGI(TAG, "Impacto confirmado e removido do NVS");
            s_b_pending_acknowledged = false;
            s_b_impact_inflight = false;
            s_s32_impact_msg_id = -1;
            s_u8_impact_attempts = 0;
            s_x_next_impact_attempt = x_now;
        } else {
            ESP_LOGE(TAG, "Falha ao remover impacto confirmado do NVS: %s",
                     esp_err_to_name(s32_err));
            s_x_next_impact_attempt = x_now + pdMS_TO_TICKS(MQTT_IMPACT_BACKOFF_MS);
        }
        return;
    }

    if (!s_b_connected || s_h_mqtt_client == NULL) return;

    const char *p_c_payload =
        s_st_pending_store.aac_payloads[s_st_pending_store.u16_head];
    char ac_resolved_payload[MQTT_JSON_BUFFER_MAX];
    p_c_payload = prv_MQTT_ResolveImpactLocation(
        p_c_payload, ac_resolved_payload, sizeof(ac_resolved_payload));
    int s32_msg_id = esp_mqtt_client_publish(s_h_mqtt_client, s_ac_impact_topic,
                                             p_c_payload, 0, 2, 0);
    if (s32_msg_id >= 0) {
        s_s32_impact_msg_id = s32_msg_id;
        s_b_impact_inflight = true;
        ESP_LOGI(TAG, "Payload publicado em %s: %s",
                 s_ac_impact_topic, p_c_payload);
        ESP_LOGI(TAG, "Impacto pendente enviado ao MQTT (msg_id=%d)", s32_msg_id);
        return;
    }

    s_u8_impact_attempts++;
    if (s_u8_impact_attempts >= MQTT_IMPACT_MAX_ATTEMPTS) {
        ESP_LOGW(TAG, "Impacto mantido no NVS apos %u tentativas; nova tentativa em %u s",
                 (unsigned)MQTT_IMPACT_MAX_ATTEMPTS,
                 (unsigned)(MQTT_IMPACT_BACKOFF_MS / 1000));
        s_u8_impact_attempts = 0;
        s_x_next_impact_attempt = x_now + pdMS_TO_TICKS(MQTT_IMPACT_BACKOFF_MS);
    } else {
        ESP_LOGW(TAG, "Falha ao enviar impacto (tentativa %u/%u); nova tentativa em %u s",
                 (unsigned)s_u8_impact_attempts, (unsigned)MQTT_IMPACT_MAX_ATTEMPTS,
                 (unsigned)(MQTT_IMPACT_RETRY_INTERVAL_MS / 1000));
        s_x_next_impact_attempt = x_now + pdMS_TO_TICKS(MQTT_IMPACT_RETRY_INTERVAL_MS);
    }
}

static void prv_MQTT_ProcessPendingLocation(void)
{
    if (s_st_pending_location_store.u16_count == 0 ||
        (s_b_location_inflight && !s_b_location_acknowledged)) {
        return;
    }

    TickType_t x_now = xTaskGetTickCount();
    if ((int32_t)(x_now - s_x_next_location_attempt) < 0) {
        return;
    }

    if (s_b_location_acknowledged) {
        esp_err_t s32_err = prv_MQTT_RemovePendingLocation();
        if (s32_err == ESP_OK) {
            ESP_LOGI(TAG, "Localizacao confirmada e removida do NVS");
            s_b_location_acknowledged = false;
            s_b_location_inflight = false;
            s_s32_location_msg_id = -1;
            s_x_next_location_attempt = x_now;
        } else {
            ESP_LOGE(TAG, "Falha ao remover localizacao confirmada do NVS: %s",
                     esp_err_to_name(s32_err));
            s_x_next_location_attempt =
                x_now + pdMS_TO_TICKS(MQTT_LOCATION_RETRY_INTERVAL_MS);
        }
        return;
    }

    if (!s_b_connected || s_h_mqtt_client == NULL) {
        return;
    }

    const char *p_c_payload =
        s_st_pending_location_store
            .aac_payloads[s_st_pending_location_store.u16_head];
    char ac_resolved_payload[MQTT_JSON_BUFFER_MAX];
    esp_err_t s32_err = prv_MQTT_ResolveLocationPayload(
        p_c_payload, ac_resolved_payload, sizeof(ac_resolved_payload));
    if (s32_err != ESP_OK) {
        ESP_LOGW(TAG,
                 "Localizacao pendente mantida no NVS; nao foi possivel validar GPS ou consultar IP: %s",
                 esp_err_to_name(s32_err));
        s_x_next_location_attempt =
            x_now + pdMS_TO_TICKS(MQTT_LOCATION_RETRY_INTERVAL_MS);
        return;
    }

    if (strcmp(p_c_payload, ac_resolved_payload) != 0) {
        s32_err = prv_MQTT_UpdatePendingLocation(ac_resolved_payload);
        if (s32_err != ESP_OK) {
            ESP_LOGE(TAG, "Falha ao persistir localizacao resolvida no NVS: %s",
                     esp_err_to_name(s32_err));
            s_x_next_location_attempt =
                x_now + pdMS_TO_TICKS(MQTT_LOCATION_RETRY_INTERVAL_MS);
            return;
        }
        p_c_payload =
            s_st_pending_location_store
                .aac_payloads[s_st_pending_location_store.u16_head];
    }

    int s32_msg_id = esp_mqtt_client_publish(
        s_h_mqtt_client, s_ac_location_topic, p_c_payload, 0, 2, 0);
    if (s32_msg_id >= 0) {
        s_s32_location_msg_id = s32_msg_id;
        s_b_location_inflight = true;
        ESP_LOGI(TAG, "Localizacao pendente enviada ao MQTT (msg_id=%d)",
                 s32_msg_id);
        return;
    }

    ESP_LOGW(TAG,
             "Falha ao enviar localizacao; registro mantido no NVS e nova tentativa em %u s",
             (unsigned)(MQTT_LOCATION_RETRY_INTERVAL_MS / 1000));
    s_x_next_location_attempt =
        x_now + pdMS_TO_TICKS(MQTT_LOCATION_RETRY_INTERVAL_MS);
}

esp_err_t MQTT_TelemetryInit(const Mqtt_TelemetryConfig_t *p_st_config)
{
    if (s_b_initialized) return ESP_ERR_INVALID_STATE;
    if (p_st_config == NULL || p_st_config->p_c_broker_uri == NULL ||
        p_st_config->p_c_client_id == NULL ||
        p_st_config->p_c_topic_impact == NULL ||
        p_st_config->p_c_topic_location == NULL || p_st_config->sz_queue_length == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (p_st_config->p_c_client_id[0] == '\0') return ESP_ERR_INVALID_ARG;

    size_t sz_impact_topic_len = strlen(p_st_config->p_c_topic_impact);
    size_t sz_location_topic_len = strlen(p_st_config->p_c_topic_location);
    if (sz_impact_topic_len == 0 || sz_impact_topic_len >= sizeof(s_ac_impact_topic) ||
        sz_location_topic_len == 0 || sz_location_topic_len >= sizeof(s_ac_location_topic)) {
        return ESP_ERR_INVALID_ARG;
    }

    memcpy(s_ac_impact_topic, p_st_config->p_c_topic_impact, sz_impact_topic_len + 1);
    memcpy(s_ac_location_topic, p_st_config->p_c_topic_location, sz_location_topic_len + 1);

    int s32_topic_length = snprintf(
        s_ac_config_topic,
        sizeof(s_ac_config_topic),
        "smarttag/%s/config",
        p_st_config->p_c_client_id
    );

    int s32_ack_length = snprintf(
        s_ac_config_ack_topic,
        sizeof(s_ac_config_ack_topic),
        "smarttag/%s/config/ack",
        p_st_config->p_c_client_id
    );

    if (s32_topic_length <= 0 ||
        (size_t)s32_topic_length >= sizeof(s_ac_config_topic) ||
        s32_ack_length <= 0 ||
        (size_t)s32_ack_length >= sizeof(s_ac_config_ack_topic)) {

        return ESP_ERR_INVALID_ARG;
    }

    // Cria a fila estática antes de iniciar o cliente MQTT
    s_h_config_queue = xQueueCreateStatic(
        1,
        sizeof(Mqtt_ConfigMessage_t),
        s_au8_config_queue_storage,
        &s_st_config_queue_control
    );

    if (s_h_config_queue == NULL) {

        return ESP_ERR_NO_MEM;
    }

    esp_err_t s32_err = nvs_open(MQTT_PENDING_STORE_NAMESPACE, NVS_READWRITE, &s_h_nvs);
    if (s32_err != ESP_OK) return s32_err;

    s32_err = prv_MQTT_LoadPendingStore();
    if (s32_err != ESP_OK) {
        nvs_close(s_h_nvs);
        return s32_err;
    }

    s32_err = prv_MQTT_LoadPendingLocationStore();
    if (s32_err != ESP_OK) {
        nvs_close(s_h_nvs);
        return s32_err;
    }

    s_h_telemetry_queue = xQueueCreate(p_st_config->sz_queue_length, sizeof(Mqtt_TelemetryData_t));
    s_h_published_queue = xQueueCreate(MQTT_PUBLISHED_QUEUE_LENGTH, sizeof(int));
    if (s_h_telemetry_queue == NULL || s_h_published_queue == NULL) {
        if (s_h_telemetry_queue != NULL) vQueueDelete(s_h_telemetry_queue);
        if (s_h_published_queue != NULL) vQueueDelete(s_h_published_queue);
        nvs_close(s_h_nvs);
        return ESP_ERR_NO_MEM;
    }

    // Configuração MQTT padrão, sem TLS/criptografia
    esp_mqtt_client_config_t st_mqtt_cfg = {
        .broker.address.uri = p_st_config->p_c_broker_uri,
        .credentials.client_id = p_st_config->p_c_client_id,
    };

    s_h_mqtt_client = esp_mqtt_client_init(&st_mqtt_cfg);
    if (s_h_mqtt_client == NULL) {
        vQueueDelete(s_h_telemetry_queue);
        vQueueDelete(s_h_published_queue);
        nvs_close(s_h_nvs);
        return ESP_FAIL;
    }

    s32_err = esp_mqtt_client_register_event(s_h_mqtt_client, ESP_EVENT_ANY_ID,
                                              prv_MQTT_EventHandler, NULL);
    if (s32_err == ESP_OK) {
        s32_err = esp_mqtt_client_start(s_h_mqtt_client);
    }
    if (s32_err != ESP_OK) {
        esp_mqtt_client_destroy(s_h_mqtt_client);
        s_h_mqtt_client = NULL;
        vQueueDelete(s_h_telemetry_queue);
        s_h_telemetry_queue = NULL;
        vQueueDelete(s_h_published_queue);
        s_h_published_queue = NULL;
        nvs_close(s_h_nvs);
        return s32_err;
    }

    s_b_initialized = true;
    ESP_LOGI(TAG, "Topico de impactos: %s", s_ac_impact_topic);
    ESP_LOGI(TAG, "Topico de localizacao: %s", s_ac_location_topic);
    return ESP_OK;
}


static void prv_MQTT_ProcessRemoteConfig(void)
{
    Mqtt_ConfigMessage_t st_message;

    char ac_ack[MQTT_CONFIG_BUFFER_MAX];

    if (xQueueReceive(
            s_h_config_queue,
            &st_message,
            0
        ) != pdTRUE) {

        return;
    }

    bool b_applied = RemoteConfig_Process(
        st_message.ac_payload,
        ac_ack,
        sizeof(ac_ack)
    );

    if (!b_applied) {

        ESP_LOGW(TAG, "Configuracao nao aplicada");

        return;
    }

    int s32_msg_id = esp_mqtt_client_enqueue(
        s_h_mqtt_client,
        s_ac_config_ack_topic,
        ac_ack,
        0,
        1,
        0,
        true
    );

    if (s32_msg_id >= 0) {

        ESP_LOGI(TAG,
                 "Confirmacao enfileirada: %s",
                 ac_ack);

    } else {

        ESP_LOGE(TAG,
                 "Falha ao enfileirar confirmacao");
    }
}


void MQTT_TelemetryTask(void *p_v_parameters)
{
    (void)p_v_parameters;
    Mqtt_TelemetryData_t st_data;
    char ac_json[MQTT_JSON_BUFFER_MAX];

    for (;;) {
        prv_MQTT_ProcessRemoteConfig();
        if (xQueueReceive(s_h_telemetry_queue, &st_data, pdMS_TO_TICKS(1000)) == pdTRUE) {
            if (!prv_MQTT_FormatJson(&st_data, ac_json, sizeof(ac_json))) {
                ESP_LOGE(TAG, "Falha ao formatar pacote JSON");
                continue;
            }

            if (st_data.e_type == MQTT_TELEMETRY_TYPE_IMPACT) {
                esp_err_t s32_err = prv_MQTT_StorePendingImpact(ac_json);
                if (s32_err != ESP_OK) {
                    ESP_LOGE(TAG, "Falha ao salvar impacto no NVS: %s",
                             esp_err_to_name(s32_err));
                    if (s_b_connected && s_h_mqtt_client != NULL) {
                        char ac_resolved_payload[MQTT_JSON_BUFFER_MAX];
                        const char *p_c_publish_payload =
                            prv_MQTT_ResolveImpactLocation(
                                ac_json, ac_resolved_payload,
                                sizeof(ac_resolved_payload));
                        int s32_msg_id = esp_mqtt_client_publish(
                            s_h_mqtt_client, s_ac_impact_topic,
                            p_c_publish_payload, 0, 2, 0);
                        if (s32_msg_id >= 0) {
                            ESP_LOGI(TAG, "Payload publicado em %s: %s",
                                     s_ac_impact_topic, p_c_publish_payload);
                            ESP_LOGW(TAG, "Impacto enviado sem persistencia NVS (msg_id=%d)",
                                     s32_msg_id);
                        } else {
                            ESP_LOGE(TAG, "Impacto nao enviado e nao persistido no NVS");
                        }
                    }
                } else {
                    ESP_LOGI(TAG, "Impacto salvo no NVS; pendentes=%u",
                             (unsigned)s_st_pending_store.u16_count);
                }
            } else {
                esp_err_t s32_err =
                    prv_MQTT_StorePendingLocation(ac_json);
                if (s32_err != ESP_OK) {
                    ESP_LOGE(TAG,
                             "Falha ao persistir localizacao no NVS: %s",
                             esp_err_to_name(s32_err));
                } else {
                    ESP_LOGI(TAG, "Localizacao salva no NVS; pendentes=%u",
                             (unsigned)s_st_pending_location_store.u16_count);
                }
            }
        }

        prv_MQTT_ProcessPublishedEvents();
        prv_MQTT_ProcessPendingImpact();
        prv_MQTT_ProcessPendingLocation();
    }
}

bool MQTT_TelemetrySend(const Mqtt_TelemetryData_t *p_st_data, TickType_t u32_wait_ticks)
{
    if (!s_b_initialized || p_st_data == NULL || s_h_telemetry_queue == NULL) return false;
    return xQueueSend(s_h_telemetry_queue, p_st_data, u32_wait_ticks) == pdTRUE;
}

bool MQTT_TelemetryIsConnected(void)
{
    return s_b_connected;
}
