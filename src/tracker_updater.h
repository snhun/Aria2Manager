#ifndef ARIA2_TRACKER_UPDATER_H
#define ARIA2_TRACKER_UPDATER_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdbool.h>
#include "aria2_proc.h"

/* WPARAM status codes posted with WM_APP_TRACKERS_DONE */
#define TRACKER_UPDATE_FAILED        0
#define TRACKER_UPDATE_CONF_ONLY     1
#define TRACKER_UPDATE_APPLIED       2
#define TRACKER_UPDATE_NO_CONF       3
#define TRACKER_UPDATE_APPLIED_STALE 4 /* hot-applied, but unrelated conf edits remain pending */

/*
 * Asynchronously fetch https://cf.trackerslist.com/all_aria2.txt via WinHTTP,
 * atomically update `bt-tracker=` in aria2.conf, and hot-apply via local JSON-RPC.
 * Posts WM_APP_TRACKERS_DONE (wparam = TRACKER_UPDATE_*, lparam = tracker_count) to hwnd.
 */
bool tracker_updater_start_async(HWND notify_hwnd, const Aria2Proc *proc);

bool tracker_updater_is_busy(void);

/*
 * True when the given conf metadata still matches the exact file written by the
 * last completed tracker update. Prevents clearing the stale-conf marker if the
 * user edited aria2.conf between the atomic rename and WM_APP_TRACKERS_DONE.
 */
bool tracker_updater_matches_written_meta(const FILETIME *mtime, DWORD size_low, DWORD size_high);

/* Reap completed worker thread handle immediately upon WM_APP_TRACKERS_DONE */
void tracker_updater_reap_thread(void);

/* Abort any in-flight background tracker update cleanly on app exit/shutdown */
void tracker_updater_cancel(void);

/*
 * Raise the abort flag without waiting. Signalling first and joining later lets
 * the worker unwind while the main thread is busy flushing aria2, which is what
 * keeps a shutdown inside the window Windows allows.
 */
void tracker_updater_cancel_begin(void);

#endif /* ARIA2_TRACKER_UPDATER_H */
