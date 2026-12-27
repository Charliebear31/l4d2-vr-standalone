/* 32-bit guest Vulkan -> 64-bit host Vulkan (see tools/gen-vkthunk.py, vkthunk.c). */
#pragma once
#include "host.h"
#include <stddef.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

enum { MK_COPY = 1, MK_STYPE, MK_PNEXT, MK_SIZET, MK_DHANDLE, MK_PFN, MK_STRUCT, MK_PTR_DIRECT, MK_PTR_STRARR,
       MK_PTR_STRUCT, MK_PTR_STRUCTPTRS, MK_PTR_DHANDLE, MK_PTR_SIZET };
typedef struct { uint8_t kind; uint16_t gofs; uint16_t hofs; uint16_t size; int16_t sub; int16_t lenidx; uint16_t count; } VktMem;
typedef struct { const char *name; uint16_t gsize; uint16_t hsize; int stype; uint8_t plain; const VktMem *m; uint16_t n; } VktStruct;
extern const VktStruct vkt_structs[];
extern const unsigned vkt_nstructs;

typedef struct VktDisp VktDisp;
extern const char *const vkt_disp_names[];
extern const unsigned vkt_ndisp;
extern const ShimEnt shims_vulkan[];
extern const char *const vkt_bad_exts[];          /* platform / provisional / disabled extensions */

#define ARG_PTR_OK(g) ((g) != 0)

void vkt_arena_reset(void);
void *vkt_alloc(size_t n);
void *vkt_in_array(int si, uint32_t g, uint32_t n);          /* guest structs -> host copies */
void vkt_out_array(int si, const void *h, uint32_t g, uint32_t n);
void vkt_in(int si, uint32_t g, void *h);
void vkt_out(int si, const void *h, uint32_t g);
int vkt_struct_index(const char *name);

/* dispatchable handles: the guest value is a 16-byte wrapper {host pointer, VktDisp *} */
void *vkt_host(uint32_t g);
VktDisp *vkt_disp(uint32_t g);
uint32_t vkt_wrap(void *host, VktDisp *d);      /* existing wrapper if there is one */
uint32_t vkt_guest_of(void *host);
void vkt_unwrap(uint32_t g);
void **vkt_dh_array_in(uint32_t g, uint32_t n);
void vkt_dh_array_out(void **h, uint32_t g, uint32_t n, VktDisp *parent);
void vkt_missing(const char *name);
void vkt_failed(const char *name, int r);   /* a Vulkan call returned an error (logged, first few per command) */
