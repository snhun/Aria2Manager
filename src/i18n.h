#ifndef ARIA2_I18N_H
#define ARIA2_I18N_H

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdbool.h>

static inline bool i18n_is_zh(void) {
    static int cached = -1;
    if (cached < 0) {
        LANGID lang = GetUserDefaultUILanguage();
        cached = (PRIMARYLANGID(lang) == LANG_CHINESE) ? 1 : 0;
    }
    return cached != 0;
}

static inline const WCHAR *i18n_tr(const WCHAR *zh, const WCHAR *en) {
    return i18n_is_zh() ? zh : en;
}

#endif /* ARIA2_I18N_H */
