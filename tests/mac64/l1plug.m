/* tests/mac64 l1: a plug-in bundle the program loads (dlopen and NSBundle, batch 3); its class subclasses the
   library's */
#import <Foundation/Foundation.h>
@interface L1Thing : NSObject
@property int value;
- (NSString *)describe;
@end
@interface L1Plug : L1Thing
- (NSString *)greet;
@end
@implementation L1Plug
- (NSString *)greet { self.value = 12; return [@"plug-in says hi; " stringByAppendingString:[self describe]]; }
@end
int plug_fn(int x) { return x * 3 + 1; }
