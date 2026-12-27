/* Windows structured exception dispatch for guest code.
 * The game installs handlers in the FS:[0] chain and raises exceptions on purpose (INT3 in
 * 0x4d9110, a debug-register helper whose handler 0x42c230 resumes after the INT3).
 * dispatch_exception() does what the Windows user-mode dispatcher does: builds an
 * EXCEPTION_RECORD and a CONTEXT on the guest stack, calls each handler in the chain, and on
 * "continue execution" loads the (possibly edited) CONTEXT back and resumes at its Eip. */
#include "shim.h"

/* CONTEXT (i386) offsets */
enum {
    CX_FLAGS = 0x00, CX_DR0 = 0x04, CX_DR7 = 0x18, CX_EDI = 0x9c, CX_ESI = 0xa0, CX_EBX = 0xa4,
    CX_EDX = 0xa8, CX_ECX = 0xac, CX_EAX = 0xb0, CX_EBP = 0xb4, CX_EIP = 0xb8, CX_CS = 0xbc,
    CX_EFLAGS = 0xc0, CX_ESP = 0xc4, CX_SS = 0xc8, CX_SIZE = 0x2cc
};
static const int cx_reg[8] = { CX_EAX, CX_ECX, CX_EDX, CX_EBX, CX_ESP, CX_EBP, CX_ESI, CX_EDI };

/* debug registers are per thread; the game reads and writes them through the CONTEXT */
static __thread uint32_t dr[8];

static uint32_t eflags_of(Cpu *c) {
    return 0x202u | R1(0x200) | R1(0x202) << 2 | R1(0x204) << 4 | R1(0x206) << 6 | R1(0x207) << 7 |
           R1(0x20a) << 10 | R1(0x20b) << 11;
}

/* Returns the address to resume at. On return the guest registers hold the CONTEXT's values. */
uint32_t dispatch_exception(Cpu *c, uint32_t code, uint32_t addr, uint32_t eip, uint32_t nparams, const uint32_t *params) {
    uint32_t esp0 = R4(0x10);
    uint32_t ctx = (esp0 - 0x800) & ~15u;
    uint32_t rec = ctx - 0x60;
    memset(GP(rec), 0, 0x50);
    M4(rec) = code; M4(rec + 4) = 0; M4(rec + 8) = 0; M4(rec + 12) = addr; M4(rec + 16) = nparams;
    for (uint32_t i = 0; i < nparams && i < 15; i++) M4(rec + 20 + 4 * i) = params[i];
    memset(GP(ctx), 0, CX_SIZE);
    M4(ctx + CX_FLAGS) = 0x1003f;                         /* CONTEXT_ALL incl. debug registers */
    for (int i = 0; i < 4; i++) M4(ctx + CX_DR0 + 4 * i) = dr[i];
    M4(ctx + 0x14) = dr[6]; M4(ctx + CX_DR7) = dr[7];
    for (int i = 0; i < 8; i++) M4(ctx + cx_reg[i]) = R4(i * 4);
    M4(ctx + CX_EIP) = eip; M4(ctx + CX_EFLAGS) = eflags_of(c); M4(ctx + CX_CS) = 0x23; M4(ctx + CX_SS) = 0x2b;
    R4(0x10) = rec - 0x20;                                /* handlers run below the records */

    uint32_t teb = R4(0x110);
    for (uint32_t frame = M4(teb); frame != 0xffffffffu && frame; frame = M4(frame)) {
        uint32_t handler = M4(frame + 4);
        uint32_t disp = R4(0x10) - 4;
        uint32_t r = guest_call(c, handler, 4, rec, frame, ctx, disp);
        if (r == 0) {                                     /* ExceptionContinueExecution */
            for (int i = 0; i < 4; i++) dr[i] = M4(ctx + CX_DR0 + 4 * i);
            dr[6] = M4(ctx + 0x14); dr[7] = M4(ctx + CX_DR7);
            for (int i = 0; i < 8; i++) R4(i * 4) = M4(ctx + cx_reg[i]);
            uint32_t fl = M4(ctx + CX_EFLAGS);
            R1(0x200) = fl & 1; R1(0x202) = fl >> 2 & 1; R1(0x204) = fl >> 4 & 1; R1(0x206) = fl >> 6 & 1;
            R1(0x207) = fl >> 7 & 1; R1(0x20a) = fl >> 10 & 1; R1(0x20b) = fl >> 11 & 1;
            return M4(ctx + CX_EIP);
        }
        if (r != 1) host_fatal("exception %08x: handler %08x returned %u (nested/collided unwind not supported)", code, handler, r);
    }
    host_fatal("unhandled guest exception %08x at %08x", code, addr);
    return 0;
}

/* INT n from translated code. The generated code then "calls" the returned address and returns
 * from the current function, so the resume address must be a function entry whose code
 * finishes the interrupted function's epilogue (true for the game's 0x4d9110 -> 0x4d9170). */
static uint32_t swi(Cpu *c, uint32_t at, uint8_t n) {
    if (n != 3) host_fatal("guest INT %u at %08x", n, at);
    /* Windows reports a breakpoint at the INT3 itself, and handlers that resume add 1 */
    uint32_t zero = 0;
    uint32_t eip = dispatch_exception(c, 0x80000003u, at, at, 1, &zero);
    return eip;
}

extern uint32_t (*rt_swi_hook)(Cpu *c, uint32_t at, uint8_t n);
void seh_install(void) { rt_swi_hook = swi; }
