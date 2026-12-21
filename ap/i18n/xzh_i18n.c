/*
 * Gettext-style UI strings. Catalog matches xingzhi-ai-395/main/i18n
 * for the launcher and settings pages. English reuses the same TTF.
 */
#include "xzh_i18n.h"

#include <string.h>

typedef struct {
    const char *zh;
    const char *en;
} i18n_pair_t;

static int s_lang = XZH_LANG_ZH;

static const i18n_pair_t s_tab[] = {
    {"%d 分钟", "%d min"},
    {"0 表示永不关机。到时只关背光，触摸后亮起",
     "0 means never. Turns the backlight off; touch to wake"},
    {"0 表示永不进入待机", "0 means never enter standby"},
    {"500 mA", "500 mA"},
    {"1000 mA", "1000 mA"},
    {"AI生图", "AI Image"},
    {"录像", "Video"},
    {"SD卡", "SD Card"},
    {"不支持", "Not supported yet"},
    {"主题", "Theme"},
    {"亮度", "Brightness"},
    {"亮度设置会自动保存", "Brightness is saved automatically"},
    {"内置卡", "Built-in SIM"},
    {"切换后立即生效并返回主页", "Applies immediately and returns to home"},
    {"副屏", "Extend"},
    {"升级", "Upgrade"},
    {"喇叭走板载蓝牙模组，这里不能配对手机",
     "Speaker uses the onboard BT module; this page cannot pair a phone"},
    {"外置卡", "External SIM"},
    {"天气", "Weather"},
    {"已是当前版本", "Already on this version"},
    {"已是最新版本", "Already up to date"},
    {"引脚测试", "Pin Test"},
    {"待机", "Standby"},
    {"待机设置会自动保存", "Standby settings are saved automatically"},
    {"录音", "Recording"},
    {"拖动调节", "Drag to adjust"},
    {"拍照", "Capture"},
    {"震动", "Vibrate"},
    {"电台", "Radio"},
    {"数字人", "Avatar"},
    {"日历", "Calendar"},
    {"暂未支持", "Not supported yet"},
    {"未实现", "Not implemented"},
    {"本机没有充电芯片，选项会保存但不会改电流",
     "No charger IC; the option is saved but current is not changed"},
    {"样机的升级页是给协处理器的，本机没有那颗芯片",
     "The upgrade page is for a companion MCU this board does not have"},
    {"测试", "Test"},
    {"永不关机", "Never power off"},
    {"永不进入", "Never enter"},
    {"水平仪", "Level"},
    {"简体中文", "简体中文"},
    {"电视", "TV"},
    {"电话", "Phone"},
    {"拨号中...", "Dialing..."},
    {"通话中", "In call"},
    {"请检查移动网络", "Check mobile network"},
    {"拨号失败", "Dial failed"},
    {"无 4G 模块", "No 4G module"},
    {"内置卡无法拨打电话，请切换到外置卡",
     "Built-in SIM cannot dial, switch to external SIM"},
    {"正在检查网络...", "Checking network..."},
    {"系统忙", "System busy"},
    {"相册", "Gallery"},
    {"相机", "Camera"},
    {"磁场", "Magnetometer"},
    {"聊天", "Chat"},
    {"翻译", "Translate"},
    {"自动关机", "Auto power off"},
    {"蓝牙", "Bluetooth"},
    {"充电", "Charge"},
    {"充电设置会自动保存", "Charge settings are saved automatically"},
    {"选择充电电流", "Select charge current"},
    {"选择界面显示语言", "Choose display language"},
    {"设置", "Settings"},
    {"计算器", "Calculator"},
    {"语言", "Language"},
    {"返回", "Back"},
    {"进入待机", "Enter standby"},
    {"定位", "Location"},
    {"验证码: %s", "Code: %s"},
    {"网络配置", "Network"},
    {"音乐", "Music"},
    {"音量", "Volume"},
    {"音量设置会自动保存", "Volume is saved automatically"},
    {"当前亮度", "Current brightness"},
    {"当前语言", "Current language"},
    {"当前音量", "Current volume"},
    {"当前档位", "Selected"},
    {"当前固件界面为简体中文", "The firmware UI is Simplified Chinese"},
    {"固件版本", "Firmware"},
    {"快速充电", "Fast charge"},
    {"正常充电", "Normal charge"},
    {"系统信息", "System Info"},
    {"2048", "2048"},
    {"电源选项", "Power options"},
    {"重启", "Reboot"},
    {"关机", "Power off"},
    {"正在关机...", "Shutting down..."},
    {"长按关机键 5 秒可强制关机", "Hold the power key 5 seconds to force off"},
    {"日", "Sun"},
    {"一", "Mon"},
    {"二", "Tue"},
    {"三", "Wed"},
    {"四", "Thu"},
    {"五", "Fri"},
    {"六", "Sat"},
};

void xzh_i18n_set_locale(int lang)
{
    s_lang = (lang == XZH_LANG_EN) ? XZH_LANG_EN : XZH_LANG_ZH;
}

int xzh_i18n_locale(void)
{
    return s_lang;
}

const char *xzh_i18n_t(const char *msgid)
{
    size_t i;

    if (msgid == NULL) {
        return "";
    }
    if (s_lang == XZH_LANG_ZH) {
        return msgid;
    }
    for (i = 0; i < sizeof(s_tab) / sizeof(s_tab[0]); i++) {
        if (strcmp(msgid, s_tab[i].zh) == 0) {
            return s_tab[i].en;
        }
    }
    return msgid;
}
