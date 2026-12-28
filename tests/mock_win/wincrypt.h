#ifndef MOCK_WINCRYPT_H
#define MOCK_WINCRYPT_H

#include "windows.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef ULONG_PTR HCRYPTPROV;

#define PROV_RSA_AES 24UL
#define CRYPT_VERIFYCONTEXT 0xF0000000UL
#define CRYPT_SILENT 0x00000040UL

BOOL WINAPI CryptAcquireContextW(HCRYPTPROV *phProv, LPCWSTR pszContainer,
                                 LPCWSTR pszProvider, DWORD dwProvType, DWORD dwFlags);
BOOL WINAPI CryptReleaseContext(HCRYPTPROV hProv, DWORD dwFlags);
BOOL WINAPI CryptGenRandom(HCRYPTPROV hProv, DWORD dwLen, BYTE *pbBuffer);

#ifdef __cplusplus
}
#endif

#endif /* MOCK_WINCRYPT_H */
