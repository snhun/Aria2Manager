#ifndef ARIA2_CRASH_H
#define ARIA2_CRASH_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdbool.h>

/*
 * Installs a top-level exception filter that writes a minidump before the
 * process dies. Dumps live in `<app_dir>\crashdumps` so the program stays
 * portable: nothing is ever written outside its own folder.
 * Also remembers whether a dump from an earlier run is already present.
 */
void crash_handler_install(const WCHAR *app_dir);

/* True when at least one dump from a previous run exists in the dump folder. */
bool crash_handler_has_previous_dump(void);

/* Marks the latest crash dump as notified so subsequent launches do not re-alert. */
void crash_handler_mark_notified(void);

/* Copies the diagnostics folder path (created lazily when a dump is written). */
void crash_handler_get_dir(WCHAR *out, size_t cap);

#endif /* ARIA2_CRASH_H */
