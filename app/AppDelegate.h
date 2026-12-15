//
//  AppDelegate.h
//  iSH
//
//  Created by Theodore Dubois on 10/17/17.
//

#import <UIKit/UIKit.h>

@interface AppDelegate : UIResponder <UIApplicationDelegate>

@property (strong, nonatomic) UIWindow *window;
- (void)exitApp;

#if !ISH_LINUX
+ (int)bootError;
// Boots the kernel exactly once per process if it has not booted yet. Called
// at launch when foregrounded, and again when a scene connects (idempotent).
+ (void)bootIfNeeded;
+ (BOOL)kernelIsBooted;

#endif

@end

#if !ISH_LINUX
extern NSString *const ProcessExitedNotification;
#else
extern NSString *const KernelPanicNotification;
#endif
