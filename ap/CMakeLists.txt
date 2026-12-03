set(incs . cli panel)

set(srcs
    ap_main.c
    xzh_factory_ui.c
    cli/modem_cli.c
    cli/camera_cli.c
    cli/gpio_cli.c
    cli/storage_cli.c
    cli/audio_cli.c
    panel/lcd_mipi_nv3051f_720x720.c
    )

set(priv_req  media_service bk_network_provisioning bk_display bk_peripheral bk_cli console avdk_utils lvgl bk_modem bk_camera bt_gpio_ext bk_vfs fatfs bk_usb audio_record audio_play bk_audio)

armino_component_register(SRCS "${srcs}" INCLUDE_DIRS "${incs}" PRIV_REQUIRES "${priv_req}")

target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-unused-variable -O3)
