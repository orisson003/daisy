/* Writable copy of the bundled `data` folder: cloned, refreshed when the app changes, the program's own files kept.
 *
 * <root>/.daisy-seeded   stamp of the installed app the copy was last brought up to date with
 * <root>/.daisy-seed.plist  for each file copied from the bundle: its path under data/ -> [size, mtime s, mtime ns]
 *                           as it was right after copying. A file that still matches its entry is a pristine copy and
 *                           may be refreshed; anything else belongs to the program (a save, a settings file) and stays. */
#import "seed_data.h"
#include <copyfile.h>
#include <errno.h>
#include <fts.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static NSArray<NSNumber *> *fileAttrs(const struct stat *st) {
    return @[@((long long)st->st_size), @((long long)st->st_mtimespec.tv_sec), @((long long)st->st_mtimespec.tv_nsec)];
}

/* Each install of an app gets a new bundle path; a rebuild also relinks the executable or touches the data folder. */
static NSString *installStamp(NSURL *bundleData) {
    struct stat exe = {0}, data = {0};
    stat(NSBundle.mainBundle.executablePath.fileSystemRepresentation, &exe);
    stat(bundleData.fileSystemRepresentation, &data);
    return [NSString stringWithFormat:@"2|%@|%lld.%ld|%lld|%lld.%ld", NSBundle.mainBundle.bundlePath,
            (long long)exe.st_mtimespec.tv_sec, exe.st_mtimespec.tv_nsec, (long long)exe.st_size,
            (long long)data.st_mtimespec.tv_sec, data.st_mtimespec.tv_nsec];
}

static NSError *posixError(NSString *what, const char *path) {
    int code = errno ? errno : EIO;
    return [NSError errorWithDomain:NSPOSIXErrorDomain code:code userInfo:@{
        NSLocalizedDescriptionKey: [NSString stringWithFormat:@"%@ %s: %s", what, path, strerror(code)]}];
}

static void setExcludedFromBackup(const char *path, BOOL excluded) {
    NSURL *url = [NSURL fileURLWithFileSystemRepresentation:path isDirectory:NO relativeToURL:nil];
    [url setResourceValue:@(excluded) forKey:NSURLIsExcludedFromBackupKey error:nil];
}

/* Byte-for-byte equal regular files (used only for files the manifest does not know, e.g. after an older host). */
static BOOL sameContents(const char *a, const char *b, off_t size) {
    FILE *fa = fopen(a, "rb"), *fb = fa ? fopen(b, "rb") : NULL;
    BOOL same = fa && fb;
    static char bufa[1 << 16], bufb[1 << 16];
    while (same && size > 0) {
        size_t n = size < (off_t)sizeof bufa ? (size_t)size : sizeof bufa;
        same = fread(bufa, 1, n, fa) == n && fread(bufb, 1, n, fb) == n && !memcmp(bufa, bufb, n);
        size -= n;
    }
    if (fa) fclose(fa);
    if (fb) fclose(fb);
    return same;
}

/* Clone src to a temporary name beside dst, then rename over dst, so dst is always either old or complete. */
static BOOL cloneFile(const char *src, const char *dst, NSError **error) {
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof tmp, "%s.daisy-tmp", dst) >= (int)sizeof tmp) { errno = ENAMETOOLONG; goto fail; }
    unlink(tmp);
    /* COPYFILE_CLONE: copy-on-write clone where the volume allows it, else a full copy; data, times and mode. */
    if (copyfile(src, tmp, NULL, COPYFILE_CLONE) != 0) goto fail;
    if (rename(tmp, dst) != 0) { unlink(tmp); goto fail; }
    return YES;
fail:
    if (error) *error = posixError(@"Could not copy", src);
    return NO;
}

NSURL *daisy_seed_writable_data(NSURL *root, BOOL requireBundleData, void (^status)(NSString *), NSError **error) {
    NSFileManager *fm = NSFileManager.defaultManager;
    NSURL *data = [root URLByAppendingPathComponent:@"data" isDirectory:YES];
    NSURL *stampURL = [root URLByAppendingPathComponent:@".daisy-seeded"];
    NSURL *manifestURL = [root URLByAppendingPathComponent:@".daisy-seed.plist"];
    NSURL *bundleData = [NSBundle.mainBundle.resourceURL URLByAppendingPathComponent:@"data" isDirectory:YES];

    BOOL isDir = NO;
    BOOL hasBundleData = [fm fileExistsAtPath:bundleData.path isDirectory:&isDir] && isDir;
    if (!hasBundleData && requireBundleData) {
        if (error) *error = [NSError errorWithDomain:@"DaisyIOS" code:1
                                            userInfo:@{NSLocalizedDescriptionKey: @"Missing bundled `data` folder."}];
        return nil;
    }
    if (![fm createDirectoryAtURL:data withIntermediateDirectories:YES attributes:nil error:error]) return nil;
    /* Earlier builds excluded the whole folder from backup, saves included; now only pristine copies are excluded. */
    [root setResourceValue:@NO forKey:NSURLIsExcludedFromBackupKey error:nil];
    if (!hasBundleData) return data;

    NSString *stamp = installStamp(bundleData);
    NSString *had = [NSString stringWithContentsOfURL:stampURL encoding:NSUTF8StringEncoding error:nil];
    if ([had isEqualToString:stamp]) return data;

    /* Entries from the last refresh; none after a first launch or after a copy made by an earlier build of the host. */
    NSDictionary *old = [NSDictionary dictionaryWithContentsOfURL:manifestURL] ?: @{};
    NSMutableDictionary *seeded = [NSMutableDictionary dictionary];
    NSUInteger copied = 0, kept = 0;
    BOOL said = NO;

    const char *srcRoot = bundleData.fileSystemRepresentation, *dstRoot = data.fileSystemRepresentation;
    size_t srcLen = strlen(srcRoot);
    char *roots[] = {(char *)srcRoot, NULL};
    FTS *fts = fts_open(roots, FTS_PHYSICAL | FTS_NOCHDIR, NULL);
    if (!fts) { if (error) *error = posixError(@"Could not read", srcRoot); return nil; }

    BOOL ok = YES;
    FTSENT *e;
    while (ok && (e = fts_read(fts))) {
        if (e->fts_info == FTS_DP) continue;
        if (e->fts_info == FTS_ERR || e->fts_info == FTS_DNR || e->fts_info == FTS_NS) {
            errno = e->fts_errno;
            if (error) *error = posixError(@"Could not read", e->fts_path);
            ok = NO;
            break;
        }
        const char *rel = e->fts_path + srcLen;
        while (*rel == '/') rel++;
        if (!*rel) continue;                                   /* the data folder itself */
        char dst[PATH_MAX];
        if (snprintf(dst, sizeof dst, "%s/%s", dstRoot, rel) >= (int)sizeof dst) continue;

        if (e->fts_info == FTS_D) {
            struct stat ds;
            if (lstat(dst, &ds) != 0 && mkdir(dst, 0755) != 0 && errno != EEXIST) {
                if (error) *error = posixError(@"Could not create", dst);
                ok = NO;
            }
            continue;
        }
        if (e->fts_info != FTS_F && e->fts_info != FTS_SL) continue;

        NSString *key = [NSString stringWithUTF8String:rel];
        if (!key) continue;
        NSArray *srcAttrs = fileAttrs(e->fts_statp);
        struct stat ds;
        BOOL exists = lstat(dst, &ds) == 0;
        NSArray *dstAttrs = exists ? fileAttrs(&ds) : nil;

        if (exists && [dstAttrs isEqualToArray:srcAttrs]) {   /* already this version (a clone keeps size and mtime) */
            seeded[key] = dstAttrs;
            setExcludedFromBackup(dst, YES);
            continue;
        }
        /* Unknown to the manifest (copied by an older host, whose copies have older times than any new bundle):
           adopt it if its contents are the bundle's, re-cloning it below so it shares the bundle's storage. */
        BOOL adopt = exists && !old[key] && S_ISREG(ds.st_mode) && e->fts_info == FTS_F &&
                     ds.st_size == e->fts_statp->st_size && sameContents(e->fts_path, dst, ds.st_size);
        if (exists && !adopt && ![dstAttrs isEqualToArray:old[key]]) {  /* the program's file: never replaced */
            /* A shipped file the program rewrote in place keeps the flag its copy got; its data is the program's now. */
            setExcludedFromBackup(dst, NO);
            kept++;
            continue;
        }
        if (!said && status) {
            status(old.count || had ? @"Updating game files…" : @"Preparing game files (first launch)…");
            said = YES;
        }
        if (!cloneFile(e->fts_path, dst, error)) { ok = NO; break; }
        struct stat ns;
        if (lstat(dst, &ns) == 0) seeded[key] = fileAttrs(&ns);
        setExcludedFromBackup(dst, YES);
        copied++;
    }
    fts_close(fts);
    if (!ok) return nil;

    /* Files the new bundle no longer has: a pristine copy stays in the manifest so a later bundle may refresh it. */
    for (NSString *key in old) {
        if (seeded[key]) continue;
        struct stat ds;
        NSString *path = [data.path stringByAppendingPathComponent:key];
        if (lstat(path.fileSystemRepresentation, &ds) == 0 && [fileAttrs(&ds) isEqualToArray:old[key]]) seeded[key] = old[key];
    }

    NSData *plist = [NSPropertyListSerialization dataWithPropertyList:seeded format:NSPropertyListBinaryFormat_v1_0
                                                              options:0 error:error];
    if (!plist || ![plist writeToURL:manifestURL options:NSDataWritingAtomic error:error]) return nil;
    if (![stamp writeToURL:stampURL atomically:YES encoding:NSUTF8StringEncoding error:error]) return nil;
    NSLog(@"[DAISY iOS] game files: %lu copied, %lu kept as the program's own", (unsigned long)copied, (unsigned long)kept);
    return data;
}
