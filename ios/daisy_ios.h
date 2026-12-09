/* Shared declarations for DAISY's iOS / iPadOS platform backend. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "pe2.h"

#ifdef __OBJC__
#import <UIKit/UIKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <QuartzCore/CAMetalLayer.h>

extern NSString *const DaisyIOSStatusNotification;

void        pe2_ios_report_status(NSString *message);
void        pe2_ios_attach_windows(UIView *root);
void        pe2_ios_remove_windows(void);
UIView     *pe2_ios_window_container(void);
CGImageRef  pe2_ios_copy_gdi_frame(uint32_t handle);
void        pe2_ios_handle_presses(NSSet<UIPress *> *presses, BOOL down);
NSString   *pe2_ios_steam_problem(void);   /* why Steam is unavailable this run, or nil */
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Generated per-game manifest (produced by tools/build_ios.py). */
extern const char    *pe2_ios_app_name;
extern const uint32_t pe2_ios_steam_appid;
extern const char    *pe2_ios_movies_dir;
extern const char    *pe2_ios_bundle_id;

/* Cross-module UIKit / GDI / Movie / Steam coordination. */
bool     pe2_ios_client_size(uint32_t handle, int32_t *width, int32_t *height);
void     pe2_ios_post_window_message(uint32_t handle, uint32_t msg, uint32_t wp, uint32_t lp);
void     pe2_ios_drop_gdi_surface(uint32_t handle);
uint32_t pe2_ios_select_font(uint32_t hwnd, uint32_t hfont);
uint32_t pe2_ios_delete_font(uint32_t hfont);
uint32_t pe2_ios_create_font(int32_t height, const char *face);
void     pe2_ios_close_movie(void);
uint32_t pe2_ios_movie_escape_state(void);

/* Steam iOS lifecycle (ios/steam_ios.m). */
void     pe2_ios_steam_begin(void);
void     pe2_ios_steam_finish(void);

/* Check whether a guest address lies inside any loaded module image. */
uint32_t pe2_ios_image_bytes(uint32_t address);

#ifdef __cplusplus
}
#endif
