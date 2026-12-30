/* Runtime header for the C code pc2c.py generates from FGUY.exe.
 * Guest = the 32-bit x86 program. Guest memory lives at MB + guest address
 * (MB is 0 in the 32-bit test build, where the real exe is mapped at its own address).
 * Registers sit in Cpu.r at Ghidra's register-space offsets (EAX=0, ECX=4, ... ESP=0x10,
 * flags 0x200.., ST0..7 = 0x1100.. step 0x10 (held as double), XMM0..7 = 0x1200.. step 0x40). */
#pragma once
#include <stdint.h>
#include <string.h>
#include <math.h>

typedef struct { uint64_t lo, hi; } u128;

typedef struct Cpu {
    _Alignas(16) uint8_t r[0x1400];
    uint32_t top;            /* x87 stack-top field (0 when empty, 7 after one push) */
    volatile uint32_t pc;    /* FGM_WHERE builds: address of the guest instruction last started */
    volatile uint32_t in_import;   /* host: import being run (index+1), 0 when in guest code */
    uint32_t tid;
    uint32_t scratch;        /* guest address of a 64-byte scratch block (cpuid results) */
    uint32_t unsup_at;       /* last address that hit an untranslated operation */
    void *user;
} Cpu;

/* a general register held in a C local inside a generated function (pc2c.py Gen.promote):
 * .d = EAX, .w = AX, .b[0] = AL, .b[1] = AH (little-endian hosts only: x86, arm64) */
typedef union { uint32_t d; uint16_t w; uint8_t b[4]; } GReg;

typedef void (*GenFn)(Cpu *);
typedef struct { uint32_t addr; GenFn fn; } FnEnt;
typedef struct { uint32_t addr; uint32_t *hook; GenFn orig; } HookEnt;   /* pc2c --hookable */
extern const FnEnt gen_table[];
extern const unsigned gen_count;
void rt_add_table(const FnEnt *t, unsigned n);     /* a translated DLL's functions */

#ifdef FGM_MB0
#define MB ((uint8_t *)0)
#else
extern uint8_t *MB;
#endif
#ifdef FGM_MEMCHK
/* test builds: every guest memory access goes through a checker */
uint8_t *rt_memchk(uint32_t a);
#define MEM(a) rt_memchk((uint32_t)(a))
#elif defined(FGM_GEN) && !defined(FGM_MB0)
/* generated functions read MB once (FGM_FN_ENTRY at the top of each): a store to guest memory
 * could otherwise be the global MB itself as far as the compiler knows, so it reloaded MB after
 * every guest store. MB is set before any game code runs and never changes. */
#define MEM(a) (mb_ + (uint32_t)(a))
#define FGM_FN_ENTRY uint8_t *const mb_ = MB; (void)mb_;
#else
#define MEM(a) (MB + (uint32_t)(a))
#endif
#ifndef FGM_FN_ENTRY
#define FGM_FN_ENTRY
#endif
/* on every backward jump of translated code (pc2c.py jump): guest memory is read again each pass */
#if defined(_MSC_VER) && !defined(__clang__)
#define FGM_LOOP_BARRIER _ReadWriteBarrier();
#else
#define FGM_LOOP_BARRIER __asm__ __volatile__("" ::: "memory");
#endif

#define R1(o)  (c->r[o])
#define R2(o)  (*(uint16_t *)(c->r + (o)))
#define R4(o)  (*(uint32_t *)(c->r + (o)))
#define R8(o)  (*(uint64_t *)(c->r + (o)))
#define R10(o) (*(double *)(c->r + (o)))
#define R16(o) (*(u128 *)(c->r + (o)))
#define M1(a)  (*(uint8_t *)MEM(a))
#define M2(a)  (*(uint16_t *)MEM(a))
#define M4(a)  (*(uint32_t *)MEM(a))
#define M8(a)  (*(uint64_t *)MEM(a))
#define M16(a) (*(u128 *)MEM(a))

static inline float F4(uint32_t b) { float f; memcpy(&f, &b, 4); return f; }
static inline double F8(uint64_t b) { double f; memcpy(&f, &b, 8); return f; }
static inline uint32_t B4(float f) { uint32_t b; memcpy(&b, &f, 4); return b; }
static inline uint64_t B8(double f) { uint64_t b; memcpy(&b, &f, 8); return b; }

static inline u128 u128_lo(uint64_t v) { u128 x = { v, 0 }; return x; }
static inline u128 u128_and(u128 a, u128 b) { u128 x = { a.lo & b.lo, a.hi & b.hi }; return x; }
static inline u128 u128_or(u128 a, u128 b) { u128 x = { a.lo | b.lo, a.hi | b.hi }; return x; }
static inline u128 u128_xor(u128 a, u128 b) { u128 x = { a.lo ^ b.lo, a.hi ^ b.hi }; return x; }
static inline u128 u128_ones(void) { u128 x = { ~0ULL, ~0ULL }; return x; }
/* whole-register shifts by a bit count (p-code INT_RIGHT/INT_LEFT on 16 bytes; >= 128 gives 0) */
static inline u128 u128_shr128(u128 a, unsigned n) {
    u128 x = { 0, 0 };
    if (n >= 128) return x;
    if (n >= 64) { x.lo = a.hi >> (n - 64); return x; }
    if (!n) return a;
    x.lo = (a.lo >> n) | (a.hi << (64 - n)); x.hi = a.hi >> n; return x;
}
static inline u128 u128_shl128(u128 a, unsigned n) {
    u128 x = { 0, 0 };
    if (n >= 128) return x;
    if (n >= 64) { x.hi = a.lo << (n - 64); return x; }
    if (!n) return a;
    x.hi = (a.hi << n) | (a.lo >> (64 - n)); x.lo = a.lo << n; return x;
}
static inline uint64_t u128_shr(u128 a, int sh) {
    if (sh == 0) return a.lo;
    if (sh < 64) return (a.lo >> sh) | (a.hi << (64 - sh));
    return a.hi >> (sh - 64);
}

#define SCARRY1(a, b)  ({ int8_t t_;  (uint8_t)__builtin_add_overflow((int8_t)(a),  (int8_t)(b),  &t_); })
#define SCARRY2(a, b)  ({ int16_t t_; (uint8_t)__builtin_add_overflow((int16_t)(a), (int16_t)(b), &t_); })
#define SCARRY4(a, b)  ({ int32_t t_; (uint8_t)__builtin_add_overflow((int32_t)(a), (int32_t)(b), &t_); })
#define SCARRY8(a, b)  ({ int64_t t_; (uint8_t)__builtin_add_overflow((int64_t)(a), (int64_t)(b), &t_); })
#define SBORROW1(a, b) ({ int8_t t_;  (uint8_t)__builtin_sub_overflow((int8_t)(a),  (int8_t)(b),  &t_); })
#define SBORROW2(a, b) ({ int16_t t_; (uint8_t)__builtin_sub_overflow((int16_t)(a), (int16_t)(b), &t_); })
#define SBORROW4(a, b) ({ int32_t t_; (uint8_t)__builtin_sub_overflow((int32_t)(a), (int32_t)(b), &t_); })
#define SBORROW8(a, b) ({ int64_t t_; (uint8_t)__builtin_sub_overflow((int64_t)(a), (int64_t)(b), &t_); })

/* p-code shifts: a shift by the width or more gives 0 (or all sign bits) */
#define SHL1(a, b) ((uint8_t)((uint64_t)(b) >= 8 ? 0 : (uint8_t)(a) << (b)))
#define SHL2(a, b) ((uint16_t)((uint64_t)(b) >= 16 ? 0 : (uint16_t)(a) << (b)))
#define SHL4(a, b) ((uint32_t)((uint64_t)(b) >= 32 ? 0 : (uint32_t)(a) << (b)))
#define SHL8(a, b) ((uint64_t)((uint64_t)(b) >= 64 ? 0 : (uint64_t)(a) << (b)))
#define SHR1(a, b) ((uint8_t)((uint64_t)(b) >= 8 ? 0 : (uint8_t)(a) >> (b)))
#define SHR2(a, b) ((uint16_t)((uint64_t)(b) >= 16 ? 0 : (uint16_t)(a) >> (b)))
#define SHR4(a, b) ((uint32_t)((uint64_t)(b) >= 32 ? 0 : (uint32_t)(a) >> (b)))
#define SHR8(a, b) ((uint64_t)((uint64_t)(b) >= 64 ? 0 : (uint64_t)(a) >> (b)))
#define SAR1(a, b) ((uint8_t)((int8_t)(a) >> ((uint64_t)(b) >= 8 ? 7 : (b))))
#define SAR2(a, b) ((uint16_t)((int16_t)(a) >> ((uint64_t)(b) >= 16 ? 15 : (b))))
#define SAR4(a, b) ((uint32_t)((int32_t)(a) >> ((uint64_t)(b) >= 32 ? 31 : (b))))
#define SAR8(a, b) ((uint64_t)((int64_t)(a) >> ((uint64_t)(b) >= 64 ? 63 : (b))))

void rt_div0(Cpu *c);
#define DIVF(name, T, S, op) static inline T name(Cpu *c, T a, T b) { \
    if (!b) { rt_div0(c); return 0; } \
    if ((S)-1 < 0 && (S)b == (S)-1) return (T)((0 op 1) ? 0 : (T)(0 - a)); \
    return (T)((S)a op (S)b); }
DIVF(DIV1, uint8_t, uint8_t, /)   DIVF(DIV2, uint16_t, uint16_t, /)
DIVF(DIV4, uint32_t, uint32_t, /) DIVF(DIV8, uint64_t, uint64_t, /)
DIVF(REM1, uint8_t, uint8_t, %)   DIVF(REM2, uint16_t, uint16_t, %)
DIVF(REM4, uint32_t, uint32_t, %) DIVF(REM8, uint64_t, uint64_t, %)
DIVF(SDIV1, uint8_t, int8_t, /)   DIVF(SDIV2, uint16_t, int16_t, /)
DIVF(SDIV4, uint32_t, int32_t, /) DIVF(SDIV8, uint64_t, int64_t, /)
DIVF(SREM1, uint8_t, int8_t, %)   DIVF(SREM2, uint16_t, int16_t, %)
DIVF(SREM4, uint32_t, int32_t, %) DIVF(SREM8, uint64_t, int64_t, %)

/* float -> int the x86 way: out of range or NaN gives the "integer indefinite" value */
static inline int64_t TRUNC8(double v) {
    return (v >= -9223372036854775808.0 && v < 9223372036854775808.0) ? (int64_t)v : INT64_MIN; }
static inline int32_t TRUNC4(double v) {
    return (v >= -2147483648.0 && v < 2147483648.0) ? (int32_t)v : INT32_MIN; }
static inline int16_t TRUNC2(double v) {
    return (v >= -32768.0 && v < 32768.0) ? (int16_t)v : INT16_MIN; }

/* round to integer in the guest's rounding mode (0 nearest-even, 1 down, 2 up, 3 toward zero) */
static inline double rt_round(unsigned rc, double v) {
    switch (rc & 3) {
    case 0: return rint(v);
    case 1: return floor(v);
    case 2: return ceil(v);
    default: return trunc(v);
    }
}

/* 80-bit x87 values in memory (fld/fstp tbyte) */
double ld80(const uint8_t *p);
void st80(uint8_t *p, double v);
#define M10(a) ld80(MEM(a))   /* read of a constant 80-bit global (fld tbyte [addr]) */

/* calls and jumps whose target is only known at run time */
void call_ind(Cpu *c, uint32_t target);
void jmp_ind(Cpu *c, uint32_t target);
/* The lookup's first probe inline at every call site: each guest call site then has its own host
 * indirect branch (one shared branch in call_ind predicted badly: 8.6% of the Quest 2 profile).
 * Anything else (a collision, an import, a table added since the hash) goes to call_ind. */
typedef struct { FnEnt *h; uint32_t mask; unsigned built_for; } RtFnHash;
extern RtFnHash *rt_cur_hash;
static inline void rt_call_ind_inline(Cpu *c, uint32_t t) {
    RtFnHash *hs = __atomic_load_n(&rt_cur_hash, __ATOMIC_ACQUIRE);
    if (__builtin_expect(hs != 0, 1)) {
        const FnEnt *e = &hs->h[((t * 2654435761u) >> 7) & hs->mask];
        if (__builtin_expect(e->addr == t && e->fn != 0, 1)) { e->fn(c); return; }
    }
    call_ind(c, t);
}
#define call_ind(c, t) rt_call_ind_inline(c, t)
#define jmp_ind(c, t) rt_call_ind_inline(c, t)
void rt_unsup(Cpu *c, uint32_t addr);
/* Trace builds call rt_trace before every guest instruction (used to find the first
 * instruction where the translated code and the original disagree). */
#ifdef FGM_TRACE
void rt_trace(Cpu *c, uint32_t addr);
#define TR(a) rt_trace(c, a)
#elif defined(FGM_WHERE)
/* host builds: where each guest thread is (stall watchdog), plus up to two code watchpoints
 * (FGM_WATCH=addr,addr) that log when that guest instruction runs */
extern uint32_t rt_watch0, rt_watch1;
void rt_watch_hit(Cpu *c, uint32_t a);
extern uint8_t *rt_cov;          /* FGM_COVERAGE: byte per guest address, 1 = has run */
void rt_cov_hit(Cpu *c, uint32_t a);
#define TR(a) do { c->pc = (a); if ((a) == rt_watch0 || (a) == rt_watch1) rt_watch_hit(c, (a)); \
                   if (rt_cov && (a) < 0x1400000u && !rt_cov[a]) rt_cov_hit(c, (a)); } while (0)
#else
#define TR(a) ((void)0)
#endif
/* Checking builds: after a call, the return address the callee popped (left in EIP, 0x284)
 * must be the instruction after the call. Anything else is a function that "returns" to
 * somewhere else on purpose, which plain C calls cannot express. */
void rt_badret(Cpu *c, uint32_t expected);
#ifdef FGM_RETCHK
#define RETCHK(a) do { if (R4(0x284) != (a)) rt_badret(c, a); } while (0)
#define RETADDR(v) (R4(0x284) = (v))
#else
#define RETCHK(a) ((void)0)
#define RETADDR(v) ((void)0)      /* pc2c --lean: the popped return address, only RETCHK reads it */
#endif
#define UNSUP(c, a) rt_unsup(c, a)

/* instructions Ghidra leaves as named operations */
uint64_t co_rdtsc(Cpu *c);
uint32_t co_swi(Cpu *c, uint32_t at, uint8_t n);
uint32_t co_in(Cpu *c, uint16_t port);
void co_out(Cpu *c, uint16_t port, uint32_t v);
uint32_t rt_cpuid(Cpu *c, uint32_t leaf);
#define co_cpuid(c, l) rt_cpuid(c, l)
#define co_cpuid_basic_info(c, l) rt_cpuid(c, l)
#define co_cpuid_Version_info(c, l) rt_cpuid(c, l)
#define co_cpuid_cache_tlb_info(c, l) rt_cpuid(c, l)
#define co_cpuid_serial_info(c, l) rt_cpuid(c, l)
#define co_cpuid_Deterministic_Cache_Parameters_info(c, l) rt_cpuid(c, l)
#define co_cpuid_MONITOR_MWAIT_Features_info(c, l) rt_cpuid(c, l)
#define co_cpuid_Thermal_Power_Management_info(c, l) rt_cpuid(c, l)
#define co_cpuid_Extended_Feature_Enumeration_info(c, l) rt_cpuid(c, l)
#define co_cpuid_Direct_Cache_Access_info(c, l) rt_cpuid(c, l)
#define co_cpuid_Architectural_Performance_Monitoring_info(c, l) rt_cpuid(c, l)
#define co_cpuid_Extended_Topology_info(c, l) rt_cpuid(c, l)
#define co_cpuid_Processor_Extended_States_info(c, l) rt_cpuid(c, l)
#define co_cpuid_Quality_of_Service_info(c, l) rt_cpuid(c, l)
#define co_cpuid_brand_part1_info(c, l) rt_cpuid(c, l)
#define co_cpuid_brand_part2_info(c, l) rt_cpuid(c, l)
#define co_cpuid_brand_part3_info(c, l) rt_cpuid(c, l)

static inline void u128_f(u128 a, float f[4]) { memcpy(f, &a, 16); }
static inline u128 f_u128(const float f[4]) { u128 x; memcpy(&x, f, 16); return x; }
static inline uint32_t co_movmskps(Cpu *c, uint32_t old, u128 a) {
    (void)c; (void)old;
    return (uint32_t)(((a.lo >> 31) & 1) | ((a.lo >> 62) & 2) | ((a.hi >> 29) & 4) | ((a.hi >> 60) & 8)); }
/* MAXPS/MINPS: if either is NaN or both are zero, the second operand is returned */
static inline u128 co_maxps(Cpu *c, u128 a, u128 b) {
    float x[4], y[4]; (void)c; u128_f(a, x); u128_f(b, y);
    for (int i = 0; i < 4; i++) x[i] = x[i] > y[i] ? x[i] : y[i];
    return f_u128(x); }
static inline u128 co_minps(Cpu *c, u128 a, u128 b) {
    float x[4], y[4]; (void)c; u128_f(a, x); u128_f(b, y);
    for (int i = 0; i < 4; i++) x[i] = x[i] < y[i] ? x[i] : y[i];
    return f_u128(x); }
/* RSQRT/RCP are approximations on a real CPU (12 bits); see rt.c */
float rt_rsqrt(float v);
float rt_rcp(float v);
static inline u128 co_rsqrtss(Cpu *c, u128 a, u128 b) {
    float x[4], y[4]; (void)c; u128_f(a, x); u128_f(b, y); x[0] = rt_rsqrt(y[0]); return f_u128(x); }
static inline u128 co_rsqrtps(Cpu *c, u128 a, u128 b) {
    float y[4]; (void)c; (void)a; u128_f(b, y);
    for (int i = 0; i < 4; i++) y[i] = rt_rsqrt(y[i]);
    return f_u128(y); }
static inline u128 co_rcpps(Cpu *c, u128 a, u128 b) {
    float y[4]; (void)c; (void)a; u128_f(b, y);
    for (int i = 0; i < 4; i++) y[i] = rt_rcp(y[i]);
    return f_u128(y); }
static inline u128 co_paddusw(Cpu *c, u128 a, u128 b) {
    uint16_t x[8], y[8]; u128 r; (void)c; memcpy(x, &a, 16); memcpy(y, &b, 16);
    for (int i = 0; i < 8; i++) { uint32_t s = (uint32_t)x[i] + y[i]; x[i] = s > 0xffff ? 0xffff : (uint16_t)s; }
    memcpy(&r, x, 16); return r; }
static inline u128 co_packssdw(Cpu *c, u128 a, u128 b) {
    int32_t x[8]; int16_t o[8]; u128 r; (void)c; memcpy(x, &a, 16); memcpy(x + 4, &b, 16);
    for (int i = 0; i < 8; i++) o[i] = x[i] > 32767 ? 32767 : x[i] < -32768 ? -32768 : (int16_t)x[i];
    memcpy(&r, o, 16); return r; }
/* PMADDWD / PSRAW / PACKSSWB, XMM (u128) and MMX (uint64_t) forms (L4D2: gameui, mss32) */
static inline u128 rt_pmaddwd128(u128 a, u128 b) {
    int16_t x[8], y[8]; int32_t o[4]; u128 r; memcpy(x, &a, 16); memcpy(y, &b, 16);
    for (int i = 0; i < 4; i++) o[i] = (int32_t)((uint32_t)(x[2 * i] * y[2 * i]) + (uint32_t)(x[2 * i + 1] * y[2 * i + 1]));
    memcpy(&r, o, 16); return r; }
static inline uint64_t rt_pmaddwd64(uint64_t a, uint64_t b) {
    int16_t x[4], y[4]; int32_t o[2]; uint64_t r; memcpy(x, &a, 8); memcpy(y, &b, 8);
    for (int i = 0; i < 2; i++) o[i] = (int32_t)((uint32_t)(x[2 * i] * y[2 * i]) + (uint32_t)(x[2 * i + 1] * y[2 * i + 1]));
    memcpy(&r, o, 8); return r; }
static inline u128 rt_psraw128(u128 a, uint64_t n) {
    int16_t x[8]; u128 r; if (n > 15) n = 15; memcpy(x, &a, 16);
    for (int i = 0; i < 8; i++) x[i] = (int16_t)(x[i] >> n);
    memcpy(&r, x, 16); return r; }
static inline uint64_t rt_psraw64(uint64_t a, uint64_t n) {
    int16_t x[4]; if (n > 15) n = 15; memcpy(x, &a, 8);
    for (int i = 0; i < 4; i++) x[i] = (int16_t)(x[i] >> n);
    memcpy(&a, x, 8); return a; }
static inline u128 rt_packsswb128(u128 a, u128 b) {
    int16_t x[16]; int8_t o[16]; u128 r; memcpy(x, &a, 16); memcpy(x + 8, &b, 16);
    for (int i = 0; i < 16; i++) o[i] = x[i] > 127 ? 127 : x[i] < -128 ? -128 : (int8_t)x[i];
    memcpy(&r, o, 16); return r; }
static inline uint64_t rt_packsswb64(uint64_t a, uint64_t b) {
    int16_t x[8]; int8_t o[8]; uint64_t r; memcpy(x, &a, 8); memcpy(x + 4, &b, 8);
    for (int i = 0; i < 8; i++) o[i] = x[i] > 127 ? 127 : x[i] < -128 ? -128 : (int8_t)x[i];
    memcpy(&r, o, 8); return r; }
/* ucrtbase / vcruntime140 (the mod's own runtime) */
static inline u128 co_pshuflw(Cpu *c, u128 d, u128 s, uint64_t imm) {
    uint16_t x[8], o[8]; u128 r; (void)c; (void)d; memcpy(x, &s, 16); memcpy(o, x, 16);
    for (int i = 0; i < 4; i++) o[i] = x[(imm >> (2 * i)) & 3];
    memcpy(&r, o, 16); return r; }
static inline uint32_t co_movmskpd(Cpu *c, uint32_t old, u128 a) {
    (void)c; (void)old; return (uint32_t)(((a.lo >> 63) & 1) | ((a.hi >> 62) & 2)); }
/* system instructions that only show up in bytes Ghidra decoded from data (msvcp140/ucrtbase
 * entries found through data pointers): flat segments, no descriptor tables */
#define co_segment(c, seg, off) ((void)(seg), (uint32_t)(off))
#define co_GlobalDescriptorTableRegister(c, x) ((void)(x))
/* FFREE: the tag word is not modelled (every register reads as valid) */
#define co_ffree(c, x) ((void)(x), (uint16_t)0)
/* PCMPISTRI (SSE4.2): the CPUID we report has no SSE4.2, so ucrtbase should never take these
 * paths; this is still the full index result (flags are not produced) */
static inline uint32_t co_pcmpistri(Cpu *c, u128 a, u128 b, uint64_t imm) {
    (void)c;
    int words = imm & 1, sgn = (imm >> 1) & 1, agg = (imm >> 2) & 3, pol = (imm >> 4) & 3, msb = (imm >> 6) & 1;
    int n = words ? 8 : 16, la = n, lb = n;
    int32_t A[16], B[16]; uint8_t ab[16], bb[16]; memcpy(ab, &a, 16); memcpy(bb, &b, 16);
    for (int i = 0; i < n; i++) {
        if (words) { uint16_t x, y; memcpy(&x, ab + 2 * i, 2); memcpy(&y, bb + 2 * i, 2);
                     A[i] = sgn ? (int16_t)x : x; B[i] = sgn ? (int16_t)y : y; }
        else { A[i] = sgn ? (int8_t)ab[i] : ab[i]; B[i] = sgn ? (int8_t)bb[i] : bb[i]; }
    }
    for (int i = 0; i < n; i++) if (!A[i]) { la = i; break; }
    for (int i = 0; i < n; i++) if (!B[i]) { lb = i; break; }
    uint32_t res = 0;
    for (int j = 0; j < n; j++) {
        int bit = 0;
        if (agg == 0) { if (j < lb) for (int i = 0; i < la; i++) if (A[i] == B[j]) { bit = 1; break; } }
        else if (agg == 1) { if (j < lb) for (int i = 0; i + 1 < la; i += 2) if (B[j] >= A[i] && B[j] <= A[i + 1]) { bit = 1; break; } }
        else if (agg == 2) { bit = (j < la && j < lb) ? A[j] == B[j] : (j >= la && j >= lb); }
        else { bit = 1; for (int i = 0; i < la && j + i < n; i++) {
                   if (j + i >= lb) break;
                   if (A[i] != B[j + i]) { bit = 0; break; } } }
        if (pol & 1) bit = (pol & 2) ? (j < lb ? !bit : bit) : !bit;
        res |= (uint32_t)bit << j;
    }
    if (!res) return (uint32_t)n;
    return msb ? (uint32_t)(31 - __builtin_clz(res)) : (uint32_t)__builtin_ctz(res);
}
#define co_pmaddwd(c, a, b) _Generic((a), u128: rt_pmaddwd128, default: rt_pmaddwd64)((a), (b))
#define co_psraw(c, a, n) _Generic((a), u128: rt_psraw128, default: rt_psraw64)((a), RT_LO64(n))
#define co_packsswb(c, a, b) _Generic((a), u128: rt_packsswb128, default: rt_packsswb64)((a), (b))
static inline double co_fcos(Cpu *c, double v) { (void)c; return cos(v); }
/* x87 transcendental helpers as Ghidra splits them (FYL2X = ST1 * log2(ST0), etc.) */
static inline double co_fsin(Cpu *c, double v) { (void)c; return sin(v); }
static inline double co_log2(Cpu *c, double v) { (void)c; return log2(v); }
static inline double co_f2xm1(Cpu *c, double v) { (void)c; return exp2(v) - 1.0; }
static inline double co_fscale(Cpu *c, double st0, double st1) { (void)c; return ldexp(st0, (int)trunc(st1)); }
static inline double co_fpatan(Cpu *c, double st1, double st0) { (void)c; return atan2(st1, st0); }
static inline u128 co_rcpss(Cpu *c, u128 a, u128 b) {
    float x[4], y[4]; (void)c; u128_f(a, x); u128_f(b, y); x[0] = rt_rcp(y[0]); return f_u128(x); }
/* 16-bit lane ops (Bink's MMX/SSE2 video code); N lanes = 4 (MMX, _64) or 8 (XMM) */
#define RT_W16(name, T, N, expr) \
    static inline T name(Cpu *c, T a, T b) { int16_t x[N], y[N]; T r; (void)c; memcpy(x, &a, sizeof a); memcpy(y, &b, sizeof b); \
        for (int i = 0; i < N; i++) { int32_t X = x[i], Y = y[i]; uint32_t UX = (uint16_t)x[i], UY = (uint16_t)y[i]; (void)X; (void)Y; (void)UX; (void)UY; x[i] = (int16_t)(expr); } \
        memcpy(&r, x, sizeof r); return r; }
#define RT_SAT_S(v) ((v) > 32767 ? 32767 : (v) < -32768 ? -32768 : (v))
RT_W16(co_paddsw_64, uint64_t, 4, RT_SAT_S(X + Y))
RT_W16(co_paddsw, u128, 8, RT_SAT_S(X + Y))
RT_W16(co_psubusw_64, uint64_t, 4, UX > UY ? UX - UY : 0)
RT_W16(co_psubusw, u128, 8, UX > UY ? UX - UY : 0)
RT_W16(co_pmulhw_64, uint64_t, 4, (X * Y) >> 16)
RT_W16(co_pmulhw, u128, 8, (X * Y) >> 16)
static inline uint64_t co_psllw_64(Cpu *c, uint64_t a, uint64_t n) {
    uint16_t x[4]; (void)c; if (n > 15) return 0; memcpy(x, &a, 8);
    for (int i = 0; i < 4; i++) x[i] = (uint16_t)(x[i] << n); memcpy(&a, x, 8); return a; }
static inline u128 co_psllw(Cpu *c, u128 a, uint64_t n) {
    uint16_t x[8]; u128 r; (void)c; memset(&r, 0, sizeof r); if (n > 15) return r; memcpy(x, &a, 16);
    for (int i = 0; i < 8; i++) x[i] = (uint16_t)(x[i] << n); memcpy(&r, x, 16); return r; }
/* LOCK prefix: Ghidra brackets the locked instruction with LOCK/UNLOCK; one global lock makes it atomic
   against other locked instructions (guest threads are real host threads) */
void rt_lock(void);
void rt_unlock(void);
#define co_LOCK(c) rt_lock()
#define co_UNLOCK(c) rt_unlock()
/* LOCKed instructions as host atomics (pc2c --lean). x86 also allows them on unaligned addresses,
 * which ARM atomics fault on: those take the lock (every access to such a word does, so they
 * still exclude each other). p = host pointer; guest and host alignment agree. */
#define RT_AT_ODD(p, n) __builtin_expect(((uintptr_t)(p) & ((n) - 1)) != 0, 0)
#define RT_AT(n, T) \
static inline T rt_at_xadd##n(void *p, T v) { \
    if (RT_AT_ODD(p, n)) { T o, w; rt_lock(); memcpy(&o, p, n); w = (T)(o + v); memcpy(p, &w, n); rt_unlock(); return o; } \
    return __atomic_fetch_add((T *)p, v, __ATOMIC_SEQ_CST); } \
static inline T rt_at_xchg##n(void *p, T v) { \
    if (RT_AT_ODD(p, n)) { T o; rt_lock(); memcpy(&o, p, n); memcpy(p, &v, n); rt_unlock(); return o; } \
    return __atomic_exchange_n((T *)p, v, __ATOMIC_SEQ_CST); } \
static inline T rt_at_and##n(void *p, T v) { \
    if (RT_AT_ODD(p, n)) { T o, w; rt_lock(); memcpy(&o, p, n); w = (T)(o & v); memcpy(p, &w, n); rt_unlock(); return o; } \
    return __atomic_fetch_and((T *)p, v, __ATOMIC_SEQ_CST); } \
static inline T rt_at_or##n(void *p, T v) { \
    if (RT_AT_ODD(p, n)) { T o, w; rt_lock(); memcpy(&o, p, n); w = (T)(o | v); memcpy(p, &w, n); rt_unlock(); return o; } \
    return __atomic_fetch_or((T *)p, v, __ATOMIC_SEQ_CST); } \
static inline T rt_at_xor##n(void *p, T v) { \
    if (RT_AT_ODD(p, n)) { T o, w; rt_lock(); memcpy(&o, p, n); w = (T)(o ^ v); memcpy(p, &w, n); rt_unlock(); return o; } \
    return __atomic_fetch_xor((T *)p, v, __ATOMIC_SEQ_CST); } \
static inline T rt_at_cas##n(void *p, T want, T v) { \
    if (RT_AT_ODD(p, n)) { T o; rt_lock(); memcpy(&o, p, n); if (o == want) memcpy(p, &v, n); rt_unlock(); return o; } \
    __atomic_compare_exchange_n((T *)p, &want, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); return want; }
RT_AT(1, uint8_t) RT_AT(2, uint16_t) RT_AT(4, uint32_t) RT_AT(8, uint64_t)
/* SSE2/SSE4.1 ops Ghidra leaves as CALLOTHER (L4D2VR's DXVK). Form is (dst, src); a memory
   source may come as a narrower integer, so take its low bits with RT_LO64. */
static inline uint64_t rt_lo_u128(u128 x) { return x.lo; }
static inline uint64_t rt_lo_int(uint64_t x) { return x; }
#define RT_LO64(x) _Generic((x), u128: rt_lo_u128, default: rt_lo_int)(x)
/* SSE4.1 ROUNDSD / ROUNDSS: only the low element of dst changes. imm bit 2 = the current mode (MXCSR),
 * else bits 0-1: nearest even, down, up, toward zero. */
static inline double rt_round_imm(double v, uint64_t imm) {
    if (imm & 4) return rint(v);
    switch (imm & 3) { case 0: return rint(v); case 1: return floor(v); case 2: return ceil(v); default: return trunc(v); } }
static inline u128 rt_roundsd(u128 a, uint64_t b, uint64_t imm) { double v; memcpy(&v, &b, 8); v = rt_round_imm(v, imm); memcpy(&a.lo, &v, 8); return a; }
static inline u128 rt_roundss(u128 a, uint64_t b, uint64_t imm) { uint32_t w = (uint32_t)b; float v; memcpy(&v, &w, 4);
    v = (float)rt_round_imm(v, imm); memcpy(&a.lo, &v, 4); return a; }
#define co_roundsd(c, a, b, n) ({ __typeof__(b) b_ = (b); rt_roundsd((a), RT_LO64(b_), (n)); })
#define co_roundss(c, a, b, n) ({ __typeof__(b) b_ = (b); rt_roundss((a), RT_LO64(b_), (n)); })
static inline double co_fptan(Cpu *c, double v) { (void)c; return tan(v); }   /* FPTAN then pushes 1.0 (p-code does that part) */
static inline u128 rt_divps(u128 a, u128 b) { float x[4], y[4]; u128_f(a, x); u128_f(b, y); for (int i = 0; i < 4; i++) x[i] /= y[i]; return f_u128(x); }
static inline u128 rt_sqrtps(u128 b) { float y[4]; u128_f(b, y); for (int i = 0; i < 4; i++) y[i] = sqrtf(y[i]); return f_u128(y); }
static inline u128 rt_divpd(u128 a, u128 b) { double x[2], y[2]; u128 r; memcpy(x, &a, 16); memcpy(y, &b, 16); x[0] /= y[0]; x[1] /= y[1]; memcpy(&r, x, 16); return r; }
static inline u128 rt_pmulld(u128 a, u128 b) { uint32_t x[4], y[4]; u128 r; memcpy(x, &a, 16); memcpy(y, &b, 16); for (int i = 0; i < 4; i++) x[i] *= y[i]; memcpy(&r, x, 16); return r; }
static inline u128 rt_pmovzxbd(uint64_t s) { uint32_t o[4]; u128 r; for (int i = 0; i < 4; i++) o[i] = (uint8_t)(s >> (8 * i)); memcpy(&r, o, 16); return r; }
static inline u128 rt_pmovzxwd(uint64_t s) { uint32_t o[4]; u128 r; for (int i = 0; i < 4; i++) o[i] = (uint16_t)(s >> (16 * i)); memcpy(&r, o, 16); return r; }
#define co_divps(c, a, b) rt_divps(a, b)
#define co_divpd(c, a, b) rt_divpd(a, b)
#define co_sqrtps(c, a, b) rt_sqrtps(b)
#define co_pmulld(c, a, b) rt_pmulld(a, b)
#define co_pmovzxbd(c, a, b) ({ __typeof__(b) b_ = (b); rt_pmovzxbd(RT_LO64(b_)); })
#define co_pmovzxwd(c, a, b) ({ __typeof__(b) b_ = (b); rt_pmovzxwd(RT_LO64(b_)); })
/* XGETBV(1) and AVX-512 converts: rt_cpuid reports no AVX, so these paths only exist in the
   CRT's feature-dispatched code; reaching one is a bug worth seeing. */
void rt_unreached_op(Cpu *c, const char *op);
#define co_xinuse(c, ...) (rt_unreached_op(c, "xgetbv"), (uint64_t)0)
#define RT_AVX512_STUB(n) (rt_unreached_op(c, #n), 0)
#define co_vcvtqq2pd_avx512vl(c, ...) ({ u128 z_ = {0}; rt_unreached_op(c, "vcvtqq2pd"); z_; })
#define co_vcvtuqq2pd_avx512vl(c, ...) ({ u128 z_ = {0}; rt_unreached_op(c, "vcvtuqq2pd"); z_; })
#define co_vcvttpd2qq_avx512vl(c, ...) ({ u128 z_ = {0}; rt_unreached_op(c, "vcvttpd2qq"); z_; })
#define co_vcvttpd2uqq_avx512vl(c, ...) ({ u128 z_ = {0}; rt_unreached_op(c, "vcvttpd2uqq"); z_; })
#define co_vcvttps2qq_avx512vl(c, ...) ({ u128 z_ = {0}; rt_unreached_op(c, "vcvttps2qq"); z_; })
#define co_vcvttps2uqq_avx512vl(c, ...) ({ u128 z_ = {0}; rt_unreached_op(c, "vcvttps2uqq"); z_; })
#define co_vcvttsd2usi_avx512f(c, ...) (rt_unreached_op(c, "vcvttsd2usi"), 0u)
#define co_vcvttss2usi_avx512f(c, ...) (rt_unreached_op(c, "vcvttss2usi"), 0u)
/* MMX (64-bit) form: two int32 from each operand -> four saturated int16 */
static inline uint64_t co_packssdw_64(Cpu *c, uint64_t a, uint64_t b) {
    int32_t x[4]; int16_t o[4]; uint64_t r; (void)c; memcpy(x, &a, 8); memcpy(x + 2, &b, 8);
    for (int i = 0; i < 4; i++) o[i] = x[i] > 32767 ? 32767 : x[i] < -32768 ? -32768 : (int16_t)x[i];
    memcpy(&r, o, 8); return r; }
