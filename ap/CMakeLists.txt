set(incs . panel)

set(srcs
    ap_main.c
    modem_cli.c
    panel/lcd_mipi_nv3051f_720x720.c
    )

set(priv_req  media_service bk_network_provisioning bk_display bk_peripheral bk_cli avdk_utils lvgl bk_modem)

armino_component_register(SRCS "${srcs}" INCLUDE_DIRS "${incs}" PRIV_REQUIRES "${priv_req}")

target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-unused-variable -O3)
