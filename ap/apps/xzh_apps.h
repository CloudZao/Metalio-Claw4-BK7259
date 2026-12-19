#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* Open a launcher app by index. Call on the LVGL thread.
 * 0 chat, 1 wifi, 3 call, 4 music, 5 calendar, 6 video rec, 7 tv, 8 camera, 9 location,
 * 10 level, 11 magnet, 13 calculator, 14 weather, 15 sd, 16 pins, 17 2048, 18 info,
 * 21 settings, 22 radio, 23 recording. */
void xzh_app_open(int app_index);
void xzh_tv_play_file(const char *path);
int xzh_tv_play_busy(void);

#ifdef __cplusplus
}
#endif
