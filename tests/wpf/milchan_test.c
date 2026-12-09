/* Selftest for w64/wpfgfx_chan.c: the milcore transport driven the way PresentationCore's DUCE drives it (connection,
   channel, resources by handle, fixed and variable-size commands, separate batches, commit, sync flush), the recorder
   read back byte for byte, the engine's handle table and bitmap ownership, notifications, and event proxies.

     clang -DDAISY_MANAGED -fsanitize=address -g -O0 -I w64 tests/wpf/milchan_test.c w64/wpfgfx_chan.c w64/wpfgfx_draw.c \
       w64/wpfgfx.c w64/wic.c w64/dwrite.c w64/wpfclass.c -framework CoreFoundation -framework CoreGraphics -framework CoreText -framework ImageIO -o build/wpf/milchan_test
     build/wpf/milchan_test build/wpf/mil.rec && python3 tools/milreplay.py build/wpf/mil.rec */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int32_t HR;
typedef struct { uint32_t a; uint16_t b, c; uint8_t d[8]; } G;
HR w_wpfgfx_cor3_MilVersionCheck(uint32_t);
HR w_wpfgfx_cor3_WgxConnection_Create(int32_t, void **);
HR w_wpfgfx_cor3_WgxConnection_Disconnect(void *);
HR w_wpfgfx_cor3_MilConnection_CreateChannel(void *, void *, void **);
HR w_wpfgfx_cor3_MilConnection_DestroyChannel(void *);
HR w_wpfgfx_cor3_MilChannel_GetMarshalType(void *, int32_t *);
HR w_wpfgfx_cor3_MilChannel_SetNotificationWindow(void *, void *, uint32_t);
HR w_wpfgfx_cor3_MilChannel_BeginCommand(void *, const void *, uint32_t, uint32_t);
HR w_wpfgfx_cor3_MilChannel_AppendCommandData(void *, const void *, uint32_t);
HR w_wpfgfx_cor3_MilChannel_EndCommand(void *);
HR w_wpfgfx_cor3_MilResource_SendCommand(const void *, uint32_t, int32_t, void *);
HR w_wpfgfx_cor3_MilChannel_CloseBatch(void *);
HR w_wpfgfx_cor3_MilChannel_CommitChannel(void *);
HR w_wpfgfx_cor3_MilComposition_SyncFlush(void *);
HR w_wpfgfx_cor3_MilResource_CreateOrAddRefOnChannel(void *, uint32_t, uint32_t *);
HR w_wpfgfx_cor3_MilResource_ReleaseOnChannel(void *, uint32_t, int32_t *);
HR w_wpfgfx_cor3_MilResource_GetRefCountOnChannel(void *, uint32_t, uint32_t *);
HR w_wpfgfx_cor3_MilResource_DuplicateHandle(void *, uint32_t, void *, uint32_t *);
HR w_wpfgfx_cor3_MilResource_SendCommandBitmapSource(uint32_t, void *, void *);
HR w_wpfgfx_cor3_MilResource_CreateCWICWrapperBitmap(void *, void **);
HR w_wpfgfx_cor3_MilComposition_PeekNextMessage(void *, void *, size_t, int32_t *);
HR w_wpfgfx_cor3_MilComposition_WaitForNextMessage(void *, int32_t, void **, int32_t, uint32_t, int32_t *);
HR w_wpfgfx_cor3_MilVisualTarget_AttachToHwnd(void *);
HR w_wpfgfx_cor3_MILCreateEventProxy(const void *, void **);
void w_wpfgfx_cor3_MilCompositionEngine_EnterCompositionEngineLock(void);
void w_wpfgfx_cor3_MilCompositionEngine_ExitCompositionEngineLock(void);
uint32_t w_wpfgfx_cor3_MILRelease(void *);
uint32_t w_wpfgfx_cor3_MILAddRef(void *);
HR w_windowscodecs_WICCreateImagingFactory_Proxy(uint32_t, void **);
HR w_windowscodecs_IWICImagingFactory_CreateBitmap_Proxy(void *, uint32_t, uint32_t, const G *, int, void **);
void wpfgfx_post(uint32_t, uint32_t, const void *, uint32_t);
void wpfgfx_record_reset(void);
uint32_t wpfgfx_engine_lookup(uint32_t, uint32_t, void **);
uint32_t wpfgfx_channel_id(void *);
HR wpfgfx_raise_event(void *, const void *, uint32_t);

/* the layer's own lookups this test does not link: no window gets a PostMessage, no Windows path is opened */
void *w64_native_fn(const char *d, const char *n) { return 0; }
int w64_hpath(const char *w, char *o, int n) { return 0; }
void w64_argb(void *dc, int x, int y, int w, int h, const void *px, int sw, int sh, int grey) {}   /* GDI's blit: no window here */

static int ok, bad;
static void arm(const char *name, int cond, const char *fmt, ...) {
    char got[256]; va_list ap; va_start(ap, fmt); vsnprintf(got, sizeof got, fmt, ap); va_end(ap);
    printf("%s %s (got %s)\n", cond ? "ok  " : "FAIL", name, got); if (cond) ok++; else bad++;
}
enum { TYPE_VISUAL = 39, TYPE_RENDERDATA = 43, TYPE_HWNDRENDERTARGET = 46 };
enum { CmdCreate = 0x07, CmdDelete = 0x08, CmdDup = 0x09, CmdBitmapSource = 0x0c, CmdRenderData = 0x18, CmdSetOffset = 0x1b,
       CmdSetVBlank = 0x05, CmdSyncFlush = 0x01 };

/* the recording, read back */
static uint8_t *rb; static long rn;
typedef struct { uint32_t kind, ch, n; const uint8_t *p; } R;
static int read_recording(const char *path, R *out, int cap) {
    FILE *f = fopen(path, "rb"); if (!f) return -1;
    fseek(f, 0, SEEK_END); rn = ftell(f); fseek(f, 0, SEEK_SET); rb = malloc(rn); fread(rb, 1, rn, f); fclose(f);
    if (rn < 12 || memcmp(rb, "DAISYMIL", 8)) return -2;
    int k = 0; long o = 12;
    while (o + 24 <= rn && k < cap) {
        uint32_t h[4]; memcpy(h, rb + o, 16); o += 24;
        out[k++] = (R){h[0], h[1], h[2], rb + o}; o += h[2] + (4 - h[2] % 4) % 4;
    }
    return o == rn ? k : -3;
}
/* the MILCMD types of a batch, in order */
static int batch_types(const R *r, uint32_t *t, int cap) {
    int k = 0;
    for (uint32_t o = 0; o + 4 <= r->n && k < cap; ) { uint32_t sz; memcpy(&sz, r->p + o, 4); memcpy(&t[k++], r->p + o + 4, 4); o += 4 + sz + (4 - sz % 4) % 4; }
    return k;
}

static int disposed, raised; static uint32_t raised_n;
static void ep_dispose(void *d) { disposed++; }
static HR ep_raise(void *d, const uint8_t *b, uint32_t n) { raised++; raised_n = n; return 0; }

int main(int argc, char **argv) {
    const char *path = argc > 1 ? argv[1] : "/tmp/daisy-mil-test.rec";
    setenv("DAISY_MIL_RECORD", path, 1); wpfgfx_record_reset();
    HR hr; void *conn = 0, *ch = 0, *ch2 = 0; int32_t mt = 0;

    w_wpfgfx_cor3_MilVersionCheck(0x200);
    hr = w_wpfgfx_cor3_WgxConnection_Create(0, &conn);
    if (!hr) hr = w_wpfgfx_cor3_MilConnection_CreateChannel(conn, 0, &ch);
    if (!hr) hr = w_wpfgfx_cor3_MilConnection_CreateChannel(conn, ch, &ch2);
    w_wpfgfx_cor3_MilChannel_GetMarshalType(ch, &mt);
    arm("a connection and two channels open, and the channel says same-thread (no interlocked presentation)", !hr && ch && ch2 && mt == 1, "hr %08x marshal %d", hr, mt);

    /* resources by handle, the way DUCE.ResourceHandle is used */
    uint32_t v = 0, v2, rd = 0, tgt = 0, n = 0;
    hr = w_wpfgfx_cor3_MilResource_CreateOrAddRefOnChannel(ch, TYPE_VISUAL, &v); v2 = v;
    HR h2 = w_wpfgfx_cor3_MilResource_CreateOrAddRefOnChannel(ch, TYPE_VISUAL, &v2);
    w_wpfgfx_cor3_MilResource_GetRefCountOnChannel(ch, v, &n);
    arm("a new visual gets a handle; adding a reference keeps the handle and counts 2", !hr && !h2 && v && v2 == v && n == 2, "h %u/%u refs %u", v, v2, n);
    w_wpfgfx_cor3_MilResource_CreateOrAddRefOnChannel(ch, TYPE_RENDERDATA, &rd);
    w_wpfgfx_cor3_MilResource_CreateOrAddRefOnChannel(ch, TYPE_HWNDRENDERTARGET, &tgt);
    arm("handles are distinct and never 0", rd && tgt && rd != v && tgt != v && tgt != rd, "%u %u %u", v, rd, tgt);

    /* a fixed command (MILCMD_VISUAL_SETOFFSET) and a variable one (MILCMD_RENDERDATA + its instruction bytes) */
    struct { uint32_t type, h; double x, y; } off = {CmdSetOffset, v, 1.5, 2.5};
    hr = w_wpfgfx_cor3_MilResource_SendCommand(&off, sizeof off, 0, ch);
    struct { uint32_t type, h, cb; } rdc = {CmdRenderData, rd, 7}; static const uint8_t ins[7] = {1, 2, 3, 4, 5, 6, 7};
    if (!hr) hr = w_wpfgfx_cor3_MilChannel_BeginCommand(ch, &rdc, sizeof rdc, 7);
    HR inside = w_wpfgfx_cor3_MilResource_CreateOrAddRefOnChannel(ch, TYPE_VISUAL, &(uint32_t){0});
    HR twice = w_wpfgfx_cor3_MilChannel_BeginCommand(ch, &rdc, sizeof rdc, 0);
    if (!hr) hr = w_wpfgfx_cor3_MilChannel_AppendCommandData(ch, ins, 3);
    if (!hr) hr = w_wpfgfx_cor3_MilChannel_AppendCommandData(ch, ins + 3, 4);
    if (!hr) hr = w_wpfgfx_cor3_MilChannel_EndCommand(ch);
    arm("a command split over Begin + two Appends + End is accepted", !hr, "%08x", hr);
    arm("a handle call or a second Begin inside an open command is WGXERR_UCE_MISSINGENDCOMMAND", inside == (HR)0x88980411 && twice == (HR)0x88980411, "%08x %08x", inside, twice);
    HR noopen = w_wpfgfx_cor3_MilChannel_AppendCommandData(ch, ins, 1), noend = w_wpfgfx_cor3_MilChannel_EndCommand(ch);
    HR tiny = w_wpfgfx_cor3_MilChannel_BeginCommand(ch, ins, 3, 0);
    arm("Append/End with no open command are WGXERR_UCE_MISSINGBEGINCOMMAND; a packet under 4 bytes is MALFORMEDPACKET",
        noopen == (HR)0x88980412 && noend == (HR)0x88980412 && tiny == (HR)0x88980403, "%08x %08x %08x", noopen, noend, tiny);

    /* a separate batch goes ahead of the open one; duplicate onto channel 2; release to zero */
    struct { uint32_t type, enable; } vb = {CmdSetVBlank, 1};
    w_wpfgfx_cor3_MilResource_SendCommand(&vb, sizeof vb, 1, ch);
    uint32_t dup = 0; hr = w_wpfgfx_cor3_MilResource_DuplicateHandle(ch, rd, ch2, &dup);
    int32_t del1 = -1, del2 = -1;
    w_wpfgfx_cor3_MilResource_ReleaseOnChannel(ch, v, &del1); w_wpfgfx_cor3_MilResource_ReleaseOnChannel(ch, v, &del2);
    HR over = w_wpfgfx_cor3_MilResource_ReleaseOnChannel(ch, v, 0);
    arm("the first release of a twice-held visual keeps it, the second deletes it, a third is E_UNEXPECTED",
        del1 == 0 && del2 == 1 && over == (HR)0x8000FFFF, "%d %d %08x", del1, del2, over);
    uint32_t again = 0; w_wpfgfx_cor3_MilResource_CreateOrAddRefOnChannel(ch, TYPE_VISUAL, &again);
    arm("a deleted handle is not handed out again before its batch is committed", again && again != v, "old %u new %u", v, again);
    hr = w_wpfgfx_cor3_MilChannel_CloseBatch(ch); if (!hr) hr = w_wpfgfx_cor3_MilChannel_CommitChannel(ch);
    uint32_t after = 0; w_wpfgfx_cor3_MilResource_CreateOrAddRefOnChannel(ch, TYPE_VISUAL, &after);
    arm("after the commit the freed handle is reused", !hr && after == v, "old %u new %u", v, after);
    arm("the engine holds what the batches said: the render data on channel 1 and its duplicate on channel 2, the deleted visual gone",
        wpfgfx_engine_lookup(wpfgfx_channel_id(ch), rd, 0) == TYPE_RENDERDATA && wpfgfx_engine_lookup(wpfgfx_channel_id(ch2), dup, 0) == TYPE_RENDERDATA &&
        wpfgfx_engine_lookup(wpfgfx_channel_id(ch), v, 0) == 0,
        "rd %u dup %u", wpfgfx_engine_lookup(wpfgfx_channel_id(ch), rd, 0), wpfgfx_engine_lookup(wpfgfx_channel_id(ch2), dup, 0));

    /* a bitmap source: the engine takes a reference, and lets it go when the resource is deleted */
    void *fac = 0, *bmp = 0, *wrap = 0; static const G PBGRA = {0x6fddc324, 0x4e03, 0x4bfe, {0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x10}};
    w_windowscodecs_WICCreateImagingFactory_Proxy(0x237, &fac);
    w_windowscodecs_IWICImagingFactory_CreateBitmap_Proxy(fac, 4, 4, &PBGRA, 1, &bmp);
    w_wpfgfx_cor3_MilResource_CreateCWICWrapperBitmap(bmp, &wrap);
    uint32_t bs = 0; w_wpfgfx_cor3_MilResource_CreateOrAddRefOnChannel(ch, 95, &bs);   /* TYPE_BITMAPSOURCE */
    hr = w_wpfgfx_cor3_MilResource_SendCommandBitmapSource(bs, wrap, ch);
    w_wpfgfx_cor3_MilComposition_SyncFlush(ch);
    void *held = 0; wpfgfx_engine_lookup(wpfgfx_channel_id(ch), bs, &held);
    uint32_t refs_held = w_wpfgfx_cor3_MILAddRef(bmp) - 1; w_wpfgfx_cor3_MILRelease(bmp);
    arm("after SyncFlush the engine holds the bitmap: ours, the wrapper's and the engine's references", !hr && held == bmp && refs_held == 3, "hr %08x held %p refs %u", hr, held, refs_held);
    w_wpfgfx_cor3_MILRelease(wrap);
    int32_t gone = 0; w_wpfgfx_cor3_MilResource_ReleaseOnChannel(ch, bs, &gone); w_wpfgfx_cor3_MilComposition_SyncFlush(ch);
    uint32_t last = w_wpfgfx_cor3_MILRelease(bmp);
    arm("deleting the resource releases the engine's reference: the last MILRelease is 0", gone == 1 && last == 0, "deleted %d last %u", gone, last);
    w_wpfgfx_cor3_MILRelease(fac);

    /* notifications */
    uint8_t m[56]; int32_t got = -1, wr = -1;
    w_wpfgfx_cor3_MilComposition_PeekNextMessage(ch, m, sizeof m, &got);
    w_wpfgfx_cor3_MilComposition_WaitForNextMessage(ch, 0, 0, 0, 10, &wr);
    arm("an empty queue peeks nothing and a 10 ms wait times out", got == 0 && wr == 0x102, "got %d wait %x", got, wr);
    struct { uint32_t res, rate; uint64_t time; } pres = {0, 60, 123456789};
    wpfgfx_post(wpfgfx_channel_id(ch), 0x0A, &pres, sizeof pres);
    w_wpfgfx_cor3_MilComposition_WaitForNextMessage(ch, 2, 0, 0, 1000, &wr);
    memset(m, 0xee, sizeof m); w_wpfgfx_cor3_MilComposition_PeekNextMessage(ch, m, sizeof m, &got);
    uint32_t ty, rate; uint64_t t; memcpy(&ty, m, 4); memcpy(&rate, m + 12, 4); memcpy(&t, m + 16, 8);
    arm("a posted Presented message wakes the wait (WAIT_OBJECT_0 + count) and reads back at WPF's offsets", wr == 2 && got == 1 && ty == 0x0A && rate == 60 && t == 123456789 && m[40] == 0,
        "wait %d got %d type %x rate %u time %llu", wr, got, ty, rate, (unsigned long long)t);

    /* the composition-engine lock is recursive, as the managed side needs */
    w_wpfgfx_cor3_MilCompositionEngine_EnterCompositionEngineLock(); w_wpfgfx_cor3_MilCompositionEngine_EnterCompositionEngineLock();
    w_wpfgfx_cor3_MilCompositionEngine_ExitCompositionEngineLock(); w_wpfgfx_cor3_MilCompositionEngine_ExitCompositionEngineLock();
    arm("the composition-engine lock can be taken twice by one thread", 1, "returned");

    /* event proxy */
    struct { void *dispose, *raise, *handle; } epd = {ep_dispose, ep_raise, (void *)7}; void *ep = 0;
    hr = w_wpfgfx_cor3_MILCreateEventProxy(&epd, &ep); memset(&epd, 0, sizeof epd);
    wpfgfx_raise_event(ep, "abcd", 4);
    uint32_t er = w_wpfgfx_cor3_MILRelease(ep);
    arm("an event proxy keeps its own copy of the descriptor, raises through it, and disposes once", !hr && raised == 1 && raised_n == 4 && er == 0 && disposed == 1,
        "hr %08x raised %d/%u release %u disposed %d", hr, raised, raised_n, er, disposed);

    w_wpfgfx_cor3_MilVisualTarget_AttachToHwnd((void *)0x1234);
    w_wpfgfx_cor3_MilConnection_DestroyChannel(ch2); w_wpfgfx_cor3_MilConnection_DestroyChannel(ch); w_wpfgfx_cor3_WgxConnection_Disconnect(conn);
    wpfgfx_record_reset();

    /* the recording, byte for byte */
    R r[64]; int k = read_recording(path, r, 64);
    arm("the recording reads back whole (header, then records end exactly at the end of the file)", k > 0, "%d records", k);
    int kinds_ok = k >= 4 && r[0].kind == 1 && r[1].kind == 2 && r[2].kind == 3 && r[3].kind == 3;
    uint32_t ver = 0; if (k > 0) memcpy(&ver, r[0].p, 4);
    arm("it opens with the SDK version, the connection, and both channels", kinds_ok && ver == 0x200, "kinds %u %u %u %u ver %x", k > 3 ? r[0].kind : 0, k > 3 ? r[1].kind : 0, k > 3 ? r[2].kind : 0, k > 3 ? r[3].kind : 0, ver);
    int b1 = -1, b2 = -1; for (int i = 0; i < k; i++) if (r[i].kind == 5) { if (b1 < 0) b1 = i; else if (b2 < 0) b2 = i; }
    uint32_t t1[16] = {0}, t2[32] = {0}; int n1 = b1 >= 0 ? batch_types(&r[b1], t1, 16) : 0, n2 = b2 >= 0 ? batch_types(&r[b2], t2, 32) : 0;
    arm("the separate batch is committed first and holds only the vblank command", n1 == 1 && t1[0] == CmdSetVBlank, "%d commands, first %x", n1, t1[0]);
    static const uint32_t want[] = {CmdCreate, CmdCreate, CmdCreate, CmdSetOffset, CmdRenderData, CmdDup, CmdDelete, CmdCreate};
    int same = n2 == 8; for (int i = 0; same && i < 8; i++) same = t2[i] == want[i];
    arm("the main batch holds create x3, set offset, render data, duplicate, delete, create, in order", same, "%d commands: %x %x %x %x %x %x %x %x", n2, t2[0], t2[1], t2[2], t2[3], t2[4], t2[5], t2[6], t2[7]);
    /* the render-data command: 12 bytes of header and the 7 instruction bytes, size word 19, padded to 20 */
    const uint8_t *p = b2 >= 0 ? r[b2].p : 0; uint32_t o = 0, sz = 0;
    for (int i = 0; p && i < 4; i++) { memcpy(&sz, p + o, 4); o += 4 + sz + (4 - sz % 4) % 4; }
    if (p) memcpy(&sz, p + o, 4);
    arm("the render data arrives as one 19-byte command with its 7 instruction bytes after the header", p && sz == 19 && !memcmp(p + o + 4 + 12, ins, 7), "size %u", sz);
    int sf = 0; for (int i = 0; i < k; i++) sf += r[i].kind == 6;
    arm("both SyncFlush calls are in the recording", sf == 2, "%d", sf);
    printf("%d ok, %d failed\n", ok, bad);
    free(rb); return bad != 0;
}
