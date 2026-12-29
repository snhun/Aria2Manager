#ifndef ARIA2_TRACKER_UPDATER_H
#define ARIA2_TRACKER_UPDATER_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdbool.h>
#include "aria2_proc.h"

/* WPARAM status codes posted with WM_APP_TRACKERS_DONE */
#define TRACKER_UPDATE_FAILED        0 /* network fetch or mirror sanitization failed */
#define TRACKER_UPDATE_NO_CONF       3
#define TRACKER_UPDATE_WRITE_FAILED  4 /* conf rejected (encoding/NUL/size) or atomic write failed */
#define TRACKER_UPDATE_WRITTEN       5 /* conf atomically updated; UI thread applies RPC with latest snapshot */

/*
 * Asynchronously fetch BT trackers (multi-mirror fallback via WinHTTP) and
 * atomically update `bt-tracker=` in aria2.conf. The UI thread hot-applies
 * the sanitized list via local JSON-RPC using the latest running_* snapshot.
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

/* Take ownership of the sanitized tracker CSV produced by the completed worker (caller frees). */
char *tracker_updater_take_pending_trackers(bool *out_conf_clean);

/* Non-blocking (0 ms) reap of a completed worker thread handle, called on WM_APP_TRACKERS_DONE
 * and in the idle maintenance timer. Handles not yet exited are reaped by a later idle
 * maintenance tick or the next start_async. */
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
