/*
 * Runtime Chinese fonts from the SD card:
 *   /sd0/font/sonti.TTF
 *   /sd0/font/MiSans-Semibold.ttf (optional; titles fall back to sonti)
 * Files stay in PSRAM for TinyTTF. Bitmap lv_font_xzh_20 is the fallback.
 */
#include "xzh_font.h"

#include <fcntl.h>
#include <sys/stat.h>

#include "os/os.h"
#include "os/mem.h"
#include "bk_posix.h"
#include "bk_vfs.h"
#include <components/log.h>

extern const lv_font_t lv_font_xzh_20;

#define TAG "xzh_font"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGW(...) BK_LOGW(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

#define FONT_LIGHT_PATH "/sd0/font/sonti.TTF"
#define FONT_BOLD_PATH  "/sd0/font/MiSans-Semibold.ttf"
#define FONT_PX         20
#define FONT_MAX_BYTES  (6 * 1024 * 1024)

static const lv_font_t *s_zh = &lv_font_xzh_20;
static const lv_font_t *s_zh_bold = &lv_font_xzh_20;
static int s_loaded;

#if LV_USE_TINY_TTF

static void *load_file(const char *path, size_t *out_sz)
{
    struct stat st;
    int fd;
    uint8_t *buf;
    size_t got = 0;

    if (path == NULL || out_sz == NULL) {
        return NULL;
    }
    if (bk_vfs_stat(path, &st) != 0 || st.st_size <= 0 ||
        (size_t)st.st_size > FONT_MAX_BYTES) {
        LOGW("missing or huge %s\r\n", path);
        return NULL;
    }
    fd = bk_vfs_open(path, O_RDONLY);
    if (fd < 0) {
        LOGE("open %s fail\r\n", path);
        return NULL;
    }
    buf = (uint8_t *)psram_malloc((size_t)st.st_size);
    if (buf == NULL) {
        LOGE("psram alloc %u for %s fail\r\n", (unsigned)st.st_size, path);
        bk_vfs_close(fd);
        return NULL;
    }
    while (got < (size_t)st.st_size) {
        int n = bk_vfs_read(fd, buf + got, (size_t)st.st_size - got);

        if (n <= 0) {
            break;
        }
        got += (size_t)n;
    }
    bk_vfs_close(fd);
    if (got != (size_t)st.st_size) {
        LOGE("short read %s %u/%u\r\n", path, (unsigned)got,
             (unsigned)st.st_size);
        psram_free(buf);
        return NULL;
    }
    *out_sz = got;
    return buf;
}

static lv_font_t *make_font(const void *data, size_t size, int px)
{
    lv_font_t *font;

    if (data == NULL || size == 0) {
        return NULL;
    }
    font = lv_tiny_ttf_create_data(data, size, px);
    if (font == NULL) {
        return NULL;
    }
    font->fallback = &lv_font_xzh_20;
    return font;
}

#endif /* LV_USE_TINY_TTF */

void xzh_font_load(void)
{
#if LV_USE_TINY_TTF
    void *light;
    void *bold;
    size_t light_sz = 0;
    size_t bold_sz = 0;
    lv_font_t *f;

    if (s_loaded) {
        return;
    }
    s_loaded = 1;

    light = load_file(FONT_LIGHT_PATH, &light_sz);
    bold = load_file(FONT_BOLD_PATH, &bold_sz);

    f = make_font(light, light_sz, FONT_PX);
    if (f != NULL) {
        s_zh = f;
        LOGI("sonti %uB px=%d\r\n", (unsigned)light_sz, FONT_PX);
    } else if (light != NULL) {
        psram_free(light);
    }
    f = make_font(bold, bold_sz, FONT_PX);
    if (f != NULL) {
        s_zh_bold = f;
        LOGI("semibold %uB px=%d\r\n", (unsigned)bold_sz, FONT_PX);
    } else if (bold != NULL) {
        psram_free(bold);
    }
    if (s_zh == &lv_font_xzh_20 && s_zh_bold != &lv_font_xzh_20) {
        s_zh = s_zh_bold;
    }
    if (s_zh_bold == &lv_font_xzh_20 && s_zh != &lv_font_xzh_20) {
        s_zh_bold = s_zh;
    }
    if (s_zh == &lv_font_xzh_20) {
        LOGW("TTF load failed, using bitmap subset\r\n");
    }
#else
    (void)s_loaded;
    LOGW("LV_USE_TINY_TTF off, using bitmap subset\r\n");
#endif
}

int xzh_font_using_ttf(void)
{
#if LV_USE_TINY_TTF
    return (s_zh != &lv_font_xzh_20) ? 1 : 0;
#else
    return 0;
#endif
}

const lv_font_t *xzh_font_zh(void)
{
    return s_zh;
}

const lv_font_t *xzh_font_zh_bold(void)
{
    return s_zh_bold;
}
