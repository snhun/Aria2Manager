#ifndef ARIA2_CONF_WATCH_H
#define ARIA2_CONF_WATCH_H

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdbool.h>

/*
 * Watches the folder that holds aria2.conf and posts WM_APP_CONF_CHANGED to
 * `notify_hwnd` whenever a file in it is written, renamed or resized. The message
 * handler re-reads only the cached conf metadata, so bursts from editors that
 * write-then-rename are cheap.
 */
bool conf_watch_start(HWND notify_hwnd, const WCHAR *dir);
void conf_watch_stop(void);

#endif /* ARIA2_CONF_WATCH_H */
