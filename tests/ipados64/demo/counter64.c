/* Self-authored 64-bit Windows (PE32+) GUI demo for DAISY on iPadOS / iPad Simulator.
 *
 * Exercises end-to-end 64-bit execution on iOS/iPadOS:
 *  - AOT x86-64 -> Arm64 translation (pe2mac/lift_a64.py)
 *  - Win32 window creation & message loop (user32.dll)
 *  - GDI brushes, CoreText fonts, and DrawTextA rendering (gdi32.dll + user32.dll)
 *  - Touch / pointer tap input (WM_LBUTTONDOWN)
 *  - Writable sandbox storage (CreateFileA / ReadFile / WriteFile -> counter.txt)
 *
 * Compiled with Apple clang (`-target x86_64-pc-windows-msvc`) and linked into
 * `data/counter64.exe` by `build_demo.py` (no external toolchain required).
 */
#include <stdint.h>

typedef void *HANDLE;
typedef void *HWND;
typedef void *HDC;
typedef void *HGDIOBJ;
typedef void *HBRUSH;
typedef void *HFONT;
typedef void *HINSTANCE;
typedef void *HICON;
typedef void *HCURSOR;
typedef void *HMENU;
typedef int64_t (*WNDPROC)(HWND, uint32_t, uint64_t, int64_t);

typedef struct { int32_t left, top, right, bottom; } RECT;
typedef struct {
    HDC hdc;
    int32_t fErase;
    RECT rcPaint;
    int32_t fRestore;
    int32_t fIncUpdate;
    uint8_t rgbReserved[32];
} PAINTSTRUCT;

typedef struct {
    HWND hwnd;
    uint32_t message;
    uint32_t pad0;
    uint64_t wParam;
    int64_t lParam;
    uint32_t time;
    int32_t pt_x;
    int32_t pt_y;
    uint32_t pad1;
} MSG;

typedef struct {
    uint32_t cbSize;
    uint32_t style;
    WNDPROC lpfnWndProc;
    int32_t cbClsExtra;
    int32_t cbWndExtra;
    HINSTANCE hInstance;
    HICON hIcon;
    HCURSOR hCursor;
    HBRUSH hbrBackground;
    const char *lpszMenuName;
    const char *lpszClassName;
    HICON hIconSm;
} WNDCLASSEXA;

#define IMP __declspec(dllimport)
/* kernel32.dll */
IMP HANDLE CreateFileA(const char *name, uint32_t acc, uint32_t share, void *sa, uint32_t disp, uint32_t flags, HANDLE tmpl);
IMP int32_t ReadFile(HANDLE h, void *buf, uint32_t n, uint32_t *got, void *ov);
IMP int32_t WriteFile(HANDLE h, const void *buf, uint32_t n, uint32_t *put, void *ov);
IMP int32_t CloseHandle(HANDLE h);
IMP void ExitProcess(uint32_t code);

/* user32.dll */
IMP uint16_t RegisterClassExA(const WNDCLASSEXA *wc);
IMP HWND CreateWindowExA(uint32_t ex, const char *cls, const char *title, uint32_t style,
                         int32_t x, int32_t y, int32_t w, int32_t h,
                         HWND parent, HMENU menu, HINSTANCE inst, void *param);
IMP int32_t ShowWindow(HWND hwnd, int32_t cmd);
IMP int32_t UpdateWindow(HWND hwnd);
IMP int32_t GetMessageA(MSG *msg, HWND hwnd, uint32_t lo, uint32_t hi);
IMP int32_t TranslateMessage(const MSG *msg);
IMP int64_t DispatchMessageA(const MSG *msg);
IMP int64_t DefWindowProcA(HWND hwnd, uint32_t msg, uint64_t wp, int64_t lp);
IMP HDC BeginPaint(HWND hwnd, PAINTSTRUCT *ps);
IMP int32_t EndPaint(HWND hwnd, const PAINTSTRUCT *ps);
IMP int32_t FillRect(HDC dc, const RECT *r, HBRUSH br);
IMP int32_t InvalidateRect(HWND hwnd, const RECT *r, int32_t erase);
IMP int32_t GetClientRect(HWND hwnd, RECT *r);
IMP int32_t DrawTextA(HDC dc, const char *s, int32_t n, RECT *r, uint32_t fmt);
IMP void PostQuitMessage(int32_t code);

/* gdi32.dll */
IMP HBRUSH CreateSolidBrush(uint32_t color);
IMP int32_t DeleteObject(HGDIOBJ obj);
IMP int32_t SetBkMode(HDC dc, int32_t mode);
IMP uint32_t SetTextColor(HDC dc, uint32_t color);
IMP HFONT CreateFontA(int32_t h, int32_t w, int32_t esc, int32_t ori, int32_t wt,
                      uint32_t it, uint32_t ul, uint32_t so, uint32_t cs,
                      uint32_t op, uint32_t cp, uint32_t q, uint32_t pf, const char *face);
IMP HGDIOBJ SelectObject(HDC dc, HGDIOBJ obj);

enum {
    WM_DESTROY     = 0x0002,
    WM_PAINT       = 0x000F,
    WM_ERASEBKGND  = 0x0014,
    WM_LBUTTONDOWN = 0x0201,
    WS_OVERLAPPEDWINDOW = 0x00CF0000,
    WS_VISIBLE     = 0x10000000,
    SW_SHOW        = 5,
    TRANSPARENT    = 1,
    DT_CENTER      = 0x0001,
    DT_VCENTER     = 0x0004,
    DT_SINGLELINE  = 0x0020,
    GENERIC_READ   = 0x80000000u,
    GENERIC_WRITE  = 0x40000000u,
    OPEN_EXISTING  = 3,
    CREATE_ALWAYS  = 2,
};

static inline uint32_t rgb(uint8_t r, uint8_t g, uint8_t b) {
    return (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16);
}

static int32_t g_count = 0;
static int32_t g_restored = 0;
static int32_t g_saved_ok = 0;
static int32_t g_last_x = -1;
static int32_t g_last_y = -1;
static HFONT g_font_big = 0;
static HFONT g_font_med = 0;
static HFONT g_font_sm = 0;

static char *append_str(char *p, const char *s) {
    while (*s) *p++ = *s++;
    *p = 0;
    return p;
}

static char *append_int(char *p, int32_t v) {
    char tmp[16];
    int n = 0;
    if (v < 0) { *p++ = '-'; v = -v; }
    if (v == 0) { *p++ = '0'; *p = 0; return p; }
    while (v > 0 && n < 15) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
    while (n > 0) *p++ = tmp[--n];
    *p = 0;
    return p;
}

static void load_count(void) {
    HANDLE h = CreateFileA("counter.txt", GENERIC_READ, 1, 0, OPEN_EXISTING, 0x80, 0);
    if ((int64_t)h == -1 || !h) return;
    char buf[32];
    uint32_t got = 0;
    if (ReadFile(h, buf, sizeof(buf) - 1, &got, 0) && got > 0) {
        int32_t v = 0;
        uint32_t i = 0;
        while (i < got && buf[i] >= '0' && buf[i] <= '9') {
            v = v * 10 + (buf[i] - '0');
            i++;
        }
        if (i > 0) {
            g_count = v;
            g_restored = 1;
        }
    }
    CloseHandle(h);
}

static void save_count(void) {
    HANDLE h = CreateFileA("counter.txt", GENERIC_WRITE, 0, 0, CREATE_ALWAYS, 0x80, 0);
    if ((int64_t)h == -1 || !h) { g_saved_ok = 0; return; }
    char buf[32];
    char *end = append_int(buf, g_count);
    *end++ = '\n';
    uint32_t put = 0;
    g_saved_ok = WriteFile(h, buf, (uint32_t)(end - buf), &put, 0) ? 1 : 0;
    CloseHandle(h);
}

static void reset_rect(const RECT *cl, RECT *out) {
    int32_t w = cl->right - cl->left;
    int32_t h = cl->bottom - cl->top;
    int32_t bw = 200;
    int32_t bh = 60;
    out->left = (w - bw) / 2;
    out->right = out->left + bw;
    out->bottom = h - 44;
    out->top = out->bottom - bh;
}

static void paint_window(HWND hwnd) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(hwnd, &ps);
    RECT cl;
    GetClientRect(hwnd, &cl);
    int32_t w = cl.right - cl.left;
    int32_t h = cl.bottom - cl.top;

    HBRUSH bg = CreateSolidBrush(rgb(18, 24, 36));
    FillRect(dc, &cl, bg);
    DeleteObject(bg);

    /* Centered interactive tap card */
    int32_t cw = w > 560 ? 520 : (w - 40);
    int32_t ch = h > 420 ? 280 : (h - 140);
    RECT card = { (w - cw) / 2, (h - ch) / 2 - 24, (w + cw) / 2, (h + ch) / 2 - 24 };
    HBRUSH cardBr = CreateSolidBrush(rgb(36, 98, 214));
    FillRect(dc, &card, cardBr);
    DeleteObject(cardBr);

    /* Bottom Reset button */
    RECT rst;
    reset_rect(&cl, &rst);
    HBRUSH rstBr = CreateSolidBrush(rgb(176, 48, 56));
    FillRect(dc, &rst, rstBr);
    DeleteObject(rstBr);

    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, rgb(245, 248, 255));

    /* Title */
    RECT tr = { 20, 24, w - 20, 72 };
    SelectObject(dc, g_font_med);
    DrawTextA(dc, "DAISY 64-bit Windows GUI Demo", -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    /* Big counter text inside card */
    char num[64];
    char *p = append_str(num, "Taps: ");
    append_int(p, g_count);
    RECT nr = { card.left, card.top + 36, card.right, card.top + 148 };
    SelectObject(dc, g_font_big);
    DrawTextA(dc, num, -1, &nr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    /* Subtitle inside card */
    char sub[128];
    if (g_last_x >= 0) {
        p = append_str(sub, g_saved_ok ? "Saved counter.txt | Last tap (" : "Save failed | Last tap (");
        p = append_int(p, g_last_x);
        p = append_str(p, ", ");
        p = append_int(p, g_last_y);
        append_str(p, ")");
    } else if (g_restored) {
        append_str(sub, "Restored from counter.txt - tap anywhere to count");
    } else {
        append_str(sub, "Tap anywhere on screen to increment & save");
    }
    RECT sr = { card.left + 12, card.top + 168, card.right - 12, card.bottom - 20 };
    SelectObject(dc, g_font_sm);
    SetTextColor(dc, rgb(220, 232, 255));
    DrawTextA(dc, sub, -1, &sr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    /* Reset button label */
    SetTextColor(dc, rgb(255, 255, 255));
    SelectObject(dc, g_font_med);
    DrawTextA(dc, "Reset", -1, &rst, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    EndPaint(hwnd, &ps);
}

static int64_t wnd_proc(HWND hwnd, uint32_t msg, uint64_t wp, int64_t lp) {
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        paint_window(hwnd);
        return 0;
    case WM_LBUTTONDOWN: {
        int32_t x = (int16_t)(lp & 0xFFFF);
        int32_t y = (int16_t)((lp >> 16) & 0xFFFF);
        RECT cl, rst;
        GetClientRect(hwnd, &cl);
        reset_rect(&cl, &rst);
        g_last_x = x;
        g_last_y = y;
        if (x >= rst.left && x < rst.right && y >= rst.top && y < rst.bottom) {
            g_count = 0;
        } else {
            g_count++;
        }
        save_count();
        InvalidateRect(hwnd, 0, 1);
        return 0;
    }
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcA(hwnd, msg, wp, lp);
    }
}

void WinMainCRTStartup(void) {
    load_count();
    g_font_big = CreateFontA(-64, 0, 0, 0, 700, 0, 0, 0, 0, 0, 0, 0, 0, "Arial");
    g_font_med = CreateFontA(-26, 0, 0, 0, 700, 0, 0, 0, 0, 0, 0, 0, 0, "Arial");
    g_font_sm  = CreateFontA(-18, 0, 0, 0, 400, 0, 0, 0, 0, 0, 0, 0, 0, "Arial");

    WNDCLASSEXA wc;
    uint8_t *z = (uint8_t *)&wc;
    for (uint32_t i = 0; i < sizeof(wc); i++) z[i] = 0;
    wc.cbSize = sizeof(wc);
    wc.style = 3; /* CS_HREDRAW | CS_VREDRAW */
    wc.lpfnWndProc = wnd_proc;
    wc.lpszClassName = "DaisyCounter64";
    RegisterClassExA(&wc);

    HWND hwnd = CreateWindowExA(0, "DaisyCounter64", "Daisy 64-bit Tap Counter",
                                WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                40, 40, 800, 600, 0, 0, 0, 0);
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    MSG msg;
    while (GetMessageA(&msg, 0, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    ExitProcess(0);
}
