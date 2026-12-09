/* gvcheck.c <file> <gvariant type>: GLib's own reading of a GVariant file tools/ostree.py wrote (tests/linux/flatpak,
   when GLib is there): whether it is in normal form (the bytes GLib itself would write for the same value), and the
   value printed in GVariant text form, which the selftest compares with ostree.py's own reading. */
#include <glib.h>
#include <stdio.h>
int main(int argc, char **argv) {
    if (argc != 3) return 2;
    gchar *data; gsize len;
    if (!g_file_get_contents(argv[1], &data, &len, NULL)) return 3;
    GVariant *v = g_variant_ref_sink(g_variant_new_from_data(G_VARIANT_TYPE(argv[2]), data, len, FALSE, NULL, NULL));
    printf("normal=%d\n", g_variant_is_normal_form(v));
    gchar *s = g_variant_print(v, FALSE);
    printf("%s\n", s);
    return 0;
}
