/* IDirect3D9: the adapter object. Reports a Shader Model 3 class card (shaped like a 2005 GeForce 7800) backed by
   the Mac's Metal device. Device creation lives in d3d9_device.m. */
#import <Metal/Metal.h>
#import <CoreGraphics/CoreGraphics.h>
#include <TargetConditionals.h>
#include "pe2.h"
#include <stdio.h>
#include <stdlib.h>

#define D3D_OK 0
#define D3DERR_NOTAVAILABLE 0x8876086Au
#define D3DERR_INVALIDCALL 0x8876086Cu
static int tr(void) { static int t = -1; if (t < 0) t = getenv("PE2_TRACE_D3D") != 0; return t; }

static const char *D3D9_M[] = {"QueryInterface", "AddRef", "Release", "RegisterSoftwareDevice", "GetAdapterCount",
    "GetAdapterIdentifier", "GetAdapterModeCount", "EnumAdapterModes", "GetAdapterDisplayMode", "CheckDeviceType",
    "CheckDeviceFormat", "CheckDeviceMultiSampleType", "CheckDepthStencilMatch", "CheckDeviceFormatConversion",
    "GetDeviceCaps", "GetAdapterMonitor", "CreateDevice"};
static uint32_t g_d3d_vt;
uint32_t pe2_d3d9_obj;
NATIVE(d3d9, Direct3DCreate9, 1) {
    if (!g_d3d_vt) g_d3d_vt = com_vtable("IDirect3D9", D3D9_M, 17);
    if (!MTLCreateSystemDefaultDevice()) { fprintf(stderr, "pe2: no Metal device\n"); return 0; }
    pe2_d3d9_obj = LO32(com_new(g_d3d_vt, 16));
    return d9_p(pe2_d3d9_obj);   /* the program's pointer to it (arm64 64-bit: inside the object window) */
}
COM(IDirect3D9, QueryInterface, 3) { return 0x80004002; }
COM(IDirect3D9, AddRef, 1) { return ++((uint32_t *)P(a[0]))[CO_REF]; }
COM(IDirect3D9, Release, 1) { return --((uint32_t *)P(a[0]))[CO_REF]; }
COM(IDirect3D9, GetAdapterCount, 1) { return 1; }
COM(IDirect3D9, GetAdapterIdentifier, 4) {
    uint8_t *id = P(a[3]); memset(id, 0, 1100);
    strcpy((char *)id, "nv4_disp.dll"); strcpy((char *)id + 512, "NVIDIA GeForce 7800 GTX"); strcpy((char *)id + 1024, "\\\\.\\DISPLAY1");
    /* DriverVersion 6.14.10.8198 (ForceWare 81.98): LowPart = 10 << 16 | 8198, HighPart = 6 << 16 | 14.
       The demo asks for at least the 77.30 driver it shipped with and shows an "update your driver" box below that. */
    uint32_t *v = (uint32_t *)(id + 1056); v[0] = (10u << 16) | 8198; v[1] = (6u << 16) | 14;
    v[2] = 0x10de; v[3] = 0x0091; v[4] = 0; v[5] = 0xa1;
    return D3D_OK;
}
static const uint32_t MODES[][2] = {{640,480},{800,600},{1024,768},{1152,864},{1280,720},{1280,768},{1280,800},{1280,960},
                                    {1280,1024},{1360,768},{1440,900},{1600,900},{1600,1200},{1680,1050},{1920,1080}};
#define NMODES (sizeof MODES / sizeof *MODES)
COM(IDirect3D9, GetAdapterModeCount, 3) { return a[2] == 22 || a[2] == 23 ? NMODES : 0; }
COM(IDirect3D9, EnumAdapterModes, 5) {
    if (a[3] >= NMODES) return D3DERR_INVALIDCALL;
    uint32_t *m = P(a[4]); m[0] = MODES[a[3]][0]; m[1] = MODES[a[3]][1]; m[2] = 60; m[3] = a[2]; return D3D_OK;
}
COM(IDirect3D9, GetAdapterDisplayMode, 3) {
    uint32_t *m = P(a[2]);
#if TARGET_OS_IOS
    uint32_t dw = 1024, dh = 768; pe2_display_size(&dw, &dh);
    m[0] = dw; m[1] = dh; m[2] = 60; m[3] = 22; return D3D_OK;
#else
    CGRect b = CGDisplayBounds(CGMainDisplayID());
    m[0] = b.size.width; m[1] = b.size.height; m[2] = 60; m[3] = 22; return D3D_OK;
#endif
}
COM(IDirect3D9, CheckDeviceType, 6) { return D3D_OK; }
static int fmt_ok(uint32_t f) {
    switch (f) {
    case 20: case 21: case 22: case 23: case 24: case 25: case 26: case 28: case 31: case 32: case 34: case 36:
    case 50: case 51: case 60: case 63: case 70: case 71: case 75: case 77: case 80: case 101: case 102:
    case 111: case 112: case 113: case 114: case 115: case 116:
    case 0x31545844: case 0x32545844: case 0x33545844: case 0x34545844: case 0x35545844:   /* DXT1-5 */
        return 1;
    default: return 0;
    }
}
COM(IDirect3D9, CheckDeviceFormat, 7) {
    uint32_t r = fmt_ok(a[6]) ? D3D_OK : D3DERR_NOTAVAILABLE;
    if (tr()) fprintf(stderr, "d3d: CheckDeviceFormat usage %#x rtype %u fmt %#x -> %s\n", a[4], a[5], a[6], r ? "no" : "ok");
    return r;
}
/* (this, adapter, devtype, format, windowed, type, pQualityLevels) */
COM(IDirect3D9, CheckDeviceMultiSampleType, 7) {
    if (a[6]) *(uint32_t *)P(a[6]) = 1;
    return a[5] == 0 ? D3D_OK : D3DERR_NOTAVAILABLE;      /* no MSAA yet: offer none */
}
COM(IDirect3D9, CheckDepthStencilMatch, 6) { return D3D_OK; }
COM(IDirect3D9, CheckDeviceFormatConversion, 5) { return D3D_OK; }
void pe2_d3d_caps(uint32_t *c) {
    memset(c, 0, 304);
    float f;
    c[0] = 1; c[2] = 0x20000; c[3] = 0x60020000; c[4] = 0x320; c[5] = 0x80000001; c[6] = 1;
    c[7] = 0x1BBFF0; c[8] = 0x1FCFF2; c[9] = 0xF732191; c[10] = 0xFF; c[11] = 0x3FFF; c[12] = 0x3FFF; c[13] = 0xFF;
    c[14] = 0x84208; c[15] = 0x1EC05; c[16] = 0x7030700; c[17] = 0x7030700; c[18] = 0x3030300; c[19] = 0x3F; c[20] = 0x3F;
    c[21] = 0x1F; c[22] = 4096; c[23] = 4096; c[24] = 512; c[25] = 8192; c[26] = 4096; c[27] = 16;
    f = 1e10f; memcpy(&c[28], &f, 4); f = -1e8f; memcpy(&c[29], &f, 4); memcpy(&c[30], &f, 4); f = 1e8f; memcpy(&c[31], &f, 4); memcpy(&c[32], &f, 4);
    c[34] = 0x1FF; c[35] = 0x100008; c[36] = 0x3FFFFFF; c[37] = 8; c[38] = 8; c[39] = 0x17B; c[40] = 8; c[41] = 6; c[42] = 4;
    f = 8192.0f; memcpy(&c[44], &f, 4); c[45] = 0xFFFFF; c[46] = 0xFFFFF; c[47] = 16; c[48] = 255;
    c[49] = 0xFFFE0300; c[50] = 256; c[51] = 0xFFFF0300; f = 65504.0f; memcpy(&c[52], &f, 4); c[53] = 0x51;
    c[58] = 1; c[59] = 0x30F; c[60] = 4; c[61] = 0x03000300;
    c[62] = 1; c[63] = 24; c[64] = 32; c[65] = 4;                 /* VS20Caps */
    c[66] = 0x1F; c[67] = 24; c[68] = 32; c[69] = 4; c[70] = 512; /* PS20Caps */
    c[71] = 0x01000100; c[72] = 65535; c[73] = 65535; c[74] = 512; c[75] = 512;
}
COM(IDirect3D9, GetDeviceCaps, 4) { pe2_d3d_caps(P(a[3])); ((uint32_t *)P(a[3]))[0] = a[2]; return D3D_OK; }
COM(IDirect3D9, GetAdapterMonitor, 2) { return 0x00050000; }
