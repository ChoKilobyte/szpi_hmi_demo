idf_component_register(SRCS "wifi_net.c" "main.c" "esp32_s3_szp.c" "font_alipuhui20_small.c"
                            "asset_store.c" "asset_io.c" "ota_manager.c" "ota_ui.c"
                            "ui_theme.c" "ui_fonts.c" "ui_face.c" "audio_visual.c"
                            "ui_alert.c" "ui_toast.c" "ui_effects.c" "ui_intent.c"
                            "tone_gen.c" "gesture.c" "audio_out.c" "orientation.c"
                            "s3_hd_render.c"
                            "ui_hd_home.c" "ui_bitmap_font.c"
                            "ui_qh_draw.c" "ui_qh_pages.c" "ui_qh_lvtext.c"
                            "ui_pet_frames.c"
                            "home_model.c" "butler_service.c" "mijia_service.c"
                            "als_camera.c" "als_algorithm.c" "auto_als.c"
                            "voice_ai.c" "wake_word.c"
                    INCLUDE_DIRS "."
                    # 仅告警页的 80px 动态鱼仍由 LVGL 渲染，其余鱼 GIF 已随旧三页删除。
                    EMBED_FILES "assets/fish/alert_80.gif")

# 审计 R1：cJSON 默认嵌套上限 1000，深层 payload 会在 6KB MQTT 任务栈上
# 递归吃栈。本协议最多 object/array 几层，统一收紧到 16。
# 组件自身已 PUBLIC 定义 CJSON_NESTING_LIMIT=${CONFIG_...}，这里用 -U 后再
# 定义，避免同名宏重复定义触发 -Werror。
# WakeNet 模型内嵌进应用镜像 rodata：不动 16MiB OTA 分区表，随 OTA 原子更新。
# 仅打包所选模型目录（默认不打包整个 wakenet_model 列表）。
idf_component_get_property(_esp_sr_dir espressif__esp-sr COMPONENT_DIR)
set(WAKE_MODEL_NAME "wn9_nihaoxiaoan_tts2")
set(_srmodels_bin "${CMAKE_CURRENT_BINARY_DIR}/srmodels/srmodels.bin")
idf_build_get_property(_idf_python PYTHON)
execute_process(
    COMMAND "${_idf_python}" "${CMAKE_CURRENT_SOURCE_DIR}/../tools/pack_wakenet_model.py"
            --esp-sr-dir "${_esp_sr_dir}"
            --model-name "${WAKE_MODEL_NAME}"
            --out "${_srmodels_bin}"
    RESULT_VARIABLE _pack_res
)
if(NOT _pack_res EQUAL 0)
    message(FATAL_ERROR "Failed to pack WakeNet model ${WAKE_MODEL_NAME}")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${_esp_sr_dir}/model/wakenet_model/${WAKE_MODEL_NAME}/wn9_data"
    "${_esp_sr_dir}/model/wakenet_model/${WAKE_MODEL_NAME}/wn9_index"
    "${_esp_sr_dir}/model/wakenet_model/${WAKE_MODEL_NAME}/_MODEL_INFO_")

file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/srmodels_embed.S"
".section .rodata\n.balign 16\n.global srmodels_bin_start\nsrmodels_bin_start:\n.incbin \"${_srmodels_bin}\"\n.global srmodels_bin_end\nsrmodels_bin_end:\n")
target_sources(${COMPONENT_LIB} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/srmodels_embed.S")
target_compile_definitions(${COMPONENT_LIB} PRIVATE WAKE_MODEL_NAME="${WAKE_MODEL_NAME}")

idf_component_get_property(_hd_cjson_lib espressif__cjson COMPONENT_LIB)
if(_hd_cjson_lib)
    target_compile_options(${_hd_cjson_lib} PRIVATE
        "-UCJSON_NESTING_LIMIT" "-DCJSON_NESTING_LIMIT=16")
endif()

# OTA 资源外置：UI_FONT_18.bin、12 帧 P4I 与 bitmap_font.bin 均由
# tools/gen_ota_assets.py 打包进 LittleFS（assets 分区双 bank），不再嵌入应用镜像。
# 20 号中文字库使用 tools/subset_alipuhui20.py 生成的小字符集兜底版本。
