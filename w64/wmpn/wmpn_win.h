/* the Windows types wine-mono's PresentationNative uses, for a Mac build (DAISY's managed route: Mac calling convention) */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#define WINAPI
#define CDECL
#define STDMETHODCALLTYPE
typedef int32_t INT, LONG, BOOL, HRESULT; typedef uint32_t UINT, DWORD, ULONG; typedef uint16_t WCHAR, WORD, USHORT; typedef uint8_t BYTE, BOOLEAN;
typedef int64_t LONGLONG, INT_PTR, LONG_PTR; typedef uint64_t ULONGLONG, UINT_PTR, ULONG_PTR, SIZE_T, DWORD_PTR;
typedef void *LPVOID, *HANDLE, *HWND, *HINSTANCE, *HMODULE; typedef const WCHAR *LPCWSTR; typedef WCHAR *LPWSTR; typedef char CHAR;
typedef int16_t SHORT; typedef float FLOAT; typedef double DOUBLE; typedef void VOID;
#define TRUE 1
#define FALSE 0
#define S_OK ((HRESULT)0)
#define E_NOTIMPL ((HRESULT)0x80004001)
#define E_OUTOFMEMORY ((HRESULT)0x8007000E)
#define E_INVALIDARG ((HRESULT)0x80070057)
#define E_FAIL ((HRESULT)0x80004005)
#define FAILED(h) ((HRESULT)(h) < 0)
#define SUCCEEDED(h) ((HRESULT)(h) >= 0)
typedef struct { LONG x, y; } POINT;
static inline void *HeapAlloc(void *h, DWORD f, SIZE_T n) { return (f & 8) ? calloc(1, n) : malloc(n); }
static inline BOOL HeapFree(void *h, DWORD f, void *p) { free(p); return 1; }
static inline void *HeapReAlloc(void *h, DWORD f, void *p, SIZE_T n) { return realloc(p, n); }
static inline void *GetProcessHeap(void) { return (void *)1; }
#define HEAP_ZERO_MEMORY 8
/* windef.h's min and max (Line Services uses them as functions would be: an undeclared name linked to nothing) */
#ifndef max
#define max(a, b) (((a) > (b)) ? (a) : (b))
#endif
#ifndef min
#define min(a, b) (((a) < (b)) ? (a) : (b))
#endif
#include "exports.h"
