/* FGM_PROFILE=start_s,seconds (PC only): a sampling profiler that works in the -Fast build (no
 * FGM_WHERE). From start_s on, every ~1 ms it suspends each other thread of the process, reads
 * its instruction pointer and resumes it. The samples go to E:/fgm/profile.txt as
 * "<host thread id> <offset from the exe's image base>"; tools/profile.py turns the offsets into
 * function names (nm) and prints where each thread spends its time. */
#ifdef _WIN32
#include <windows.h>
#include <tlhelp32.h>
#include <mmsystem.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include "host.h"

static int p_start, p_secs;

static DWORD WINAPI prof_thread(void *arg) {
    (void)arg;
    Sleep((DWORD)p_start * 1000);
    FILE *f = fopen("E:/fgm/profile.txt", "w");
    if (!f) { host_log("profile: cannot write E:/fgm/profile.txt"); return 0; }
    uintptr_t base = (uintptr_t)GetModuleHandleW(0);
    DWORD me = GetCurrentThreadId(), pid = GetCurrentProcessId();
    timeBeginPeriod(1);
    host_log("profile: sampling for %d s", p_secs);
    ULONGLONG end = GetTickCount64() + (ULONGLONG)p_secs * 1000; long n = 0;
    while (GetTickCount64() < end) {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        THREADENTRY32 te = { sizeof te };
        for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
            if (te.th32OwnerProcessID != pid || te.th32ThreadID == me) continue;
            HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, te.th32ThreadID);
            if (!h) continue;
            if (SuspendThread(h) != (DWORD)-1) {
                CONTEXT ctx; ctx.ContextFlags = CONTEXT_CONTROL;
                if (GetThreadContext(h, &ctx)) { fprintf(f, "%lu %llx\n", te.th32ThreadID, (unsigned long long)(ctx.Rip - base)); n++; }
                ResumeThread(h);
            }
            CloseHandle(h);
        }
        CloseHandle(snap);
        Sleep(1);
    }
    fclose(f);
    host_log("profile: %ld samples written to E:/fgm/profile.txt", n);
    return 0;
}

void profiler_start(void) {
    const char *e = getenv("FGM_PROFILE");
    if (!e) return;
    p_start = atoi(e); p_secs = 20;
    const char *c = strchr(e, ','); if (c) p_secs = atoi(c + 1);
    CreateThread(0, 0, prof_thread, 0, 0, 0);
}
#else
void profiler_start(void) {}
#endif
