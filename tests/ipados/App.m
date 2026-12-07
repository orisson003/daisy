#import <UIKit/UIKit.h>
extern NSString *runProbe(void);
@interface ProbeApp : UIResponder <UIApplicationDelegate>
@property(nonatomic,strong) UIWindow *window;
@end
@implementation ProbeApp
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window=[[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *vc=[UIViewController new];
    UITextView *text=[UITextView new];text.editable=NO;
    text.font=[UIFont monospacedSystemFontOfSize:18 weight:UIFontWeightRegular];
    text.textContainerInset=UIEdgeInsetsMake(70,24,24,24);vc.view=text;
    self.window.rootViewController=vc;[self.window makeKeyAndVisible];
    text.text=@"Testing the iPad memory layout…";
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0),^{
        NSString *result=runProbe();
        NSLog(@"Daisy iPad probe\n%@",result);
        dispatch_async(dispatch_get_main_queue(),^{text.text=result;});
    });
    return YES;
}
@end
int main(int argc,char **argv){@autoreleasepool{return UIApplicationMain(argc,argv,nil,NSStringFromClass(ProbeApp.class));}}
