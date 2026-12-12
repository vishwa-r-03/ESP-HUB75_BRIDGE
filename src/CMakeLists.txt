# Source list is explicit on purpose: every time we add a module,
# we add its .c file here. This avoids globbing surprises.
idf_component_register(
    SRCS
        "main.c"
        "common/app_errors.c"
        "config_store/config_store.c"
    INCLUDE_DIRS
        "."
    PRIV_REQUIRES
        esp_system
        nvs_flash
        esp_event
        esp_netif
)