# Source list is explicit on purpose: every time we add a module,
# we add its .c file here. This avoids globbing surprises.
idf_component_register(
    SRCS
        "main.c"
        "common/app_errors.c"
        "config_store/config_store.c"
        "time_svc/time_svc.c"
        "time_svc/rtc_ds3231.c"
        "net_mgr/net_mgr.c"
        "ctrl_adapter/ctrl_adapter.c"
    INCLUDE_DIRS
        "."
    PRIV_REQUIRES
        esp_system
        nvs_flash
        esp_event
        esp_netif
        esp_timer
        esp_driver_i2c
        esp_driver_spi
        esp_driver_gpio
        esp_eth
        esp_http_client
        json
        mbedtls
        lwip
)