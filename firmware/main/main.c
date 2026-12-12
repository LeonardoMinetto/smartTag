/*
 * Firmware principal:
 * - Wi-Fi bloqueante inicializado direto no main.
 * - MPU-6050 monitorando pancadas.
 * - GPS NEO-M8N lendo coordenadas.
 * - Task MQTT enviando os dados em JSON.
 */

#include <stdio.h>
#include <stdbool.h>
#include <string.h>
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "driver/i2c.h"
#include "driver/uart.h"
#include "esp_err.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_event.h"
#include "esp_wifi.h"
#include "esp_eap_client.h"
#include "mpu6050_impact.h"
#include "mpu6050_fft.h"
#include "gps_neo_m8n.h"
#include "mqtt_telemetry.h"
#include "remote_config.h"
#include "secrets.h"
#define TAG "MAIN"


#define MQTT_DEVICE_ID     "ST-042"
#define MQTT_TOPIC_IMPACT  "smarttag/" MQTT_DEVICE_ID "/events"
#define MQTT_TOPIC_LOCATION "smarttag/" MQTT_DEVICE_ID "/location"
#define MQTT_QUEUE_LENGTH  8
#define GPS_MQTT_INTERVAL_MS (10U * 60U * 1000U)

// Pinos
#define PINO_LED    GPIO_NUM_2

// Configuração I2C/MPU
#define MPU_I2C_PORT       I2C_NUM_0
#define MPU_I2C_SDA_GPIO   32
#define MPU_I2C_SCL_GPIO   33
#define MPU_I2C_FREQ_HZ    40000
#define MPU_I2C_ADDRESS    0x68
#define MPU_SAMPLE_PERIOD_MS       5
#define MPU_IMPACT_THRESHOLD_MPS2 35.0
#define IMPACT_QUEUE_LENGTH        8

// Configuração UART/GPS
#define GPS_UART_PORT      UART_NUM_2
#define GPS_UART_RX_GPIO   26
#define GPS_UART_TX_GPIO   25
#define GPS_BAUD_RATE      9600
#define GPS_RX_BUFFER_SIZE 2048

static Gps_Data_t s_st_gps_data_at_impact;
static bool s_b_gps_data_available_at_impact;
static Mpu6050_ImpactEvent_t s_st_last_impact;
static QueueHandle_t s_h_impact_queue;
static volatile bool s_b_wifi_got_ip = false;
static bool s_b_i2c_installed = false;

static void prv_MAIN_WifiEventHandler(void *p_v_arg, esp_event_base_t e_event_base,
                                      int32_t s32_event_id, void *p_v_event_data)
{
    (void)p_v_arg;
    (void)p_v_event_data;
    if (e_event_base == WIFI_EVENT && s32_event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (e_event_base == WIFI_EVENT && s32_event_id == WIFI_EVENT_STA_DISCONNECTED) {
        s_b_wifi_got_ip = false;
        esp_wifi_connect();
    } else if (e_event_base == IP_EVENT && s32_event_id == IP_EVENT_STA_GOT_IP) {
        s_b_wifi_got_ip = true;
    }
}

static void prv_MAIN_LogI2cPinLevels(int s32_sda_gpio, int s32_scl_gpio)
{
    gpio_config_t st_io_cfg = {
        .pin_bit_mask = (1ULL << s32_sda_gpio) | (1ULL << s32_scl_gpio),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE
    };
    gpio_config(&st_io_cfg);
    ESP_LOGI(TAG, "Niveis I2C em repouso: SDA(GPIO%d)=%d SCL(GPIO%d)=%d",
             s32_sda_gpio, gpio_get_level(s32_sda_gpio),
             s32_scl_gpio, gpio_get_level(s32_scl_gpio));
}

static esp_err_t prv_MAIN_ConfigI2c(int s32_sda_gpio, int s32_scl_gpio, uint32_t u32_freq_hz)
{
    if (s_b_i2c_installed) {
        (void)i2c_driver_delete(MPU_I2C_PORT);
        s_b_i2c_installed = false;
    }
    i2c_config_t st_config = {
        .mode = I2C_MODE_MASTER,
        .sda_io_num = s32_sda_gpio,
        .scl_io_num = s32_scl_gpio,
        .sda_pullup_en = GPIO_PULLUP_ENABLE,
        .scl_pullup_en = GPIO_PULLUP_ENABLE,
        .master.clk_speed = u32_freq_hz,
#if ESP_IDF_VERSION_MAJOR >= 5
        .clk_flags = 0,
#endif
    };
    esp_err_t s32_err = i2c_param_config(MPU_I2C_PORT, &st_config);
    if (s32_err != ESP_OK) return s32_err;
    s32_err = i2c_driver_install(MPU_I2C_PORT, I2C_MODE_MASTER, 0, 0, 0);
    if (s32_err == ESP_OK || s32_err == ESP_ERR_INVALID_STATE) {
        s_b_i2c_installed = true;
        return ESP_OK;
    }
    return s32_err;
}

static esp_err_t prv_MAIN_InitI2cForMpu(void)
{
    prv_MAIN_LogI2cPinLevels(MPU_I2C_SDA_GPIO, MPU_I2C_SCL_GPIO);
    return prv_MAIN_ConfigI2c(MPU_I2C_SDA_GPIO, MPU_I2C_SCL_GPIO, MPU_I2C_FREQ_HZ);
}

static int prv_MAIN_ScanI2cBus(int s32_sda_gpio, int s32_scl_gpio, uint32_t u32_freq_hz)
{
    int s32_found = 0;

    ESP_LOGI(TAG, "Escaneando I2C (SDA=%d, SCL=%d, freq=%lu Hz)...",
             s32_sda_gpio, s32_scl_gpio, (unsigned long)u32_freq_hz);

    for (uint8_t u8_addr = 0x03; u8_addr <= 0x77; u8_addr++) {
        i2c_cmd_handle_t h_cmd = i2c_cmd_link_create();
        i2c_master_start(h_cmd);
        i2c_master_write_byte(h_cmd, (uint8_t)((u8_addr << 1) | I2C_MASTER_WRITE), true);
        i2c_master_stop(h_cmd);

        esp_err_t s32_err = i2c_master_cmd_begin(MPU_I2C_PORT, h_cmd, pdMS_TO_TICKS(50));
        i2c_cmd_link_delete(h_cmd);

        if (s32_err == ESP_OK) {
            ESP_LOGI(TAG, "Dispositivo I2C encontrado em 0x%02X", u8_addr);
            s32_found++;
        } else if (s32_err == ESP_ERR_TIMEOUT) {
            ESP_LOGW(TAG, "Timeout no barramento I2C (verifique pull-up / SDA / SCL)");
            break;
        }
    }

    if (s32_found == 0) {
        ESP_LOGW(TAG, "Nenhum dispositivo I2C encontrado (SDA=%d, SCL=%d, %lu Hz)",
                 s32_sda_gpio, s32_scl_gpio, (unsigned long)u32_freq_hz);
    }
    return s32_found;
}

static bool prv_MAIN_TryInitMpuAnyAddr(const Mpu6050_ImpactConfig_t *p_st_mpu_config, esp_err_t *p_s32_last_err)
{
    const uint8_t au8_addrs[2] = { MPU_I2C_ADDRESS, (MPU_I2C_ADDRESS == 0x68) ? 0x69 : 0x68 };
    for (size_t i = 0; i < 2; i++) {
        esp_err_t s32_err = MPU6050_ImpactInit(MPU_I2C_PORT, au8_addrs[i], p_st_mpu_config);
        if (s32_err == ESP_OK) {
            if (i > 0) {
                ESP_LOGW(TAG, "MPU6050 inicializado no endereco alternativo 0x%02X", au8_addrs[i]);
            }
            return true;
        }
        *p_s32_last_err = s32_err;
    }
    return false;
}

static bool prv_MAIN_InitMpuWithFallback(const Mpu6050_ImpactConfig_t *p_st_mpu_config)
{
    esp_err_t s32_err = ESP_FAIL;

    if (prv_MAIN_TryInitMpuAnyAddr(p_st_mpu_config, &s32_err)) {
        return true;
    }

    ESP_LOGE(TAG, "Falha no MPU6050 a %lu Hz (SDA=%d, SCL=%d): %s",
             (unsigned long)MPU_I2C_FREQ_HZ, MPU_I2C_SDA_GPIO, MPU_I2C_SCL_GPIO,
             esp_err_to_name(s32_err));
    (void)prv_MAIN_ScanI2cBus(MPU_I2C_SDA_GPIO, MPU_I2C_SCL_GPIO, MPU_I2C_FREQ_HZ);

    /* Testa se SDA e SCL estao invertidos fisicamente */
    if (prv_MAIN_ConfigI2c(MPU_I2C_SCL_GPIO, MPU_I2C_SDA_GPIO, MPU_I2C_FREQ_HZ) == ESP_OK) {
        (void)prv_MAIN_ScanI2cBus(MPU_I2C_SCL_GPIO, MPU_I2C_SDA_GPIO, MPU_I2C_FREQ_HZ);
        if (prv_MAIN_TryInitMpuAnyAddr(p_st_mpu_config, &s32_err)) {
            ESP_LOGW(TAG, "ATENCAO: MPU6050 respondeu com SDA=%d e SCL=%d invertidos!",
                     MPU_I2C_SCL_GPIO, MPU_I2C_SDA_GPIO);
            return true;
        }
    }

    (void)prv_MAIN_ConfigI2c(MPU_I2C_SDA_GPIO, MPU_I2C_SCL_GPIO, MPU_I2C_FREQ_HZ);
    ESP_LOGE(TAG, "MPU6050 indisponivel: %s. Seguindo sem MPU6050", esp_err_to_name(s32_err));
    return false;
}

static void prv_MAIN_GpsReaderTask(void *p_v_parameters)
{
    (void)p_v_parameters;
    for (;;) {
        esp_err_t s32_err = GPS_Update();
        if (s32_err != ESP_OK) {
            ESP_LOGW(TAG, "Falha ao ler GPS: %s", esp_err_to_name(s32_err));
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

static void prv_MAIN_GpsTelemetryTask(void *p_v_parameters)
{
    (void)p_v_parameters;
    const TickType_t x_interval = pdMS_TO_TICKS(GPS_MQTT_INTERVAL_MS);
    TickType_t x_last_wake_time = xTaskGetTickCount();

    for (;;) {
        vTaskDelayUntil(&x_last_wake_time, x_interval);

        Mqtt_TelemetryData_t st_telemetry_data = {
            .e_type = MQTT_TELEMETRY_TYPE_GPS,
            .st_gps = {0},
            .b_gps_available = false
        };
        st_telemetry_data.b_gps_available = GPS_GetData(&st_telemetry_data.st_gps);

        if (!MQTT_TelemetrySend(&st_telemetry_data, 0)) {
            ESP_LOGE(TAG, "Fila MQTT cheia; envio periodico do GPS descartado");
        }
    }
}

void app_main(void)
{
    esp_err_t s32_err;

    gpio_reset_pin(PINO_LED);
    gpio_set_direction(PINO_LED, GPIO_MODE_OUTPUT);
    gpio_set_level(PINO_LED, 0);

    /* --- Conexão Wi-Fi Serial --- */
    s32_err = nvs_flash_init();
    if (s32_err == ESP_ERR_NVS_NO_FREE_PAGES || s32_err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        s32_err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(s32_err);
    double f64_saved_threshold =
    RemoteConfig_Load(
        MPU_IMPACT_THRESHOLD_MPS2
    );

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t st_wifi_init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&st_wifi_init_cfg));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &prv_MAIN_WifiEventHandler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &prv_MAIN_WifiEventHandler, NULL, NULL));

    wifi_config_t st_wifi_cfg = {
        .sta = {
            .ssid = WIFI_SSID,
        },
    };

    if (WIFI_USE_WPA2_ENTERPRISE) {
        st_wifi_cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_ENTERPRISE;
        ESP_ERROR_CHECK(esp_eap_client_set_identity(
            (const uint8_t *)WIFI_EAP_USERNAME,
            strlen(WIFI_EAP_USERNAME)
        ));
        ESP_ERROR_CHECK(esp_eap_client_set_username(
            (const uint8_t *)WIFI_EAP_USERNAME,
            strlen(WIFI_EAP_USERNAME)
        ));
        ESP_ERROR_CHECK(esp_eap_client_set_password(
            (const uint8_t *)WIFI_EAP_PASSWORD,
            strlen(WIFI_EAP_PASSWORD)
        ));
    } else {
        size_t sz_password = strlen(WIFI_PASSWORD);
        if (sz_password >= sizeof(st_wifi_cfg.sta.password)) {
            ESP_LOGE(TAG, "Senha Wi-Fi maior que o limite suportado");
            return;
        }

        memcpy(st_wifi_cfg.sta.password, WIFI_PASSWORD, sz_password + 1);
        st_wifi_cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    }

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &st_wifi_cfg));
    if (WIFI_USE_WPA2_ENTERPRISE) {
        ESP_ERROR_CHECK(esp_wifi_sta_enterprise_enable());
    }
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "Conectando ao Wi-Fi...");
    while (!s_b_wifi_got_ip) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    ESP_LOGI(TAG, "Wi-Fi conectado!");

    esp_sntp_config_t st_sntp_config =
        ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    s32_err = esp_netif_sntp_init(&st_sntp_config);
    if (s32_err != ESP_OK) {
        ESP_LOGW(TAG, "Falha ao iniciar sincronizacao de horario: %s",
                 esp_err_to_name(s32_err));
    }

    /* --- Inicialização dos Periféricos --- */
    s_h_impact_queue = xQueueCreate(IMPACT_QUEUE_LENGTH, sizeof(Mpu6050_ImpactEvent_t));
    if (s_h_impact_queue == NULL) {
        ESP_LOGE(TAG, "Falha ao criar fila de impacto");
        return;
    }

    s32_err = prv_MAIN_InitI2cForMpu();
    if (s32_err != ESP_OK) {
        ESP_LOGE(TAG, "Falha ao inicializar I2C: %s", esp_err_to_name(s32_err));
        return;
    }

    Mpu6050_ImpactConfig_t st_mpu_config = {
        .h_event_queue = s_h_impact_queue,
        .u32_sample_period_ms = MPU_SAMPLE_PERIOD_MS,
        .f64_impact_accel_threshold_mps2 = f64_saved_threshold,
        .u8_accel_range = 3, // Escala de +/-16 g
        .u8_gyro_range = 0
    };
    bool b_mpu_ready = prv_MAIN_InitMpuWithFallback(&st_mpu_config);
    if (b_mpu_ready) {
        MPU6050_FftInit();
    }

    s32_err = GPS_Init(GPS_UART_PORT, GPS_UART_RX_GPIO, GPS_UART_TX_GPIO, GPS_BAUD_RATE, GPS_RX_BUFFER_SIZE);
    if (s32_err != ESP_OK) {
        ESP_LOGE(TAG, "Falha ao inicializar GPS: %s", esp_err_to_name(s32_err));
        return;
    }

    Mqtt_TelemetryConfig_t st_mqtt_config = {
        .p_c_broker_uri = MQTT_BROKER_URI,
        .p_c_client_id = MQTT_DEVICE_ID,
        .p_c_topic_impact = MQTT_TOPIC_IMPACT,
        .p_c_topic_location = MQTT_TOPIC_LOCATION,
        .sz_queue_length = MQTT_QUEUE_LENGTH
    };
    s32_err = MQTT_TelemetryInit(&st_mqtt_config);
    if (s32_err != ESP_OK) {
        ESP_LOGE(TAG, "Falha ao inicializar MQTT: %s", esp_err_to_name(s32_err));
        return;
    }

    /* --- Criação das Tasks --- */

    if (b_mpu_ready) {

        if (xTaskCreate(MPU6050_ImpactTask, "mpu6050", 4096, NULL, configMAX_PRIORITIES - 3, NULL) != pdPASS) {
            ESP_LOGE(TAG,
                    "Falha ao criar task MPU6050");

            b_mpu_ready = false;
        }
    }

    // Informa se o detector está disponível
    RemoteConfig_SetReady(b_mpu_ready);

    if (xTaskCreate(MQTT_TelemetryTask, "mqtt", 8192, NULL, 6, NULL) != pdPASS) {
        ESP_LOGE(TAG,
                "Falha ao criar task MQTT");

        return;
    }

    xTaskCreate(prv_MAIN_GpsReaderTask, "gps", 3072, NULL, 5, NULL);
    if (xTaskCreate(prv_MAIN_GpsTelemetryTask, "gps_mqtt", 3072, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Falha ao criar task de envio periodico do GPS");
        return;
    }

    ESP_LOGI(TAG, "Sistema rodando...");

    for (;;) {
        if (xQueueReceive(s_h_impact_queue, &s_st_last_impact, portMAX_DELAY) == pdTRUE) {
            s_b_gps_data_available_at_impact = GPS_GetData(&s_st_gps_data_at_impact);

            ESP_LOGW(TAG,"IMPACTO! Acel=%.2f m/s2 | Vel=%.2f m/s | Temp=%.1f C",
			 s_st_last_impact.f32_acceleration_mps2,
			 s_st_last_impact.f32_velocity_mps,
			 s_st_last_impact.f32_temperature_c);

            if (s_b_gps_data_available_at_impact) {
                ESP_LOGI(TAG,
                         "GPS no impacto: fix=%s | lat=%.7f | lon=%.7f | alt=%.2f m | "
                         "vel=%.2f km/h | curso=%.2f graus | satelites=%u",
                         s_st_gps_data_at_impact.b_position_valid ? "valido" : "invalido",
                         s_st_gps_data_at_impact.f64_latitude_deg,
                         s_st_gps_data_at_impact.f64_longitude_deg,
                         s_st_gps_data_at_impact.f32_altitude_m,
                         s_st_gps_data_at_impact.f32_speed_kmh,
                         s_st_gps_data_at_impact.f32_course_deg,
                         (unsigned)s_st_gps_data_at_impact.u8_satellites);
            } else {
                ESP_LOGW(TAG, "GPS no impacto: dados indisponiveis");
            }

            Mqtt_TelemetryData_t st_telemetry_data = {
                .e_type = MQTT_TELEMETRY_TYPE_IMPACT,
                .st_impact = s_st_last_impact,
                .st_gps = s_st_gps_data_at_impact,
                .b_gps_available = s_b_gps_data_available_at_impact
            };

            if (!MQTT_TelemetrySend(&st_telemetry_data, portMAX_DELAY)) {
                ESP_LOGE(TAG, "Falha ao enfileirar impacto para persistencia MQTT");
            }

            for (int i = 0; i < 10; i++) {
                gpio_set_level(PINO_LED, 1);
                vTaskDelay(pdMS_TO_TICKS(250));
                gpio_set_level(PINO_LED, 0);
                vTaskDelay(pdMS_TO_TICKS(250));
            }
        }
    }
}
