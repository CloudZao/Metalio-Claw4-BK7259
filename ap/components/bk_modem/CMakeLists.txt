# Project-local override of SDK bk_modem (same component name).
# EXTRA_COMPONENTS_DIRS (xiaozhi/CMakeLists.txt) registers ap/components later
# and overrides SDK COMPONENT_DIR — NT26 PPP UART fixes stay in-tree, SDK untouched.
#
# All sources live here (forked from SDK + hemi NT26 PPP patches).
# Do not point INCLUDE_DIRS at SDK include/ (duplicate headers break #pragma once).

armino_build_get_property(armino_path ARMINO_PATH)
set(SDK_MODEM "${armino_path}/components/bk_modem")

if(NOT EXISTS "${SDK_MODEM}/CMakeLists.txt")
    message(FATAL_ERROR
        "bk_modem override: SDK component not found at ${SDK_MODEM}. "
        "Check ARMINO_PATH.")
endif()

set(LOCAL_MODEM "${CMAKE_CURRENT_LIST_DIR}")

set(incs ${LOCAL_MODEM}/include)
set(srcs "")

if (CONFIG_BK_MODEM)
    list(APPEND srcs
        ${LOCAL_MODEM}/src/bk_modem_at_cmd.c
        ${LOCAL_MODEM}/src/bk_modem_dce.c
        ${LOCAL_MODEM}/src/bk_modem_dte.c
        ${LOCAL_MODEM}/src/bk_modem_main.c
        ${LOCAL_MODEM}/src/bk_modem_netif.c
        ${LOCAL_MODEM}/src/bk_modem_usbh_if.c
        ${LOCAL_MODEM}/src/bk_modem_uart.c
    )
endif()

armino_component_register(
    SRCS "${srcs}"
    INCLUDE_DIRS "${incs}"
    REQUIRES driver
    PRIV_REQUIRES bk_common bk_wifi bk_rtos os_source lwip_intf_v2_1 bk_usb
)
