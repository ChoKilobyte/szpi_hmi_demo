idf_component_register(
    SRC_DIRS "src" "src/audio" "src/rtsp" "src/hap" "src/plist"
             "src/network" "src/dac" "src/resampler" "src/shims"
    INCLUDE_DIRS "include" "src" "src/audio" "src/rtsp" "src/hap" "src/plist"
                 "src/network" "src/dac" "src/resampler" "src/shims"
    REQUIRES esp_netif esp_event
    PRIV_REQUIRES nvs_flash esp_wifi esp_timer esp_driver_i2s esp_driver_gpio
                  lwip mbedtls esp_http_client esp_ringbuf
                  espressif__mdns espressif__libsodium espressif__esp_audio_codec
)

# 上游为了时序精度开了 O3 + fast-math（音频管线对浮点性能敏感），保持同样的优化
target_compile_options(${COMPONENT_LIB} PRIVATE -O3 -ffast-math -fsingle-precision-constant -fno-math-errno)

# 上游代码风格较旧，屏蔽与本工程无关的告警（本工程默认 -Werror）
target_compile_options(${COMPONENT_LIB} PRIVATE
    -Wno-calloc-transposed-args
    -Wno-unused-but-set-variable
    -Wno-missing-field-initializers
    -Wno-format-truncation
    -Wno-stringop-truncation
    -Wno-address-of-packed-member
)
