/* Helpers shared by the import shim files. */
#pragma once
#include "host.h"
#include <stdlib.h>
#include <pthread.h>

/* ---- calling guest code from a shim (callbacks: _initterm, qsort, thread starts, WndProc) */
uint32_t guest_call(Cpu *c, uint32_t fn, int nargs, ...);       /* cdecl or stdcall, returns EAX */

/* ---- strings: guest wide strings are UTF-16 ---- */
typedef uint16_t gwchar;
size_t gw_len(const gwchar *s);
void gw_to_utf8(const gwchar *s, char *out, size_t cap);
void utf8_to_gw(const char *s, gwchar *out, size_t cap);       /* cap in characters, always terminated */

/* ---- printf family with arguments read from guest memory ----
 * va = guest address of the first variadic argument. Returns the full length. */
int g_vformat(char *out, size_t cap, const char *fmt, uint32_t va);
int g_vformat_w(gwchar *out, size_t cap, const gwchar *fmt, uint32_t va);

/* ---- paths: a Windows path from the game -> a host path under the game folder ---- */
void host_path(const char *guest_path, char *out, size_t cap);

/* ---- handles ---- */
enum { H_FREE, H_FILE, H_EVENT, H_MUTEX, H_SEM, H_THREAD, H_FIND, H_MAPPING, H_HEAP, H_MISC };
typedef struct Handle {
    int type;
    void *p;                 /* FILE*, or the object below */
    uint32_t a, b;
} Handle;
uint32_t handle_new(int type, void *p);
Handle *handle_get(uint32_t h, int type);    /* 0 if not that type */
void handle_free(uint32_t h);

/* ---- time (one place, so a fixed clock can be swapped in for recorded test runs) ---- */
uint64_t host_time_ns(void);                 /* monotonic, starts near 0 */
uint64_t host_wall_ms(void);                 /* since 1970 */

extern uint32_t g_last_error;
