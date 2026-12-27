/* Quest build: only the D3DX declarations shims_d3d.c names (the calls themselves go to
 * d3dx_port.c there; d3dx_stubs.c answers the real-D3DX names, which are never reached). */
#pragma once
#include <d3d9.h>
#define D3DX_DEFAULT ((UINT)-1)
#undef INTERFACE
#define INTERFACE ID3DXBuffer
DECLARE_INTERFACE_(ID3DXBuffer, IUnknown)
{
    STDMETHOD(QueryInterface)(THIS_ REFIID riid, void **out) PURE;
    STDMETHOD_(ULONG, AddRef)(THIS) PURE;
    STDMETHOD_(ULONG, Release)(THIS) PURE;
    STDMETHOD_(void *, GetBufferPointer)(THIS) PURE;
    STDMETHOD_(DWORD, GetBufferSize)(THIS) PURE;
};
#undef INTERFACE
#define ID3DXBuffer_Release(p) (p)->lpVtbl->Release(p)
#define ID3DXBuffer_GetBufferPointer(p) (p)->lpVtbl->GetBufferPointer(p)
#define ID3DXBuffer_GetBufferSize(p) (p)->lpVtbl->GetBufferSize(p)
#include "d3dx9math.h"
#include "d3dx9shader.h"
#include "d3dx9tex.h"
