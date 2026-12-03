set(incs .)
set(srcs
	bq27220_i2c.c
	bq27220_app.c
	cli_bat.c
)

set(priv_req avdk_utils bk_cli driver bk_common)

armino_component_register(SRCS "${srcs}" INCLUDE_DIRS "${incs}" PRIV_REQUIRES "${priv_req}")
