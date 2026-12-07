#import <Foundation/Foundation.h>
#include "pe2.h"

extern const pe2_moddesc loader_test_mod;
const char *pe2_program_exe = "loader-test.exe";
const pe2_modreg pe2_modules[] = {
    {"loader-test.exe", &loader_test_mod, 0x5000, NULL}, {0}
};
const pe2_apiarg pe2_api_args[] = {{0}};
const uint32_t pe2_napi_args = 0;

/* The console fixture renders no frames. */
uint64_t pe2_frame_no(void) { return 0; }

/* Only the two Kernel32 imports used by this fixture are linked into the probe. */
NATIVE(kernel32, SetLastError, 1) { set_last_error(a[0]); return 0; }
NATIVE(kernel32, GetLastError, 0) { return *teb32(TEB_LASTERR); }

NSString *runLoaderTest(void) {
    NSString *root = NSBundle.mainBundle.resourcePath;
    NSString *exe = [root stringByAppendingPathComponent:@"data/loader-test.exe"];
    if (![NSFileManager.defaultManager isReadableFileAtPath:exe])
        return @"Windows loader: FAIL (bundled fixture missing)";
    setenv("PE2_ROOT", root.fileSystemRepresentation, 1);
    char *argv[] = {"DaisyProbe", NULL};
    pe2_init(1, argv);
    set_last_error(0);
    pe2_run(pe2_program_exe);
    uint32_t result = *teb32(TEB_LASTERR);
    return [NSString stringWithFormat:@"Windows loader: %@ (last error 0x%x, expected 0x1235)",
        result == 0x1235 ? @"PASS" : @"FAIL", result];
}
