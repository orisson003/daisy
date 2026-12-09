/* An XCB program built for Linux against Debian's libxcb1-dev, on the layer's X11 (the same windows and events as its
   Xlib): connect, the screen from the setup's iterator (a 16-byte structure returned by value), a window with a
   background and an event mask in its value list, map, wait for the Expose, fill a rectangle with a GC, name the
   window through an interned atom, send itself a key, wait for it, read pixels with xcb_get_image. Replies and events
   are freed with free(), as XCB's are. BAD on a wrong value; last line "done", status 42. */
#include <xcb/xcb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void) {
    int sn = -1;
    xcb_connection_t *c = xcb_connect(NULL, &sn);
    if (!c || xcb_connection_has_error(c)) { printf("BAD xcb_connect\n"); return 1; }
    xcb_screen_t *s = xcb_setup_roots_iterator(xcb_get_setup(c)).data;
    printf("screen %d: root %u, %ux%u, depth %u\n", sn, s->root, s->width_in_pixels, s->height_in_pixels, s->root_depth);
    if (!s->root || s->root_depth != 24) printf("BAD screen\n");
    xcb_window_t w = xcb_generate_id(c);
    uint32_t vals[] = {0xffffff, XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_KEY_PRESS};
    xcb_create_window(c, XCB_COPY_FROM_PARENT, w, s->root, 0, 0, 120, 80, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, s->root_visual,
                      XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK, vals);
    xcb_map_window(c, w); xcb_flush(c);
    xcb_generic_event_t *e; int exposed = 0;
    while (!exposed && (e = xcb_wait_for_event(c))) { if ((e->response_type & 0x7f) == XCB_EXPOSE) exposed = 1; free(e); }
    xcb_gcontext_t g = xcb_generate_id(c);
    uint32_t fg = 0xc04020; xcb_create_gc(c, g, w, XCB_GC_FOREGROUND, &fg);
    xcb_rectangle_t r = {10, 10, 50, 30}; xcb_poly_fill_rectangle(c, w, g, 1, &r);
    xcb_intern_atom_reply_t *ar = xcb_intern_atom_reply(c, xcb_intern_atom(c, 0, 12, "_NET_WM_NAME"), NULL);
    printf("_NET_WM_NAME atom %u\n", ar ? ar->atom : 0);
    if (!ar || !ar->atom) printf("BAD atom\n");
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, w, ar->atom, XCB_ATOM_STRING, 8, 8, "DAISY xcb");
    free(ar);
    xcb_key_press_event_t k; memset(&k, 0, sizeof k);
    k.response_type = XCB_KEY_PRESS; k.detail = 38; k.event = w; k.root = s->root; k.same_screen = 1;
    xcb_send_event(c, 0, w, XCB_EVENT_MASK_KEY_PRESS, (const char *)&k); xcb_flush(c);
    e = xcb_wait_for_event(c);
    printf("event %u (sent %d), keycode %u\n", e->response_type & 0x7f, (e->response_type & 0x80) != 0, ((xcb_key_press_event_t *)e)->detail);
    if ((e->response_type & 0x7f) != XCB_KEY_PRESS || ((xcb_key_press_event_t *)e)->detail != 38) printf("BAD key event\n");
    free(e);
    xcb_get_image_reply_t *im = xcb_get_image_reply(c, xcb_get_image(c, XCB_IMAGE_FORMAT_Z_PIXMAP, w, 0, 0, 120, 80, ~0u), NULL);
    uint32_t *px = im ? (uint32_t *)xcb_get_image_data(im) : NULL;
    printf("xcb_get_image: %d bytes, rectangle %06x, background %06x\n", im ? xcb_get_image_data_length(im) : 0,
           px ? px[20 * 120 + 30] & 0xffffff : 0, px ? px[70 * 120 + 100] & 0xffffff : 0);
    if (!px || (px[20 * 120 + 30] & 0xffffff) != 0xc04020 || (px[70 * 120 + 100] & 0xffffff) != 0xffffff) printf("BAD pixels\n");
    free(im);
    xcb_destroy_window(c, w); xcb_disconnect(c);
    printf("done\n");
    return 42;
}
