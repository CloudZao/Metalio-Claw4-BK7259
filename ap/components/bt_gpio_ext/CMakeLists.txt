# BH1098 BT-chip GPIO expander host driver (UART2 framed protocol,
# see UART_GPIO_Expander_Protocol_V3.0.md). Exposes bt_gpio_ext_* API
# and registers the "ap_cmd btgpio ..." debug CLI.
set(incs .)
set(srcs bt_gpio_ext.c)

armino_component_register(
    SRCS "${srcs}"
    INCLUDE_DIRS "${incs}"
    PRIV_REQUIRES bk_cli driver bk_common
)
