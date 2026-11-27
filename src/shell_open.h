#ifndef ARIA2_SHELL_OPEN_H
#define ARIA2_SHELL_OPEN_H

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdbool.h>

/*
 * Open a folder or file through a detached explorer.exe instead of ShellExecuteW,
 * keeping combase.dll / windows.storage.dll out of the resident process.
 */
void shell_open_path(const WCHAR *path);

/*
 * Older versions registered a private `aria2://` protocol handler under HKCU.
 * That scheme is not an IANA-registered protocol and the feature is gone, so the
 * leftover key is removed when it still points at this executable.
 * Returns true when something was deleted.
 */
bool shell_open_remove_legacy_scheme(void);

#endif /* ARIA2_SHELL_OPEN_H */
