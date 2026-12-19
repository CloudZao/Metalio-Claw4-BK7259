#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* RGB565 packed, even w/h. Caller frees *out with psram_free. */
int xzh_cam_jpeg_rgb565(const uint16_t *rgb, int w, int h,
                        uint8_t **out, uint32_t *len);

void xzh_rgb565_to_nv12(const uint16_t *rgb, int w, int h, uint8_t *nv12);

#ifdef __cplusplus
}
#endif
