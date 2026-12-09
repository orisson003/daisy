// m64: a program that replaces operator new and delete (docs/MAC64.md, C++). On an Intel Mac its replacement takes
// every allocation libc++ makes for it too (dyld lets the main program's definition win over libc++abi's). Here the
// main program is this arm64 executable: it defines them, and each forwards to the program's own (lifted) function,
// so libdaisycxx's allocations (a string's buffer, a stream's) go where the program's deletes expect them.
// Linked only into a program that has a replacement (tools/build_m64.py); m64_new_guest names the program's own
// functions (0 for a form it does not replace, which then takes the standard default).
//
// Before the program's image is ready (the Mac's own libraries allocate while they start), allocations come from a
// malloc zone of their own, and a delete of one goes back to that zone, never to the program.
#include <cstdint>
#include <cstdlib>
#include <malloc/malloc.h>
#include <new>
extern "C" {
#include "m64.h"
extern const uint64_t m64_new_guest[6];   // new, new[], delete, delete[], delete(p, n), delete[](p, n)
extern int m64_new_ready;                 // set by m64load.c once every image is mapped and bound
}
static malloc_zone_t *early_zone() { static malloc_zone_t *z = malloc_create_zone(0, 0); return z; }
static void *early_new(std::size_t n) {
    void *p = malloc_zone_malloc(early_zone(), n ? n : 1);
    if (!p) throw std::bad_alloc();
    return p;
}
static bool early(void *p) { return p && malloc_zone_from_ptr(p) == early_zone(); }
static void *guest_new(int k, std::size_t n) {
    uint64_t a[1] = {(uint64_t)n};
    return (void *)(uintptr_t)m64_call(m64_new_guest[k], 1, a, 0, 0, 0, 0, 0, 0, 0);
}
static void guest_delete(int k, void *p, std::size_t n, int sized) {
    uint64_t a[2] = {(uint64_t)(uintptr_t)p, (uint64_t)n};
    m64_call(m64_new_guest[k], sized ? 2 : 1, a, 0, 0, 0, 0, 0, 0, 0);
}

void *operator new(std::size_t n) {
    if (!m64_new_ready || !m64_new_guest[0]) return early_new(n);
    return guest_new(0, n);
}
void *operator new[](std::size_t n) {
    if (m64_new_ready && m64_new_guest[1]) return guest_new(1, n);
    return ::operator new(n);
}
void *operator new(std::size_t n, const std::nothrow_t &) noexcept {
    try { return ::operator new(n); } catch (...) { return nullptr; }
}
void *operator new[](std::size_t n, const std::nothrow_t &) noexcept {
    try { return ::operator new[](n); } catch (...) { return nullptr; }
}
void operator delete(void *p) noexcept {
    if (!p) return;
    if (early(p) || !m64_new_guest[2]) { malloc_zone_free(malloc_zone_from_ptr(p) ? malloc_zone_from_ptr(p) : malloc_default_zone(), p); return; }
    guest_delete(2, p, 0, 0);
}
void operator delete[](void *p) noexcept {
    if (p && !early(p) && m64_new_guest[3]) { guest_delete(3, p, 0, 0); return; }
    ::operator delete(p);
}
void operator delete(void *p, std::size_t n) noexcept {
    if (p && !early(p) && m64_new_guest[4]) { guest_delete(4, p, n, 1); return; }
    ::operator delete(p);
}
void operator delete[](void *p, std::size_t n) noexcept {
    if (p && !early(p) && m64_new_guest[5]) { guest_delete(5, p, n, 1); return; }
    ::operator delete[](p);
}
void operator delete(void *p, const std::nothrow_t &) noexcept { ::operator delete(p); }
void operator delete[](void *p, const std::nothrow_t &) noexcept { ::operator delete[](p); }
