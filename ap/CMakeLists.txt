set(incs . cli panel face font home apps net chat factory test i18n)

set(srcs
    ap_main.c
    home/xzh_home.c
    home/xzh_boot.c
    apps/xzh_apps.c
    apps/xzh_loc.c
    apps/xzh_sd.c
    apps/xzh_level.c
    apps/xzh_calc.c
    apps/xzh_mag.c
    apps/xzh_weather.c
    apps/xzh_game.c
    apps/xzh_info.c
    apps/xzh_set.c
    apps/xzh_radio.c
    apps/xzh_rec.c
    apps/xzh_cam.c
    apps/xzh_cam_jpeg.c
    apps/xzh_vrec.c
    apps/xzh_call.c
    apps/xzh_mon.c
    apps/xzh_batt.c
    apps/xzh_pwr.c
    net/xzh_net.c
    chat/xzh_chat.c
    chat/xzh_xiaozhi.c
    chat/xzh_audio.c
    chat/xzh_kws.c
    factory/xzh_factory_ui.c
    test/xzh_test.c
    font/lv_font_xzh_20.c
    font/xzh_font.c
    i18n/xzh_i18n.c
    cli/modem_cli.c
    cli/camera_cli.c
    cli/gpio_cli.c
    cli/storage_cli.c
    cli/audio_cli.c
    cli/face_cli.c
    panel/lcd_mipi_nv3051f_720x720.c
    )

if (CONFIG_XZH_FACE_RECOG)
    list(APPEND srcs face/xzh_face.c)
endif()

set(priv_req  media_service bk_network_provisioning bk_wifi bk_display bk_peripheral bk_cli console avdk_utils lvgl bk_modem bk_camera bt_gpio_ext bk_vfs fatfs bk_usb audio_record audio_play bk_audio bk_audio_player bq27220 cx2271 cx25601n easy_flash webclient json bk_websocket psa_mbedtls lwip_intf_v2_1 bk_asr_service bk_tflite_micro bk_frame_buffer)

if (CONFIG_XZH_FACE_RECOG)
    list(APPEND priv_req bk_face_nn)
endif()

if (CONFIG_AVI_PLAYER)
    list(APPEND priv_req bk_video_player)
endif()

if (CONFIG_BK_ENCODER)
    list(APPEND priv_req bk_encoder)
endif()

if (CONFIG_VIDEO_RECORDER)
    list(APPEND priv_req bk_video_recorder)
    armino_build_get_property(armino_path ARMINO_PATH)
    list(APPEND incs ${armino_path}/components/bk_video_recorder/include)
endif()

armino_component_register(SRCS "${srcs}" INCLUDE_DIRS "${incs}" PRIV_REQUIRES "${priv_req}")

target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-unused-variable -O3)
