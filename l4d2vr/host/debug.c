/* Debug hooks the translated code calls in FGM_WHERE builds (fgm/rt/cpu.h TR macro).
 * L4D2_WATCH=addr[,addr]: log every time the guest reaches that instruction, with registers. */
#include "host.h"
#include <stdlib.h>

uint8_t *rt_cov;                                   /* coverage: not used for L4D2 (addresses > 20 MB) */
void rt_cov_hit(Cpu *c, uint32_t a) { (void)c; rt_cov[a] = 1; }

uint32_t rt_watch0 = 0xffffffffu, rt_watch1 = 0xffffffffu;
/* [reg-4]: the vtable of an object whose `this` points 4 bytes in (Source's IClientRenderable
 * sub-object); 0xdead when the register is not a plausible pointer */
static uint32_t vt_at(uint32_t r) { return r >= 0x10004u && r < 0xF0000000u ? M4(r - 4) : 0xdeadu; }
void rt_watch_hit(Cpu *c, uint32_t a) {
    static unsigned hits[2];
    unsigned *h = &hits[a == rt_watch1];
    /* [reg-4] reads only with L4D2_WATCH_VT=1: a register that is not a pointer can name unmapped
     * guest memory (run 51 crashed here) */
    static int want_vt = -1; if (want_vt < 0) want_vt = getenv("L4D2_WATCH_VT") != 0;
    uint32_t vc = want_vt ? vt_at(R4(4)) : 1, vb = want_vt ? vt_at(R4(12)) : 1, vs = want_vt ? vt_at(R4(24)) : 1;
    if (++*h > 20 && vc && vb && vs) return;   /* the first 20, then only hits with a zero [reg-4] */
    host_log("WATCH %08x #%u t%u eax %08x ecx %08x edx %08x ebx %08x esp %08x ebp %08x esi %08x edi %08x [esp] %08x  [ecx-4] %08x [ebx-4] %08x [esi-4] %08x",
             a, *h, c->tid, R4(0), R4(4), R4(8), R4(12), R4(16), R4(20), R4(24), R4(28), M4(R4(16)), vc, vb, vs);
    /* L4D2_WATCH_DUMP=reg,offset,count (reg 0..7 = eax..edi): dwords at [reg+offset] */
    static int dreg = -1; static uint32_t doff, dn;
    if (dreg == -1) {
        const char *d = getenv("L4D2_WATCH_DUMP"); dreg = -2;
        if (d) { char *e; dreg = (int)strtoul(d, &e, 0); if (*e == ',') doff = (uint32_t)strtoul(e + 1, &e, 0); if (*e == ',') dn = (uint32_t)strtoul(e + 1, &e, 0); }
    }
    if (dreg >= 0 && dreg < 8) {
        uint32_t b = R4(4 * dreg) + doff;
        if (b >= 0x10000u && b < 0xF0000000u)
            for (uint32_t i = 0; i < dn && i < 64; i += 4)
                host_log("  [%08x] %08x %08x %08x %08x", b + 4 * i, M4(b + 4 * i), M4(b + 4 * i + 4), M4(b + 4 * i + 8), M4(b + 4 * i + 12));
    }
}
void debug_install(void) {
    const char *w = getenv("L4D2_WATCH");
    if (!w) return;
    rt_watch0 = (uint32_t)strtoul(w, 0, 16);
    const char *comma = strchr(w, ',');
    if (comma) rt_watch1 = (uint32_t)strtoul(comma + 1, 0, 16);
    host_log("watching %08x %08x", rt_watch0, rt_watch1);
}

/* cpu.h: an op only feature-dispatched code reaches (AVX-512, XGETBV) */
void rt_unreached_op(Cpu *c, const char *op) {
    static volatile int once; if (once++ < 8) fprintf(stderr, "unreached op %s\n", op);
    (void)c;
}

