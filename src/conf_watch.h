#ifndef ARIA2_CONF_WATCH_H
#define ARIA2_CONF_WATCH_H

/*
 * 单线程事件驱动的 aria2.conf 变更监听（零后台线程）
 *
 * 第一性原理设计：
 *   - 进程空闲时主线程已在 MsgWaitForMultipleObjectsEx 中阻塞，直接把
 *     FindFirstChangeNotificationW 句柄纳入同一等待集合，彻底省去专用监听线程、
 *     线程栈与退出同步事件。
 *   - 触发后通过 250ms 定时器防抖合并 aria2.log / aria2.session 连续刷盘事件，
 *     并在 stat aria2.conf 之前先 FindNextChangeNotification，保证零漏报。
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdbool.h>

/* 启动目录监听并采样 aria2.conf 基线元数据；失败返回 false（不影响主流程）。 */
bool conf_watch_start(const WCHAR *dir, const WCHAR *conf_path);

/* 返回当前应加入 MsgWaitForMultipleObjects 的通知句柄；防抖暂停或未启动时返回 NULL。 */
HANDLE conf_watch_wait_handle(void);

/* 当目录通知句柄被触发时由主循环调用：暂停监听并启动 250ms 防抖定时器。 */
void conf_watch_on_signaled(HWND hwnd);

/* 当 IDT_CONF_DEBOUNCE 触发时调用：重新布防并核对 aria2.conf 元数据，真正变化时返回 true。 */
bool conf_watch_on_debounce_timer(HWND hwnd);

/* 立即释放目录监听句柄（无阻塞、无线程 join）。 */
void conf_watch_stop(void);

#endif /* ARIA2_CONF_WATCH_H */
