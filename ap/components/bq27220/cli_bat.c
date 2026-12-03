/* `ap_cmd bat` CLI (ported from the xiaozhi reference cli_app_bq27220.c). */
#include <os/str.h>
#include "cli.h"
#include "bq27220_app.h"

static void cli_bat_help(void)
{
    CLI_RAW_LOGI("usage:\r\n");
    CLI_RAW_LOGI("  ap_cmd bat status     full sample once (same fields as log on)\r\n");
    CLI_RAW_LOGI("  ap_cmd bat log on     every 2s full sample + print\r\n");
    CLI_RAW_LOGI("  ap_cmd bat log off    disable gauge log\r\n");
}

static void cli_bat_cmd(char *pcWriteBuffer, int xWriteBufferLen, int argc, char **argv)
{
    bq27220_sample_t s;

    (void)pcWriteBuffer;
    (void)xWriteBufferLen;

    if (argc >= 2 && os_strcmp(argv[1], "status") == 0) {
        /* 按需完整采样；勿连续狂刷，手册限约 2 次标准命令/秒。
         * bq27220_init 幂等：首次调用完成 sw_i2c 挂载 + 探测 + 启动 2s 采样。 */
        if (bq27220_init() != BK_OK) {
            CLI_RAW_LOGI("bat: init fail (probe NACK? wiring? addr 0x55)\r\n");
            return;
        }
        if (bq27220_read_sample(&s) != BK_OK) {
            CLI_RAW_LOGI("bat: read fail\r\n");
            return;
        }
        bq27220_log_sample(&s);
        return;
    }

    if (argc >= 3 && os_strcmp(argv[1], "log") == 0) {
        if (os_strcmp(argv[2], "on") == 0) {
            bq27220_set_log_enable(true);
            CLI_RAW_LOGI("bat log enabled (2s)\r\n");
            return;
        }
        if (os_strcmp(argv[2], "off") == 0) {
            bq27220_set_log_enable(false);
            CLI_RAW_LOGI("bat log disabled\r\n");
            return;
        }
    }

    cli_bat_help();
}

#define BAT_CMD_CNT (sizeof(s_bat_commands) / sizeof(struct cli_command))
static const struct cli_command s_bat_commands[] = {
    {"bat", "ap_cmd bat {status|log on|log off}", cli_bat_cmd},
};

int cli_app_bq27220_init(void)
{
    return cli_register_commands(s_bat_commands, BAT_CMD_CNT);
}
