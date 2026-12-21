#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#define XZH_LANG_ZH 0
#define XZH_LANG_EN 1

void xzh_i18n_set_locale(int lang);
int xzh_i18n_locale(void);

/* msgid is the zh-CN source string. Unknown ids return msgid. */
const char *xzh_i18n_t(const char *msgid);

#ifdef __cplusplus
}
#endif
