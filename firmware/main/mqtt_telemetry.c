#include "mqtt_telemetry.h"
#include "remote_config.h"
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "esp_event.h"
#include "mqtt_client.h"
#include "nvs.h"

#define TAG "MQTT_TELEMETRY"

#define MQTT_JSON_BUFFER_MAX 384
#define MQTT_PENDING_IMPACT_CAPACITY 16
#define MQTT_PUBLISHED_QUEUE_LENGTH 16
#define MQTT_IMPACT_MAX_ATTEMPTS 3
#define MQTT_IMPACT_RETRY_INTERVAL_MS 5000
#define MQTT_IMPACT_BACKOFF_MS 60000
#define MQTT_PENDING_STORE_MAGIC 0x4D515451U
#define MQTT_PENDING_STORE_VERSION 1U
#define MQTT_PENDING_STORE_NAMESPACE "mqtt_impacts"
#define MQTT_PENDING_STORE_KEY "pending"
#define MQTT_CONFIG_BUFFER_MAX 256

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
static char s_ac_impact_topic[128];
static char s_ac_location_topic[128];
static volatile bool s_b_connected = false;
static bool s_b_initialized = false;
static bool s_b_impact_inflight;
static bool s_b_pending_acknowledged;
static int s_s32_impact_msg_id = -1;
static uint8_t s_u8_impact_attempts;
static TickType_t s_x_next_impact_attempt;

static esp_err_t prv_MQTT_CommitPendingStore(void)
{
    esp_err_t s32_err = nvs_set_blob(s_h_nvs, MQTT_PENDING_STORE_KEY,
                                     &s_st_pending_store, sizeof(s_st_pending_store));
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
    if (sz_store != sizeof(s_st_pending_store) ||
        s_st_pending_store.u32_magic != MQTT_PENDING_STORE_MAGIC ||
        s_st_pending_store.u16_version != MQTT_PENDING_STORE_VERSION ||
        s_st_pending_store.u16_head >= MQTT_PENDING_IMPACT_CAPACITY ||
        s_st_pending_store.u16_count > MQTT_PENDING_IMPACT_CAPACITY) {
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
            "\"satellites\":%u"
            "}",
            p_st_data->b_gps_available ? "true" : "false",
            (p_st_data->b_gps_available && p_st_data->st_gps.b_position_valid) ? "true" : "false",
            p_st_data->b_gps_available ? p_st_data->st_gps.f64_latitude_deg : 0.0,
            p_st_data->b_gps_available ? p_st_data->st_gps.f64_longitude_deg : 0.0,
            p_st_data->b_gps_available ? p_st_data->st_gps.f32_altitude_m : 0.0f,
            p_st_data->b_gps_available ? p_st_data->st_gps.f32_speed_kmh : 0.0f,
            p_st_data->b_gps_available ? p_st_data->st_gps.f32_course_deg : 0.0f,
            p_st_data->b_gps_available ? (unsigned)p_st_data->st_gps.u8_satellites : 0U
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
        "\"satellites\":%u"
        "}",
        (long long)p_st_data->st_impact.s64_timestamp_us,
        p_st_data->st_impact.f32_acceleration_mps2,
        p_st_data->st_impact.f64_threshold_mps2,
        p_st_data->st_impact.f32_velocity_mps,
		p_st_data->st_impact.f32_temperature_c,
        p_st_data->b_gps_available ? "true" : "false",
        (p_st_data->b_gps_available && p_st_data->st_gps.b_position_valid) ? "true" : "false",
        p_st_data->b_gps_available ? p_st_data->st_gps.f64_latitude_deg : 0.0,
        p_st_data->b_gps_available ? p_st_data->st_gps.f64_longitude_deg : 0.0,
        p_st_data->b_gps_available ? p_st_data->st_gps.f32_altitude_m : 0.0f,
        p_st_data->b_gps_available ? p_st_data->st_gps.f32_speed_kmh : 0.0f,
        p_st_data->b_gps_available ? p_st_data->st_gps.f32_course_deg : 0.0f,
        p_st_data->b_gps_available ? (unsigned)p_st_data->st_gps.u8_satellites : 0U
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
    int s32_msg_id = esp_mqtt_client_publish(s_h_mqtt_client, s_ac_impact_topic,
                                             p_c_payload, 0, 2, 0);
    if (s32_msg_id >= 0) {
        s_s32_impact_msg_id = s32_msg_id;
        s_b_impact_inflight = true;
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
                        int s32_msg_id = esp_mqtt_client_publish(
                            s_h_mqtt_client, s_ac_impact_topic, ac_json, 0, 2, 0);
                        if (s32_msg_id >= 0) {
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
                if (s_b_connected && s_h_mqtt_client != NULL) {
                    int s32_msg_id = esp_mqtt_client_publish(
                        s_h_mqtt_client, s_ac_location_topic, ac_json, 0, 2, 0);
                    if (s32_msg_id >= 0) {
                        ESP_LOGI(TAG, "GPS publicado (msg_id=%d): %s", s32_msg_id, ac_json);
                    } else {
                        ESP_LOGE(TAG, "Falha na publicacao periodica do GPS");
                    }
                } else {
                    ESP_LOGW(TAG, "MQTT desconectado; envio periodico do GPS descartado");
                }
            }
        }

        prv_MQTT_ProcessPublishedEvents();
        prv_MQTT_ProcessPendingImpact();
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
