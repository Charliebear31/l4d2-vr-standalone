/* The few Windows types and COM macros the Direct3D 9 headers (compat/d3d9*.h, from mingw-w64 /
 * Wine, LGPL) and the D3D layer need, for the Quest (Android) build. Not used on PC. */
#pragma once
#ifndef _WIN32
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#define WINAPI
#define CALLBACK
#define STDMETHODCALLTYPE
#define CONST const
#define VOID void
#define FAR
#define __MSABI_LONG(x) x   /* LONG is 32-bit here, so plain int constants */
#define NEAR
#define __stdcall
#define __cdecl
#define DECLSPEC_HIDDEN
#define __MINGW_EXTENSION
#define __C89_NAMELESS
#define DUMMYUNIONNAME
#define DUMMYSTRUCTNAME

typedef uint8_t  BYTE;
typedef uint16_t WORD;
typedef uint32_t DWORD, UINT, ULONG, *LPDWORD;
typedef int32_t  LONG, INT, BOOL, WINBOOL, HRESULT;
typedef uint64_t ULONGLONG, UINT64, DWORD64;
typedef uint32_t UINT32; typedef int32_t INT32; typedef uint16_t UINT16; typedef uint8_t UINT8;
typedef int64_t  LONGLONG, INT64;
typedef float    FLOAT;
typedef char     CHAR;
typedef uint16_t WCHAR;
typedef unsigned char UCHAR;
typedef short    SHORT;
typedef unsigned short USHORT;
typedef uintptr_t UINT_PTR, ULONG_PTR, DWORD_PTR, SIZE_T;
typedef intptr_t INT_PTR, LONG_PTR;
typedef void *HANDLE, *HWND, *HMONITOR, *HDC, *HMODULE, *HINSTANCE, *LPVOID, *PVOID;
typedef const void *LPCVOID;
typedef const char *LPCSTR; typedef char *LPSTR;
typedef const WCHAR *LPCWSTR; typedef WCHAR *LPWSTR;
typedef BYTE *LPBYTE;
typedef LONG *LPLONG;
typedef UINT *LPUINT;

#ifndef TRUE
#define TRUE 1
#define FALSE 0
#endif
#ifndef MAX_PATH
#define MAX_PATH 260
#endif

typedef union { struct { DWORD LowPart; LONG HighPart; } u; LONGLONG QuadPart; } LARGE_INTEGER;
typedef struct { DWORD LowPart; LONG HighPart; } LUID;
typedef struct { LONG left, top, right, bottom; } RECT, *LPRECT;
typedef const RECT *LPCRECT;
typedef struct { LONG x, y; } POINT, *LPPOINT;
typedef struct { LONG cx, cy; } SIZE;
typedef struct { BYTE peRed, peGreen, peBlue, peFlags; } PALETTEENTRY, *LPPALETTEENTRY;
typedef struct { DWORD dwSize, iType, nCount, nRgnSize; RECT rcBound; } RGNDATAHEADER;
typedef struct { RGNDATAHEADER rdh; char Buffer[1]; } RGNDATA, *LPRGNDATA;

typedef struct _GUID { DWORD Data1; WORD Data2, Data3; BYTE Data4[8]; } GUID, IID, CLSID;
typedef const GUID *REFGUID, *REFIID, *REFCLSID;
typedef GUID *LPGUID;
#define IsEqualGUID(a, b) (!memcmp((a), (b), sizeof(GUID)))
#define IsEqualIID IsEqualGUID
#ifdef INITGUID
#define DEFINE_GUID(n, l, w1, w2, b1, b2, b3, b4, b5, b6, b7, b8) \
    const GUID n = { l, w1, w2, { b1, b2, b3, b4, b5, b6, b7, b8 } }
#else
#define DEFINE_GUID(n, l, w1, w2, b1, b2, b3, b4, b5, b6, b7, b8) extern const GUID n
#endif

#define S_OK           ((HRESULT)0)
#define S_FALSE        ((HRESULT)1)
#define E_FAIL         ((HRESULT)0x80004005)
#define E_NOINTERFACE  ((HRESULT)0x80004002)
#define E_NOTIMPL      ((HRESULT)0x80004001)
#define E_OUTOFMEMORY  ((HRESULT)0x8007000E)
#define E_INVALIDARG   ((HRESULT)0x80070057)
#define E_POINTER      ((HRESULT)0x80004003)
#define SUCCEEDED(h)   ((HRESULT)(h) >= 0)
#define FAILED(h)      ((HRESULT)(h) < 0)
#define MAKE_HRESULT(s, f, c) ((HRESULT)(((uint32_t)(s) << 31) | ((uint32_t)(f) << 16) | ((uint32_t)(c))))
#define MAKEFOURCC(a, b, c, d) ((DWORD)(BYTE)(a) | ((DWORD)(BYTE)(b) << 8) | ((DWORD)(BYTE)(c) << 16) | ((DWORD)(BYTE)(d) << 24))

/* COM in C: struct I { const IVtbl *lpVtbl; } */
#define interface struct
#define PURE
#define THIS_ INTERFACE *This,
#define THIS  INTERFACE *This
#define STDMETHOD(m)       HRESULT (STDMETHODCALLTYPE *m)
#define STDMETHOD_(t, m)   t (STDMETHODCALLTYPE *m)
#define STDMETHODIMP       HRESULT STDMETHODCALLTYPE
#define STDMETHODIMP_(t)   t STDMETHODCALLTYPE
#define DECLARE_INTERFACE(i) \
    typedef interface i { const struct i##Vtbl *lpVtbl; } i; \
    typedef struct i##Vtbl i##Vtbl; \
    struct i##Vtbl
#define DECLARE_INTERFACE_(i, b) DECLARE_INTERFACE(i)
#define DECLARE_INTERFACE_IID_(i, b, s) DECLARE_INTERFACE(i)
#define __CRT_UUID_DECL(t, a, b, c, d, e, f, g, h, i, j, k)

#undef INTERFACE
#define INTERFACE IUnknown
DECLARE_INTERFACE(IUnknown) {
    STDMETHOD(QueryInterface)(THIS_ REFIID riid, void **ppvObject) PURE;
    STDMETHOD_(ULONG, AddRef)(THIS) PURE;
    STDMETHOD_(ULONG, Release)(THIS) PURE;
};
#undef INTERFACE
typedef IUnknown *LPUNKNOWN;
#define IUnknown_QueryInterface(p, a, b) (p)->lpVtbl->QueryInterface(p, a, b)
#define IUnknown_AddRef(p)  (p)->lpVtbl->AddRef(p)
#define IUnknown_Release(p) (p)->lpVtbl->Release(p)
DEFINE_GUID(IID_IUnknown, 0x00000000, 0x0000, 0x0000, 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46);

typedef struct { DWORD cb; } WNDCLASS_UNUSED;
#endif

/* debug output folders (E:/fgm/... paths only matter on the PC) */
#include <sys/stat.h>
static inline BOOL CreateDirectoryA(const char *p, void *sa) { (void)sa; return mkdir(p, 0777) == 0; }
