/* tests/mac64 o1: Objective-C and Foundation across the convention boundary: a class of the program's own (instance
   variables, properties, class methods, a struct-returning method, super calls), a category on a Mac class, blocks
   handed to Foundation, formats (stringWithFormat:, NSLog), nil-terminated lists. Every line must match the arm64-native build (run.sh). */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>

typedef struct { double x, y, w, h; } box;

@protocol Shape
- (double)area;
@end

@interface Base : NSObject { @public int baseVal; }
- (NSString *)describe;
@end
@implementation Base
- (instancetype)init { if ((self = [super init])) baseVal = 10; return self; }
- (NSString *)describe { return [NSString stringWithFormat:@"Base(%d)", baseVal]; }
@end

@interface MyRect : Base <Shape>
@property double w, h;
@property (copy) NSString *name;
+ (instancetype)rectWithW:(double)w h:(double)h;
- (box)boxAt:(double)x y:(double)y;
- (double)scaled:(double)k by:(int)n plus:(float)f;
@end
@implementation MyRect
+ (instancetype)rectWithW:(double)w h:(double)h { MyRect *r = [[self alloc] init]; r.w = w; r.h = h; r.name = @"r"; return r; }
- (double)area { return self.w * self.h; }
- (box)boxAt:(double)x y:(double)y { box b = {x, y, self.w, self.h}; return b; }
- (double)scaled:(double)k by:(int)n plus:(float)f { return k * n + f; }
- (NSString *)describe { return [NSString stringWithFormat:@"%@ -> MyRect %@ %.1fx%.1f", [super describe], self.name, self.w, self.h]; }
- (NSComparisonResult)compareArea:(MyRect *)o { double a = [self area], b = [o area]; return a < b ? NSOrderedAscending : a > b ? NSOrderedDescending : NSOrderedSame; }
@end

@interface NSString (M64)
- (NSString *)m64_shout;
@end
@implementation NSString (M64)
- (NSString *)m64_shout { return [[self uppercaseString] stringByAppendingString:@"!"]; }
@end

int main(void) {
    @autoreleasepool {
        MyRect *r = [MyRect rectWithW:3 h:4];
        printf("area %.1f conforms %d responds %d\n", [r area], [r conformsToProtocol:@protocol(Shape)], [r respondsToSelector:@selector(area)]);
        box b = [r boxAt:1 y:2];
        printf("box %.1f %.1f %.1f %.1f\n", b.x, b.y, b.w, b.h);
        printf("scaled %.2f\n", [r scaled:1.5 by:3 plus:0.25f]);
        printf("%s\n", [[r describe] UTF8String]);
        printf("ivar %d class %s super %s\n", r->baseVal, class_getName([r class]), class_getName([r superclass]));
        printf("%s\n", [[@"hello" m64_shout] UTF8String]);
        NSArray *a = [NSArray arrayWithObjects:[MyRect rectWithW:5 h:5], [MyRect rectWithW:1 h:2], [MyRect rectWithW:2 h:2], nil];
        NSArray *s = [a sortedArrayUsingSelector:@selector(compareArea:)];
        printf("sorted %.0f %.0f %.0f\n", [s[0] area], [s[1] area], [s[2] area]);
        NSArray *s2 = [a sortedArrayUsingComparator:^NSComparisonResult(MyRect *x, MyRect *y) { return [y compareArea:x]; }];
        printf("block-sorted %.0f %.0f %.0f\n", [s2[0] area], [s2[1] area], [s2[2] area]);
        __block double total = 0;
        [a enumerateObjectsUsingBlock:^(MyRect *o, NSUInteger i, BOOL *stop) { total += [o area] * (i + 1); }];
        printf("enumerate %.0f\n", total);
        NSDictionary *d = [NSDictionary dictionaryWithObjectsAndKeys:@1, @"one", @2, @"two", nil];
        printf("dict %lu %d\n", (unsigned long)d.count, [d[@"two"] intValue]);
        NSMutableString *m = [NSMutableString string];
        for (int i = 0; i < 3; i++) [m appendFormat:@"[%d %.1f %@]", i, i / 2.0, @"x"];
        printf("%s\n", m.UTF8String);
        NSLog(@"NSLog %d %@ %.3f", 7, @"works", 0.125);
        dispatch_queue_t q = dispatch_queue_create("m64", 0); __block int v = 0;
        dispatch_sync(q, ^{ v = 41 + 1; });
        printf("dispatch %d\n", v);
        NSString *path = [NSTemporaryDirectory() stringByAppendingPathComponent:@"m64o1.txt"];
        [@"file text" writeToFile:path atomically:YES encoding:NSUTF8StringEncoding error:nil];
        printf("file %s\n", [[NSString stringWithContentsOfFile:path encoding:NSUTF8StringEncoding error:nil] UTF8String]);
        [[NSFileManager defaultManager] removeItemAtPath:path error:nil];
    }
    return 0;
}
