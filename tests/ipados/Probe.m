#import <Foundation/Foundation.h>
#import <mach/mach.h>
#import <mach/vm_map.h>
#import <mach-o/ldsyms.h>
#import <mach-o/loader.h>
#import <sys/mman.h>
#include "probe.h"
#include "pe2.h"
#import <TargetConditionals.h>
extern NSString *runLoaderTest(void);

extern void probe_B00401000(cpu_t *);
void probe_return(cpu_t *cpu) { /* One lifted block ends at the return sentinel. */ }
static volatile uint32_t sample = 0x12345678;

static BOOL execute(uint8_t *memory, uint32_t stack) {
    cpu_t c = {0};
    pe2_mem = memory;
    c.r[ESP] = stack;
    uint32_t args[] = {0xfffffff0, 5, 7};
    memcpy(memory + stack, args, sizeof(args));
    probe_B00401000(&c);
    pe2_mem = NULL;
    return c.r[EAX] == 22 && c.eip == args[0] && c.r[ESP] == stack + 4;
}

static const vm_size_t windowSize = 1ULL << 32;
static const vm_size_t aliasOffset = PE2_HOSTALIAS;

static kern_return_t mapImage(vm_address_t *destination, int flags, vm_size_t *size) {
    const struct mach_header_64 *header = &_mh_execute_header;
    const struct load_command *command = (const void *)(header + 1);
    uint64_t low = UINT64_MAX, high = 0, slide = 0;
    for (unsigned i = 0; i < header->ncmds; i++) {
        if (command->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *segment = (const void *)command;
            if (segment->vmsize && strcmp(segment->segname, "__PAGEZERO") &&
                strcmp(segment->segname, "__LINKEDIT")) {
                if (!strcmp(segment->segname, "__TEXT"))
                    slide = (uintptr_t)header - segment->vmaddr;
                low = MIN(low, segment->vmaddr);
                high = MAX(high, segment->vmaddr + segment->vmsize);
            }
        }
        command = (const void *)((const char *)command + command->cmdsize);
    }
    if (high <= low) return KERN_INVALID_ADDRESS;
    *size = high - low;
    vm_prot_t current, maximum;
    uintptr_t source = low + slide;
    uintptr_t offset = (uintptr_t)&sample - source;
    if (*size < sizeof(sample) || offset > *size - sizeof(sample)) return KERN_INVALID_ADDRESS;
    kern_return_t result = vm_remap(mach_task_self(), destination, *size, 0, flags,
                                    mach_task_self(), source, FALSE, &current, &maximum,
                                    VM_INHERIT_SHARE);
    if (result != KERN_SUCCESS) return result;
    volatile uint32_t *mirror = (void *)(*destination + offset);
    uint32_t saved = sample;
    sample ^= UINT32_MAX;
    BOOL shared = *mirror == sample;
    sample = saved;
    if (shared) {
        pe2_img_lo = source;
        pe2_img_hi = source + *size;
        return KERN_SUCCESS;
    }
    vm_deallocate(mach_task_self(), *destination, *size);
    return KERN_FAILURE;
}

static BOOL testLayout(vm_address_t base, NSMutableString *log) {
    vm_address_t start = base;
    kern_return_t result = vm_allocate(mach_task_self(), &start, aliasOffset, VM_FLAGS_FIXED);
    if (result != KERN_SUCCESS) {
        [log appendFormat:@"  Guest range: %s\n", mach_error_string(result)];
        return NO;
    }

    BOOL guarded = mprotect((void *)base, 0x10000, PROT_NONE) == 0;
    BOOL ran = execute((void *)base, 0x20000);
    [log appendFormat:@"  Guest range: PASS. Low guard: %@. Translated call: %@\n",
        guarded ? @"PASS" : @"FAIL", ran ? @"PASS (22)" : @"FAIL"];
    vm_address_t alias = base + aliasOffset;
    vm_size_t size = 0;
    result = mapImage(&alias, VM_FLAGS_FIXED, &size);
    BOOL finished = NO;
    if (result == KERN_SUCCESS) {
        [log appendString:@"  Image alias and shared data: PASS\n"];
        vm_address_t tail = (alias + size + 0xffff) & ~(vm_address_t)0xffff;
        if (tail < base + windowSize) {
            vm_size_t length = base + windowSize - tail;
            result = vm_allocate(mach_task_self(), &tail, length, VM_FLAGS_FIXED);
            if (result == KERN_SUCCESS) {
                finished = mprotect((void *)tail, length, PROT_NONE) == 0;
                [log appendFormat:@"  Tail guard: %@\n", finished ? @"PASS" : @"FAIL"];
                if (finished && guarded && ran) {
                    /* The loader and guest thread keep using this window until app exit. */
                    pe2_mem = (uint8_t *)base;
                    [log appendString:runLoaderTest()];
                    return YES;
                }
                vm_deallocate(mach_task_self(), tail, length);
            } else [log appendFormat:@"  Tail reservation: %s\n", mach_error_string(result)];
        }
        vm_deallocate(mach_task_self(), alias, size);
    } else [log appendFormat:@"  Image alias: %s\n", mach_error_string(result)];
    vm_deallocate(mach_task_self(), base, aliasOffset);
    return NO;
}

NSString *runProbe(void) {
    NSMutableString *log = [NSMutableString stringWithString:@"Daisy Windows loader test\n"];
    uint8_t scratch[64] = {0};
    [log appendFormat:@"Translated function: %@\n", execute(scratch, 16) ? @"PASS (22)" : @"FAIL"];
    unsigned limit = TARGET_OS_OSX ? 16384 : 8;
    for (unsigned multiple = 1; multiple < limit; multiple++) {
        [log appendFormat:@"Base %u GiB\n", 4 * multiple];
        if (testLayout(windowSize * multiple, log)) {
            return log;
        }
    }
    [log appendString:@"Full lower-address layout: FAIL\n"];
    vm_address_t anywhere = 0;
    kern_return_t result = vm_allocate(mach_task_self(), &anywhere, aliasOffset, VM_FLAGS_ANYWHERE);
    [log appendFormat:@"2.5 GiB at OS-chosen address: %s\n", mach_error_string(result)];
    if (result == KERN_SUCCESS) vm_deallocate(mach_task_self(), anywhere, aliasOffset);
    anywhere = 0;
    vm_size_t size = 0;
    result = mapImage(&anywhere, VM_FLAGS_ANYWHERE, &size);
    [log appendFormat:@"Image alias at OS-chosen address: %s\n", mach_error_string(result)];
    if (result == KERN_SUCCESS) vm_deallocate(mach_task_self(), anywhere, size);
    return log;
}
