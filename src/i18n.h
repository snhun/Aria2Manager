#ifndef ARIA2_I18N_H
#define ARIA2_I18N_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdbool.h>

/* Single-definition UI language detector (defined in main.c) */
bool i18n_is_zh(void);

static inline const WCHAR *i18n_tr(const WCHAR *zh, const WCHAR *en) {
    return i18n_is_zh() ? zh : en;
}

#endif /* ARIA2_I18N_H */
