/* Host side of the L4D2 + L4D2VR port (from fgm/host): loads the user's game binaries and the
 * bundled mod d3d9.dll into guest memory and stands in for Windows. Shared by the PC (x64
 * Windows) and Quest (arm64 Android) builds. */
#pragma once
#include "cpu.h"
#include <stdio.h>
#include <string.h>
#include <pthread.h>

/* ---- guest memory map (all inside the 4 GB block at MB) ----
 * 0x00400000  left4dead2.exe
 * 0x20000000  translated DLLs, each at its slot from dll-bases.txt (to 0x27000000)
 * 0x30000000  heap (grows up, committed on demand)
 * 0xA0000000  VirtualAlloc / file mappings
 * 0xE0000000  thread stacks + TEBs
 * 0xF0000000  import stubs (never mapped); 0xF8000000 host module handles (never mapped)
 * left4dead2.exe is large-address-aware, so pointers above 0x80000000 are fine. */
#define G_IMAGE      0x00400000u
#define G_DLLS_LO    0x20000000u
#define G_DLLS_HI    0x27900000u               /* last slot: mssmp3.asi at 0x27700000 */
#define G_HEAP_LO    0x30000000u
#define G_HEAP_HI    0xA0000000u
#define G_VALLOC_LO  0xA0000000u               /* VirtualAlloc / file mappings, 64K aligned */
#define G_VALLOC_HI  0xE0000000u
#define G_STACKS     0xE0000000u               /* thread stacks + TEBs, up to 0xF0000000 */
#define G_IMPORT     0xF0000000u
#define G_STACK_SIZE 0x00400000u
#define GAME_WIN_DIR "C:\\L4D2"                /* the game folder as the game sees it */

#define GP(a)   ((void *)(MB + (uint32_t)(a)))            /* guest address -> host pointer */
#define GPN(a)  ((a) ? GP(a) : (void *)0)                 /* same, 0 stays NULL */
#define GA(p)   ((uint32_t)((uint8_t *)(p) - MB))         /* host pointer -> guest address */

/* ---- import shims ----
 * A shim runs with the guest stack as the caller left it: [esp] = return address,
 * [esp+4] = first argument. It must pop the return address (and, for stdcall, the arguments)
 * and leave the result in EAX. */
#define ESP      R4(0x10)
#define EAX      R4(0x00)
#define ECX      R4(0x04)
#define EDX      R4(0x08)
#define ARG(i)   M4(ESP + 4 + 4 * (i))
#define RET_STD(n, v)  do { uint32_t v_ = (uint32_t)(v); R4(0x284) = M4(ESP); ESP += 4 + 4 * (n); EAX = v_; return; } while (0)
#define RET_CDECL(v)   do { uint32_t v_ = (uint32_t)(v); R4(0x284) = M4(ESP); ESP += 4; EAX = v_; return; } while (0)
#define RET_STD64(n, v) do { uint64_t v_ = (uint64_t)(v); R4(0x284) = M4(ESP); ESP += 4 + 4 * (n); EAX = (uint32_t)v_; EDX = (uint32_t)(v_ >> 32); return; } while (0)
/* cdecl returning a double in ST0 (the C runtime's math functions) */
void x87_push(Cpu *c, double v);
double x87_pop(Cpu *c);
#define RET_CDECL_F(v) do { double v_ = (v); R4(0x284) = M4(ESP); ESP += 4; x87_push(c, v_); return; } while (0)

typedef void (*Shim)(Cpu *c);
typedef struct { const char *dll, *name; Shim fn; } ShimEnt;
#define SHIM(dll, name) static void shim_##dll##_##name(Cpu *c)
#define ENT(dll, name)  { #dll, #name, shim_##dll##_##name }

/* each shim file exports a table ending in {0,0,0} */
extern const ShimEnt shims_crt[], shims_kernel[], shims_user[], shims_misc[];

/* imports.c */
typedef struct { char dll[24]; char name[72]; uint32_t ordinal; Shim fn; uint32_t calls; } Import;
extern Import *g_imports;
extern unsigned g_nimports;
void imports_bind(void);                      /* fills the image's import table with stub addresses */
uint32_t import_stub_for(const char *dll, const char *name);   /* stub address by name (GetProcAddress) */
uint32_t stub_new(const char *iface, const char *method, Shim fn);   /* guest-callable address for a host function */
extern const ShimEnt shims_d3d[], shims_dinput[], shims_fmod[], shims_net[], shims_audio[];

/* mem.c */
int  mem_init(void);
void *mem_commit(uint32_t addr, uint32_t size);
uint32_t g_malloc(uint32_t size);
void g_free(uint32_t addr);
uint32_t g_realloc(uint32_t addr, uint32_t size);
uint32_t g_msize(uint32_t addr);
uint32_t g_strdup(const char *s);
uint32_t g_valloc(uint32_t addr, uint32_t size, int commit);   /* VirtualAlloc: reserve and/or commit */
uint32_t crt_data_import(const char *name);                    /* address of an imported CRT variable, or 0 */

/* loader.c */
typedef struct { uint32_t base, size, entry, export_rva, export_size, import_rva, import_size, rsrc_rva, rsrc_size, tls_rva, code_lo, code_hi; } Image;
int load_image(const char *path, Image *img);
int load_image_at(const char *path, Image *img, uint32_t base);
int import_has_shim(uint32_t stub);
extern const ShimEnt *const g_shim_tables[];   /* shims.c: every shim table, 0-terminated */
uint32_t crt_data_import_dll(const char *dll, const char *name);   /* imported CRT variable, or 0 */
extern Image g_exe;
extern char g_game_dir[1024];                 /* the copied base game (Steam folder layout) */
extern char g_mod_dir[1024];                  /* the bundled L4D2VR files (d3d9.dll, vr/, left4dead2/) */

const char *host_command_line(void);          /* main.c: the game's command line */

/* modules.c */
void modules_bind_exe(Cpu *c);
uint32_t mod_load_library(Cpu *c, const char *path);
uint32_t mod_get_handle(const char *path);    /* 0 path = the exe */
uint32_t mod_get_proc(uint32_t h, const char *name, uint32_t ordinal);
uint32_t mod_from_address(uint32_t a);
int mod_file_name(uint32_t h, char *out, size_t cap);
int mod_free_library(uint32_t h);

/* threads.c */
Cpu *cpu_new(uint32_t stack_size);            /* a Cpu with its own guest stack and TEB */
void cpu_call(Cpu *c, uint32_t fn, int nargs, const uint32_t *args);   /* call guest code, stdcall or cdecl caller-cleans */

void steam_install_overrides(void);
void seh_install(void);
uint32_t dispatch_exception(Cpu *c, uint32_t code, uint32_t addr, uint32_t eip, uint32_t nparams, const uint32_t *params);
void host_fatal(const char *fmt, ...);
void host_check_write(const char *hp);
/* util.c: the three-layer game folder (user / port / game), see host_path */
extern char g_user_dir[1024];
void host_user_dir_init(void);
void host_path(const char *g, char *out, size_t cap);
void host_write_redirect(char *hp, size_t cap);
void host_user_layer_changed(void);   /* drop remembered user-layer lookups (util.c resolve_cached) */
const char *host_layer_rel(const char *hp);
#define HOST_LAYERS 19                        /* user, port, game + up to 16 folders inside left4dead2/addons */
int host_layer_dirs(const char *hp_dir, char out[HOST_LAYERS][1200]);
void host_mods_init(void);                    /* after g_game_dir / the user folder are known */
struct stat;
int host_stat_nocase(const char *path, struct stat *st);   /* stat, ignoring case in names if needed */
int game_files_check(const char *dir);           /* required_files.c: missing/wrong-size required game files */
extern const char g_exe_sha256[];                /* the FGUY.exe the code was translated from */
int sha256_file(const char *path, char hex[65]);            /* stops the PC build before it writes into the game folder */
void host_log(const char *fmt, ...);
