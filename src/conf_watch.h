#ifndef ARIA2_CONF_WATCH_H
#define ARIA2_CONF_WATCH_H

/*
 * 单线程事件驱动的 aria2.conf 精确变更监听（零后台线程、零日志噪声唤醒）
 *
 * 第一性原理设计：
 *   - 采用 OVERLAPPED ReadDirectoryChangesW，将其手动重置事件句柄纳入主循环的
 *     MsgWaitForMultipleObjectsEx 等待集合：既保持零后台线程，又能按文件名精确
 *     过滤掉同目录 aria2.log / aria2.session 的高频写入噪声；
 *   - 仅当通知记录命中目标配置文件（或内核事件缓冲溢出）时才启动 250ms 防抖定时器，
 *     并在防抖到期前先重新投递 ReadDirectoryChangesW，随后由调用方强制按内容哈希
 *     校验配置，从而在 FAT32/exFAT 等 2 秒粗时间戳文件系统上同样零漏报。
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdbool.h>

/* 启动目录监听；失败返回 false（不影响主流程）。 */
bool conf_watch_start(const WCHAR *dir, const WCHAR *conf_path);

/* 返回当前应加入 MsgWaitForMultipleObjectsEx 的事件句柄；防抖暂停或未启动时返回 NULL。 */
HANDLE conf_watch_wait_handle(void);

/* 当事件句柄被触发时由主循环调用：按文件名过滤，命中目标配置才启动 250ms 防抖定时器。 */
void conf_watch_on_signaled(HWND hwnd);

/* 当 IDT_CONF_DEBOUNCE 触发时调用：重新布防并返回 true，通知调用方强制按内容哈希重读配置。 */
bool conf_watch_on_debounce_timer(HWND hwnd);

/* 取消挂起 I/O 并释放句柄（无后台线程 join）。 */
void conf_watch_stop(void);

#endif /* ARIA2_CONF_WATCH_H */
