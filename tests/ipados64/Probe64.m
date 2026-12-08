/* DaisyProbe64: probes iOS / iPadOS 64-bit virtual address space, lifted x86-64 PE32+
 * loading & native thunk dispatch (w64/a64glue.c + w64/loader.c), and signal PC-redirection.
 */
#import <Foundation/Foundation.h>
#import <TargetConditionals.h>
#include "w64.h"
#include <mach/mach.h>
#include <mach/vm_map.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/ucontext.h>
#include <unistd.h>

extern const w64_mod *const p64_mod;
extern int w64_map_images(char *err, size_t errcap);

/* Minimal stubs when linking w64 core (a64glue.c + loader.c + seh.c) without full w64 runtime. */
void w64_tend(uint32_t code) { (void)code; }
int w64_is_code(uint64_t a) { (void)a; return 0; }
const char *w64_ws_ord(int ord) { (void)ord; return NULL; }
const char *w64_ole_ord(int ord) { (void)ord; return NULL; }

NSString *runProbe64(void) {
    NSMutableString *log = [NSMutableString new];
#if TARGET_OS_SIMULATOR
    [log appendString:@"Daisy 64-bit iPadOS Probe (iOS Simulator — macOS kernel!)\n"];
    [log appendString:@"Note: Simulator uses macOS VA space; run on a physical iPad for real iPadOS limits.\n\n"];
#else
    [log appendString:@"Daisy 64-bit iPadOS Probe (Physical Device)\n\n"];
#endif
    [log appendFormat:@"Host page size: %d bytes, pointer size: %zu bits\n", getpagesize(), sizeof(void *) * 8];

    void *any = mmap(NULL, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (any != MAP_FAILED) {
        [log appendFormat:@"OS-chosen mmap address: %p\n\n", any];
        munmap(any, 0x10000);
    }

    [log appendString:@"== 1. Fixed 64-bit VA Survey (64 MiB each) ==\n"];
    static const uint64_t gbs[] = {5, 8, 12, 16, 32, 64, 128, 256, 512, 1024};
    vm_size_t probeSize = 64u << 20;
    for (size_t i = 0; i < sizeof(gbs) / sizeof(*gbs); i++) {
        uint64_t target = gbs[i] << 30;
        vm_address_t va = (vm_address_t)target;
        kern_return_t kr = vm_allocate(mach_task_self(), &va, probeSize, VM_FLAGS_FIXED);
        BOOL vmOK = (kr == KERN_SUCCESS && va == (vm_address_t)target);
        if (kr == KERN_SUCCESS) vm_deallocate(mach_task_self(), va, probeSize);

        void *mp = mmap((void *)target, probeSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        BOOL mmapOK = (mp == (void *)target);
        if (mp != MAP_FAILED) munmap(mp, probeSize);

        [log appendFormat:@"%4llu GiB (%#13llx): vm_alloc=%@  mmap=%@\n",
            (unsigned long long)gbs[i], (unsigned long long)target,
            vmOK ? @"PASS" : @"FAIL", mmapOK ? @"EXACT" : @"moved"];
    }

    [log appendString:@"\n== 2. Lifted 64-bit PE32+ (probe64.exe @ 0x140000000) ==\n"];
    static BOOL mapped = NO;
    static BOOL loaded = NO;
    if (!mapped) {
        char err[256] = {0};
        if (w64_map_images(err, sizeof err) != 0) {
            [log appendFormat:@"Map image at %#llx: FAIL (%s)\n", (unsigned long long)p64_mod->base, err];
            return log;
        }
        mapped = YES;
        [log appendFormat:@"Map image at %#llx: PASS\n", (unsigned long long)p64_mod->base];
    } else {
        [log appendFormat:@"Map image at %#llx: PASS (already mapped)\n", (unsigned long long)p64_mod->base];
    }

    if (!loaded) {
        w64_init();
        int rc = w64_load(p64_mod);
        if (rc != 0) {
            [log appendFormat:@"w64_load(probe64.exe): FAIL (rc=%d)\n", rc];
            return log;
        }
        loaded = YES;
    }
    [log appendString:@"w64_load + IAT bind (kernel32!ProbeAdd64): PASS\n"];

    uint64_t entry = p64_mod->base + p64_mod->entry;
    const uint64_t args[2] = {5, 7};
    uint64_t expected = 0x0000000100000088ull; /* (5 + 7) * 3 + 0x100000064 */
    uint64_t got = a64_call64(entry, 2, args);
    [log appendFormat:@"a64_call64(5, 7) = %#llx (expected %#llx): %@\n",
        (unsigned long long)got, (unsigned long long)expected,
        got == expected ? @"PASS" : @"FAIL"];

    typedef uint64_t (*cb2_fn)(uint64_t, uint64_t);
    cb2_fn cb = (cb2_fn)a64_cb((void *)(uintptr_t)entry);
    uint64_t cbGot = cb ? cb(5, 7) : 0;
    [log appendFormat:@"Static callback slot a64_cb(5, 7) = %#llx: %@\n",
        (unsigned long long)cbGot, cbGot == expected ? @"PASS" : @"FAIL"];

    return log;
}

/* ---- Probe 3: verify POSIX signal uc_mcontext->__ss.__pc redirection on real iPadOS ---- */
static volatile void *g_fault_target;
static volatile uint64_t g_fault_count;
static uint64_t g_recover_pc;

static void probeFaultHandler(int sig, siginfo_t *si, void *uc_) {
    (void)sig;
    ucontext_t *uc = (ucontext_t *)uc_;
    if (si->si_addr == (void *)g_fault_target && g_recover_pc) {
        g_fault_count++;
        uc->uc_mcontext->__ss.__pc = g_recover_pc;
        return;
    }
    _exit(139);
}

static uint64_t triggerFaultWithRecovery(volatile uint8_t *guardPage) {
    uint64_t recovered = 0;
    __asm__ volatile (
        "adr x9, 1f\n"
        "str x9, [%[rec]]\n"
        "ldrb w10, [%[addr]]\n"
        "mov %[out], #0\n"
        "b 2f\n"
        "1:\n"
        "mov %[out], #1\n"
        "2:\n"
        : [out] "=&r"(recovered)
        : [addr] "r"(guardPage), [rec] "r"(&g_recover_pc)
        : "x9", "x10", "memory"
    );
    g_recover_pc = 0;
    return recovered;
}

NSString *runSignalFaultProbe64(void) {
    size_t ps = (size_t)getpagesize();
    void *page = mmap(NULL, ps, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (page == MAP_FAILED) return @"Signal PC redirect: FAIL (could not map guard page)";

    static uint8_t altStack[65536];
    stack_t ss = {.ss_sp = altStack, .ss_size = sizeof(altStack), .ss_flags = 0};
    sigaltstack(&ss, NULL);

    struct sigaction sa = {0}, oldSegv = {0}, oldBus = {0};
    sa.sa_sigaction = probeFaultHandler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, &oldSegv);
    sigaction(SIGBUS, &sa, &oldBus);

    g_fault_target = page;
    g_fault_count = 0;
    uint64_t ok = triggerFaultWithRecovery((volatile uint8_t *)page);

    sigaction(SIGSEGV, &oldSegv, NULL);
    sigaction(SIGBUS, &oldBus, NULL);
    munmap(page, ps);

    return [NSString stringWithFormat:@"Signal PC redirect (__ss.__pc): %@ (faults caught=%llu)",
            (ok && g_fault_count == 1) ? @"PASS" : @"FAIL", (unsigned long long)g_fault_count];
}
