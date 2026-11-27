#ifndef ARIA2_CRASH_H
#define ARIA2_CRASH_H

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdbool.h>

/*
 * Installs a top-level exception filter that writes a minidump before the
 * process dies. `fallback_dir` is used only when %LOCALAPPDATA% is unavailable.
 * Also remembers whether a dump from an earlier run is already present.
 */
void crash_handler_install(const WCHAR *fallback_dir);

/* True when at least one dump from a previous run exists in the dump folder. */
bool crash_handler_has_previous_dump(void);

/* Copies the diagnostics folder path (exists after crash_handler_install). */
void crash_handler_get_dir(WCHAR *out, size_t cap);

#endif /* ARIA2_CRASH_H */
