#ifndef ARIA2_URL_SCHEME_H
#define ARIA2_URL_SCHEME_H

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdbool.h>

/* Register aria2:// protocol under HKCU\Software\Classes\aria2 (no admin required) */
bool url_scheme_register(void);

/* Unregister aria2:// protocol from HKCU\Software\Classes\aria2 */
bool url_scheme_unregister(void);

/* Check whether aria2:// is currently registered to this executable */
bool url_scheme_is_registered(void);

/*
 * Handle an incoming aria2:// URL argument.
 * Returns true if the URL was handled as a one-shot action (browse/open) and the
 * helper invocation should exit immediately without starting a second tray instance.
 * Sets *out_is_start = true if the URL was aria2://start.
 */
bool url_scheme_handle_cmdline(const WCHAR *url_w, bool *out_is_start);

/*
 * Open a folder or file via detached explorer.exe without calling ShellExecuteW,
 * keeping combase.dll / windows.storage.dll out of the resident daemon process.
 */
void url_scheme_open_path(const WCHAR *path);

#endif /* ARIA2_URL_SCHEME_H */
