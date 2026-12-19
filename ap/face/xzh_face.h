#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    XZH_FACE_MODE_IDLE = 0,
    XZH_FACE_MODE_LEARN,
    XZH_FACE_MODE_RECOGNIZE,
} xzh_face_mode_t;

#define XZH_FACE_PANEL    720
#define XZH_FACE_NN_W     320
#define XZH_FACE_NN_H     320
#define XZH_FACE_EXIT_Y   90
#define XZH_FACE_OK_Y0    580
#define XZH_FACE_OK_X0    180
#define XZH_FACE_OK_X1    540

int xzh_face_init(void);
void xzh_face_deinit(void);
void xzh_face_set_mode(xzh_face_mode_t mode);

/*
 * ISP NV12 (720x720 fullscreen). Downsamples to 320 for the detector,
 * copies the preview into dst720 and overlays boxes + Learn/Exit HUD.
 */
int xzh_face_feed_nv12(const uint8_t *nv12, uint16_t w, uint16_t h,
                       uint8_t *dst720, uint32_t dst_size);

/* Learn: save the latest pending embedding (tap the on-screen OK region). */
int xzh_face_confirm_enroll(void);
bool xzh_face_pending(void);

bool xzh_face_learn_done(void);
uint32_t xzh_face_learn_id(void);
int xzh_face_learn_samples(void);
bool xzh_face_matched(void);
uint32_t xzh_face_match_id(void);
float xzh_face_match_score(void);
const char *xzh_face_status(void);
int xzh_face_list(char *buf, size_t len);

/* Blocking camera+DPU session. Caller must have FatFS mounted and MSC down.
 * Models stay loaded; call xzh_face_deinit() when leaving the Face page. */
int xzh_face_run_session(xzh_face_mode_t mode);

int xzh_face_cli_init(void);

#ifdef __cplusplus
}
#endif
