/* m64: C library calls whose structures differ between what an old program was built for and the Mac's today
   (runtime/m64/m64.h). Raw handlers by imported name (m64glue.c m64_raw_name_only). */
#include "m64.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
static void ret(cpu_t *c, uint64_t v) { c->r[0] = v; c->eip = LD64(0, c->r[4]); c->r[4] += 8; }

/* ---------------------------------------------------------------- 32-bit inode layouts (programs before 10.6)
   A program built for Mac OS X 10.5 imports plain stat, lstat, fstat, readdir, readdir_r, statfs and fstatfs, whose
   structures are the 32-bit-inode ones; the $INODE64 names are today's layout, the only one arm64 has. Binding the
   plain names to arm64's functions wrote 144-byte stat records into the program's 120-byte ones, and its readdir read
   names from the wrong offset. These calls fill the program's legacy structures from today's. Layouts as the SDK
   gives them with _DARWIN_NO_64_BIT_INODE for x86_64: struct stat 120 bytes, dirent 264, statfs 336. */
#include <sys/stat.h>
#include <sys/mount.h>
#include <dirent.h>
static void stat_old(const struct stat *s, uint8_t *o) {
    memset(o, 0, 120);
    int32_t dev = s->st_dev, rdev = s->st_rdev; uint32_t ino = (uint32_t)s->st_ino;
    memcpy(o + 0, &dev, 4); memcpy(o + 4, &ino, 4); memcpy(o + 8, &s->st_mode, 2); memcpy(o + 10, &s->st_nlink, 2);
    memcpy(o + 12, &s->st_uid, 4); memcpy(o + 16, &s->st_gid, 4); memcpy(o + 20, &rdev, 4);
    memcpy(o + 24, &s->st_atimespec, 16); memcpy(o + 40, &s->st_mtimespec, 16); memcpy(o + 56, &s->st_ctimespec, 16);
    memcpy(o + 72, &s->st_size, 8); memcpy(o + 80, &s->st_blocks, 8); memcpy(o + 88, &s->st_blksize, 4);
    memcpy(o + 92, &s->st_flags, 4); memcpy(o + 96, &s->st_gen, 4);
}
static void raw_stat_old(cpu_t *c, uint64_t fn) {
    (void)fn; struct stat s; int r = stat((const char *)(uintptr_t)c->r[7], &s);
    if (!r) stat_old(&s, (uint8_t *)(uintptr_t)c->r[6]); ret(c, (uint64_t)(int64_t)r);
}
static void raw_lstat_old(cpu_t *c, uint64_t fn) {
    (void)fn; struct stat s; int r = lstat((const char *)(uintptr_t)c->r[7], &s);
    if (!r) stat_old(&s, (uint8_t *)(uintptr_t)c->r[6]); ret(c, (uint64_t)(int64_t)r);
}
static void raw_fstat_old(cpu_t *c, uint64_t fn) {
    (void)fn; struct stat s; int r = fstat((int)c->r[7], &s);
    if (!r) stat_old(&s, (uint8_t *)(uintptr_t)c->r[6]); ret(c, (uint64_t)(int64_t)r);
}
static int dirent_old(const struct dirent *d, uint8_t *o) {   /* the record's length */
    uint32_t ino = (uint32_t)d->d_ino; size_t n = d->d_namlen < 255 ? d->d_namlen : 255;
    uint16_t rl = (uint16_t)((8 + n + 1 + 3) & ~3u);
    memset(o, 0, 264); memcpy(o, &ino, 4); memcpy(o + 4, &rl, 2); o[6] = d->d_type; o[7] = (uint8_t)n;
    memcpy(o + 8, d->d_name, n); return rl;
}
/* readdir's record lives until the next readdir of the same directory: one buffer per open directory */
static struct { DIR *d; uint8_t *b; } g_odir[256]; static pthread_mutex_t g_odm = PTHREAD_MUTEX_INITIALIZER;
static uint8_t *odir_buf(DIR *d) {
    pthread_mutex_lock(&g_odm); uint8_t *b = 0; int fr = -1;
    for (int i = 0; i < 256 && !b; i++) { if (g_odir[i].d == d) b = g_odir[i].b; else if (fr < 0 && !g_odir[i].d) fr = i; }
    if (!b) { if (fr < 0) fr = (int)(((uintptr_t)d >> 4) & 255); free(g_odir[fr].b); g_odir[fr].d = d; b = g_odir[fr].b = malloc(264); }
    pthread_mutex_unlock(&g_odm); return b;
}
static void raw_readdir_old(cpu_t *c, uint64_t fn) {
    (void)fn; DIR *d = (DIR *)(uintptr_t)c->r[7]; struct dirent *e = readdir(d);
    if (!e) { ret(c, 0); return; }
    uint8_t *b = odir_buf(d); if (!b) { ret(c, 0); return; }
    dirent_old(e, b); ret(c, (uint64_t)(uintptr_t)b);
}
static void raw_readdir_r_old(cpu_t *c, uint64_t fn) {
    (void)fn; DIR *d = (DIR *)(uintptr_t)c->r[7]; uint8_t *ent = (uint8_t *)(uintptr_t)c->r[6]; uint64_t res = c->r[2];
    struct dirent e, *got = 0;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    int r = readdir_r(d, &e, &got);
#pragma clang diagnostic pop
    if (!r && got) dirent_old(&e, ent);
    if (res) ST64(0, res, got ? (uint64_t)(uintptr_t)ent : 0);
    ret(c, (uint64_t)(int64_t)r);
}
static void raw_closedir_old(cpu_t *c, uint64_t fn) {
    (void)fn; DIR *d = (DIR *)(uintptr_t)c->r[7];
    pthread_mutex_lock(&g_odm); for (int i = 0; i < 256; i++) if (g_odir[i].d == d) { free(g_odir[i].b); g_odir[i].d = 0; g_odir[i].b = 0; } pthread_mutex_unlock(&g_odm);
    ret(c, (uint64_t)(int64_t)closedir(d));
}
static void statfs_old(const struct statfs *s, uint8_t *o) {
    memset(o, 0, 336);
    int64_t v[7] = {s->f_bsize, s->f_iosize, (int64_t)s->f_blocks, (int64_t)s->f_bfree, (int64_t)s->f_bavail, (int64_t)s->f_files, (int64_t)s->f_ffree};
    memcpy(o + 8, v, sizeof v); memcpy(o + 64, &s->f_fsid, 8); memcpy(o + 72, &s->f_owner, 4);
    int16_t ty = (int16_t)s->f_type; memcpy(o + 78, &ty, 2); int64_t fl = s->f_flags; memcpy(o + 80, &fl, 8);
    strncpy((char *)o + 104, s->f_fstypename, 14); strncpy((char *)o + 119, s->f_mntonname, 89); strncpy((char *)o + 209, s->f_mntfromname, 89);
}
static void raw_statfs_old(cpu_t *c, uint64_t fn) {
    (void)fn; struct statfs s; int r = statfs((const char *)(uintptr_t)c->r[7], &s);
    if (!r) statfs_old(&s, (uint8_t *)(uintptr_t)c->r[6]); ret(c, (uint64_t)(int64_t)r);
}
static void raw_fstatfs_old(cpu_t *c, uint64_t fn) {
    (void)fn; struct statfs s; int r = fstatfs((int)c->r[7], &s);
    if (!r) statfs_old(&s, (uint8_t *)(uintptr_t)c->r[6]); ret(c, (uint64_t)(int64_t)r);
}
/* ___chkstk_darwin: an x86-64 function with a frame over a page calls it with the frame's size in rax, then subtracts
   rax from rsp; it probes the pages and returns every register as it was. Bound to the Mac's arm64 one (which takes
   its size in x15) through the untyped call, rax came back as x0, the program's rdi: main's 11 KB frame became one of
   argc bytes, its locals lay under its stack pointer, and calls overwrote them (the Java launcher's stack canary,
   exit 134). The program's stack is mapped whole (m64glue.c m64_cpu), so nothing needs probing: it returns. */
static void raw_chkstk(cpu_t *c, uint64_t fn) { (void)fn; c->eip = LD64(0, c->r[4]); c->r[4] += 8; }
void m64_posix_init(void) {
    m64_raw_name_only("___chkstk_darwin", raw_chkstk);
    m64_raw_name_only("stat", raw_stat_old); m64_raw_name_only("lstat", raw_lstat_old); m64_raw_name_only("fstat", raw_fstat_old);
    m64_raw_name_only("readdir", raw_readdir_old); m64_raw_name_only("readdir_r", raw_readdir_r_old); m64_raw_name_only("closedir", raw_closedir_old);
    m64_raw_name_only("statfs", raw_statfs_old); m64_raw_name_only("fstatfs", raw_fstatfs_old);
}

