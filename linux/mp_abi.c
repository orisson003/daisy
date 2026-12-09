/* What the mips64 n64 ABI numbers differently from the Linux layer (generic Linux numbering, linux/lx_sys.c), both
   ways: linux/la_rt.c calls mp_in on a system call's arguments before lx_sys and mp_out on its result after it.

   MIPS kept the numbers of the systems Linux was first ported from, so they differ in places no other route has to
   care about (asm/errno.h, fcntl.h, mman.h, socket.h, resource.h, ioctls.h, termbits.h, stat.h of
   mips64el-linux-gnuabi64): errno past 34, the open flags, the mmap flags, the socket types and SOL_SOCKET options
   (SOL_SOCKET itself is 0xffff), the resource numbers, the terminal ioctls and termios (23 control characters in
   another order, three local-mode bits), and struct stat (32-bit device numbers and times). A structure the layer
   writes in the generic layout goes to a scratch buffer first and is rewritten into the program's. Signal numbers,
   sigaction, sigaltstack and the signal frame are linux/la_rt.c's (LA_ISA_MIPS64). */
#include "mp_cpu.h"
#include "lx_sysnr.h"
#include <string.h>

#include "mp_conv.h"
int mp_errno(int64_t r) { int64_t e = -r; return e > 0 && e < 134 ? gen2mips[e] : (int)e; }

/* struct stat: generic (lx_sys's put_stat_a64, 128 bytes) -> n64 (104 bytes: 32-bit dev, rdev and times) */
static void stat_out(const uint8_t *g, uint8_t *m) {
    uint64_t dev, ino, rdev, size, blocks, at, an, mt, mn, ct, cn; uint32_t mode, nlink, uid, gid, blksize;
    memcpy(&dev, g, 8); memcpy(&ino, g + 8, 8); memcpy(&mode, g + 16, 4); memcpy(&nlink, g + 20, 4); memcpy(&uid, g + 24, 4);
    memcpy(&gid, g + 28, 4); memcpy(&rdev, g + 32, 8); memcpy(&size, g + 48, 8); memcpy(&blksize, g + 56, 4);
    memcpy(&blocks, g + 64, 8); memcpy(&at, g + 72, 8); memcpy(&an, g + 80, 8); memcpy(&mt, g + 88, 8); memcpy(&mn, g + 96, 8);
    memcpy(&ct, g + 104, 8); memcpy(&cn, g + 112, 8);
    memset(m, 0, 104);
    uint32_t v;
    v = (uint32_t)dev; memcpy(m, &v, 4); memcpy(m + 16, &ino, 8); memcpy(m + 24, &mode, 4); memcpy(m + 28, &nlink, 4);
    memcpy(m + 32, &uid, 4); memcpy(m + 36, &gid, 4); v = (uint32_t)rdev; memcpy(m + 40, &v, 4); memcpy(m + 56, &size, 8);
    v = (uint32_t)at; memcpy(m + 64, &v, 4); v = (uint32_t)an; memcpy(m + 68, &v, 4);
    v = (uint32_t)mt; memcpy(m + 72, &v, 4); v = (uint32_t)mn; memcpy(m + 76, &v, 4);
    v = (uint32_t)ct; memcpy(m + 80, &v, 4); v = (uint32_t)cn; memcpy(m + 84, &v, 4);
    memcpy(m + 88, &blksize, 4); memcpy(m + 96, &blocks, 8);
}
static int stat_arg(int id) {
    if (id == LX_fstat || id == LX_stat || id == LX_lstat) return 1;
    if (id == LX_newfstatat) return 2;
    return -1;
}

void mp_in(int id, uint64_t *a, mp_scratch *s) {
    s->user = 0;
    int k = stat_arg(id);
    if (k >= 0 && a[k]) { s->user = a[k]; a[k] = (uint64_t)(uintptr_t)s->buf; return; }
    switch (id) {
    case LX_open: a[1] = oflags_in(a[1]); break;
    case LX_openat: a[2] = oflags_in(a[2]); break;
    case LX_fcntl: a[1] = fcntl_cmd_in(a[1]); if (a[1] == 4) a[2] = oflags_in(a[2]); break;
    case LX_mmap: a[3] = mmap_in(a[3]); break;
    case LX_pipe2: case LX_eventfd2: case LX_timerfd_create: a[1] = nb_in(a[1]); break;
    case LX_dup3: a[2] = nb_in(a[2]); break;
    case LX_accept4: a[3] = nb_in(a[3]); break;
    case LX_socket: case LX_socketpair: a[1] = sock_type_in(a[1]); break;
    case LX_setsockopt: case LX_getsockopt:
        if (a[1] == 0xffff) { a[1] = 1; a[2] = (uint64_t)sockopt_in((int)a[2]); }
        break;
    case LX_getrlimit: a[0] = rlimit_in(a[0]); break;
    case LX_prlimit64: a[1] = rlimit_in(a[1]); break;
    case LX_ioctl: {
        uint32_t q = (uint32_t)a[1], g = ioctl_in(q);
        if ((q == 0x540e || q == 0x540f || q == 0x5410) && a[2]) {
            termios_in((const uint8_t *)(uintptr_t)a[2], s->buf); s->user = a[2]; a[2] = (uint64_t)(uintptr_t)s->buf;
        } else if (q == 0x540d && a[2]) { s->user = a[2]; a[2] = (uint64_t)(uintptr_t)s->buf; }
        a[1] = g;
        break;
    }
    }
}

int64_t mp_out(int id, const uint64_t *a, int64_t r, mp_scratch *s) {
    if (s->user && r >= 0) {
        if (stat_arg(id) >= 0) stat_out(s->buf, (uint8_t *)(uintptr_t)s->user);
        else if (id == LX_ioctl && a[1] == 0x5401) termios_out(s->buf, (uint8_t *)(uintptr_t)s->user);
    }
    if (id == LX_fcntl && a[1] == 3 && r >= 0) r = (int64_t)oflags_out((uint64_t)r);
    if (id == LX_getsockopt && r == 0 && a[1] == 1 && a[2] == 3 && a[3]) {   /* SO_TYPE: the socket type back */
        int32_t *v = (int32_t *)(uintptr_t)a[3]; if (*v == 1) *v = 2; else if (*v == 2) *v = 1;
    }
    return r;
}
