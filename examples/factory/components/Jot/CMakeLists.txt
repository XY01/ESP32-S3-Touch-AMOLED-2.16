idf_component_register(
    SRCS
        "Jot.cpp"
        "jot_ts_bridge.cpp"
        "jot_backend.c"
        "jot_client.c"
        "jot_serial.c"
        "assets/img_app_jot.c"
    INCLUDE_DIRS "."
    REQUIRES
        brookesia_core
        factory_io
        audio_session
        storage_service
        tailscale_service
        system_status
        power_service
        app_fonts
        nvs_flash
    PRIV_REQUIRES
        Settings
        esp_http_client
        esp-tls
        mbedtls
        espressif__cjson
        esp_driver_usb_serial_jtag
        esp_timer
        heap
        lwip
)

set_source_files_properties(
    "Jot.cpp"
    "jot_ts_bridge.cpp"
    PROPERTIES
        COMPILE_FLAGS "-Wno-missing-field-initializers"
)
