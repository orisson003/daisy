/* The shim's side of the link to the helper process (plugipc.h): start it, send one request, wait for its reply.
   The helper is the rewritten plug-in, at Contents/Helpers/<executable>-host in the shim's own bundle. */
#pragma once
#include "plugipc.h"
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

typedef struct {
    pid_t pid; int to, from, ato, afrom, dead;
    pipc_shm *sh; char shm_name[64];
    pthread_mutex_t lock, alock;
} pclient;

extern char **environ;
static int pc_full(int fd, void *b, size_t n, int wr) {
    for (size_t d = 0; d < n;) {
        ssize_t r = wr ? write(fd, (const char *)b + d, n - d) : read(fd, (char *)b + d, n - d);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        d += (size_t)r;
    }
    return 0;
}
/* where: any address inside the shim (dladdr names the file it is in) */
static int pc_start(pclient *c, const void *where) {
    memset(c, 0, sizeof *c); pthread_mutex_init(&c->lock, NULL); pthread_mutex_init(&c->alock, NULL); c->dead = 1;
    Dl_info di; if (!dladdr(where, &di) || !di.dli_fname) return -1;
    char helper[2048]; const char *slash = strrchr(di.dli_fname, '/'); if (!slash) return -1;
    /* .../Contents/MacOS/<Name>  ->  .../Contents/Helpers/<Name>-host */
    snprintf(helper, sizeof helper, "%.*s/../Helpers/%s-host", (int)(slash - di.dli_fname), di.dli_fname, slash + 1);
    snprintf(c->shm_name, sizeof c->shm_name, "/m32plug.%d.%lx", getpid(), (unsigned long)(uintptr_t)c & 0xffffff);
    shm_unlink(c->shm_name);
    int fd = shm_open(c->shm_name, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd < 0 || ftruncate(fd, sizeof(pipc_shm))) { if (fd >= 0) close(fd); return -1; }
    c->sh = mmap(NULL, sizeof(pipc_shm), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (c->sh == MAP_FAILED) { close(fd); c->sh = NULL; shm_unlink(c->shm_name); return -1; }
    /* the block itself is also handed over as fd 7: a rewritten Linux helper has no macOS shm_open to find it by name */
    { int g = fcntl(fd, F_DUPFD_CLOEXEC, 10); close(fd); fd = g; }
    int req[2], rep[2], areq[2], arep[2];
    if (pipe(req) || pipe(rep) || pipe(areq) || pipe(arep)) return -1;
    /* above 6 first: a pipe end that was itself 3 to 6 would be overwritten by another dup2 in the child */
    int *all[4] = {req, rep, areq, arep};
    for (int k = 0; k < 4; k++) for (int *f = all[k]; f < all[k] + 2; f++) { int g = fcntl(*f, F_DUPFD_CLOEXEC, 10); close(*f); *f = g; }
    posix_spawn_file_actions_t fa; posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, req[0], 3); posix_spawn_file_actions_adddup2(&fa, rep[1], 4);
    posix_spawn_file_actions_adddup2(&fa, areq[0], 5); posix_spawn_file_actions_adddup2(&fa, arep[1], 6);
    if (fd >= 0) posix_spawn_file_actions_adddup2(&fa, fd, 7);
    /* the helper's environment: the host's, plus where the shared block is */
    int n = 0; while (environ[n]) n++;
    char **env = calloc(n + 2, sizeof *env); char serve[96]; snprintf(serve, sizeof serve, "M32_SERVE=%s", c->shm_name);
    int k = 0; for (int i = 0; i < n; i++) if (strncmp(environ[i], "M32_SERVE=", 10) && strncmp(environ[i], "DYLD_", 5)) env[k++] = environ[i];
    env[k++] = serve; env[k] = NULL;
    char *argv[] = {helper, NULL};
    int r = posix_spawn(&c->pid, helper, &fa, NULL, argv, env);
    posix_spawn_file_actions_destroy(&fa); free(env); if (fd >= 0) close(fd);
    close(req[0]); close(rep[1]); close(areq[0]); close(arep[1]);
    if (r) { close(req[1]); close(rep[0]); close(areq[1]); close(arep[0]); fprintf(stderr, "plug-in shim: cannot start %s: %s\n", helper, strerror(r)); return -1; }
    c->to = req[1]; c->from = rep[0]; c->ato = areq[1]; c->afrom = arep[0]; c->dead = 0;
    signal(SIGPIPE, SIG_IGN);           /* a helper that died must not take the host with it */
    return 0;
}
/* one request: the reply overwrites the message. A helper that is gone answers nothing; the request returns -1. */
static int pc_call(pclient *c, pipc_msg *m) {
    int au = pipc_audio(m); pthread_mutex_t *l = au ? &c->alock : &c->lock;
    pthread_mutex_lock(l);
    int r = -1;
    if (!c->dead) {
        if (pc_full(au ? c->ato : c->to, m, sizeof *m, 1) || pc_full(au ? c->afrom : c->from, m, sizeof *m, 0)) c->dead = 1; else r = 0;
    }
    pthread_mutex_unlock(l);
    return r;
}
static void pc_stop(pclient *c) {
    if (!c->dead) { pipc_msg m = {0}; m.op = PIPC_QUIT; pc_call(c, &m); }
    if (c->to > 0) close(c->to); if (c->from > 0) close(c->from); if (c->ato > 0) close(c->ato); if (c->afrom > 0) close(c->afrom);
    if (c->pid > 0) { int st; for (int i = 0; i < 100 && waitpid(c->pid, &st, WNOHANG) == 0; i++) usleep(10000); kill(c->pid, SIGKILL); waitpid(c->pid, &st, WNOHANG); }
    if (c->sh) { munmap(c->sh, sizeof(pipc_shm)); shm_unlink(c->shm_name); }
    c->dead = 1; c->sh = NULL;
}
