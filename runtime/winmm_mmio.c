/* Read-only WinMM RIFF stream I/O (mmio*) for 32-bit applications. */
#include "pe2.h"
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

enum { mmioBase = 0x61000, chunkNotFound = 265, badRead = 258, badSeek = 260 };
enum { findChunk = 0x10, findRiff = 0x20, findList = 0x40 };
enum { fourccRiff = 0x46464952, fourccList = 0x5453494c };

typedef struct { uint32_t id, size, type, dataOffset, flags; } MmChunk;
typedef struct {
    uint32_t flags, type, proc, error, task, size, buffer, next, endRead, endWrite;
    int32_t bufferOffset, diskOffset;
    uint32_t extra[5], handle;
} MmInfo;
_Static_assert(sizeof(MmInfo) == 72, "MMIOINFO x86 size");

typedef struct {
    int fd;
    uint32_t handle, length, position, offset, count;
    uint8_t *buffer;
} MmStream;

static MmStream g_streams[128];
static const uint32_t g_bufcap = 8192;

static MmStream *mm_find(uint32_t handle) {
    uint32_t i = handle - mmioBase;
    return i < sizeof(g_streams) / sizeof(*g_streams) && g_streams[i].handle == handle ? &g_streams[i] : NULL;
}
static ssize_t mm_read_at(MmStream *s, uint32_t offset, void *bytes, uint32_t size) {
    return pread(s->fd, bytes, size, offset);
}
static MmInfo mm_describe(MmStream *s) {
    uint32_t buf = A32(s->buffer);
    return (MmInfo){
        .type = 0x204b5344, .size = g_bufcap, .buffer = buf,
        .next = buf + s->position - s->offset, .endRead = buf + s->count,
        .endWrite = buf + g_bufcap, .bufferOffset = (int32_t)s->offset,
        .diskOffset = (int32_t)(s->offset + s->count), .handle = s->handle
    };
}
static uint32_t mm_fill(MmStream *s) {
    ssize_t n = mm_read_at(s, s->position, s->buffer, g_bufcap);
    if (n < 0) return badRead;
    s->offset = s->position;
    s->count = (uint32_t)n;
    return 0;
}
static uint32_t mm_apply_cursor(MmStream *s, const MmInfo *info) {
    uint32_t buf = A32(s->buffer);
    if (info->bufferOffset != (int32_t)s->offset || info->buffer != buf ||
        info->next < buf || info->next - buf > s->count) return 11;
    s->position = s->offset + info->next - buf;
    return 0;
}

NATIVE(winmm, mmioOpenA, 3) {
    if (!a[0] || (a[2] & 0x1003)) return 0; /* read-only disk files */
    char *path = win2host(P(a[0]));
    int fd = open(path, O_RDONLY);
    free(path);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size > INT32_MAX) {
        if (fd >= 0) close(fd);
        if (a[1]) ((MmInfo *)P(a[1]))->error = 257;
        return 0;
    }
    for (size_t i = 0; i < sizeof(g_streams) / sizeof(*g_streams); ++i) {
        if (g_streams[i].handle) continue;
        uint8_t *buf = lo_alloc(g_bufcap, 0);
        if (!buf) break;
        g_streams[i] = (MmStream){.fd = fd, .handle = mmioBase + (uint32_t)i, .length = (uint32_t)st.st_size, .buffer = buf};
        return g_streams[i].handle;
    }
    close(fd);
    if (a[1]) ((MmInfo *)P(a[1]))->error = 256;
    return 0;
}
NATIVE(winmm, mmioClose, 2) {
    MmStream *s = mm_find(a[0]);
    if (!s) return 5;
    int r = close(s->fd);
    lo_free(s->buffer);
    *s = (MmStream){0};
    return r == 0 ? 0 : 257;
}
NATIVE(winmm, mmioSeek, 3) {
    MmStream *s = mm_find(a[0]);
    if (!s || a[2] > 2) return UINT32_MAX;
    int64_t origin = a[2] == 0 ? 0 : (a[2] == 1 ? s->position : s->length);
    int64_t pos = origin + (int32_t)a[1];
    if (pos < 0 || pos > INT32_MAX) return UINT32_MAX;
    return s->position = (uint32_t)pos;
}
NATIVE(winmm, mmioRead, 3) {
    MmStream *s = mm_find(a[0]);
    if (!s || (!a[1] && a[2]) || a[2] > INT32_MAX) return UINT32_MAX;
    ssize_t n = mm_read_at(s, s->position, P(a[1]), a[2]);
    if (n < 0) return UINT32_MAX;
    s->position += (uint32_t)n;
    return (uint32_t)n;
}
NATIVE(winmm, mmioGetInfo, 3) {
    MmStream *s = mm_find(a[0]);
    if (!s || !a[1]) return 5;
    if (s->position < s->offset || s->position >= s->offset + s->count) {
        uint32_t err = mm_fill(s);
        if (err) return err;
    }
    *(MmInfo *)P(a[1]) = mm_describe(s);
    return 0;
}
NATIVE(winmm, mmioSetInfo, 3) {
    MmStream *s = mm_find(a[0]);
    return s && a[1] ? mm_apply_cursor(s, P(a[1])) : 5;
}
NATIVE(winmm, mmioAdvance, 3) {
    MmStream *s = mm_find(a[0]);
    if (!s || !a[1] || a[2]) return 5;
    MmInfo *info = P(a[1]);
    uint32_t err = mm_apply_cursor(s, info);
    if (!err) err = mm_fill(s);
    if (!err) *info = mm_describe(s);
    return err;
}
NATIVE(winmm, mmioDescend, 4) {
    MmStream *s = mm_find(a[0]);
    if (!s || !a[1]) return 5;
    MmChunk *out = P(a[1]), *parent = a[2] ? P(a[2]) : NULL;
    uint64_t limit = parent ? (uint64_t)parent->dataOffset + parent->size : s->length;
    if (limit > s->length) return badRead;
    uint32_t flags = a[3];
    uint32_t pos = s->position;
    while ((uint64_t)pos + 8 <= limit) {
        uint32_t fields[2], type = 0;
        if (mm_read_at(s, pos, fields, sizeof(fields)) != sizeof(fields)) return badRead;
        MmChunk ch = {.id = fields[0], .size = fields[1], .dataOffset = pos + 8};
        uint64_t end = (uint64_t)ch.dataOffset + ch.size;
        if (end > limit) return badRead;
        bool container = ch.id == fourccRiff || ch.id == fourccList;
        if (container && (ch.size < 4 || mm_read_at(s, ch.dataOffset, &type, 4) != 4)) return badRead;
        bool match = flags & findRiff ? ch.id == fourccRiff && type == out->type :
                     flags & findList ? ch.id == fourccList && type == out->type :
                     flags & findChunk ? ch.id == out->id : true;
        if (match) {
            ch.type = type;
            *out = ch;
            s->position = ch.dataOffset + (container ? 4 : 0);
            return 0;
        }
        pos = (uint32_t)(end + (ch.size & 1));
    }
    return chunkNotFound;
}
NATIVE(winmm, mmioAscend, 3) {
    MmStream *s = mm_find(a[0]);
    if (!s || !a[1]) return 5;
    const MmChunk *ch = P(a[1]);
    uint64_t end = (uint64_t)ch->dataOffset + ch->size + (ch->size & 1);
    if (end > s->length) return badSeek;
    s->position = (uint32_t)end;
    return 0;
}
