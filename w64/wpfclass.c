/* presentationnative_cor3!MILGetClassificationTables: the Unicode classification PresentationCore's text stack reads
   (MS.Internal.Classification, UnicodeClasses.cs).

   What the managed side needs, and only this: GetUnicodeClass(cp) -> a class number below UnicodeClass.Max (0x1D8), and
   per class a CharacterAttribute {byte Script; byte ItemClass; ushort Flags; byte BreakType; byte BiDi; short LineBreak}.
   It reads Script (ScriptID), ItemClass, Flags (CharacterAttributeFlags: complex, RTL, line/para break, fast text,
   ideographic, space, digit, letter...) and BiDi (DirectionClass); the class numbers themselves mean nothing to it. So
   the classes here are made, not copied: each distinct attribute tuple the Unicode data produces is one class.
   LineBreak and BreakType are for line services (ours): LineBreak is ICU's UAX #14 class number.

   The properties come from the Mac's own ICU (libicucore, opened at run time), so the table is the system's Unicode
   version. The table shape is the one Classification.cs walks: short*** of 17 planes (indexed (cp >> 16) % 17), each
   256 page pointers; a "pointer" below UnicodeClass.Max is the class of the whole page (or plane), anything else
   points at 256 shorts. Identical pages are shared. Built once, on first call, and kept for the life of the process.

   The mirroring and combining-mark tables WPF passes through are read only by PresentationNative's own line services,
   so they are empty here; our line services ask ICU directly. */
#ifndef DAISY_W32
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "w64.h"

enum { MAXCLASS = 0x1D8 };
/* ScriptID (UnicodeClasses.cs), in order */
static const char *const wpf_scripts[] = {"", "Arab", "Armn", "Beng", "Bopo", "Brai", "Bugi", "Buhd", "Cans", "Cher", "Hani", "Copt",
    "Cprt", "Cyrl", "Dsrt", "Deva", "Ethi", "Geor", "Glag", "Goth", "Grek", "Gujr", "Guru", "Hang", "Hano", "Hebr", "Knda", "Kana",
    "Khar", "Khmr", "Laoo", "Latn", "Limb", "Linb", "Mlym", "<math>", "Mong", "<music>", "Mymr", "Talu", "Ogam", "Ital", "Xpeo", "Orya",
    "Osma", "Runr", "Shaw", "Sinh", "Sylo", "Syrc", "Tglg", "Tagb", "Tale", "Taml", "Telu", "Thaa", "Thai", "Tibt", "Tfng", "Ugar", "Yiii"};
enum { S_DEFAULT = 0, S_ARABIC = 1, S_ARMENIAN = 2, S_BOPOMOFO = 4, S_CJK = 0xA, S_CYRILLIC = 0xD, S_GEORGIAN = 0x11, S_GREEK = 0x14,
       S_HANGUL = 0x17, S_HEBREW = 0x19, S_KANA = 0x1B, S_LATIN = 0x1F, S_MATH = 0x23, S_MUSIC = 0x25, S_YI = 0x3C, S_DIGIT = 0x3D, S_CONTROL = 0x3E };
/* ItemClass */
enum { IC_DIGIT, IC_AN, IC_CS, IC_ES, IC_ET, IC_STRONG, IC_WEAK, IC_SIMPLEMARK, IC_COMPLEXMARK, IC_CONTROL, IC_JOINER, IC_NUMBERSIGN };
/* CharacterAttributeFlags */
enum { F_COMPLEX = 1, F_RTL = 2, F_LINEBREAK = 4, F_FORMATANCHOR = 8, F_FASTTEXT = 0x10, F_IDEO = 0x20, F_EXTENDED = 0x40,
       F_SPACE = 0x80, F_DIGIT = 0x100, F_PARABREAK = 0x200, F_CRLF = 0x400, F_LETTER = 0x800 };
/* DirectionClass, by ICU's UCharDirection number (L R EN ES ET AN CS B S WS ON LRE LRO AL RLE RLO PDF NSM BN FSI LRI RLI PDI);
   the isolates, newer than WPF's bidi, are neutrals */
static const uint8_t dir_of_icu[23] = {0, 1, 3, 5, 7, 2, 6, 11, 17, 18, 19, 12, 13, 4, 14, 15, 16, 8, 9, 19, 19, 19, 19};

/* ICU, looked up once */
static int32_t (*u_prop)(int32_t, int32_t); static const char *(*u_sname)(int32_t); static int32_t (*u_mirror)(int32_t);
enum { BIDI = 0x1000, GC = 0x1005, LB = 0x1008, SCRIPT = 0x100A, BIDI_MIRRORED = 0x0003 };
/* ICU general categories: Lu 1 Ll 2 Lt 3 Lm 4 Lo 5 Mn 6 Me 7 Mc 8 Nd 9 Nl 10 No 11 Zs 12 Zl 13 Zp 14 Cc 15 Cf 16 Co 17 Cs 18 */

typedef struct { uint8_t script, item; uint16_t flags; uint8_t brk, bidi; int16_t lb; } attr;   /* CharacterAttribute, 8 bytes */
static attr g_attr[MAXCLASS]; static int g_nattr, g_overflow;
static int16_t **g_planes[17]; static void *g_table[17];
static uint8_t g_script_of_icu[256];   /* ICU UScriptCode -> ScriptID, 255 for a script WPF does not name */

static int complex_script(int s) {   /* scripts whose text needs shaping: never the fast path */
    return !(s == S_DEFAULT || s == S_LATIN || s == S_GREEK || s == S_CYRILLIC || s == S_ARMENIAN || s == S_GEORGIAN || s == S_CJK ||
             s == S_KANA || s == S_BOPOMOFO || s == S_YI || s == S_DIGIT || s == S_CONTROL || s == S_MATH || s == S_MUSIC);
}
static attr attr_of(int32_t cp) {
    attr a = {0};
    int gc = u_prop(cp, GC), bd = u_prop(cp, BIDI), sc = u_prop(cp, SCRIPT);
    int s = sc >= 0 && sc < 256 ? g_script_of_icu[sc] : 255, unknown = s == 255;
    if (unknown) s = S_DEFAULT;
    if (cp >= 0x1D400 && cp <= 0x1D7FF) s = S_MATH;
    if (cp >= 0x1D100 && cp <= 0x1D1FF) s = S_MUSIC;
    if (gc == 9) s = S_DIGIT;
    if (gc == 15 || gc == 16 || gc == 13 || gc == 14) s = S_CONTROL;
    a.script = (uint8_t)s; a.bidi = bd >= 0 && bd < 23 ? dir_of_icu[bd] : 19; a.lb = (int16_t)u_prop(cp, LB);
    int mark = gc == 6 || gc == 7 || gc == 8;
    /* item class: how itemization groups the character */
    if (cp == 0x200C || cp == 0x200D) a.item = IC_JOINER;
    else if ((cp >= 0x600 && cp <= 0x605) || cp == 0x6DD || cp == 0x70F || cp == 0x890 || cp == 0x891 || cp == 0x8E2 || cp == 0x110BD || cp == 0x110CD) a.item = IC_NUMBERSIGN;
    else if (gc == 15 || gc == 16 || gc == 13 || gc == 14) a.item = IC_CONTROL;
    else if (mark) a.item = (!complex_script(s) && !unknown && gc == 6) ? IC_SIMPLEMARK : IC_COMPLEXMARK;
    else if (bd == 2) a.item = IC_DIGIT;
    else if (bd == 5) a.item = IC_AN;
    else if (bd == 6) a.item = IC_CS;
    else if (bd == 3) a.item = IC_ES;
    else if (bd == 4) a.item = IC_ET;
    else if (bd == 0 || bd == 1 || bd == 13) a.item = IC_STRONG;
    else a.item = IC_WEAK;
    uint16_t f = 0;
    if (bd == 1 || bd == 13 || bd == 14 || bd == 15) f |= F_RTL;
    /* line ends: LF VT FF CR NEL and LINE SEPARATOR end a line; PARAGRAPH SEPARATOR a paragraph */
    if (cp == 0x0A || cp == 0x0B || cp == 0x0C || cp == 0x0D || cp == 0x85 || cp == 0x2028) f |= F_LINEBREAK;
    if (cp == 0x2029) f |= F_PARABREAK;
    if (cp == 0x0A || cp == 0x0D) f |= F_CRLF;
    if (cp == 0xFFFC) f |= F_FORMATANCHOR;   /* OBJECT REPLACEMENT CHARACTER: an embedded object's place */
    if (cp >= 0xD800 && cp <= 0xDFFF) f |= F_EXTENDED;   /* a surrogate half: the pair is looked up as one scalar */
    if (gc == 12 || bd == 9) f |= F_SPACE;
    if (gc == 9) f |= F_DIGIT;
    if (gc >= 1 && gc <= 5) f |= F_LETTER;
    int complex = unknown || complex_script(s) || mark || gc == 16 || (f & F_RTL) || bd == 5 || (bd >= 11 && bd <= 16) || (bd >= 19 && bd <= 22) || (f & F_EXTENDED);
    if (complex) f |= F_COMPLEX;
    else if (s == S_CJK || s == S_KANA || s == S_BOPOMOFO || s == S_YI) f |= F_IDEO;
    /* fast text: not unassigned, not private use, and in the BMP (a supplementary character needs font fallback) */
    else if (s != S_CONTROL && s != S_MATH && s != S_MUSIC && gc != 17 && gc != 0 && cp <= 0xFFFF) f |= F_FASTTEXT;
    a.flags = f;
    /* CharBreakingType: ControlBreak 1, DigitBreak 2, PairMirrorBreak 4, SingleMirrorBreak 8 */
    if (s == S_CONTROL) a.brk = 1;
    else if (gc == 9) a.brk = 2;
    else if (u_prop(cp, BIDI_MIRRORED)) a.brk = u_mirror(cp) != cp ? 4 : 8;
    return a;
}
static int class_of(attr a) {
    for (int i = 0; i < g_nattr; i++) if (!memcmp(&g_attr[i], &a, sizeof a)) return i;
    if (g_nattr < MAXCLASS) { g_attr[g_nattr] = a; return g_nattr++; }
    /* more distinct tuples than UnicodeClass.Max allows: the nearest class without line-break detail */
    g_overflow++;
    for (int i = 0; i < g_nattr; i++) if (g_attr[i].script == a.script && g_attr[i].item == a.item && g_attr[i].flags == a.flags && g_attr[i].bidi == a.bidi) return i;
    return 0;
}
static int build_status;   /* 1 built, -1 ICU missing */
static void build(void) {
    void *h = dlopen("/usr/lib/libicucore.A.dylib", RTLD_LAZY);
    if (h) { u_prop = dlsym(h, "u_getIntPropertyValue"); u_sname = dlsym(h, "uscript_getShortName"); u_mirror = dlsym(h, "u_charMirror"); }
    if (!u_prop || !u_sname || !u_mirror) { fprintf(stderr, "wpfgfx: libicucore not usable: text classification tables are empty\n"); build_status = -1; return; }
    for (int i = 0; i < 256; i++) {
        const char *n = u_sname(i); g_script_of_icu[i] = 255;
        if (!n) continue;
        if (!strcmp(n, "Zyyy") || !strcmp(n, "Zinh") || !strcmp(n, "Zzzz")) { g_script_of_icu[i] = S_DEFAULT; continue; }
        if (!strcmp(n, "Hira")) { g_script_of_icu[i] = S_KANA; continue; }
        if (!strcmp(n, "Qaac")) { g_script_of_icu[i] = 0xB; continue; }   /* Coptic's old code */
        for (int k = 1; k < (int)(sizeof wpf_scripts / sizeof *wpf_scripts); k++) if (!strcmp(n, wpf_scripts[k])) { g_script_of_icu[i] = (uint8_t)k; break; }
    }
    class_of((attr){S_DEFAULT, IC_WEAK, 0, 0, 19, 0});   /* class 0: a Default-script weak neutral, where code points go if classes run out */
    int16_t (*pages)[256] = 0; int npages = 0, cap = 0;
    for (int pl = 0; pl < 17; pl++) {
        intptr_t *dir = calloc(256, sizeof *dir); int16_t page[256]; int plane_uniform = -2;
        for (int pg = 0; pg < 256; pg++) {
            int uni = -2;
            for (int k = 0; k < 256; k++) {
                int c = class_of(attr_of(pl << 16 | pg << 8 | k)); page[k] = (int16_t)c;
                uni = k == 0 ? c : uni == c ? c : -1;
            }
            if (uni >= 0) dir[pg] = uni;
            else {
                int found = -1;
                for (int q = 0; q < npages; q++) if (!memcmp(pages[q], page, sizeof page)) { found = q; break; }
                if (found < 0) {
                    if (npages == cap) { cap = cap ? cap * 2 : 256; pages = realloc(pages, cap * sizeof *pages); }
                    memcpy(pages[npages], page, sizeof page); found = npages++;
                }
                dir[pg] = -1 - found;   /* resolved to a pointer once all pages exist */
            }
            plane_uniform = pg == 0 ? (int)dir[pg] : plane_uniform == dir[pg] ? plane_uniform : -1;
        }
        g_planes[pl] = (int16_t **)dir;
        g_table[pl] = plane_uniform >= 0 ? (void *)(intptr_t)plane_uniform : dir;
        if (plane_uniform >= 0) { g_planes[pl] = 0; free(dir); }
    }
    /* pages move no more: turn page numbers into pointers */
    for (int pl = 0; pl < 17; pl++) if (g_planes[pl]) {
        intptr_t *dir = (intptr_t *)g_planes[pl];
        for (int pg = 0; pg < 256; pg++) if (dir[pg] < 0) dir[pg] = (intptr_t)pages[-1 - dir[pg]];
    }
    if (g_overflow) fprintf(stderr, "wpfgfx: %d code points share a class without line-break detail (more than %d classes)\n", g_overflow, MAXCLASS);
    build_status = 1;
}
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static int16_t g_none[1];

/* RawClassificationTables: UnicodeClasses, CharacterAttributes, Mirroring, then CombiningMarksClassificationData (48 bytes) */
W64(presentationnative_cor3, MILGetClassificationTables, void, void **out) {
    pthread_once(&g_once, build);
    if (!out) return;
    memset(out, 0, 72);
    out[0] = g_table; out[1] = g_attr; out[2] = g_none;
}
/* for line services and the text analyzer: the class and attributes of one code point, as the managed side sees them */
int wpfclass_of(uint32_t cp) {
    pthread_once(&g_once, build);
    if (cp > 0x10FFFF || build_status != 1) return 0;
    void *pl = g_table[(cp >> 16) % 17];
    if ((intptr_t)pl < MAXCLASS) return (int)(intptr_t)pl;
    intptr_t pg = ((intptr_t *)pl)[(cp & 0xFFFF) >> 8];
    if (pg < MAXCLASS) return (int)pg;
    return ((int16_t *)pg)[cp & 0xFF];
}
const void *wpfclass_attr(int cls) { return cls >= 0 && cls < MAXCLASS ? &g_attr[cls] : 0; }
int wpfclass_count(void) { pthread_once(&g_once, build); return g_nattr; }
/* ICU's script code of a code point (0 Common, 1 Inherited), and whether it draws nothing (controls, format characters,
   line and paragraph separators): for the text analyzer's AnalyzeScript */
int wpfclass_icu_script(uint32_t cp, int *novisual) {
    pthread_once(&g_once, build);
    if (build_status != 1) { if (novisual) *novisual = 0; return 0; }
    int gc = u_prop((int32_t)cp, GC);
    if (novisual) *novisual = gc == 15 || gc == 16 || gc == 13 || gc == 14;
    return u_prop((int32_t)cp, SCRIPT);
}
#endif
