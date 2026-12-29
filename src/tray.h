#ifndef ARIA2_TRAY_H
#define ARIA2_TRAY_H

/*
 * 系统托盘图标、气泡通知、右键菜单与开机自启动（HKCU\...\Run）管理
 *
 * 第一性原理设计：
 *   - 视觉状态缓存：托盘图标与悬停提示按枚举状态缓存，只有状态真正变化时才调用
 *     Shell_NotifyIconW(NIM_MODIFY)，避免高频 IPC 唤醒 Explorer。
 *   - 防菜单重入：TrackPopupMenuEx 内部会开启嵌套模态消息循环，窗口在菜单展开
 *     期间仍会继续收到消息；通过 menu_open 护栏 + TPM_RETURNCMD 同步返回命令，
 *     彻底杜绝连击弹出重叠菜单或在菜单未退出时销毁主窗口的问题。
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdbool.h>
#include "aria2_proc.h"

typedef enum TrayVisualState {
    TRAY_STATE_UNKNOWN = 0,
    TRAY_STATE_STOPPED,
    TRAY_STATE_MISSING_EXE,
    TRAY_STATE_CONF_OVERSIZED,
    TRAY_STATE_GAVE_UP,
    TRAY_STATE_MANUAL_STOPPED,
    TRAY_STATE_RUNNING,
    TRAY_STATE_RUNNING_NO_RPC,
    TRAY_STATE_RUNNING_RPC_SECURE,
    TRAY_STATE_RUNNING_SECRET_OVERFLOW,
    TRAY_STATE_RUNNING_NO_JOB,
    TRAY_STATE_RUNNING_STALE
} TrayVisualState;

typedef struct TrayState {
    HWND            hwnd;
    UINT            taskbar_created_msg;
    bool            icon_added;
    TrayVisualState last_state;
    bool            menu_open;
    HICON           icon_running;
    HICON           icon_stopped;
} TrayState;

/* 图标加载失败时优雅降级为系统默认图标或 NULL，不阻断程序启动。 */
void tray_init(TrayState *tray, HWND hwnd, HINSTANCE hinst);
void tray_reload_icons(TrayState *tray, HINSTANCE hinst, UINT dpi, const Aria2Proc *proc);
bool tray_add_or_restore(TrayState *tray, const Aria2Proc *proc);
void tray_update_status(TrayState *tray, const Aria2Proc *proc);
void tray_show_balloon(const TrayState *tray, const WCHAR *title, const WCHAR *msg, bool is_error);
void tray_show_menu(TrayState *tray, const Aria2Proc *proc, bool log_open, bool tracker_busy);
void tray_cleanup(TrayState *tray);

/* 当前用户开机自启动（仅写入 HKCU，不触碰 HKLM，无需管理员权限） */
bool autostart_is_enabled(void);
bool autostart_set_enabled(bool enable);

#endif /* ARIA2_TRAY_H */
