#ifndef ARIA2_TRACKER_UPDATER_H
#define ARIA2_TRACKER_UPDATER_H

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdbool.h>
#include "aria2_proc.h"

/*
 * Asynchronously fetch https://cf.trackerslist.com/all_aria2.txt via WinHTTP,
 * atomically update `bt-tracker=` in aria2.conf, and hot-apply via local JSON-RPC.
 * Posts WM_APP_TRACKERS_DONE (wparam = success ? 1 : 0, lparam = tracker_count) to hwnd.
 */
bool tracker_updater_start_async(HWND notify_hwnd, const Aria2Proc *proc);

bool tracker_updater_is_busy(void);

/* Signal any in-flight background tracker update to abort cleanly on app exit/shutdown */
void tracker_updater_cancel(void);

#endif /* ARIA2_TRACKER_UPDATER_H */
