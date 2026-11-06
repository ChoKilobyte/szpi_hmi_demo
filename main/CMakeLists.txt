idf_component_register(SRCS "wifi_net.c" "main.c" "esp32_s3_szp.c" "font_alipuhui20.c"
                            "ui_theme.c" "ui_pages.c"
                            "ui_page_home.c" "ui_page_chat.c" "ui_page_music.c"
                            "ui_page_device.c" "ui_fonts.c" "ui_mascot.c"
                            "ui_face.c" "ui_status_arc.c" "ui_screensaver.c" "audio_visual.c"
                            "ui_alert.c" "ui_toast.c" "ui_quick_panel.c" "ui_effects.c" "ui_intent.c"
                            "tone_gen.c" "gesture.c" "audio_out.c" "orientation.c"
                            "s3_hd_render.c"
                    INCLUDE_DIRS "."
                    # listening.gif、laugh_alt.gif 仍在 assets/fish/ 备用，但不嵌入固件。
                    EMBED_FILES "assets/fish/idle_neutral.gif"
                                "assets/fish/happy.gif"
                                "assets/fish/sad.gif"
                                "assets/fish/surprised.gif"
                                "assets/fish/thinking.gif"
                                "assets/fish/sleepy.gif"
                                "assets/fish/confused.gif"
                                "assets/fish/screensaver_sleepy_64.gif"
                                "assets/fish/alert_80.gif")

# 18 号中文 binfont 嵌进应用镜像（Flash），运行时由 ui_fonts.c 的内存 lv_fs 读取。
target_add_binary_data(${COMPONENT_LIB} "fonts/UI_FONT_18.bin" BINARY)

# 旧 mascot 代码仅为兼容保留编译，不再初始化、解码或挂到任何页面。
target_add_binary_data(${COMPONENT_LIB} "assets/mascot_120.jpg" BINARY)
