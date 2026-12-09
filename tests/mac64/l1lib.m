/* tests/mac64 l1: the program's own library (@rpath/libl1.dylib, batch 3): functions, data, a __thread variable, a
   class the program and its plug-in subclass, an exception thrown inside the library, a callback into the program */
#import <Foundation/Foundation.h>
int l1_counter = 40;
__thread int l1_tls = 7;
int l1_add(int a, int b) { return a + b + l1_counter++; }
int l1_tls_bump(void) { return ++l1_tls; }
int l1_apply(int (*f)(int), int v) { return f(v) * 2; }
void l1_throw(const char *why) { [NSException raise:@"L1Error" format:@"from the library: %s", why]; }
@interface L1Thing : NSObject
@property int value;
- (NSString *)describe;
@end
@implementation L1Thing
- (NSString *)describe { return [NSString stringWithFormat:@"%@ value %d", NSStringFromClass([self class]), self.value]; }
@end
