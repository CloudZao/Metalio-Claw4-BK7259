#include <os/os.h>
#include <os/str.h>
#include "cli.h"
#include <components/log.h>
#include "xzh_factory.h"
#include "xzh_face.h"

#define TAG "xzh_face"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

#if CONFIG_XZH_FACE_RECOG

static void cli_face_help(void)
{
    LOGI("ap_cmd face learn | recog | list\r\n");
}

static int face_prepare_sd(void)
{
    if (cli_app_msc_is_up()) {
        if (cli_app_msc_down() != 0) {
            LOGE("msc off failed\r\n");
            return -1;
        }
    }
    if (cli_app_storage_ensure_mounted() != 0) {
        LOGE("sd mount failed\r\n");
        return -1;
    }
    return 0;
}

static void cli_face_cmd(char *pcWriteBuffer, int xWriteBufferLen, int argc, char **argv)
{
    (void)pcWriteBuffer;
    (void)xWriteBufferLen;

    if (argc < 2) {
        cli_face_help();
        return;
    }
    if (os_strcmp(argv[1], "list") == 0) {
        if (face_prepare_sd() != 0) {
            return;
        }
        if (xzh_face_init() != 0) {
            LOGE("face init failed\r\n");
            return;
        }
        char buf[256];
        xzh_face_list(buf, sizeof(buf));
        LOGI("%s", buf);
        xzh_face_deinit();
        return;
    }
    if (os_strcmp(argv[1], "learn") == 0) {
        if (face_prepare_sd() != 0) {
            return;
        }
        if (xzh_face_run_session(XZH_FACE_MODE_LEARN) != 0) {
            LOGE("learn failed: %s\r\n", xzh_face_status());
            return;
        }
        LOGI("%s\r\n", xzh_face_status());
        return;
    }
    if (os_strcmp(argv[1], "recog") == 0) {
        if (face_prepare_sd() != 0) {
            return;
        }
        if (xzh_face_run_session(XZH_FACE_MODE_RECOGNIZE) != 0) {
            LOGE("recog failed: %s\r\n", xzh_face_status());
            return;
        }
        LOGI("%s\r\n", xzh_face_status());
        return;
    }
    cli_face_help();
}

static const struct cli_command s_face_commands[] = {
    {"face", "ap_cmd face learn|recog|list", cli_face_cmd},
};

int xzh_face_cli_init(void)
{
    return cli_register_commands(s_face_commands,
                                 sizeof(s_face_commands) / sizeof(s_face_commands[0]));
}

#else

int xzh_face_cli_init(void)
{
    return 0;
}

#endif
