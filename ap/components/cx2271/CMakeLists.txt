set(incs .)
set(srcs cx2271.c)

set(priv_req avdk_utils driver bk_common)

armino_component_register(SRCS "${srcs}" INCLUDE_DIRS "${incs}" PRIV_REQUIRES "${priv_req}")
