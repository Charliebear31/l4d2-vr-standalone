/* Half precision for pixel shaders (Quest). D3D9 shaders arrive as SPIR-V with every value 32-bit; the Adreno GPU does
 * 16-bit maths about twice as fast, and RelaxedPrecision allows that per value. vk_relax() returns a copy of a fragment
 * shader with the decoration added, or NULL to use the original.
 * Mode 1: only values that cannot reach a place where 16 bits would show: texture coordinates, depth, discard
 *         tests, integers. Found by walking the data flow backwards from those places.
 * Mode 2: every float (test: the most that can be gained; textures swim). */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "host.h"
enum { HI = 1, FLT = 2, PTR = 4, BUILTIN = 8 };
static unsigned relax_seen, relax_done, relax_vals, relax_all;
/* where an instruction has its result id (0 none) and result type (0 none) */
static int res_at(uint32_t op) {
    switch (op) {
    case 54: case 55: case 59: case 61: case 65: case 66: case 12: case 57: case 1: case 248: return op == 248 ? 1 : 2;
    default: break;
    }
    if (op >= 41 && op <= 52) return 2;                                   /* constants */
    if ((op >= 77 && op <= 84) || (op >= 86 && op <= 98) || op == 100 || (op >= 103 && op <= 107)) return 2;
    if (op >= 109 && op <= 215 && op != 203) return 2;                     /* conversions, arithmetic, logic, derivatives */
    if (op == 245 || op == 305 || op == 320 || op == 400) return 2;
    return 0;
}
static int relaxable(uint32_t op) {
    return (op >= 87 && op <= 98) || op == 61 || op == 12 || (op >= 79 && op <= 83) || op == 127 || op == 129 || op == 131 || op == 133 || op == 136 ||
           (op >= 140 && op <= 148) || op == 169 || op == 245;
}
uint32_t *vk_relax(const uint32_t *w, size_t bytes, size_t *outbytes, int mode) {
    size_t n = bytes / 4; if (n < 6 || w[0] != 0x07230203u) return NULL;
    uint32_t bound = w[3]; int frag = 0; size_t ins = 0;
    if (bound > 200000) return NULL;
    for (size_t i = 5; i < n; ) {
        uint32_t op = w[i] & 0xFFFF, len = w[i] >> 16; if (!len || i + len > n) return NULL;
        if (op == 15 && w[i + 1] == 4) frag = 1;
        if (!ins && ((op >= 19 && op <= 39) || (op >= 41 && op <= 52) || op == 59 || op == 1)) ins = i;
        i += len;
    }
    relax_seen++;
    if (!frag || !ins) return NULL;
    uint8_t *f = calloc(bound, 1); uint32_t *ty = calloc(bound, 4), *root = calloc(bound, 4); uint8_t *tf = calloc(bound, 1);   /* tf: 1 float32 or vector of it */
    uint32_t *ptrto = calloc(bound, 4), *sc = calloc(bound, 4);
    for (size_t i = 5; i < n; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xFFFF, len = w[i] >> 16;
        if (op == 22 && w[i + 2] == 32) tf[w[i + 1]] = 1;
        if (op == 23 && tf[w[i + 2]]) tf[w[i + 1]] = 1;
        if (op == 32) { ptrto[w[i + 1]] = w[i + 3]; sc[w[i + 1]] = w[i + 2]; }
        if (op == 71 && len > 3 && w[i + 2] == 11) f[w[i + 1]] |= BUILTIN;
        if (res_at(op) == 2 && len > 2) {
            uint32_t r = w[i + 2], t = w[i + 1]; if (r >= bound || t >= bound) goto out;
            ty[r] = t; if (tf[t]) f[r] |= FLT; if (ptrto[t]) f[r] |= PTR;
            if (op == 59) { root[r] = r; if (sc[t] != 6 && sc[t] != 7) f[r] |= 0; }
            if (op == 65 || op == 66) root[r] = root[w[i + 3]];
        }
    }
    if (mode == 1) {
        /* seeds */
        for (size_t i = 5; i < n; i += w[i] >> 16) {
            uint32_t op = w[i] & 0xFFFF, len = w[i] >> 16;
#define MARK(id) do { uint32_t d_ = (id); if (d_ < bound) f[d_] |= HI; } while (0)
            if (op >= 87 && op <= 98) for (uint32_t k = 4; k < len; k++) { if (k == 4 || k > 5 || (op >= 89 && op <= 94)) MARK(w[i + k]); }  /* coordinate, dref, lod, gradients */
            else if (op == 105) for (uint32_t k = 4; k < len; k++) MARK(w[i + k]);
            else if (op >= 109 && op <= 126) MARK(w[i + 3]);                /* conversions and bit casts */
            else if (op >= 156 && op <= 191 && op != 169) for (uint32_t k = 3; k < len; k++) MARK(w[i + k]);   /* comparisons: alpha test */
            else if (op >= 207 && op <= 215) MARK(w[i + 3]);                /* derivatives */
            else if (op == 57) for (uint32_t k = 4; k < len; k++) MARK(w[i + k]);
            else if (op == 254) MARK(w[i + 1]);
            else if (op == 62 && w[i + 1] < bound) { uint32_t rt = root[w[i + 1]]; if (!rt || (f[rt] & BUILTIN)) MARK(w[i + 2]); }   /* depth out, unknown pointers */
        }
        for (int again = 1, rounds = 0; again && rounds < 400; rounds++) {
            again = 0;
            for (size_t i = 5; i < n; i += w[i] >> 16) {
                uint32_t op = w[i] & 0xFFFF, len = w[i] >> 16;
                if (op == 62) { uint32_t rt = root[w[i + 1]]; if (rt && (f[rt] & HI) && !(f[w[i + 2]] & HI)) { f[w[i + 2]] |= HI; again = 1; } continue; }
                if (op == 63) { uint32_t a = root[w[i + 1]], b = root[w[i + 2]]; if (a && b && (f[a] & HI) && !(f[b] & HI)) { f[b] |= HI; again = 1; } continue; }
                if (res_at(op) != 2 || len < 3 || !(f[w[i + 2]] & HI)) continue;
                if (op == 61) { uint32_t rt = root[w[i + 3]]; if (rt && !(f[rt] & HI)) { f[rt] |= HI; again = 1; } continue; }
                if (op >= 87 && op <= 98) continue;                        /* a texel used as a coordinate: its own coordinate is high anyway */
                if ((op >= 41 && op <= 52) || op == 59) continue;
                uint32_t from = op == 12 ? 5 : 3, to = len;
                if (op == 81) to = 4; else if (op == 82) to = 5; else if (op == 79) to = 5;
                for (uint32_t k = from; k < to; k++) { uint32_t d = w[i + k]; if (d < bound && d && (f[d] & FLT) && !(f[d] & HI)) { f[d] |= HI; again = 1; } }
            }
        }
    }
    uint32_t cnt = 0, all = 0; uint32_t *add = malloc(12 * (size_t)bound);
    for (size_t i = 5; i < n; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xFFFF;
        if (op == 59) { uint32_t r = w[i + 2], t = w[i + 1]; if ((sc[t] == 6 || sc[t] == 7) && tf[ptrto[t]] && !(f[r] & HI)) { add[cnt * 3] = 3u << 16 | 71; add[cnt * 3 + 1] = r; add[cnt * 3 + 2] = 0; cnt++; } continue; }
        if (!relaxable(op) || !(f[w[i + 2]] & FLT)) continue;
        all++; if (f[w[i + 2]] & HI) continue;
        add[cnt * 3] = 3u << 16 | 71; add[cnt * 3 + 1] = w[i + 2]; add[cnt * 3 + 2] = 0; cnt++;
    }
    uint32_t *o = NULL;
    if (cnt) {
        o = malloc(bytes + 12 * (size_t)cnt);
        memcpy(o, w, ins * 4); memcpy(o + ins, add, 12 * (size_t)cnt); memcpy(o + ins + 3 * (size_t)cnt, w + ins, (n - ins) * 4);
        *outbytes = n * 4 + 12 * (size_t)cnt;
    }
    free(add); relax_done++; relax_vals += cnt; relax_all += all;
    if (relax_done == 1 || relax_done % 200 == 0) host_log("relax: %u pixel shaders of %u, %u of %u values in half precision", relax_done, relax_seen, relax_vals, relax_all);
    free(f); free(ty); free(root); free(tf); free(ptrto); free(sc);
    return o;
out:
    free(f); free(ty); free(root); free(tf); free(ptrto); free(sc);
    return NULL;
}