/* Windows calls that engines (Unreal, Unity) make: fibers, threads, processors, timers, device and security queries.
   Where this Mac has no such thing the call fails with the Windows code for that; it does not pretend to succeed. */
#include "w64.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <strings.h>
#include <mach/mach.h>
#include <sys/sysctl.h>
#define K(n, r, ...) W64(KERNEL32, n, r, __VA_ARGS__)
#define H WINAPI64
#ifdef DAISY_W32
static void err(uint32_t e) { *(uint32_t *)(w64_teb() + 0x34) = e; }   /* a 32-bit program's TEB keeps it at 0x34 */
#else
static void err(uint32_t e) { *(uint32_t *)(w64_teb() + 0x68) = e; }
#endif
void *w64_native_fn(const char *, const char *); void w64_tend(uint32_t); uint64_t w64_thread(void *, void *, uint32_t *, uint64_t); uint32_t w64_wait1(void *, uint32_t);
#define FAIL(D, n, e) W64(D, n, uint64_t, void) { err(e); return 0; }
#define RET(D, n, v) W64(D, n, uint64_t, void) { return v; }
static int wl(const uint16_t *s) { int n = 0; while (s[n]) n++; return n; }
/* ---- fibers: each has its own stack; the switch saves what a Windows call must keep */
typedef struct fib { void *sp, *base, *lo, *hi; H void (*f)(void *); void *arg; uint64_t seh; } fib;
void w64_fib_switch(void **save, void *to);
#if W64_LIFTED
/* a fiber is a saved register file of the program's (w64/a64glue.c): the switch swaps it, no host stack changes */
void a64_fiber_switch(void **save, void *to); void *a64_fiber_new(uint64_t top, uint64_t fn, uint64_t arg);
#define w64_fib_switch(save, to) a64_fiber_switch((save), (to))
#elif defined(__aarch64__)
/* a .NET program on arm64: the callee-saved registers (x19-x30, d8-d15) and sp, as the arm64 convention asks */
__asm__(".text\n.globl _w64_fib_switch\n.p2align 2\n_w64_fib_switch:\n"
    " sub sp, sp, #160\n stp x19, x20, [sp]\n stp x21, x22, [sp, #16]\n stp x23, x24, [sp, #32]\n stp x25, x26, [sp, #48]\n"
    " stp x27, x28, [sp, #64]\n stp x29, x30, [sp, #80]\n stp d8, d9, [sp, #96]\n stp d10, d11, [sp, #112]\n stp d12, d13, [sp, #128]\n"
    " stp d14, d15, [sp, #144]\n mov x9, sp\n str x9, [x0]\n mov sp, x1\n"
    " ldp x19, x20, [sp]\n ldp x21, x22, [sp, #16]\n ldp x23, x24, [sp, #32]\n ldp x25, x26, [sp, #48]\n ldp x27, x28, [sp, #64]\n"
    " ldp x29, x30, [sp, #80]\n ldp d8, d9, [sp, #96]\n ldp d10, d11, [sp, #112]\n ldp d12, d13, [sp, #128]\n ldp d14, d15, [sp, #144]\n"
    " add sp, sp, #160\n ret\n");
#else
__asm__(".text\n.globl _w64_fib_switch\n_w64_fib_switch:\n push %rbp\n push %rbx\n push %r12\n push %r13\n push %r14\n push %r15\n sub $8,%rsp\n stmxcsr (%rsp)\n fnstcw 4(%rsp)\n mov %rsp,(%rdi)\n mov %rsi,%rsp\n ldmxcsr (%rsp)\n fldcw 4(%rsp)\n add $8,%rsp\n pop %r15\n pop %r14\n pop %r13\n pop %r12\n pop %rbx\n pop %rbp\n ret\n");
#endif
#define CURF (*(fib **)(w64_teb() + 0x20))
static void fenter(void) { fib *f = CURF; f->f(f->arg); w64_tend(0); pthread_exit(0); }
K(ConvertThreadToFiber, void *, void *a) { fib *f = calloc(1, sizeof *f); f->arg = a; uint8_t *t = w64_teb(); memcpy(&f->hi, t + 8, 8); memcpy(&f->lo, t + 16, 8); CURF = f; return f; }
K(ConvertThreadToFiberEx, void *, void *a, uint32_t x) { return w_KERNEL32_ConvertThreadToFiber(a); }
K(ConvertFiberToThread, int, void) { free(CURF); CURF = 0; return 1; }
K(CreateFiber, void *, uint64_t n, void *fn, void *a) { if (n < 1 << 18) n = 1 << 18; n = (n + 0xffff) & ~0xffffull; fib *f = calloc(1, sizeof *f); if (posix_memalign(&f->base, 16384, n)) { free(f); err(8); return 0; } f->lo = f->base; f->hi = (char *)f->base + n; f->f = fn; f->arg = a; /* 11 slots, not 10: fenter must start with rsp = 8 mod 16 as after a call, or the first aligned spill faults (movaps in SwitchToFiber) */ uint64_t *s = (uint64_t *)f->hi - 11; memset(s, 0, 88); uint32_t mx = 0x1f80; uint16_t cw = 0x37f; memcpy(s, &mx, 4); memcpy((char *)s + 4, &cw, 2); s[7] = (uint64_t)fenter; f->sp = s;
#if W64_LIFTED
    f->sp = a64_fiber_new((uint64_t)f->hi, (uint64_t)fn, (uint64_t)a);
#elif defined(__aarch64__)   /* the frame w64_fib_switch restores: x30 (slot 11) = fenter, every other register 0 */
    { uint64_t *q = (uint64_t *)(((uintptr_t)f->hi - 160) & ~(uintptr_t)15); memset(q, 0, 160); q[11] = (uint64_t)(uintptr_t)fenter; f->sp = q; }
#endif
    return f; }
K(CreateFiberEx, void *, uint64_t c, uint64_t n, uint32_t fl, void *fn, void *a) { return w_KERNEL32_CreateFiber(n ? n : c, fn, a); }
K(DeleteFiber, void, fib *f) { if (f == CURF) { w64_tend(0); pthread_exit(0); } free(f->base); free(f); }
K(SwitchToFiber, void, fib *f) { fib *c = CURF; if (c == f) return; CURF = f; uint8_t *t = w64_teb(); memcpy(t + 8, &f->hi, 8); memcpy(t + 16, &f->lo, 8); w64_fib_switch(&c->sp, f->sp); }
K(IsThreadAFiber, int, void) { return CURF != 0; }
/* ---- processors and memory */
static int ncpu(void) { int n = 1; size_t z = sizeof n; sysctlbyname("hw.logicalcpu", &n, &z, 0, 0); return n > 64 ? 64 : n; }
K(GetNumaHighestNodeNumber, int, uint32_t *n) { *n = 0; return 1; }
#ifndef DAISY_W32   /* the 32-bit runtime has its own (runtime/sys_more.c) */
/* activation contexts (side-by-side manifests): there is one context, the program's own, and it is always active */
K(CreateActCtxW, uint64_t, const void *c) { return 0xac70; }
K(CreateActCtxA, uint64_t, const void *c) { return 0xac70; }
K(ActivateActCtx, int, uint64_t h, uint64_t *cookie) { if (cookie) *cookie = 1; return 1; }
K(DeactivateActCtx, int, uint32_t fl, uint64_t cookie) { return 1; }
K(ReleaseActCtx, void, uint64_t h) { }
K(AddRefActCtx, void, uint64_t h) { }
K(GetCurrentActCtx, int, uint64_t *h) { if (h) *h = 0; return 1; }
K(ZombifyActCtx, int, uint64_t h) { return 1; }
K(QueryActCtxW, int, uint32_t fl, uint64_t h, void *sub, uint32_t cls, void *buf, uint64_t n, uint64_t *need) {
    if (cls != 1) { err(1168); return 0; }           /* ERROR_NOT_FOUND: no manifest data to report */
    if (need) *need = 16;
    if (n < 16 || !buf) { err(122); return 0; }      /* ActivationContextBasicInformation: { handle, flags } */
    memset(buf, 0, 16); return 1;
}
#endif
K(GetNumaNodeProcessorMask, int, uint8_t n, uint64_t *m) { if (n) { err(87); return 0; } int c = ncpu(); *m = c == 64 ? ~0ull : (1ull << c) - 1; return 1; }
K(GetNumaNodeProcessorMaskEx, int, uint16_t n, uint64_t *m) { m[0] = m[1] = 0; return w_KERNEL32_GetNumaNodeProcessorMask((uint8_t)n, m); }
K(GetNumaProcessorNode, int, uint8_t p, uint8_t *o) { *o = p < ncpu() ? 0 : 0xff; return p < ncpu(); }
K(GetNumaProcessorNodeEx, int, void *p, uint16_t *o) { *o = 0; return 1; }
K(GetCurrentProcessorNumberEx, void, uint16_t *o) { size_t c = 0; pthread_cpu_number_np(&c); o[0] = 0; ((uint8_t *)o)[2] = (uint8_t)c; ((uint8_t *)o)[3] = 0; }
K(SetThreadGroupAffinity, int, void *t, const uint64_t *a, uint64_t *o) { if (o) { int c = ncpu(); o[0] = (1ull << c) - 1; o[1] = 0; } return 1; }
K(GetThreadIdealProcessorEx, int, void *t, uint32_t *o) { *o = 0; return 1; }
K(GetProcessHandleCount, int, void *p, uint32_t *n) { *n = 64; return 1; }
K(GetProcessWorkingSetSize, int, void *p, uint64_t *a, uint64_t *b) { *a = 204800; *b = 1413120; return 1; }
K(SetProcessWorkingSetSize, int, void *p, uint64_t a, uint64_t b) { return 1; }
K(GetSystemTimes, int, uint64_t *idle, uint64_t *kern, uint64_t *user) { host_cpu_load_info_data_t c; mach_msg_type_number_t n = HOST_CPU_LOAD_INFO_COUNT; if (host_statistics(mach_host_self(), HOST_CPU_LOAD_INFO, (host_info_t)&c, &n)) return 0; if (idle) *idle = c.cpu_ticks[2] * 100000ull; if (kern) *kern = (c.cpu_ticks[1] + (uint64_t)c.cpu_ticks[2]) * 100000; if (user) *user = (c.cpu_ticks[0] + (uint64_t)c.cpu_ticks[3]) * 100000; return 1; }
K(SetCriticalSectionSpinCount, uint32_t, void *c, uint32_t n) { return 0; }
K(CreateMemoryResourceNotification, void *, int t) { H void *(*f)(void *, int, int, void *) = w64_native_fn("KERNEL32.dll", "CreateEventW"); return f(0, 1, 0, 0); }
K(QueryMemoryResourceNotification, int, void *h, int *o) { *o = 0; return 1; }
K(QueryDepthSList, uint16_t, const uint16_t *h) { return h[0]; }
K(CreateWaitableTimerW, void *, void *s, int man, const void *n) { H void *(*f)(void *, const void *, uint32_t, uint32_t) = w64_native_fn("KERNEL32.dll", "CreateWaitableTimerExW"); return f(s, n, man ? 1 : 0, 0x1f0003); }
        
FAIL(KERNEL32, InitializeProcThreadAttributeList, 50) FAIL(KERNEL32, UpdateProcThreadAttribute, 50) RET(KERNEL32, DeleteProcThreadAttributeList, 0) FAIL(KERNEL32, ReOpenFile, 5) FAIL(KERNEL32, ReadConsoleA, 6) FAIL(KERNEL32, SetConsoleScreenBufferSize, 6) FAIL(KERNEL32, SetConsoleWindowInfo, 6) FAIL(KERNEL32, GetDllDirectoryW, 0)
 RET(KERNEL32, RegisterApplicationRestart, 0) RET(KERNEL32, UnregisterApplicationRestart, 0) RET(KERNEL32, GetApplicationRestartSettings, 0x80070490) FAIL(KERNEL32, ReadDirectoryChangesW, 50)
K(K32EnumProcessModules, int, void *p, uint64_t *o, uint32_t n, uint32_t *need) { extern const w64_mod *w64_main; *need = 8; if (n >= 8) *o = w64_main->base; return 1; }
K(K32EnumProcessModulesEx, int, void *p, uint64_t *o, uint32_t n, uint32_t *need, uint32_t f) { return w_KERNEL32_K32EnumProcessModules(p, o, n, need); }
K(K32GetModuleFileNameExW, uint32_t, void *p, void *m, uint16_t *o, uint32_t n) { H uint32_t (*f)(void *, uint16_t *, uint32_t) = w64_native_fn("KERNEL32.dll", "GetModuleFileNameW"); return f(m, o, n); }
K(K32GetModuleBaseNameW, uint32_t, void *p, void *m, uint16_t *o, uint32_t n) { uint16_t b[1024]; int k = w_KERNEL32_K32GetModuleFileNameExW(p, m, b, 1024), s = 0; for (int i = 0; i < k; i++) if (b[i] == '\\') s = i + 1; int i = 0; for (; s + i < k && i < (int)n - 1; i++) o[i] = b[s + i]; o[i] = 0; return i; }
K(K32GetModuleInformation, int, void *p, uint64_t m, uint64_t *o, uint32_t n) { const w64_mod *w64_mod_at(uint64_t); const w64_mod *q = w64_mod_at(m); if (!q) { err(6); return 0; } o[0] = q->base; o[1] = q->size; o[2] = q->base + q->entry; return 1; }
K(GetDateFormatEx, int, void *l, uint32_t f, void *t, void *m, void *o, int n, void *c) { H int (*g)(uint32_t, uint32_t, void *, void *, void *, int) = w64_native_fn("KERNEL32.dll", "GetDateFormatW"); return g(0x409, f, t, m, o, n); }
K(GetTimeFormatEx, int, void *l, uint32_t f, void *t, void *m, void *o, int n) { H int (*g)(uint32_t, uint32_t, void *, void *, void *, int) = w64_native_fn("KERNEL32.dll", "GetTimeFormatW"); return g(0x409, f, t, m, o, n); }
static int numfmt(const uint16_t *v, uint16_t *o, int n, const char *pre) { uint16_t b[128]; int k = 0, len = wl(v), dot = len; for (int i = 0; i < len; i++) if (v[i] == '.') { dot = i; break; } for (const char *p = pre; *p; p++) b[k++] = *p; int s = 0; if (len && v[0] == '-') { b[k++] = '-'; s = 1; } for (int i = s; i < dot && k < 100; i++) { if (i > s && (dot - i) % 3 == 0) b[k++] = ','; b[k++] = v[i]; } b[k++] = '.'; for (int i = 1; i <= 2; i++) b[k++] = dot + i < len ? v[dot + i] : '0'; b[k++] = 0; if (!n) return k; if (n < k) { err(122); return 0; } memcpy(o, b, k * 2); return k; }
K(GetNumberFormatEx, int, void *l, uint32_t f, const uint16_t *v, void *fm, uint16_t *o, int n) { return numfmt(v, o, n, ""); }
K(GetCurrencyFormatEx, int, void *l, uint32_t f, const uint16_t *v, void *fm, uint16_t *o, int n) { return numfmt(v, o, n, "$"); }
K(ReplaceFileW, int, const uint16_t *a, const uint16_t *b, const uint16_t *bak, uint32_t f, void *x, void *y) { H int (*mv)(const uint16_t *, const uint16_t *, uint32_t) = w64_native_fn("KERNEL32.dll", "MoveFileExW"); if (bak) mv(a, bak, 1); return mv(b, a, 1); }
void *w64_rezero(void *p, uint64_t n, int zero), *w64_zslack(void *q, uint64_t n);
K(GlobalReAlloc, void *, void *p, uint64_t n, uint32_t f) { if (f & 0x80) return p; return w64_rezero(p, n, f & 0x40); }   /* GMEM_MODIFY: flags only; GMEM_ZEROINIT clears the growth */
K(lstrcpynW, uint16_t *, uint16_t *d, const uint16_t *s, int n) { int i = 0; for (; i < n - 1 && s[i]; i++) d[i] = s[i]; if (n > 0) d[i] = 0; return d; }
/* ---- timer queues and thread-pool work */
/* A deleted timer's callback never starts again, and DeleteTimerQueueTimer with INVALID_HANDLE_VALUE waits for one
   that is running, as on Windows: programs free the callback's data right after the call (it ran on freed data).
   A delete from inside the callback itself does not wait (it would wait for itself). */
/* Each firing is due at a time worked out from the first (start + due + k * period), not "sleep the period after the
   callback": a 16 ms timer whose callback took 4 ms fired every 20 ms. ChangeTimerQueueTimer takes effect at once,
   for a waiting timer too (it changed only the period, after the next sleep), and re-arms one that already ended. */
typedef struct { H void (*f)(void *, uint8_t); void *a; uint32_t due, per; int dead, running, ended, gen; uint64_t next; pthread_t th; pthread_mutex_t m; pthread_cond_t c; } tmr;
static uint64_t tnow(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static H uint32_t trunq(void *p) {
    tmr *t = p; t->th = pthread_self();
    pthread_mutex_lock(&t->m);
    for (;;) {
        while (!t->dead) { uint64_t now = tnow(); if (now >= t->next) break; uint64_t d = t->next - now; struct timespec ts = {(time_t)(d / 1000000000), (long)(d % 1000000000)}; pthread_cond_timedwait_relative_np(&t->c, &t->m, &ts); }
        if (t->dead) break;
        t->running = 1; int g = t->gen; pthread_mutex_unlock(&t->m);
        t->f(t->a, 1);
        pthread_mutex_lock(&t->m); t->running = 0; pthread_cond_broadcast(&t->c);
        if (t->gen != g) continue;   /* changed while it ran: the new times stand */
        if (!t->per) break;
        t->next += (uint64_t)t->per * 1000000ull; uint64_t now = tnow(); if (t->next < now) t->next = now;   /* a late callback does not fire a burst to catch up */
    }
    t->ended = 1; pthread_mutex_unlock(&t->m);
    return 0; }   /* the record stays allocated: a handle the program still holds must stay readable */
K(CreateTimerQueue, void *, void) { return calloc(1, 8); }
K(CreateTimerQueueTimer, int, void **o, void *q, void *f, void *a, uint32_t due, uint32_t per, uint32_t fl) { tmr *t = calloc(1, sizeof *t); t->f = f; t->a = a; t->due = due; t->per = per; t->next = tnow() + (uint64_t)due * 1000000ull; pthread_mutex_init(&t->m, 0); pthread_cond_init(&t->c, 0); *o = t; return w64_thread((void *)trunq, t, 0, 0) != 0; }
K(ChangeTimerQueueTimer, int, void *q, tmr *t, uint32_t due, uint32_t per) {
    if (!t) { err(87); return 0; } pthread_mutex_lock(&t->m); if (t->dead) { pthread_mutex_unlock(&t->m); err(87); return 0; }
    t->due = due; t->per = per; t->next = tnow() + (uint64_t)due * 1000000ull; t->gen++; int again = t->ended; t->ended = 0; pthread_cond_broadcast(&t->c); pthread_mutex_unlock(&t->m);
    if (again && !w64_thread((void *)trunq, t, 0, 0)) { err(8); return 0; } return 1; }
K(DeleteTimerQueueTimer, int, void *q, tmr *t, void *e) {
    if (!t) { err(87); return 0; }
    pthread_mutex_lock(&t->m); t->dead = 1; pthread_cond_broadcast(&t->c);
    if (e == (void *)-1 && !pthread_equal(t->th, pthread_self())) while (t->running) pthread_cond_wait(&t->c, &t->m);
    int busy = t->running; pthread_mutex_unlock(&t->m);
    if (busy && !e) { err(997); return 0; }   /* ERROR_IO_PENDING: the callback is still running, as Windows reports */
    return 1; }
K(DeleteTimerQueueEx, int, void *q, void *e) { return 1; }
typedef struct { H void (*f)(void *, void *, void *); void *a; } tpw;
static H uint32_t tpr(void *p) { tpw *w = p; w->f(0, w->a, w); return 0; }
K(CreateThreadpoolWork, void *, void *f, void *a, void *e) { tpw *w = calloc(1, sizeof *w); w->f = f; w->a = a; return w; }
K(SubmitThreadpoolWork, void, tpw *w) { w64_thread((void *)tpr, w, 0, 0); }
K(CloseThreadpoolWork, void, tpw *w) { }
/* ---- security, certificates: not present */
#define ADV(n, e) FAIL(advapi32, n, e)
ADV(AllocateLocallyUniqueId, 50) ADV(CryptCreateHash, 0x80090008) ADV(CryptHashData, 0x80090008) ADV(CryptGetHashParam, 0x80090008) ADV(CryptDestroyHash, 0x80090008) ADV(CryptDecrypt, 0x80090008) ADV(CryptDestroyKey, 0x80090008) ADV(CryptEnumProvidersW, 259) ADV(CryptExportKey, 0x80090008) ADV(CryptGetProvParam, 0x80090008) ADV(CryptGetUserKey, 0x80090008) ADV(CryptSetHashParam, 0x80090008) ADV(CryptSignHashW, 0x80090008)
RET(advapi32, DeregisterEventSource, 1) RET(advapi32, ReportEventW, 1) RET(advapi32, InitializeSecurityDescriptor, 1) RET(advapi32, SetSecurityDescriptorDacl, 1) ADV(CreateProcessWithLogonW, 50) ADV(ImpersonateLoggedOnUser, 50) ADV(OpenThreadToken, 1008) RET(advapi32, RevertToSelf, 1) RET(advapi32, SetEntriesInAclW, 50) RET(advapi32, SetNamedSecurityInfoW, 50)  ADV(ConvertStringSecurityDescriptorToSecurityDescriptorW, 50)
int w64_sid_member(const void *sid);   /* gap2.c: the accounts the program runs as */
W64(advapi32, CheckTokenMembership, int, void *t, void *s, int *m) { *m = w64_sid_member(s); return 1; }
#define CRY(n) FAIL(crypt32, n, 0x80092004)
CRY(CertNameToStrW) CRY(CryptMsgClose) CRY(CryptMsgGetParam) CRY(CryptQueryObject) CRY(CertGetEnhancedKeyUsage) CRY(CertGetIntendedKeyUsage) CRY(CertGetNameStringW)   /* stores, chains and the chain policy: cert.c */
RET(wintrust, WinVerifyTrust, 0x800b0100)
/* ---- devices: none listed */
RET(cfgmgr32, CM_Get_DevNode_PropertyW, 0x25) RET(cfgmgr32, CM_MapCrToWin32Err, 1168) RET(setupapi, CM_Get_Device_IDW, 0xd) RET(setupapi, CM_Get_Device_ID_ListW, 0xd) RET(setupapi, CM_Locate_DevNodeW, 0xd) W64(setupapi, CM_Get_Device_ID_List_SizeW, uint32_t, uint32_t *n, void *f, uint32_t fl) { *n = 1; return 0; }
RET(setupapi, SetupDiGetClassDevsExW, ~0ull) RET(setupapi, SetupDiGetClassDevsW, ~0ull) FAIL(setupapi, SetupDiGetDevicePropertyW, 1168) RET(setupapi, SetupDiOpenDevRegKey, ~0ull) FAIL(setupapi, SetupGetInfDriverStoreLocationW, 2) FAIL(setupapi, SetupDiGetDeviceInterfaceDetailW, 259)
#define HID(n) FAIL(hid, n, 1)
HID(HidD_FreePreparsedData) HID(HidD_GetAttributes) HID(HidD_GetHidGuid) HID(HidD_GetManufacturerString) HID(HidD_GetPreparsedData) HID(HidD_GetProductString) HID(HidD_GetSerialNumberString) HID(HidP_GetButtonCaps) HID(HidP_GetCaps) HID(HidP_GetData) HID(HidP_GetValueCaps) HID(HidP_MaxDataListLength) HID(HidP_SetUsageValue) HID(HidP_SetUsages)
/* ---- graphics side doors */
RET(d3d9, D3DPERF_BeginEvent, -1) RET(d3d9, D3DPERF_EndEvent, -1) RET(d3d9, D3DPERF_GetStatus, 0) RET(d3d9, D3DPERF_SetMarker, 0) RET(d3d9, D3DPERF_SetOptions, 0)
RET(dwmapi, DwmEnableMMCSS, 0) RET(dwmapi, DwmFlush, 0) RET(dwmapi, DwmGetCompositionTimingInfo, 0x88980090)
/* opengl32: w64/wgl.m */
RET(uiautomationcore, UiaClientsAreListening, 0) RET(uiautomationcore, UiaHostProviderFromHwnd, 0x80004001) RET(uiautomationcore, UiaRaiseAutomationEvent, 0) RET(uiautomationcore, UiaRaiseAutomationPropertyChangedEvent, 0) RET(uiautomationcore, UiaReturnRawElementProvider, 0)
RET(imm32, ImmCreateContext, 0) RET(imm32, ImmDestroyContext, 1) RET(imm32, ImmGetDescriptionW, 0) RET(imm32, ImmGetIMEFileNameW, 0) RET(imm32, ImmGetConversionStatus, 0) RET(imm32, ImmEscapeW, 0) RET(imm32, ImmSetCompositionFontW, 0)
FAIL(iphlpapi, IcmpCreateFile, 50) RET(iphlpapi, IcmpCloseHandle, 1) FAIL(iphlpapi, IcmpSendEcho, 11010)
RET(user32, ActivateKeyboardLayout, 0x4090409) RET(user32, AllowSetForegroundWindow, 1) RET(user32, DisableProcessWindowsGhosting, 0) RET(user32, DrawStateW, 0) RET(user32, GetProcessWindowStation, 0x5754) RET(user32, GetThreadDesktop, 0x4454) FAIL(user32, LoadCursorFromFileW, 2) RET(user32, SetWindowDisplayAffinity, 1) W64(user32, GetWindowDisplayAffinity, int, void *w, uint32_t *o) { *o = 0; return 1; }
RET(user32, DisplayConfigGetDeviceInfo, 50) RET(user32, GetDisplayConfigBufferSizes, 50) RET(user32, QueryDisplayConfig, 50) W64(user32, GetRawInputDeviceInfoW, uint32_t, void *h, uint32_t c, void *o, uint32_t *n) { *n = 0; return 0; } W64(user32, GetRawInputBuffer, uint32_t, void *o, uint32_t *n, uint32_t h) { *n = 0; return 0; }
W64(user32, GetWindowInfo, int, void *w, uint8_t *o) { H int (*f)(void *, void *) = w64_native_fn("user32.dll", "GetWindowRect"); H int64_t (*g)(void *, int) = w64_native_fn("user32.dll", "GetWindowLongPtrW"); if (!f(w, o + 4)) return 0; memcpy(o + 20, o + 4, 16); uint32_t s = (uint32_t)g(w, -16), e = (uint32_t)g(w, -20); memcpy(o + 36, &s, 4); memcpy(o + 40, &e, 4); memset(o + 44, 0, 16); return 1; }
W64(user32, EnumDisplayDevicesA, int, const void *d, uint32_t i, uint8_t *o, uint32_t f) { if (i) return 0; memset(o + 4, 0, 420); strcpy((char *)o + 4, "\\\\.\\DISPLAY1"); strcpy((char *)o + 36, "Mac display"); uint32_t st = 5; memcpy(o + 164, &st, 4); return 1; }
FAIL(shell32, ShellExecuteExW, 50) FAIL(shell32, SHFileOperationW, 50) RET(ole32, CoCreateFreeThreadedMarshaler, 0x80004001) RET(ole32, CoSetProxyBlanket, 0) RET(ole32, CLSIDFromProgID, 0x800401f3) RET(ole32, DoDragDrop, 0x80004001)
W64(ole32, CoTaskMemRealloc, void *, void *p, uint64_t n) { return realloc(p, n); }
W64(ole32, PropVariantCopy, uint32_t, uint8_t *d, const uint8_t *s) { uint16_t t; memcpy(&t, s, 2); memcpy(d, s, 24); if (t == 31) { const uint16_t *p; memcpy(&p, s + 8, 8); int n = wl(p) + 1; uint16_t *q = malloc(n * 2); memcpy(q, p, n * 2); memcpy(d + 8, &q, 8); } return 0; }
W64(ole32, IIDFromString, uint32_t, const uint16_t *s, uint8_t *o) { H uint32_t (*f)(const uint16_t *, uint8_t *) = w64_native_fn("ole32.dll", "CLSIDFromString"); if (!f) return 0x800401f3; return f(s, o); }
W64(winmm, waveOutGetDevCapsA, uint32_t, uint32_t i, uint8_t *o, uint32_t n) { memset(o, 0, n); strcpy((char *)o + 8, "Mac speakers"); uint32_t f = 0xfff; memcpy(o + 40, &f, 4); *(uint16_t *)(o + 44) = 2; return 0; }
/* ---- console text */
W64(msvcrt, _cputs, int, const char *s) { fputs(s, stderr); return 0; }
W64(msvcrt, _cputws, int, const uint16_t *s) { while (*s) fputc((char)*s++, stderr); return 0; }
W64(msvcrt, _putch, int, int c) { fputc(c, stderr); return c; }
W64(msvcrt, _kbhit, int, void) { return 0; }
W64(msvcrt, _getch, int, void) { return -1; }
K(GetCurrentDirectoryA, uint32_t, uint32_t n, char *o) { const char *w64_cwdwin(void), *c = w64_cwdwin(); uint32_t k = strlen(c); if (n <= k) return k + 1; strcpy(o, c); return k; }
#include <wctype.h>
#include <math.h>
W64(msvcrt, iswxdigit, int, uint16_t c) { return (c >= '0' && c <= '9') || ((c | 32) >= 'a' && (c | 32) <= 'f'); }
W64(msvcrt, _wtof, double, const uint16_t *s) { char b[128]; int i = 0; while (s[i] && i < 127) { b[i] = (char)s[i]; i++; } b[i] = 0; return strtod(b, 0); }
W64(msvcrt, logbf, float, float x) { return logbf(x); }
W64(msvcrt, logb, double, double x) { return logb(x); }
W64(msvcrt, _get_heap_handle, void *, void) { H void *(*f)(void) = w64_native_fn("KERNEL32.dll", "GetProcessHeap"); return f(); }
static uint64_t wnum(const uint16_t *s, uint16_t **e, int b, int sg) { char t[80]; int i = 0; while (s[i] && s[i] < 128 && i < 79) { t[i] = (char)s[i]; i++; } t[i] = 0; char *q; uint64_t v = sg ? (uint64_t)strtoll(t, &q, b) : strtoull(t, &q, b); if (e) *e = (uint16_t *)s + (q - t); return v; }
W64(msvcrt, _wcstoui64, uint64_t, const uint16_t *s, uint16_t **e, int b) { return wnum(s, e, b, 0); }
W64(msvcrt, _wtoi64, int64_t, const uint16_t *s) { return wnum(s, 0, 10, 1); }
K(GetCPInfoExW, int, uint32_t cp, uint32_t f, uint8_t *o) { memset(o, 0, 544); o[0] = cp == 65001 ? 4 : 1; o[4] = '?'; *(uint16_t *)(o + 18) = '?'; uint32_t c = cp < 2 ? 1252 : cp; memcpy(o + 20, &c, 4); return 1; }
W64(msvcrt, _mbspbrk, char *, const char *s, const char *a) { return strpbrk(s, a); }
/* ---- symbols and crash dumps: none on this Mac */
#define DBH(n) FAIL(dbghelp, n, 50)
DBH(SymGetModuleInfoW64) DBH(SymGetModuleInfo64) DBH(SymGetOptions) DBH(SymSetSearchPathW) DBH(SymCleanup) DBH(SymUnloadModule64) DBH(SymLoadModuleExW) DBH(MiniDumpWriteDump)
#ifndef DAISY_W32   /* walks 64-bit interface tables */
static H uint32_t qisearch(void *o, const int *t, const uint32_t *iid, void **out) { *out = 0; for (; ; t += 4) { const uint32_t *g; memcpy(&g, t, 8); if (!g) return 0x80004002u; if (!memcmp(g, iid, 16)) { *out = (char *)o + t[2]; void **vt = *(void ***)*out; ((H uint32_t (*)(void *))vt[1])(*out); return 0; } } }
__attribute__((used, section("__DATA,w64nat"))) static const w64_native r_qis = {"shlwapi.dll", "#219", (void *)qisearch}; __attribute__((used, section("__DATA,w64nat"))) static const w64_native r_qis2 = {"shlwapi.dll", "QISearch", (void *)qisearch};
#endif
W64(d3d12, D3D12SerializeRootSignature, uint32_t, void *a, uint32_t v, void **o, void **e) { *o = 0; return 0x80004001u; }

/* the program sees one process: itself */
K(ReadProcessMemory, int, uint64_t p, const void *a, void *b, uint64_t n, uint64_t *got) { vm_size_t k = 0; kern_return_t r = p == (uint64_t)-1 ? vm_read_overwrite(mach_task_self(), (vm_address_t)a, n, (vm_address_t)b, &k) : 5; if (got) *got = k; if (r) err(p == (uint64_t)-1 ? 299 : 5); return !r; }
K(K32EnumProcesses, int, uint32_t *p, uint32_t n, uint32_t *got) { if (n >= 4) *p = getpid(); if (got) *got = n >= 4 ? 4 : 0; return 1; }
static void pe32(uint8_t *e, int w) { memset(e + 4, 0, w ? 560 : 300); *(uint32_t *)(e + 8) = getpid(); *(uint32_t *)(e + 28) = 1; *(uint32_t *)(e + 32) = 1; *(int32_t *)(e + 36) = 8; char n[260]; snprintf(n, 260, "%s.exe", getprogname()); for (int i = 0; n[i]; i++) if (w) ((uint16_t *)(e + 44))[i] = n[i]; else e[44 + i] = n[i]; }
K(Process32FirstW, int, void *s, uint8_t *e) { if (!e || *(uint32_t *)e < 568) { err(24); return 0; } pe32(e, 1); return 1; }
K(Process32First, int, void *s, uint8_t *e) { if (!e || *(uint32_t *)e < 304) { err(24); return 0; } pe32(e, 0); return 1; }
FAIL(KERNEL32, Process32NextW, 18) FAIL(KERNEL32, Process32Next, 18) FAIL(KERNEL32, Thread32First, 18) FAIL(KERNEL32, Thread32Next, 18)

/* ---- called by the Final Fantasy XIV benchmark (DirectX 11). Each answers as Windows does when the thing is absent. */
RET(USER32, SetProcessDpiAwarenessContext, 1)
W64(HID, HidD_GetFeature, int, void *h, void *b, uint32_t n) { err(1); return 0; }
W64(HID, HidD_SetFeature, int, void *h, void *b, uint32_t n) { err(1); return 0; }
W64(WMVCore, WMCreateReader, uint32_t, void *a, uint32_t r, void **o) { if (o) *o = 0; return 0x80004005u; }
W64(SHELL32, SHGetSpecialFolderLocation, uint32_t, void *w, int f, void **o) { if (o) *o = 0; return 0x80004005u; }
W64(SHELL32, ShellExecuteA, int64_t, void *w, void *o, void *f, void *p, void *d, int s) { return 2; }   /* ERROR_FILE_NOT_FOUND: nothing opened */
W64(OLEAUT32, VariantInit, void, uint8_t *v) { if (v) memset(v, 0, 24); }
W64(SETUPAPI, SetupDiGetDeviceRegistryPropertyW, int, void *s, void *d, uint32_t p, uint32_t *t, void *b, uint32_t n, uint32_t *need) { err(13); return 0; }
/* the benchmark ships no Bink video library: opening a movie fails, so the movie is skipped */
W64(bink2w64, BinkOpen, void *, const char *n, uint32_t f) { return 0; }
W64(bink2w64, BinkOpenDirectSound, void *, void *p) { return 0; }
W64(bink2w64, BinkSetSoundSystem, int, void *o, void *p) { return 0; }

/* ---- Final Fantasy XIV benchmark, second batch */
K(SetThreadIdealProcessor, uint32_t, void *t, uint32_t p) { return 0; }   /* a scheduling hint; macOS places threads itself */
static uint16_t *aw(const char *s, uint16_t *o, int n) { if (!s) return 0; int i = 0; for (; s[i] && i < n - 1; i++) o[i] = (uint8_t)s[i]; o[i] = 0; return o; }
K(GetDiskFreeSpaceExA, int, const char *p, uint64_t *a, uint64_t *t, uint64_t *f) { uint16_t w[1024]; H int (*g)(const uint16_t *, uint64_t *, uint64_t *, uint64_t *) = w64_native_fn("KERNEL32.dll", "GetDiskFreeSpaceExW"); return g(aw(p, w, 1024), a, t, f); }
K(K32GetModuleFileNameExA, uint32_t, void *p, void *m, char *o, uint32_t n) { uint16_t w[1024]; H uint32_t (*g)(void *, void *, uint16_t *, uint32_t) = w64_native_fn("KERNEL32.dll", "K32GetModuleFileNameExW"); uint32_t k = g(p, m, w, 1024), i = 0; for (; i < k && i + 1 < n; i++) o[i] = (char)w[i]; if (n) o[i] = 0; return i; }
/* DEVMODEA = DEVMODEW with 32-byte instead of 64-byte name fields: 220 -> 156 bytes */
W64(USER32, EnumDisplaySettingsA, int, const char *d, uint32_t i, uint8_t *m) { uint16_t dn[64]; uint8_t w[220] = {0}; *(uint16_t *)(w + 68) = 220; H int (*g)(const uint16_t *, uint32_t, uint8_t *) = w64_native_fn("USER32.dll", "EnumDisplaySettingsW"); if (!g(aw(d, dn, 64), i, w)) return 0;
    for (int k = 0; k < 32; k++) m[k] = (uint8_t)((uint16_t *)w)[k]; memcpy(m + 32, w + 64, 38); for (int k = 0; k < 32; k++) m[70 + k] = (uint8_t)((uint16_t *)(w + 102))[k]; memcpy(m + 102, w + 166, 54); *(uint16_t *)(m + 36) = 156; return 1; }
W64(USER32, GetKeyNameTextA, int, int32_t l, char *o, int n) { uint16_t w[256]; H int (*g)(int32_t, uint16_t *, int) = w64_native_fn("USER32.dll", "GetKeyNameTextW"); int k = g(l, w, 256), i = 0; for (; i < k && i + 1 < n; i++) o[i] = (char)w[i]; if (n > 0) o[i] = 0; return i; }
W64(USER32, GetPriorityClipboardFormat, int, uint32_t *f, int n) { return 0; }   /* the clipboard holds none of them */
W64(GDI32, ExtEscape, int, void *d, int e, int ni, const void *in, int no, void *out) { return 0; }   /* escape not implemented by this device */
W64(ADVAPI32, BuildExplicitAccessWithNameA, void, uint8_t *e, char *n, uint32_t p, uint32_t m, uint32_t i) { if (e) memset(e, 0, 48); }
W64(ADVAPI32, SetEntriesInAclA, uint32_t, uint32_t c, void *l, void *o, void **n) { if (n) *n = 0; return 50; }
W64(ole32, CoFreeUnusedLibraries, void, void) {}
W64(bink2w64, BinkNextFrame, void, void *b) {} W64(bink2w64, BinkClose, void, void *b) {} W64(bink2w64, BinkPause, int, void *b, int p) { return 0; }
W64(bink2w64, BinkCopyToBuffer, int, void *b, void *d, int p, uint32_t h, uint32_t x, uint32_t y, uint32_t f) { return 0; }
W64(bink2w64, BinkGoto, void, void *b, uint32_t f, int32_t g) {} W64(bink2w64, BinkSetVolume, void, void *b, uint32_t t, int32_t v) {}
W64(bink2w64, BinkStartAsyncThread, int, int t, void *p) { return 0; } W64(bink2w64, BinkDoFrameAsync, int, void *b, uint32_t a, uint32_t c) { return 0; }
W64(bink2w64, BinkDoFrameAsyncWait, int, void *b, int32_t u) { return 1; } W64(bink2w64, BinkRequestStopAsyncThread, int, int t) { return 1; }
W64(bink2w64, BinkWaitStopAsyncThread, int, int t) { return 1; } W64(bink2w64, BinkSetSoundTrack, void, uint32_t n, uint32_t *t) {}

/* ---- Final Fantasy XIV benchmark, third batch */
W64(IMM32, ImmSetConversionStatus, int, void *c, uint32_t a, uint32_t b) { return 1; }
W64(IMM32, ImmSetOpenStatus, int, void *c, int o) { return 1; }
W64(IMM32, ImmDisableTextFrameService, int, uint32_t t) { return 1; }
/* I/O here completes before the call returns: the OVERLAPPED holds status (Internal) and bytes (InternalHigh) */
void w64_sleep_ms(uint32_t ms);
/* bWait: a connect or read still pending on its helper thread (named pipes) is waited for */
K(GetOverlappedResult, int, void *h, uint64_t *o, uint32_t *n, int w) { if (!o) { err(87); return 0; } while (w && __atomic_load_n(&o[0], __ATOMIC_ACQUIRE) == 0x103) w64_sleep_ms(1); if (n) *n = (uint32_t)o[1]; if (o[0] == 0x103) { err(996); return 0; } if (o[0]) { err((uint32_t)o[0]); return 0; } return 1; }
K(GetOverlappedResultEx, int, void *h, uint64_t *o, uint32_t *n, uint32_t t, int a) { return w_KERNEL32_GetOverlappedResult(h, o, n, t != 0); }
K(CreateProcessA, int, const char *a, char *c, void *pa, void *ta, int i, uint32_t f, void *e, const char *d, void *si, void *pi) { err(2); return 0; }   /* no Windows programs are started from here */
K(DebugActiveProcess, int, uint32_t p) { err(5); return 0; }
K(GetSystemDefaultLCID, uint32_t, void) { return 0x409; }
W64(USER32, ToAscii, int, uint32_t vk, uint32_t sc, const uint8_t *ks, uint16_t *o, uint32_t f) { uint16_t w[4] = {0}; H int (*g)(uint32_t, uint32_t, const uint8_t *, uint16_t *, int, uint32_t) = w64_native_fn("USER32.dll", "ToUnicode");
    int n = g ? g(vk, sc, ks, w, 4, f) : 0; if (n <= 0) return n; uint8_t *b = (uint8_t *)o; int k = 0; for (int i = 0; i < n && i < 2; i++) b[k++] = w[i] < 256 ? (uint8_t)w[i] : '?'; return k; }
W64(USER32, SetClipboardViewer, void *, void *w) { return 0; }   /* no previous viewer in the chain */
W64(USER32, ChangeClipboardChain, int, void *a, void *b) { return 1; }
/* HID game devices: none are listed by SetupDi, so these are only asked about handles that do not exist */
W64(HID, HidD_GetHidGuid, void, uint32_t *g) { g[0] = 0x4D1E55B2; g[1] = 0x11CFF16F; g[2] = 0x1100CB88; g[3] = 0x30000011; }
W64(HID, HidD_GetAttributes, int, void *h, void *a) { err(6); return 0; }
W64(HID, HidD_GetPreparsedData, int, void *h, void **p) { if (p) *p = 0; err(6); return 0; }
W64(HID, HidD_FreePreparsedData, int, void *p) { return 1; }
W64(HID, HidD_GetSerialNumberString, int, void *h, void *b, uint32_t n) { err(6); return 0; }
W64(HID, HidD_GetManufacturerString, int, void *h, void *b, uint32_t n) { err(6); return 0; }
W64(HID, HidD_GetProductString, int, void *h, void *b, uint32_t n) { err(6); return 0; }
W64(HID, HidP_GetCaps, uint32_t, void *p, void *c) { return 0xC0110001u; }   /* HIDP_STATUS_INVALID_PREPARSED_DATA */
W64(HID, HidP_GetValueCaps, uint32_t, int t, void *c, uint16_t *n, void *p) { if (n) *n = 0; return 0xC0110001u; }

/* ---- calls that stopped real programs at their first use (MPC-HC, WinMerge, Godot, Luanti, Audacity) */
#include <malloc/malloc.h>
K(LocalReAlloc, void *, void *p, uint64_t n, uint32_t f) {
    if (f & 0x80) return p;                                   /* LMEM_MODIFY: flags only */
    void *w64_rezero(void *, uint64_t, int); return w64_rezero(p, n, f & 0x40);   /* clears from the old requested size: see w64_zslack */
}
K(LocalSize, uint64_t, void *p) { return p ? malloc_size(p) : 0; }
K(SetConsoleCP, int, uint32_t c) { return 1; }
K(SetProcessDEPPolicy, int, uint32_t f) { return 1; }
/* power requests keep a PC awake while a video plays; the Mac decides that itself */
K(PowerCreateRequest, void *, void *ctx) { return calloc(1, 8); }
K(PowerSetRequest, int, void *h, int t) { return 1; }
K(PowerClearRequest, int, void *h, int t) { return 1; }
/* thread-pool waits: a callback when a handle is signalled or the wait times out */
typedef struct { void *f, *a, *h; uint32_t ms; volatile int gen, busy; } tpwait;
static H uint32_t tpwr(void *p) {
    tpwait *w = p; int g = w->gen; uint32_t r = w64_wait1(w->h, w->ms);
    if (g == w->gen && w->f) { H void (*cb)(void *, void *, void *, uint32_t) = w->f; GCALL(void, cb, 4, (void *)0, w->a, (void *)w, r == 0 ? 0u : 0x102u); };   /* WAIT_OBJECT_0 or WAIT_TIMEOUT */
    w->busy = 0; return 0;
}
K(CreateThreadpoolWait, void *, void *f, void *a, void *e) { tpwait *w = calloc(1, sizeof *w); w->f = f; w->a = a; return w; }
K(SetThreadpoolWait, void, tpwait *w, void *h, const int64_t *due) {
    if (!w) return; w->gen++; if (!h) return;
    w->h = h; w->ms = 0xffffffffu;
    if (due) { int64_t v = *due; w->ms = v < 0 ? (uint32_t)(-v / 10000) : 0; }   /* relative (negative, 100 ns) or "now" */
    w->busy = 1; w64_thread((void *)tpwr, w, 0, 0);
}
K(WaitForThreadpoolWaitCallbacks, void, tpwait *w, int cancel) { if (!w) return; if (cancel) w->gen++; for (int i = 0; i < 2000 && w->busy && !cancel; i++) usleep(1000); }
K(CloseThreadpoolWait, void, tpwait *w) { if (w) w->gen++; }   /* a waiter still parked keeps reading it: not freed */
W64(msvcrt, _setmaxstdio, int, int n) { return n; }
W64(msvcrt, _getmaxstdio, int, void) { return 8192; }
W64(SHCORE, SetProcessDpiAwareness, uint32_t, int v) { return 0; }
W64(SHCORE, GetDpiForMonitor, uint32_t, void *m, int t, uint32_t *x, uint32_t *y) { if (x) *x = 96; if (y) *y = 96; return 0; }
W64(SHCORE, GetProcessDpiAwareness, uint32_t, void *p, int *v) { if (v) *v = 1; return 0; }
W64(SHELL32, SetCurrentProcessExplicitAppUserModelID, uint32_t, const uint16_t *id) { return 0; }
W64(SHELL32, SHGetPropertyStoreForWindow, uint32_t, void *w, const void *iid, void **o) { if (o) *o = 0; return 0x80004001u; }
W64(SHLWAPI, SHStrDupW, uint32_t, const uint16_t *s, uint16_t **o) {
    if (!o) return 0x80070057u; size_t n = 0; if (s) while (s[n]) n++;
    *o = malloc(2 * (n + 1)); if (!*o) return 0x8007000eu; if (s) memcpy(*o, s, 2 * n); (*o)[n] = 0; return 0;
}
W64(SHLWAPI, PathAppendA, int, char *p, const char *m) {
    if (!p || !m) return 0; while (*m == '\\' || *m == '/') m++; size_t n = strlen(p);
    if (n && p[n - 1] != '\\' && *m) p[n++] = '\\'; snprintf(p + n, 260 > n ? 260 - n : 0, "%s", m); return 1;
}
W64(uiautomationcore, UiaLookupId, int, int type, const void *guid) { return 0; }
W64(user32, SetWindowsHookExA, void *, int i, void *f, void *m, uint32_t t) { return (void *)1; }
W64(user32, GetThreadDpiAwarenessContext, void *, void) { return (void *)(intptr_t)-4; }   /* PER_MONITOR_AWARE_V2 */
W64(user32, IsValidDpiAwarenessContext, int, void *c) { return 1; }
W64(gdi32, GetTextCharsetInfo, int, void *dc, void *sig, uint32_t f) { if (sig) memset(sig, 0, 24); return 0; }   /* ANSI_CHARSET */
W64(user32, AreDpiAwarenessContextsEqual, int, void *a, void *b) { return a == b; }
W64(kernel32, SetThreadLocale, int, uint32_t l) { return 1; }   /* one locale (English, US): GetThreadLocale stays 0x409 */
W64(user32, GetAwarenessFromDpiAwarenessContext, int, void *c) { return 2; }
/* OLE automation error objects (#200 GetErrorInfo, #201 SetErrorInfo): none is ever pending */
W64(oleaut32, GetErrorInfo, uint32_t, uint32_t r, void **o) { if (o) *o = 0; return 1; }
W64(oleaut32, SetErrorInfo, uint32_t, uint32_t r, void *e) { return 0; }
__attribute__((used, section("__DATA,w64nat"))) static const w64_native ro_oa200 = {"oleaut32.dll", "#200", (void *)w_oleaut32_GetErrorInfo};
__attribute__((used, section("__DATA,w64nat"))) static const w64_native ro_oa201 = {"oleaut32.dll", "#201", (void *)w_oleaut32_SetErrorInfo};
/* No type libraries ship with DAISY: TYPE_E_CANTLOADLIBRARY, the answer Windows gives for a missing one (#161 LoadTypeLib) */
W64(oleaut32, LoadTypeLib, uint32_t, const uint16_t *f, void **o) { if (o) *o = 0; return 0x80029C4Au; }
__attribute__((used, section("__DATA,w64nat"))) static const w64_native ro_oa161 = {"oleaut32.dll", "#161", (void *)w_oleaut32_LoadTypeLib};
/* COM calls never cross apartments here, so there is no message filter to keep */
W64(ole32, CoRegisterMessageFilter, uint32_t, void *n, void **o) { if (o) *o = 0; return 0; }

/* A memory IStream: SHCreateMemStream (WinMerge reads its resources through one) and CreateStreamOnHGlobal.
   The stream owns a growing copy; an HGLOBAL passed in is copied, not shared. */
typedef struct { void **vt; int32_t ref; uint8_t *p; uint64_t n, cap, pos; } mstrm;
static int ms_grow(mstrm *m, uint64_t need) { if (need <= m->cap) return 1; uint64_t c = m->cap ? m->cap : 256; while (c < need) c *= 2; uint8_t *q = realloc(m->p, c); if (!q) return 0; memset(q + m->cap, 0, c - m->cap); m->p = q; m->cap = c; return 1; }
static WINAPI64 uint32_t ms_qi(mstrm *m, const uint8_t *iid, void **o) { uint32_t d = *(const uint32_t *)iid; if (d == 0 || d == 0xc || d == 0x0c733a30) { m->ref++; *o = m; return 0; } *o = 0; return 0x80004002u; }
static WINAPI64 uint32_t ms_addref(mstrm *m) { return (uint32_t)__atomic_add_fetch(&m->ref, 1, __ATOMIC_SEQ_CST); }
static WINAPI64 uint32_t ms_release(mstrm *m) { int32_t r = __atomic_sub_fetch(&m->ref, 1, __ATOMIC_SEQ_CST); if (r <= 0) { free(m->p); free(m); return 0; } return (uint32_t)r; }
static WINAPI64 uint32_t ms_read(mstrm *m, void *b, uint32_t cb, uint32_t *got) { uint64_t k = m->pos < m->n ? m->n - m->pos : 0; if (k > cb) k = cb; memcpy(b, m->p + m->pos, k); m->pos += k; if (got) *got = (uint32_t)k; return k < cb ? 1 : 0; }   /* S_FALSE when short */
static WINAPI64 uint32_t ms_write(mstrm *m, const void *b, uint32_t cb, uint32_t *put) { if (!ms_grow(m, m->pos + cb)) return 0x8007000eu; memcpy(m->p + m->pos, b, cb); m->pos += cb; if (m->pos > m->n) m->n = m->pos; if (put) *put = cb; return 0; }
static WINAPI64 uint32_t ms_seek(mstrm *m, int64_t off, uint32_t from, uint64_t *np) { int64_t base = from == 0 ? 0 : from == 1 ? (int64_t)m->pos : from == 2 ? (int64_t)m->n : -1; if (base < 0) return 0x80030001u; if (base + off < 0) return 0x80030019u; m->pos = (uint64_t)(base + off); if (np) *np = m->pos; return 0; }
static WINAPI64 uint32_t ms_setsize(mstrm *m, uint64_t n) { if (!ms_grow(m, n)) return 0x8007000eu; if (n < m->n) memset(m->p + n, 0, m->n - n); m->n = n; return 0; }
static WINAPI64 uint32_t ms_copyto(mstrm *m, void **dst, uint64_t cb, uint64_t *rd, uint64_t *wr) {
    uint64_t k = m->pos < m->n ? m->n - m->pos : 0; if (k > cb) k = cb; uint32_t w = 0;
    WINAPI64 uint32_t (*wf)(void *, const void *, uint32_t, uint32_t *) = ((void **)*dst)[4]; uint32_t hr = GCALL(uint32_t, wf, 4, (void *)dst, (const void *)(m->p + m->pos), (uint32_t)k, &w);   /* dst->Write */
    m->pos += k; if (rd) *rd = k; if (wr) *wr = w; return hr; }
static WINAPI64 uint32_t ms_ok(void) { return 0; }
static WINAPI64 uint32_t ms_nolock(void) { return 0x80030100u; }   /* STG_E_INVALIDFUNCTION: no region locks */
static WINAPI64 uint32_t ms_stat(mstrm *m, uint8_t *st, uint32_t flag) { (void)flag; memset(st, 0, 80); *(uint32_t *)(st + 8) = 2; *(uint64_t *)(st + 16) = m->n; *(uint32_t *)(st + 48) = 2; return 0; }   /* STGTY_STREAM, STGM_READWRITE */
static WINAPI64 uint32_t ms_clone(mstrm *m, void **o);
static void *ms_vt[] = {ms_qi, ms_addref, ms_release, ms_read, ms_write, ms_seek, ms_setsize, ms_copyto, ms_ok, ms_ok, ms_nolock, ms_nolock, ms_stat, ms_clone};
static mstrm *ms_new(const void *b, uint64_t n) { mstrm *m = calloc(1, sizeof *m); if (!m) return 0; m->vt = ms_vt; m->ref = 1; if (n && (!ms_grow(m, n) || (memcpy(m->p, b, n), 0))) { free(m); return 0; } m->n = n; return m; }
static WINAPI64 uint32_t ms_clone(mstrm *m, void **o) { mstrm *c = ms_new(m->p, m->n); if (!c) return 0x8007000eu; c->pos = m->pos; *o = c; return 0; }
W64(SHLWAPI, SHCreateMemStream, void *, const void *b, uint32_t n) { return ms_new(b, b ? n : 0); }
W64(ole32, CreateStreamOnHGlobal, uint32_t, void *h, int del, void **o) {
    (void)del;   /* an HGLOBAL is the malloc block itself (GlobalLock is the identity); its allocated size is the best length known */
    mstrm *m = h ? ms_new(h, malloc_size(h)) : ms_new(0, 0); if (!m) return 0x8007000eu; *o = m; return 0; }
/* the ANSI path and span helpers (a WinMerge comparison asks for them) */
W64(SHLWAPI, PathAddBackslashA, char *, char *p) { size_t n = strlen(p); if (n + 1 >= 260) return 0; if (!n || p[n - 1] != '\\') { p[n] = '\\'; p[n + 1] = 0; n++; } return p + n; }
W64(SHLWAPI, PathAddBackslashW, uint16_t *, uint16_t *p) { size_t n = 0; while (p[n]) n++; if (n + 1 >= 260) return 0; if (!n || p[n - 1] != '\\') { p[n] = '\\'; p[n + 1] = 0; n++; } return p + n; }
W64(SHLWAPI, PathRemoveFileSpecA, int, char *p) {
    char *l = 0; for (char *q = p; *q; q++) if (*q == '\\' || *q == '/') l = q; if (!l) { int had = *p != 0; *p = 0; return had; }
    if (l == p || (l == p + 2 && p[1] == ':')) { if (!l[1]) return 0; l[1] = 0; return 1; }   /* keep the root's backslash */
    *l = 0; return 1;
}
W64(SHLWAPI, StrSpnA, int, const char *s, const char *set) { return (int)strspn(s, set); }
W64(SHLWAPI, StrCSpnA, int, const char *s, const char *set) { return (int)strcspn(s, set); }
W64(SHLWAPI, StrIsIntlEqualA, int, int cs, const char *a, const char *b, int n) { return n < 0 ? (cs ? strcmp(a, b) : strcasecmp(a, b)) == 0 : (cs ? strncmp(a, b, n) : strncasecmp(a, b, n)) == 0; }
W64(SHLWAPI, StrIsIntlEqualW, int, int cs, const uint16_t *a, const uint16_t *b, int n) {
    for (int i = 0; n < 0 || i < n; i++) { uint16_t x = a[i], y = b[i]; if (!cs) { if (x >= 'A' && x <= 'Z') x += 32; if (y >= 'A' && y <= 'Z') y += 32; } if (x != y) return 0; if (!x) return 1; } return 1; }

/* a definite answer, each as Windows gives it when the thing is not there */
FAIL(advapi32, LookupAccountNameW, 1332)          /* ERROR_NONE_MAPPED: no such account (Flameshot) */
FAIL(advapi32, OpenSCManagerW, 5)                 /* access denied: no service manager to open (OBS) */
K(IsValidLanguageGroup, int, uint32_t g, uint32_t f) { return g >= 1 && g <= 17; }
W64(secur32, AcquireCredentialsHandleW, uint32_t, void *a, void *b, uint32_t c, void *d, void *e, void *f, void *g, void *h, void *i) { return 0x80090305; }   /* SEC_E_SECPKG_NOT_FOUND */
W64(secur32, AcquireCredentialsHandleA, uint32_t, void *a, void *b, uint32_t c, void *d, void *e, void *f, void *g, void *h, void *i) { return 0x80090305; }
/* the kernel display interface: no adapter to open (OBS asks for its GPU's details and goes on without them) */
W64(gdi32, D3DKMTOpenAdapterFromLuid, uint32_t, void *p) { return 0xC00000BB; }   /* STATUS_NOT_SUPPORTED */
W64(gdi32, D3DKMTQueryAdapterInfo, uint32_t, void *p) { return 0xC00000BB; }
W64(gdi32, D3DKMTCloseAdapter, uint32_t, void *p) { return 0; }
W64(gdi32, D3DKMTSetProcessSchedulingPriorityClass, uint32_t, void *h, int c) { return 0; }

// The one interactive window station and desktop. WinForms asks (SystemInformation.UserInteractive) before it shows a
// dialog and refused every MessageBox when this failed. UOI_FLAGS: WSF_VISIBLE; UOI_NAME: WinSta0 / Default.
static uint32_t uoi(void *h, int i, void *buf, uint32_t len, uint32_t *need, int wide)
{
    if (i == 1) { uint32_t f[3] = {0, 0, 1}; if (need) *need = 12; if (len < 12 || !buf) { err(122); return 0; } memcpy(buf, f, 12); return 1; }
    if (i == 2 || i == 3) {
        const char *n = i == 3 ? (h == (void *)0x5754 ? "WindowStation" : "Desktop") : (h == (void *)0x5754 ? "WinSta0" : "Default");
        uint32_t k = (uint32_t)strlen(n) + 1, bytes = wide ? 2 * k : k;
        if (need) *need = bytes; if (len < bytes || !buf) { err(122); return 0; }
        for (uint32_t j = 0; j < k; j++) { if (wide) ((uint16_t *)buf)[j] = (uint8_t)n[j]; else ((char *)buf)[j] = n[j]; }
        return 1;
    }
    err(87); return 0;
}
W64(user32, GetUserObjectInformationW, int, void *h, int i, void *buf, uint32_t len, uint32_t *need) { return uoi(h, i, buf, len, need, 1); }
W64(user32, GetUserObjectInformationA, int, void *h, int i, void *buf, uint32_t len, uint32_t *need) { return uoi(h, i, buf, len, need, 0); }
