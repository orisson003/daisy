/* tests/mac64 o2: exceptions through the program's frames (batch 2): an NSException Foundation throws and the program
   catches by class, one it throws itself (@throw), an @finally on the way (a cleanup that ends in _Unwind_Resume), a
   subclass caught as its superclass, one rethrown from a catch, and one through a frame of the Mac's (a block run by
   Foundation) back into the program. Every line must match the arm64-native build. */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
@interface MyErr : NSException
@end
@implementation MyErr
@end
static int depth(int n) { if (!n) @throw [MyErr exceptionWithName:@"MyErr" reason:@"deep" userInfo:nil]; return depth(n - 1) + 1; }
int main(void) {
    @autoreleasepool {
        @try { [NSException raise:@"M64Test" format:@"code %d", 5]; }
        @catch (NSException *e) { printf("caught %s %s\n", e.name.UTF8String, e.reason.UTF8String); }
        @try { NSArray *a = @[@1]; (void)a[3]; } @catch (NSException *e) { printf("caught %s\n", e.name.UTF8String); }
        @try { @try { depth(5); } @finally { printf("finally ran\n"); } }
        @catch (NSException *e) { printf("caught as NSException: %s %s\n", class_getName([e class]), e.reason.UTF8String); }
        @try { @try { depth(1); } @catch (MyErr *e) { printf("inner %s\n", e.name.UTF8String); @throw; } }
        @catch (id e) { printf("outer %s\n", [[e name] UTF8String]); }
        @try { [@[@1, @2] enumerateObjectsUsingBlock:^(id o, NSUInteger i, BOOL *stop) { if (i == 1) depth(0); }]; }
        @catch (MyErr *e) { printf("through Foundation: %s\n", e.reason.UTF8String); }
        printf("done\n");
    }
    return 0;
}
