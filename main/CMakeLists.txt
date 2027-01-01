idf_component_register(
    SRCS
        "app_main.c"
        "board_service.c"
        "display_service.c"
        "touch_service.c"
        "ui_service.c"
        "ui_face.c"
        "ui_animation.c"
        "ui_face_assets.c"
        "vocat_ui_font_20.c"
        "button_service.c"
        "app_state.c"
        "event_bus.c"
        "audio_in.c"
        "wake_word.c"
        "wake_model_sync.c"
        "audio_out.c"
        "ws_service.c"


        "opus_codec.c"

        "proto_service.c"
        "led_service.c"
        "wifi_service.c"
        "cfg_service.c"
        "device_handshake.c"
        "device_handshake_http.c"
        "device_handshake_service.c"
        "device_mqtt_protocol.c"
        "device_mqtt_storage.c"
        "device_mqtt_service.c"
        "device_ota.c"
        "log_service.c"
        "provisioning_service.c"
        "tls_trust_anchor.c"
    INCLUDE_DIRS "."
    REQUIRES
        esp_codec_dev
        esp-sr
        opus_codec
        esp_websocket_client
        mqtt
        esp_wifi
        nvs_flash
        esp_timer
        esp_system
        esp_netif
        esp_http_client
        esp_https_ota
        bootloader_support
        app_update
        driver
        freertos
        log
        esp_hw_support
        spi_flash
        esp_psram
        mbedtls
        cjson
        esp_http_server
        esp_driver_gpio
        esp_driver_i2c
        esp_driver_i2s
        esp_driver_uart
        esp_ringbuf
        esp_lcd
        esp_partition
        esp_lcd_st77916
        lvgl
        esp_driver_spi
        esp_driver_ledc
)

# 8883 使用平台私有 CA，与 HTTPS/WSS 公共根证书包不同。没有 CA 时只禁用
# MQTT，不伪造证书、不跳过校验；放入证书后重新 reconfigure/build 即可。
set(device_mqtt_ca "${CMAKE_CURRENT_SOURCE_DIR}/certs/device_mqtt_ca.pem")
if(EXISTS "${device_mqtt_ca}")
    target_add_binary_data(${COMPONENT_LIB} "${device_mqtt_ca}" TEXT)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE DEVICE_MQTT_HAS_CA=1)
else()
    message(WARNING "MQTT disabled until main/certs/device_mqtt_ca.pem is supplied")
endif()

# 平台 HTTPS/WSS 入口的自定义信任根（ISRG Root X2）。
# 用它代替 esp_crt_bundle_attach：省掉 ~140 张 CA 的解析和 3 次 ECDSA P-384
# 验签，实测每次握手 2.7s→~0.3s。证书随代码发布（公开根，无私钥）。
set(platform_tls_ca "${CMAKE_CURRENT_SOURCE_DIR}/certs/platform_tls_ca.pem")
if(EXISTS "${platform_tls_ca}")
    target_add_binary_data(${COMPONENT_LIB} "${platform_tls_ca}" TEXT)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE DEVICE_PLATFORM_TLS_CA=1)
else()
    message(WARNING "platform_tls_ca.pem missing; falling back to full CA bundle (slow)")
endif()

# Suppress warnings from IDF headers in third-party code
target_compile_options(${COMPONENT_LIB} PRIVATE
    -Wno-unused-function
    -Wno-unused-variable
)

set(wake_model_image "${CMAKE_CURRENT_BINARY_DIR}/wake_model.bin")
add_custom_command(
    OUTPUT "${wake_model_image}"
    COMMAND ${PYTHON} "${CMAKE_CURRENT_SOURCE_DIR}/scripts/pack_wake_model.py"
        --models "${CMAKE_BINARY_DIR}/srmodels/srmodels.bin"
        --output "${wake_model_image}"
    DEPENDS "${CMAKE_BINARY_DIR}/srmodels/srmodels.bin"
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/pack_wake_model.py"
    VERBATIM)
add_custom_target(wake_model_bin ALL DEPENDS "${wake_model_image}")
add_dependencies(${COMPONENT_LIB} wake_model_bin)
set(generated_wake_model_asm "${CMAKE_CURRENT_BINARY_DIR}/wake_model.bin.S")
add_custom_command(
    OUTPUT "${generated_wake_model_asm}"
    COMMAND ${CMAKE_COMMAND} -E copy "${wake_model_image}" "${generated_wake_model_asm}"
    DEPENDS "${wake_model_image}"
    VERBATIM)
target_sources(${COMPONENT_LIB} PRIVATE "${generated_wake_model_asm}")
