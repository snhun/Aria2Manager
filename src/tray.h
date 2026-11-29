#ifndef ARIA2_TRAY_H
#define ARIA2_TRAY_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdbool.h>
#include "aria2_proc.h"

typedef struct TrayState {
    HWND            hwnd;
    UINT            taskbar_created_msg;
    bool            icon_added;
    bool            last_running;
    HICON           icon_running;
    HICON           icon_stopped;
} TrayState;

bool tray_init(TrayState *tray, HWND hwnd, HINSTANCE hinst);
bool tray_add_or_restore(TrayState *tray, bool running);
void tray_update_status(TrayState *tray, bool running);
void tray_show_balloon(TrayState *tray, const WCHAR *title, const WCHAR *msg, bool is_error);
void tray_show_menu(TrayState *tray, const Aria2Proc *proc, bool log_open, bool tracker_busy);
void tray_cleanup(TrayState *tray);

/* HKCU Run registry auto-startup helpers */
bool autostart_is_enabled(void);
bool autostart_set_enabled(bool enable);

#endif /* ARIA2_TRAY_H */
