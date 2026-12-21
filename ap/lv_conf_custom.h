#ifndef PROJECT_LV_CONF_CUSTOM_H
#define PROJECT_LV_CONF_CUSTOM_H

/*
 * Project-level LVGL config.
 * Include the default component config first, then override only the
 * options needed by this project.
 */
#include "lv_conf.h"

#undef LV_FONT_MONTSERRAT_16
#define LV_FONT_MONTSERRAT_16 1

#undef LV_FONT_MONTSERRAT_24
#define LV_FONT_MONTSERRAT_24 1

/* PNG icons live on the SD card. Cache keeps a decoded page resident. */
#undef LV_USE_LODEPNG
#define LV_USE_LODEPNG 1

#undef LV_USE_TJPGD
#define LV_USE_TJPGD 1

#undef LV_USE_SNAPSHOT
#define LV_USE_SNAPSHOT 1

#undef LV_CACHE_DEF_SIZE
#define LV_CACHE_DEF_SIZE (3 * 1024 * 1024)

#undef LV_IMAGE_HEADER_CACHE_DEF_CNT
#define LV_IMAGE_HEADER_CACHE_DEF_CNT 40

#undef LV_USE_TINY_TTF
#define LV_USE_TINY_TTF 1
#undef LV_TINY_TTF_FILE_SUPPORT
#define LV_TINY_TTF_FILE_SUPPORT 0
#undef LV_TINY_TTF_CACHE_GLYPH_CNT
#define LV_TINY_TTF_CACHE_GLYPH_CNT 256
#undef LV_TINY_TTF_CACHE_KERNING_CNT
#define LV_TINY_TTF_CACHE_KERNING_CNT 256

/* TinyTTF/STB rasterizes glyphs on swdraw, not the main lvgl task.
 * Default 8KB overflows on the first Chinese label. */
#undef LV_DRAW_THREAD_STACK_SIZE
#define LV_DRAW_THREAD_STACK_SIZE (32 * 1024)

#undef LV_USE_NATIVE_HELIUM_ASM
#define LV_USE_NATIVE_HELIUM_ASM 1

#undef LV_USE_DRAW_SW_ASM
#define LV_USE_DRAW_SW_ASM LV_DRAW_SW_ASM_HELIUM

#endif /* PROJECT_LV_CONF_CUSTOM_H */
