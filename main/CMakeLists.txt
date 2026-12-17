idf_component_register(SRCS "wifi_net.c" "main.c" "esp32_s3_szp.c" "font_alipuhui20.c"
                            "ui_theme.c" "ui_fonts.c" "ui_face.c" "audio_visual.c"
                            "ui_alert.c" "ui_toast.c" "ui_effects.c" "ui_intent.c"
                            "tone_gen.c" "gesture.c" "audio_out.c" "orientation.c"
                            "s3_hd_render.c"
                            "ui_hd_home.c" "ui_bitmap_font.c" "ui_bitmap_font_data.c"
                            "ui_qh_draw.c" "ui_qh_pages.c" "ui_qh_lvtext.c"
                            "ui_pet_frames.c"
                            "home_model.c" "butler_service.c" "mijia_service.c"
                            "als_camera.c" "als_algorithm.c" "auto_als.c"
                            "voice_ai.c"
                    INCLUDE_DIRS "."
                    # 仅告警页的 80px 动态鱼仍由 LVGL 渲染，其余鱼 GIF 已随旧三页删除。
                    EMBED_FILES "assets/fish/alert_80.gif")

# 审计 R1：cJSON 默认嵌套上限 1000，深层 payload 会在 6KB MQTT 任务栈上
# 递归吃栈。本协议最多 object/array 几层，统一收紧到 16。
# 组件自身已 PUBLIC 定义 CJSON_NESTING_LIMIT=${CONFIG_...}，这里用 -U 后再
# 定义，避免同名宏重复定义触发 -Werror。
idf_component_get_property(_hd_cjson_lib espressif__cjson COMPONENT_LIB)
if(_hd_cjson_lib)
    target_compile_options(${_hd_cjson_lib} PRIVATE
        "-UCJSON_NESTING_LIMIT" "-DCJSON_NESTING_LIMIT=16")
endif()

# 18 号中文 binfont 嵌进应用镜像（Flash），运行时由 ui_fonts.c 的内存 lv_fs 读取。
target_add_binary_data(${COMPONENT_LIB} "fonts/UI_FONT_18.bin" BINARY)

# Apple 首页宠物帧：P4I1（112×121，256 色 + RLE，黑底保留）。
# 由 tools/convert_pet_frames.py 生成；CMake 符号按 basename
# （_binary_idle_00_p4i_start/end），见 ui_pet_frames.c。
set(HD_PET_FRAMES
    "assets/pet/idle_00.p4i" "assets/pet/idle_01.p4i"
    "assets/pet/idle_02.p4i" "assets/pet/idle_03.p4i"
    "assets/pet/waiting_00.p4i" "assets/pet/waiting_01.p4i"
    "assets/pet/waiting_02.p4i" "assets/pet/waiting_03.p4i"
    "assets/pet/jumping_00.p4i" "assets/pet/jumping_01.p4i"
    "assets/pet/jumping_02.p4i" "assets/pet/jumping_03.p4i")
foreach(pet_frame ${HD_PET_FRAMES})
    target_add_binary_data(${COMPONENT_LIB} "${pet_frame}" BINARY)
endforeach()
