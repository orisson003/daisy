/* Writable copy of the app's bundled, read-only `data` folder (ios/seed_data.m). Shared by AppHost.m and AppHost64.m. */
#pragma once
#import <Foundation/Foundation.h>

/* Brings <root>/data up to date with the bundle's `data` folder and returns it, or nil with *error set.
 *
 * - Files are cloned (APFS copy-on-write, falling back to a plain copy), so a clone uses no extra space until written.
 * - The work runs on the first launch and again whenever the installed app changes; other launches only compare a stamp.
 * - A file the program has changed or created is never replaced or removed: only files still identical to what an
 *   earlier launch copied are refreshed. Those copies are excluded from backup; the program's own files (saves) are not.
 * - requireBundleData: with no bundled `data` folder, fail (YES) or just create an empty <root>/data (NO).
 * - status, if given, is called (on the calling thread) with a progress line when files are copied. */
NSURL *daisy_seed_writable_data(NSURL *root, BOOL requireBundleData, void (^status)(NSString *message),
                                NSError **error);
