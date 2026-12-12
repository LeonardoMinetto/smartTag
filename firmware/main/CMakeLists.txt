idf_component_register(
    SRCS
        "main.c"
        "mpu6050_impact.c"
        "mpu6050_fft.c"
        "gps_neo_m8n.c"
        "mqtt_telemetry.c"
        "remote_config.c"

    INCLUDE_DIRS "."

    REQUIRES
        driver
        esp_timer
        esp_driver_uart
        esp_driver_i2c
        esp_driver_gpio
        nvs_flash
        esp_wifi
        esp_netif
        esp_event
        esp_http_client
        mbedtls
        wpa_supplicant
)