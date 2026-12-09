/* A static x86-64 Linux program with no C library: the system calls GLib, GIO and GTK make beyond hello.c's (found on
   mousepad's closure, docs/LINUX.md 5b), each checked against what Linux answers. tests/linux/build.sh builds it as a
   static-pie and runs it as a Mac program: no line with BAD, last line "done", exit 42. */
typedef unsigned long u64;
typedef unsigned int u32;

static long sc(long n, long a, long b, long c, long d, long e, long f) {
    register long r10 __asm__("r10") = d, r8 __asm__("r8") = e, r9 __asm__("r9") = f;
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "memory");
    return r;
}
/* the compiler writes zero-filled arrays and structure copies as calls to these even with -ffreestanding: with no C
   library they must be here (-fno-builtin keeps these loops from becoming calls to themselves) */
void *memset(void *d, int c, unsigned long n) { unsigned char *p = d; while (n--) *p++ = (unsigned char)c; return d; }
void *memcpy(void *d, const void *s, unsigned long n) { unsigned char *p = d; const unsigned char *q = s; while (n--) *p++ = *q++; return d; }
static u64 len(const char *s) { u64 n = 0; while (s[n]) n++; return n; }
static void out(const char *s) { sc(1, 1, (long)s, (long)len(s), 0, 0, 0); }
static void num(long v) {
    char b[24]; int k = 23; b[k] = 0; int neg = v < 0; u64 u = neg ? -(u64)v : (u64)v;
    do { b[--k] = (char)('0' + u % 10); u /= 10; } while (u);
    if (neg) b[--k] = '-';
    out(b + k);
}
static void check(int ok, const char *what, long got) { out(ok ? "" : "BAD "); out(what); if (!ok) { out(" (got "); num(got); out(")"); } out("\n"); }
static void cpy(char *d, const char *s) { while ((*d++ = *s++)) {} }
static void cat(char *d, const char *s) { while (*d) d++; cpy(d, s); }

enum { AT_FDCWD = -100, O_RDWR = 2, O_CREAT = 0100, O_TRUNC = 01000, EAGAIN = 11, ENOSYS = 38, ENODATA = 61, EEXIST = 17 };

void _start_c(long *sp) {
    char **envp = (char **)(sp + 1 + sp[0] + 1); const char *tmp = "/tmp";
    for (char **e = envp; *e; e++) { const char *s = *e; if (s[0] == 'T' && s[1] == 'M' && s[2] == 'P' && s[3] == 'D' && s[4] == 'I' && s[5] == 'R' && s[6] == '=') tmp = s + 7; }
    char path[512]; cpy(path, tmp); cat(path, "/daisy-fscalls-probe"); char path2[512]; cpy(path2, path); cat(path2, "-2");
    sc(87, (long)path, 0, 0, 0, 0, 0); sc(87, (long)path2, 0, 0, 0, 0, 0);

    long fd = sc(257, AT_FDCWD, (long)path, O_RDWR | O_CREAT | O_TRUNC, 0644, 0, 0);
    check(fd >= 0, "openat creates the test file", fd);
    sc(1, fd, (long)"hello", 5, 0, 0, 0);

    /* statx: size, mode, and the device numbers makedev turns back into stat's st_dev */
    unsigned char sx[256], st[144];
    long r = sc(332, AT_FDCWD, (long)path, 0, 0xfff, (long)sx, 0);
    long r2 = sc(262, AT_FDCWD, (long)path, (long)st, 0, 0, 0);
    u64 size = *(u64 *)(sx + 40); u32 mode = *(unsigned short *)(sx + 28);
    u32 maj = *(u32 *)(sx + 136), min = *(u32 *)(sx + 140);
    u64 dev = ((u64)(maj & 0xfff) << 8) | ((u64)(maj & ~0xfffu) << 32) | (min & 0xff) | ((u64)(min & ~0xffu) << 12);
    check(r == 0 && r2 == 0 && size == 5 && (mode & 0170000) == 0100000 && (mode & 0777) == 0644, "statx: size 5, a regular file, mode 644", r ? r : (long)size);
    check(dev == *(u64 *)st, "statx: the device, through makedev, is stat's st_dev", (long)dev);

    /* statfs and fstatfs: a block size and block counts, a known type magic */
    unsigned char sf[120];
    r = sc(137, (long)tmp, (long)sf, 0, 0, 0, 0);
    check(r == 0 && *(u64 *)(sf + 8) > 0 && *(u64 *)(sf + 16) > 0 && (*(u64 *)sf == 0xEF53 || *(u64 *)sf == 0x6969), "statfs: block size, blocks, a local or remote type", r);
    r = sc(138, fd, (long)sf, 0, 0, 0, 0);
    check(r == 0 && *(u64 *)(sf + 8) > 0, "fstatfs on the open file", r);

    /* ftruncate, fchmod, utimensat (UTIME_OMIT keeps one time), renameat2 NOREPLACE, flock */
    check(sc(77, fd, 2, 0, 0, 0, 0) == 0 && (sc(332, AT_FDCWD, (long)path, 0, 0xfff, (long)sx, 0), *(u64 *)(sx + 40) == 2), "ftruncate to 2 bytes", *(long *)(sx + 40));
    check(sc(91, fd, 0600, 0, 0, 0, 0) == 0 && (sc(332, AT_FDCWD, (long)path, 0, 0xfff, (long)sx, 0), (*(unsigned short *)(sx + 28) & 0777) == 0600), "fchmod 600", *(unsigned short *)(sx + 28) & 0777);
    long tv[4] = {1000000000, 0, 0, (1 << 30) - 2};             /* atime 1e9, mtime omitted */
    r = sc(280, AT_FDCWD, (long)path, (long)tv, 0, 0, 0);
    sc(332, AT_FDCWD, (long)path, 0, 0xfff, (long)sx, 0);
    check(r == 0 && *(long *)(sx + 64) == 1000000000 && *(long *)(sx + 112) != 1000000000, "utimensat: atime set, mtime left (UTIME_OMIT)", r ? r : *(long *)(sx + 64));
    check(sc(73, fd, 2 | 4, 0, 0, 0, 0) == 0 && sc(73, fd, 8, 0, 0, 0, 0) == 0, "flock LOCK_EX|LOCK_NB, then LOCK_UN", 0);
    long f2 = sc(257, AT_FDCWD, (long)path2, O_RDWR | O_CREAT, 0644, 0, 0); sc(3, f2, 0, 0, 0, 0, 0);
    r = sc(316, AT_FDCWD, (long)path, AT_FDCWD, (long)path2, 1, 0);
    check(r == -EEXIST, "renameat2 RENAME_NOREPLACE onto an existing name: EEXIST", r);

    /* xattrs: set, get, a missing one is ENODATA */
    r = sc(190, fd, (long)"user.daisy", (long)"v1", 2, 0, 0);
    char xv[8] = {0}; long g = sc(193, fd, (long)"user.daisy", (long)xv, sizeof xv, 0, 0);
    check(r == 0 && g == 2 && xv[0] == 'v' && xv[1] == '1', "fsetxattr then fgetxattr", r ? r : g);
    check(sc(193, fd, (long)"user.none", (long)xv, sizeof xv, 0, 0) == -ENODATA, "fgetxattr of a missing name: ENODATA", 0);

    /* eventfd2: EFD_NONBLOCK; a read at zero is EAGAIN; writes add; poll sees it readable; a read takes it all */
    long ev = sc(290, 0, 04000, 0, 0, 0, 0);
    u64 v = 0;
    check(ev >= 0 && sc(0, ev, (long)&v, 8, 0, 0, 0) == -EAGAIN, "eventfd2: a read at zero is EAGAIN", ev);
    v = 2; sc(1, ev, (long)&v, 8, 0, 0, 0); v = 3; sc(1, ev, (long)&v, 8, 0, 0, 0);
    struct { int fd; short ev, rev; } pf = {(int)ev, 1, 0};
    r = sc(7, (long)&pf, 1, 0, 0, 0, 0);
    v = 0; long rd = sc(0, ev, (long)&v, 8, 0, 0, 0);
    check(r == 1 && (pf.rev & 1) && rd == 8 && v == 5, "eventfd2: two writes (2, 3) poll readable and read back as 5", (long)v);
    pf.rev = 0; r = sc(7, (long)&pf, 1, 0, 0, 0, 0);
    check(r == 0, "eventfd2: read to zero, it no longer polls readable", r);

    /* epoll: an eventfd in an epoll set reports EPOLLIN with the program's data, once level-triggered */
    long ep = sc(291, 0, 0, 0, 0, 0, 0);
    struct __attribute__((packed)) { u32 events; u64 data; } ee = {1, 0x1122334455667788ull}, got[4];
    r = sc(233, ep, 1, ev, (long)&ee, 0, 0);
    long n0 = sc(232, ep, (long)got, 4, 0, 0, 0);
    v = 1; sc(1, ev, (long)&v, 8, 0, 0, 0);
    long n1 = sc(232, ep, (long)got, 4, 100, 0, 0);
    check(ep >= 0 && r == 0 && n0 == 0 && n1 == 1 && (got[0].events & 1) && got[0].data == 0x1122334455667788ull, "epoll: nothing, then the eventfd's EPOLLIN with its 64-bit data (12-byte packed events)", n1);
    check(sc(233, ep, 1, ev, (long)&ee, 0, 0) == -EEXIST, "epoll_ctl ADD twice: EEXIST", 0);
    check(sc(233, ep, 2, ev, 0, 0, 0) == 0 && sc(232, ep, (long)got, 4, 0, 0, 0) == 0, "epoll_ctl DEL: no more events", 0);

    /* memfd_create: a descriptor that truncates, writes and reads back */
    long mf = sc(319, (long)"daisy", 1, 0, 0, 0, 0);
    char mb[4] = {0};
    check(mf >= 0 && sc(77, mf, 4096, 0, 0, 0, 0) == 0 && sc(18, mf, (long)"abc", 3, 100, 0, 0) == 3 && sc(17, mf, (long)mb, 3, 100, 0, 0) == 3 && mb[2] == 'c', "memfd_create: truncate, pwrite, pread", mf);

    /* refused on purpose, quietly: GLib falls back without them */
    check(sc(294, 0, 0, 0, 0, 0, 0) == -ENOSYS, "inotify_init1: ENOSYS (GLib then polls files)", 0);
    check(sc(436, 3, ~0u, 0, 0, 0, 0) == -ENOSYS, "close_range: ENOSYS (GLib closes one by one)", 0);

    /* identity */
    u32 ru[3] = {9, 9, 9};
    check(sc(118, (long)&ru[0], (long)&ru[1], (long)&ru[2], 0, 0, 0) == 0 && ru[0] == (u32)sc(102, 0, 0, 0, 0, 0, 0), "getresuid: the real uid getuid gives", ru[0]);
    u32 cpu = 99; check(sc(309, (long)&cpu, 0, 0, 0, 0, 0) == 0 && cpu == 0, "getcpu", cpu);

    /* the reviewer's batch */
    struct { short type, whence; int pad; long start, len; int pid, pad2; } fl = {1, 0, 0, 0, 0, 0, 0};   /* F_WRLCK, whole file */
    r = sc(72, fd, 6, (long)&fl, 0, 0, 0);                                  /* F_SETLK */
    struct { short type, whence; int pad; long start, len; int pid, pad2; } q = {1, 0, 0, 0, 0, 0, 0};
    long r3 = sc(72, fd, 5, (long)&q, 0, 0, 0);                             /* F_GETLK: our own lock does not conflict */
    check(r == 0 && r3 == 0 && q.type == 2, "fcntl F_SETLK takes a write lock, F_GETLK (this process) reports F_UNLCK", r ? r : r3);
    fl.type = 2; check(sc(72, fd, 6, (long)&fl, 0, 0, 0) == 0, "fcntl F_SETLK F_UNLCK", 0);
    check(sc(292, fd, fd, 0, 0, 0, 0) == -22, "dup3 onto the same descriptor: EINVAL", 0);
    long pg = sc(9, 0, 65536, 3, 0x22, -1, 0);                              /* anonymous, private, read-write */
    char *pm = (char *)pg; for (int k = 0; k < 65536; k++) pm[k] = 7;
    sc(28, pg + 4096, 32768, 4, 0, 0, 0);                                   /* MADV_DONTNEED on 32 KB from 4 KB in */
    int z = 1; for (int k = 4096; k < 4096 + 32768; k++) if (pm[k]) z = 0;
    check(z && pm[0] == 7 && pm[4096 + 32768] == 7, "madvise MADV_DONTNEED: the range reads back zero, the bytes around it kept", z);
    /* mremap: grown (moved if it must), the old bytes kept, the new ones zero; then shrunk in place */
    long rm = sc(25, pg, 65536, 1 << 20, 1, 0, 0);                        /* MREMAP_MAYMOVE */
    check(rm > 0 && ((char *)rm)[0] == 7 && ((char *)rm)[65535] == 7 && ((char *)rm)[(1 << 20) - 1] == 0, "mremap: 64 KB grown to 1 MB keeps its bytes, the rest zero", rm);
    check(rm > 0 && sc(25, rm, 1 << 20, 4096, 0, 0, 0) == rm, "mremap: shrunk in place", rm);
    /* a file mapping at a 4 KB offset (not a 16 KB host page): its bytes, as Linux maps them */
    long f3 = sc(257, AT_FDCWD, (long)path2, O_RDWR | O_TRUNC, 0644, 0, 0);
    static char blk[8192]; for (int k = 0; k < 8192; k++) blk[k] = (char)(k / 4096 + 'A');
    sc(1, f3, (long)blk, 8192, 0, 0, 0);
    long mp = sc(9, 0, 4096, 1, 2, f3, 4096);                               /* PROT_READ, MAP_PRIVATE, offset 4096 */
    check(mp > 0 && ((char *)mp)[0] == 'B' && ((char *)mp)[4095] == 'B', "mmap of a file at a 4 KB offset: the second 4 KB, 'B'", mp);
    sc(3, f3, 0, 0, 0, 0, 0);
    char pr[256] = {0}; long pf2 = sc(2, (long)"/proc/self/status", 0, 0, 0, 0, 0); long pn = pf2 >= 0 ? sc(0, pf2, (long)pr, 255, 0, 0, 0) : pf2;
    int hasp = 0; for (int k = 0; k + 4 < pn; k++) if (pr[k] == '\n' && pr[k + 1] == 'P' && pr[k + 2] == 'i' && pr[k + 3] == 'd' && pr[k + 4] == ':') hasp = 1;
    check(pn > 0 && hasp, "/proc/self/status has a Pid: line", pn);
    char lk[512] = {0}; char fdp[32]; cpy(fdp, "/proc/self/fd/"); char dn[4] = {(char)('0' + fd % 10), 0}; cat(fdp, dn);
    long ln = fd < 10 ? sc(89, (long)fdp, (long)lk, sizeof lk, 0, 0, 0) : 0;
    int same = ln > 0; for (long k = 0; same && path[k]; k++) if (k >= ln || lk[ln - 1 - k] != path[len(path) - 1 - k]) same = 0;
    check(fd >= 10 || same, "readlink /proc/self/fd/N names the open file", ln);

    sc(3, fd, 0, 0, 0, 0, 0); sc(87, (long)path, 0, 0, 0, 0, 0); sc(87, (long)path2, 0, 0, 0, 0, 0);
    out("done\n");
    sc(231, 42, 0, 0, 0, 0, 0);
}
__asm__(".text\n.globl _start\n_start:\n  xor %ebp, %ebp\n  mov %rsp, %rdi\n  and $-16, %rsp\n  call _start_c\n  hlt\n");
