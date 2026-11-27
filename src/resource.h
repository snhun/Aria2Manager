#ifndef ARIA2_RESOURCE_H
#define ARIA2_RESOURCE_H

#define IDI_APP_ICON            101
#define IDI_APP_STOPPED_ICON    102

/* Tray Popup Menu Command IDs */
#define IDM_OPEN_DOWNLOAD_DIR   2001
#define IDM_EDIT_CONFIG         2002
#define IDM_UPDATE_TRACKERS     2003
#define IDM_RESTART_ARIA2       2004
#define IDM_TOGGLE_LOG_VIEWER   2005
#define IDM_CLEAR_LOG           2006
#define IDM_TOGGLE_AUTOSTART    2007
#define IDM_REGISTER_SCHEME     2008
#define IDM_EXIT                2009

/* Custom Window Messages */
#define WM_APP_TRAYICON         (WM_APP + 1)
#define WM_APP_ARIA2_EXITED     (WM_APP + 2)
#define WM_APP_ENSURE_RUNNING   (WM_APP + 3)
#define WM_APP_TRACKERS_DONE    (WM_APP + 4)
#define WM_APP_LOG_CLOSED       (WM_APP + 5)
#define WM_APP_CONF_CHANGED     (WM_APP + 6)

/* Timer IDs */
#define IDT_RESTART_BACKOFF     1
#define IDT_IDLE_MEM_TRIM       2
#define IDT_TRAY_RETRY          3

#endif /* ARIA2_RESOURCE_H */
