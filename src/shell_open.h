#ifndef ARIA2_SHELL_OPEN_H
#define ARIA2_SHELL_OPEN_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdbool.h>

/*
 * Open a folder or file through a detached explorer.exe instead of ShellExecuteW,
 * keeping combase.dll / windows.storage.dll out of the resident process.
 */
void shell_open_path(const WCHAR *path);

#endif /* ARIA2_SHELL_OPEN_H */
