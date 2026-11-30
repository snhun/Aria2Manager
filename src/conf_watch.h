#ifndef ARIA2_CONF_WATCH_H
#define ARIA2_CONF_WATCH_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdbool.h>

/*
 * Watches the folder that holds aria2.conf and posts WM_APP_CONF_CHANGED to
 * `notify_hwnd` when `conf_path` itself is created, removed, resized or rewritten.
 * Other files in the folder (aria2.log, aria2.session) are filtered out in the
 * watcher thread, so the UI thread is woken only for real configuration changes.
 */
bool conf_watch_start(HWND notify_hwnd, const WCHAR *dir, const WCHAR *conf_path);

/*
 * Ask the watcher to stop without waiting for it. Used at shutdown to overlap
 * its teardown with work that has to happen anyway, instead of serialising a
 * fixed wait in front of it.
 */
void conf_watch_request_stop(void);

void conf_watch_stop(void);

#endif /* ARIA2_CONF_WATCH_H */
