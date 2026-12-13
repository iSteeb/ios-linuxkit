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

// iOS kills an app it has to suspend while it holds an SQLite database lock
// (RUNNINGBOARD 0xdead10cc), so every filesystem transaction is finished and
// held before the app can be suspended. All of these are main-thread only.
- (void)allScenesDidEnterBackground;
- (void)resumeLinuxFromSuspension;
// Runs block now, or when Linux resumes if it is frozen for suspension.
+ (void)runWhenLinuxResumes:(void (^)(void))block;
#endif

@end

#if !ISH_LINUX
extern NSString *const ProcessExitedNotification;
#else
extern NSString *const KernelPanicNotification;
#endif
