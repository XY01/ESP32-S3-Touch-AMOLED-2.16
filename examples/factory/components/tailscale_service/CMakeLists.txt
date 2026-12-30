idf_component_register(
    SRCS "tailscale_service.cpp"
    INCLUDE_DIRS "include"
    REQUIRES
        camm2325__microlink
        esp_event
        esp_netif
        esp_wifi
        nvs_flash
        storage_service
        system_status
    PRIV_REQUIRES
        esp_timer
        heap
)

target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-missing-field-initializers)
