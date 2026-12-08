#import <UIKit/UIKit.h>

extern NSString *runProbe64(void);
extern NSString *runSignalFaultProbe64(void);

@interface Probe64App : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@property(nonatomic, strong) UITextView *textView;
@end

@implementation Probe64App
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *vc = [UIViewController new];
    vc.view.backgroundColor = UIColor.systemBackgroundColor;

    UITextView *tv = [UITextView new];
    tv.translatesAutoresizingMaskIntoConstraints = NO;
    tv.editable = NO;
    tv.font = [UIFont monospacedSystemFontOfSize:14 weight:UIFontWeightRegular];
    tv.text = @"Running 64-bit iPadOS probe…";
    [vc.view addSubview:tv];
    self.textView = tv;

    UIButtonConfiguration *cfg = [UIButtonConfiguration filledButtonConfiguration];
    cfg.title = @"Test Signal PC-Redirect (SEH)";
    cfg.cornerStyle = UIButtonConfigurationCornerStyleCapsule;
    __weak typeof(self) weakSelf = self;
    UIButton *btn = [UIButton buttonWithConfiguration:cfg primaryAction:[UIAction actionWithHandler:^(UIAction *action) {
        NSString *res = runSignalFaultProbe64();
        NSLog(@"[DaisyProbe64] %@", res);
        weakSelf.textView.text = [weakSelf.textView.text stringByAppendingFormat:@"\n== 3. Signal / SEH Fault Probe ==\n%@\n", res];
    }]];
    btn.translatesAutoresizingMaskIntoConstraints = NO;
    [vc.view addSubview:btn];

    UILayoutGuide *safe = vc.view.safeAreaLayoutGuide;
    [NSLayoutConstraint activateConstraints:@[
        [tv.topAnchor constraintEqualToAnchor:safe.topAnchor constant:12],
        [tv.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:16],
        [tv.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-16],
        [tv.bottomAnchor constraintEqualToAnchor:btn.topAnchor constant:-12],
        [btn.centerXAnchor constraintEqualToAnchor:safe.centerXAnchor],
        [btn.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor constant:-16],
    ]];

    self.window.rootViewController = vc;
    [self.window makeKeyAndVisible];

    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSString *result = runProbe64();
        NSLog(@"[DaisyProbe64]\n%@", result);
        dispatch_async(dispatch_get_main_queue(), ^{
            weakSelf.textView.text = result;
        });
    });
    return YES;
}
@end

int main(int argc, char **argv) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass(Probe64App.class));
    }
}
