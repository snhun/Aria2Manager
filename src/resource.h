#ifndef ARIA2_RESOURCE_H
#define ARIA2_RESOURCE_H

/* 图标资源 ID：Windows 资源管理器默认把数值最小的图标作为 .exe 文件图标 */
#define IDI_APP_ICON            101
#define IDI_APP_STOPPED_ICON    102

/* 系统托盘右键菜单命令 ID */
#define IDM_OPEN_DOWNLOAD_DIR   2001
#define IDM_EDIT_CONFIG         2002
#define IDM_UPDATE_TRACKERS     2003
#define IDM_RESTART_ARIA2       2004
#define IDM_STOP_ARIA2          2005
#define IDM_TOGGLE_LOG_VIEWER   2006
#define IDM_CLEAR_LOG           2007
#define IDM_TOGGLE_AUTOSTART    2008
#define IDM_OPEN_APP_DIR        2009
#define IDM_EXIT                2010

/* 跨线程/内部异步事件消息（均由后台线程或子窗口 PostMessage 到主隐藏窗口） */
#define WM_APP_TRAYICON         (WM_APP + 1)
#define WM_APP_ARIA2_EXITED     (WM_APP + 2)
#define WM_APP_TRACKERS_DONE    (WM_APP + 3)
#define WM_APP_LOG_CLOSED       (WM_APP + 4)
#define WM_APP_CONF_CHANGED     (WM_APP + 5)
#define WM_APP_ALREADY_RUNNING  (WM_APP + 6)

/* 主窗口定时器 ID */
#define IDT_RESTART_BACKOFF     1 /* 异常退出后的指数退避重启 */
#define IDT_IDLE_MEM_TRIM       2 /* 操作完成 5 秒后归还空闲工作集内存 */
#define IDT_TRAY_RETRY          3 /* 开机 Explorer 尚未就绪时重试注册托盘图标 */
#define IDT_CHILD_POLL          4 /* RegisterWait 失败时的保底 1 秒存活轮询 */

#endif /* ARIA2_RESOURCE_H */
