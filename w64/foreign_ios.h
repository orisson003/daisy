/* foreign.h's counterpart on iOS/iPadOS: there are no other programs' windows to list (an app cannot see them), so a
   handle is never a foreign window and the functions below answer "none". The window functions in win.h and user32.m
   test FWL(h) first and fall through to this program's own windows. */
typedef struct fwin { uint32_t magic; uint32_t id; int pid, live, x, y, w, h; uint64_t gone; uint16_t t[256]; } fwin;
#define FW(h) ((fwin *)0)
static void fw_snap(void) {}
static fwin *FWL(void *h) { (void)h; return 0; }
static int64_t fw_long(fwin *f, int i) { (void)f; (void)i; return 0; }
static int fw_text(fwin *f, uint16_t *o, int n) { (void)f; if (n > 0) o[0] = 0; return 0; }
static int fw_textlen(fwin *f) { (void)f; return 0; }
static const char fw_class[] = "DaisyMacWindow";
static uint32_t fw_tid(fwin *f) { (void)f; return 0; }
static void fw_activate(fwin *f) { (void)f; }
static fwin *fw_at(int x, int y, int pid) { (void)x; (void)y; (void)pid; return 0; }
