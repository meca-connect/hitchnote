idf_component_register(SRCS "mic.c" "wake.c" "screen.c" "usb.c" "storage.c" "network.c" "web.c" "cloud.c" "notes.c" "pairing.c" "climate.c"
    EMBED_TXTFILES "console.html"
    INCLUDE_DIRS "." REQUIRES esp_driver_i2s esp_driver_i2c esp_driver_gpio esp_lcd esp_timer esp_driver_spi espressif__tinyusb
    fatfs sdmmc esp_driver_sdmmc nvs_flash esp_wifi esp_netif esp_event esp_https_server esp_http_client json mbedtls)
idf_component_get_property(tiny espressif__tinyusb COMPONENT_LIB)
idf_component_get_property(uac espressif__usb_device_uac COMPONENT_DIR)
target_include_directories(${tiny} PUBLIC "${COMPONENT_DIR}" "${uac}/tusb_uac")
