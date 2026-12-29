#ifndef MOCK_WINDOWS_H
#define MOCK_WINDOWS_H

#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>
#include <wchar.h>
#include <stdio.h>

#ifndef MOCK_WINSOCK2_H
#include "winsock2.h"
#endif

typedef void *HANDLE;
typedef void *HMODULE;
typedef void *LPVOID;
typedef void *PVOID;
typedef uint64_t ULONGLONG;
typedef wchar_t WCHAR;
typedef const WCHAR *LPCWSTR;
typedef unsigned char BYTE;
typedef struct HINSTANCE__ *HINSTANCE;

#ifndef TRUE
#define TRUE 1
#endif
#ifndef FALSE
#define FALSE 0
#endif
#ifndef WINAPI
#define WINAPI
#endif
#ifndef CALLBACK
#define CALLBACK
#endif

#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)
#define MAX_PATH 260
#define GENERIC_READ 0x80000000UL
#define GENERIC_WRITE 0x40000000UL
#define FILE_SHARE_READ 1UL
#define FILE_SHARE_WRITE 2UL
#define FILE_SHARE_DELETE 4UL
#define OPEN_EXISTING 3UL
#define CREATE_NEW 1UL
#define FILE_FLAG_SEQUENTIAL_SCAN 0x08000000UL
#define FILE_ATTRIBUTE_NORMAL 0x80UL
#define FILE_ATTRIBUTE_DIRECTORY 0x10UL
#define INVALID_FILE_ATTRIBUTES ((DWORD)-1)
#define ERROR_FILE_NOT_FOUND 2UL
#define ERROR_PATH_NOT_FOUND 3UL
#define ERROR_ACCESS_DENIED 5UL
#define ERROR_SHARING_VIOLATION 32UL
#define ERROR_LOCK_VIOLATION 33UL
#define ERROR_ALREADY_EXISTS 183UL
#define ERROR_FILE_EXISTS 80UL
#define MOVEFILE_REPLACE_EXISTING 1UL
#define CREATE_SUSPENDED 0x4UL
#define CREATE_NEW_PROCESS_GROUP 0x200UL
#define CREATE_NO_WINDOW 0x08000000UL
#define NORMAL_PRIORITY_CLASS 0x20UL
#define JobObjectExtendedLimitInformation 9
#define JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE 0x2000UL
#define WAIT_OBJECT_0 0UL
#define WAIT_TIMEOUT 0x102UL
#define WAIT_FAILED ((DWORD)-1)
#define CP_UTF8 65001UL
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800UL

typedef struct _FILETIME {
    DWORD dwLowDateTime;
    DWORD dwHighDateTime;
} FILETIME;

typedef struct _WIN32_FILE_ATTRIBUTE_DATA {
    DWORD dwFileAttributes;
    FILETIME ftCreationTime;
    FILETIME ftLastAccessTime;
    FILETIME ftLastWriteTime;
    DWORD nFileSizeHigh;
    DWORD nFileSizeLow;
} WIN32_FILE_ATTRIBUTE_DATA;

typedef struct _BY_HANDLE_FILE_INFORMATION {
    DWORD dwFileAttributes;
    FILETIME ftCreationTime;
    FILETIME ftLastAccessTime;
    FILETIME ftLastWriteTime;
    DWORD dwVolumeSerialNumber;
    DWORD nFileSizeHigh;
    DWORD nFileSizeLow;
    DWORD nNumberOfLinks;
    DWORD nFileIndexHigh;
    DWORD nFileIndexLow;
} BY_HANDLE_FILE_INFORMATION;

typedef struct _JOBOBJECT_BASIC_LIMIT_INFORMATION {
    ULONGLONG PerProcessUserTimeLimit;
    ULONGLONG PerJobUserTimeLimit;
    DWORD LimitFlags;
    size_t MinimumWorkingSetSize;
    size_t MaximumWorkingSetSize;
    DWORD ActiveProcessLimit;
    uintptr_t Affinity;
    DWORD PriorityClass;
    DWORD SchedulingClass;
} JOBOBJECT_BASIC_LIMIT_INFORMATION;

typedef struct _JOBOBJECT_EXTENDED_LIMIT_INFORMATION {
    JOBOBJECT_BASIC_LIMIT_INFORMATION BasicLimitInformation;
    int IoInfo[6];
    size_t ProcessMemoryLimit;
    size_t JobMemoryLimit;
    size_t PeakProcessMemoryUsed;
    size_t PeakJobMemoryUsed;
} JOBOBJECT_EXTENDED_LIMIT_INFORMATION;

typedef struct _STARTUPINFOW {
    DWORD cb;
    WCHAR *lpReserved;
    WCHAR *lpDesktop;
    WCHAR *lpTitle;
    DWORD dwX, dwY, dwXSize, dwYSize, dwXCountChars, dwYCountChars;
    DWORD dwFillAttribute, dwFlags;
    WORD wShowWindow;
    WORD cbReserved2;
    BYTE *lpReserved2;
    HANDLE hStdInput, hStdOutput, hStdError;
} STARTUPINFOW;

typedef struct _PROCESS_INFORMATION {
    HANDLE hProcess;
    HANDLE hThread;
    DWORD dwProcessId;
    DWORD dwThreadId;
} PROCESS_INFORMATION;

typedef struct _RTL_RUN_ONCE {
    PVOID Ptr;
} RTL_RUN_ONCE, *PRTL_RUN_ONCE, *PINIT_ONCE;
typedef RTL_RUN_ONCE INIT_ONCE;
typedef BOOL (CALLBACK *PINIT_ONCE_FN)(PINIT_ONCE InitOnce, PVOID Parameter, PVOID *Context);
#define INIT_ONCE_STATIC_INIT { NULL }

#define GetFileExInfoStandard 0

/* 注意：POSIX swprintf 截断时会写 '\0'，而 msvcrt _snwprintf 不保证；调用方仍须检查返回值。 */
#ifndef _snwprintf
#define _snwprintf swprintf
#endif
#ifndef _snprintf
#define _snprintf snprintf
#endif

HMODULE WINAPI GetModuleHandleW(const WCHAR *name);
void *WINAPI GetProcAddress(HMODULE mod, const char *name);
BOOL WINAPI InitOnceExecuteOnce(PINIT_ONCE once, PINIT_ONCE_FN cb, PVOID param, PVOID *context);
BOOL WINAPI CloseHandle(HANDLE h);
DWORD WINAPI GetFileAttributesW(const WCHAR *path);
BOOL WINAPI GetFileAttributesExW(const WCHAR *path, int level, WIN32_FILE_ATTRIBUTE_DATA *data);
HANDLE WINAPI CreateFileW(const WCHAR *path, DWORD access, DWORD share, void *sa, DWORD disp, DWORD flags, HANDLE tmpl);
BOOL WINAPI GetFileInformationByHandle(HANDLE h, BY_HANDLE_FILE_INFORMATION *info);
BOOL WINAPI ReadFile(HANDLE h, void *buf, DWORD to_read, DWORD *read, void *ov);
BOOL WINAPI WriteFile(HANDLE h, const void *buf, DWORD to_write, DWORD *written, void *ov);
DWORD WINAPI GetModuleFileNameW(void *mod, WCHAR *buf, DWORD size);
BOOL WINAPI CreateDirectoryW(const WCHAR *path, void *sa);
BOOL WINAPI MoveFileExW(const WCHAR *src, const WCHAR *dst, DWORD flags);
int WINAPI MultiByteToWideChar(unsigned int cp, DWORD flags, const char *src, int clen, WCHAR *dst, int cch);
DWORD WINAPI GetLastError(void);
void WINAPI SetLastError(DWORD err);
BOOL WINAPI SetInformationJobObject(HANDLE h, int cls, void *info, DWORD len);
HANDLE WINAPI CreateJobObjectW(void *sa, const WCHAR *name);
BOOL WINAPI CreateProcessW(const WCHAR *app, WCHAR *cmd, void *pa, void *ta, BOOL inherit, DWORD flags, void *env, const WCHAR *cwd, STARTUPINFOW *si, PROCESS_INFORMATION *pi);
BOOL WINAPI AssignProcessToJobObject(HANDLE job, HANDLE proc);
DWORD WINAPI ResumeThread(HANDLE th);
BOOL WINAPI TerminateProcess(HANDLE proc, unsigned int code);
DWORD WINAPI WaitForSingleObject(HANDLE h, DWORD ms);
ULONGLONG WINAPI GetTickCount64(void);
HMODULE WINAPI LoadLibraryExW(const WCHAR *name, HANDLE file, DWORD flags);
HMODULE WINAPI LoadLibraryW(const WCHAR *name);
typedef unsigned int UINT;
UINT WINAPI GetSystemDirectoryW(WCHAR *buf, UINT size);
BOOL WINAPI FreeLibrary(HMODULE mod);
void WINAPI Sleep(DWORD ms);

#endif
