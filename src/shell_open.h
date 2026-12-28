#ifndef ARIA2_SHELL_OPEN_H
#define ARIA2_SHELL_OPEN_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdbool.h>

/*
 * Open a folder through a detached explorer.exe instead of ShellExecuteW,
 * keeping combase.dll / windows.storage.dll out of the resident process.
 */
bool shell_open_path(const WCHAR *path);

/*
 * Open a plain text file (aria2.conf / aria2.log) directly in System32's
 * notepad.exe via CreateProcessW so unassociated .conf files always open in
 * a text editor without pulling in ShellExecuteW's COM runtime.
 */
bool shell_open_text_file(const WCHAR *path);

#endif /* ARIA2_SHELL_OPEN_H */
