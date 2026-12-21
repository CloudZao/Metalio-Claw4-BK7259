set(incs .)
set(srcs "")

if (CONFIG_APP_OV2710)
    list(APPEND srcs csi_ov2710.c)
endif()

armino_component_register(
    SRCS "${srcs}"
    INCLUDE_DIRS "${incs}"
    PRIV_REQUIRES bk_camera avdk_driver avdk_utils bk_common driver
)

if (CONFIG_APP_OV2710)
    # ov2710_detect is only referenced through the linker section created by
    # BK_CAMERA_SENSOR_DETECT_SECTION; force the object into the link.
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-u ov2710_detect")
endif()
