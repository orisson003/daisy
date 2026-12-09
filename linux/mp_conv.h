/* What MIPS numbers differently from generic Linux (and i386), for both MIPS routes: the n64 one (linux/mp_abi.c,
   around the 64-bit layer) and the o32 one (linux/lm32_rt.c, around the 32-bit layer). asm/errno.h, fcntl.h, mman.h,
   socket.h, resource.h, ioctls.h and termbits.h of the MIPS headers; both ABIs number these the same. */
#pragma once
#include <stdint.h>
#include <string.h>

/* generic errno -> MIPS errno (1-34 are the same) */
static const uint16_t gen2mips[134] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24,
    25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 45, 78, 46, 89, 93, 90, 41, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 50, 51, 52, 53,
    54, 55, 58, 59, 60, 61, 62, 63, 64, 65, 66, 67, 68, 69, 70, 71, 74, 73, 77, 79, 80, 81, 82, 83, 84, 85, 86, 87, 88, 91,
    92, 94, 95, 96, 97, 98, 99, 120, 121, 122, 123, 124, 125, 126, 127, 128, 129, 130, 131, 132, 133, 134, 143, 144, 145,
    146, 147, 148, 149, 150, 151, 135, 137, 138, 139, 140, 1133, 159, 160, 158, 161, 162, 163, 164, 165, 166, 167, 168};

/* open flags: MIPS -> generic (the x86-64 and i386 numbering the layers read) and back */
static const uint32_t ofl[][2] = {{0x8, 0x400}, {0x10, 0x1000}, {0x80, 0x800}, {0x100, 0x40}, {0x200, 0x200}, {0x400, 0x80},
    {0x800, 0x100}, {0x4000, 0x100000}, {0x2000, 0x8000}, {0x8000, 0x4000}};
static uint64_t oflags_in(uint64_t m) {
    uint64_t g = m & ~(uint64_t)0xeff8;                       /* the access mode and the generic high flags stay */
    for (unsigned k = 0; k < sizeof ofl / sizeof *ofl; k++) if (m & ofl[k][0]) g |= ofl[k][1];
    return g;
}
static uint64_t oflags_out(uint64_t g) {
    uint64_t m = g & ~(uint64_t)(0x40 | 0x80 | 0x100 | 0x400 | 0x800 | 0x1000 | 0x4000 | 0x8000 | 0x100000);
    for (unsigned k = 0; k < sizeof ofl / sizeof *ofl; k++) if (g & ofl[k][1]) m |= ofl[k][0];
    return m;
}
/* O_NONBLOCK in the flags of pipe2, dup3, eventfd2, timerfd_create, accept4 and the socket types (O_CLOEXEC is equal) */
static uint64_t nb_in(uint64_t m) { return (m & ~(uint64_t)0x80) | ((m & 0x80) ? 0x800 : 0); }
static uint64_t sock_type_in(uint64_t m) {
    uint64_t t = m & 0xf, g = t == 1 ? 2 : t == 2 ? 1 : t;   /* SOCK_DGRAM 1 and SOCK_STREAM 2 are swapped */
    return (nb_in(m) & ~(uint64_t)0xf) | g;
}
static int sockopt_in(int o) {
    switch (o) {
    case 0x0004: return 2;  case 0x0008: return 9;  case 0x0010: return 5;  case 0x0020: return 6;  case 0x0080: return 13;
    case 0x0100: return 10; case 0x0200: return 15; case 0x1008: return 3;  case 0x1007: return 4;  case 0x1001: return 7;
    case 0x1002: return 8;  case 0x1003: return 19; case 0x1004: return 18; case 0x1005: return 21; case 0x1006: return 20;
    case 0x1009: return 30; case 0x1028: return 38; case 0x1029: return 39; case 17: return 16; case 18: return 17;
    default: return o;
    }
}
static uint64_t mmap_in(uint64_t m) {
    static const uint32_t t[][2] = {{0x400, 0x4000}, {0x800, 0x20}, {0x1000, 0x100}, {0x2000, 0x800}, {0x4000, 0x1000}, {0x8000, 0x2000}};
    uint64_t g = m & ~(uint64_t)0xfc00;
    for (unsigned k = 0; k < sizeof t / sizeof *t; k++) if (m & t[k][0]) g |= t[k][1];
    return g;
}
static uint64_t rlimit_in(uint64_t r) {
    switch (r) { case 5: return 7; case 6: return 9; case 7: return 5; case 8: return 6; case 9: return 8; default: return r; }
}
/* terminals: the request numbers, and termios (iflag, oflag, cflag, lflag, c_line, c_cc[23]: 40 bytes; generic 36) */
static uint32_t ioctl_in(uint32_t q) {
    switch (q) {
    case 0x540d: return 0x5401; case 0x540e: return 0x5402; case 0x540f: return 0x5403; case 0x5410: return 0x5404;
    case 0x5405: return 0x5409; case 0x5406: return 0x540a; case 0x5407: return 0x540b; case 0x40087468: return 0x5413;
    case 0x80087467: return 0x5414; case 0x40047477: return 0x540f; case 0x80047476: return 0x5410; case 0x7472: return 0x5411;
    case 0x467f: return 0x541b; case 0x667e: return 0x5421; case 0x5480: return 0x540e; case 0x5471: return 0x5422;
    default: return q;
    }
}
static const int8_t cc_m2g[23] = {0, 1, 2, 3, 6, 5, 16, 7, 8, 9, 10, -1, 12, 13, 14, 15, 4, 11, -1, -1, -1, -1, -1};
static uint32_t lflag_swap(uint32_t v, int to_generic) {
    /* IEXTEN 0x100 <-> 0x8000, FLUSHO 0x2000 <-> 0x1000, TOSTOP 0x8000 <-> 0x100 */
    uint32_t keep = v & ~(0x100u | 0x2000 | 0x8000 | 0x1000), out = keep;
    if (to_generic) { if (v & 0x100) out |= 0x8000; if (v & 0x2000) out |= 0x1000; if (v & 0x8000) out |= 0x100; }
    else { if (v & 0x8000) out |= 0x100; if (v & 0x1000) out |= 0x2000; if (v & 0x100) out |= 0x8000; }
    return out;
}
static void termios_in(const uint8_t *m, uint8_t *g) {
    uint32_t w[4]; memcpy(w, m, 16); w[3] = lflag_swap(w[3], 1); memcpy(g, w, 16);
    g[16] = m[16]; memset(g + 17, 0, 19);
    for (int k = 0; k < 23; k++) if (cc_m2g[k] >= 0) g[17 + cc_m2g[k]] = m[17 + k];
}
static void termios_out(const uint8_t *g, uint8_t *m) {
    uint32_t w[4]; memcpy(w, g, 16); w[3] = lflag_swap(w[3], 0); memcpy(m, w, 16);
    m[16] = g[16]; memset(m + 17, 0, 23);
    for (int k = 0; k < 23; k++) if (cc_m2g[k] >= 0) m[17 + k] = g[17 + cc_m2g[k]];
}
/* fcntl commands: MIPS's F_GETLK 14, F_SETOWN 24, F_GETOWN 23 and (o32) F_GETLK64 33, F_SETLK64 34, F_SETLKW64 35;
   the 64-bit generic layer reads x86-64's (5, 8, 9), the 32-bit one i386's (5, 8, 9, 12, 13, 14) */
static uint64_t fcntl_cmd_in(uint64_t c) {
    switch (c) { case 14: return 5; case 24: return 8; case 23: return 9; case 33: return 12; case 34: return 13; case 35: return 14; default: return c; }
}
