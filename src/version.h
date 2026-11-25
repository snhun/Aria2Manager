#ifndef ARIA2_VERSION_H
#define ARIA2_VERSION_H

/* Fallback defaults for local builds; CI/CMake overrides via -DAPP_VERSION=x.y.z */
#ifndef APP_VER_MAJOR
#define APP_VER_MAJOR 1
#endif

#ifndef APP_VER_MINOR
#define APP_VER_MINOR 0
#endif

#ifndef APP_VER_PATCH
#define APP_VER_PATCH 0
#endif

#define ARIA2_STR_HELPER(x)  #x
#define ARIA2_STR(x)         ARIA2_STR_HELPER(x)

#define ARIA2_WSTR_HELPER(x) L##x
#define ARIA2_WSTR(x)        ARIA2_WSTR_HELPER(x)

#define APP_VERSION_STR      ARIA2_STR(APP_VER_MAJOR) "." ARIA2_STR(APP_VER_MINOR) "." ARIA2_STR(APP_VER_PATCH)
#define APP_VERSION_STR_4    APP_VERSION_STR ".0"
#define APP_VERSION_WSTR     ARIA2_WSTR(ARIA2_STR(APP_VER_MAJOR)) L"." ARIA2_WSTR(ARIA2_STR(APP_VER_MINOR)) L"." ARIA2_WSTR(ARIA2_STR(APP_VER_PATCH))

#endif /* ARIA2_VERSION_H */
