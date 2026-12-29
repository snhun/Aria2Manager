#ifndef MOCK_WINSOCK2_H
#define MOCK_WINSOCK2_H

#include <stddef.h>
#include <stdint.h>
#include <sys/time.h>

typedef uintptr_t SOCKET;
typedef unsigned long u_long;
typedef unsigned short u_short;
typedef unsigned int u_int;
typedef unsigned long ULONG;
typedef uintptr_t ULONG_PTR;
typedef int BOOL;
typedef unsigned long DWORD;
typedef unsigned short WORD;
typedef char CHAR;
typedef DWORD *LPDWORD;

#ifndef TRUE
#define TRUE 1
#endif
#ifndef FALSE
#define FALSE 0
#endif
#ifndef WINAPI
#define WINAPI
#endif
#define WSAAPI

typedef struct sockaddr {
    unsigned short sa_family;
    char sa_data[14];
} sockaddr;

struct sockaddr_in {
    short sin_family;
    u_short sin_port;
    struct { uint32_t s_addr; } sin_addr;
    char sin_zero[8];
};

typedef struct WSABUF {
    ULONG len;
    char *buf;
} WSABUF, *LPWSABUF;

typedef struct WSADATA {
    WORD wVersion;
    char pad[400];
} WSADATA, *LPWSADATA;

typedef struct _OVERLAPPED {
    ULONG_PTR Internal;
    ULONG_PTR InternalHigh;
    void *hEvent;
} OVERLAPPED, *LPWSAOVERLAPPED;
typedef struct _SECURITY_ATTRIBUTES SECURITY_ATTRIBUTES;
typedef int (*LPWSAOVERLAPPED_COMPLETION_ROUTINE)(DWORD, DWORD, LPWSAOVERLAPPED, DWORD);

#define INVALID_SOCKET ((SOCKET)~0)
#define SOCKET_ERROR (-1)
#define WSAEWOULDBLOCK 10035
#define AF_INET 2
#define SOCK_STREAM 1
#define IPPROTO_TCP 6
#define TCP_NODELAY 1
#define SOL_SOCKET 0xffff
#define SO_ERROR 0x1007
#define SO_RCVTIMEO 0x1006
#define SO_SNDTIMEO 0x1005
#define FIONBIO 0x8004667eL
#ifdef FD_SETSIZE
#undef FD_SETSIZE
#endif
#define FD_SETSIZE 64

typedef struct mock_fd_set_s {
    u_int fd_count;
    SOCKET fd_array[FD_SETSIZE];
} mock_fd_set_s;
#define fd_set mock_fd_set_s

#define MAKEWORD(a,b) ((WORD)(((unsigned char)(a)) | ((WORD)((unsigned char)(b))) << 8))

#endif
