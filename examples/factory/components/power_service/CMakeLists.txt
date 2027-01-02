idf_component_register(
    SRCS
        "net_session.cpp"
        "power_service.cpp"
    INCLUDE_DIRS "include"
    REQUIRES
        system_status
        tailscale_service
        factory_io
        audio_session
        espressif__esp_lvgl_adapter
        nvs_flash
        esp_wifi
        esp_netif
        esp_event
        esp_timer
        esp_pm
        esp_driver_gpio
        esp_hw_support
        heap
        log
)

target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-missing-field-initializers)
