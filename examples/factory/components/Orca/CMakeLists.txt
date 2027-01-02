idf_component_register(
    SRCS
        "Orca.cpp"
        "orca_backend.c"
        "orca_client.c"
        "orca_notify.c"
        "orca_serial.c"
        "assets/img_app_orca.c"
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
        Jot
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
    "Orca.cpp"
    PROPERTIES
        COMPILE_FLAGS "-Wno-missing-field-initializers"
)
