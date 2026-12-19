#pragma once

#ifdef __cplusplus
extern "C" {
#endif

enum {
    XZH_XZ_IDLE = 0,
    XZH_XZ_CONNECTING,
    XZH_XZ_ACTIVATING,
    XZH_XZ_LISTENING,
    XZH_XZ_SPEAKING,
    XZH_XZ_ERROR,
};

enum {
    XZH_XZ_EV_STATE = 0,
    XZH_XZ_EV_USER,
    XZH_XZ_EV_ASST,
    XZH_XZ_EV_EMOTION,
};

void xzh_xiaozhi_boot(void);
void xzh_xiaozhi_start(void);
void xzh_xiaozhi_stop(void);
void xzh_xiaozhi_wake(void);
void xzh_xiaozhi_abort(void);
void xzh_xiaozhi_set_interrupt(int on);
int xzh_xiaozhi_get_interrupt(void);
int xzh_xiaozhi_get_state(void);
int xzh_xiaozhi_is_active(void);
const char *xzh_xiaozhi_act_code(void);
int xzh_xiaozhi_poll_event(int *kind, int *extra, char *text, int text_sz);

#ifdef __cplusplus
}
#endif
