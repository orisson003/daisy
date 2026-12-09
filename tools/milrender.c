/* milrender: a milcore recording (DAISY_MIL_RECORD) drawn by DAISY's composition engine into PNGs, on any Mac,
   without the program. One PNG per window target, <prefix>-<channel>-<handle>.png, as the target stood when its
   channel closed or the recording ended. Bitmaps are left out: their pixels lived in the recorded run. Text is drawn:
   each glyph run's font is found again from the font record the live engine wrote.

     clang -O1 -I w64 tools/milrender.c w64/wpfgfx_draw.c w64/wpfgfx_chan.c w64/wpfgfx.c w64/wic.c w64/dwrite.c w64/wpfclass.c \
       -DDAISY_MANAGED -framework CoreFoundation -framework CoreGraphics -framework CoreText -framework ImageIO -o build/milrender
     build/milrender <recording> <prefix> */
#include <stdio.h>
#include <string.h>
int wpfgfx_replay(const char *, const char *);
/* the parts of the Windows layer the engine reaches for, absent here: no window to present into, no Windows paths */
void *w64_native_fn(const char *dll, const char *name) { return 0; }
void w64_argb(void *dc, int x, int y, int w, int h, const void *px, int sw, int sh, int grey) {}
int w64_hpath(const char *w, char *o, int n) { return 0; }
int main(int argc, char **argv) {
    if (argc != 3) { fprintf(stderr, "usage: milrender <recording> <prefix>\n"); return 2; }
    int n = wpfgfx_replay(argv[1], argv[2]);
    if (n < 0) { fprintf(stderr, "milrender: %s is not a milcore recording\n", argv[1]); return 1; }
    if (!n) { fprintf(stderr, "milrender: %s holds no window target to draw\n", argv[1]); return 1; }
    return 0;
}
