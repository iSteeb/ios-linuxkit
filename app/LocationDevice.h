//
//  LocationDevice.h
//  iSH
//
//  Created by Theodore Dubois on 10/20/19.
//

extern struct dev_ops location_dev;

#ifdef __OBJC__
#import <Foundation/Foundation.h>
#import <CoreLocation/CoreLocation.h>
#import <UIKit/UIKit.h>

NS_ASSUME_NONNULL_BEGIN

/// How Location Diary is switched on.
typedef NS_ENUM(NSInteger, LocationDiaryMode) {
    LocationDiaryModeOff = 0,
    /// Until the app is closed; not remembered.
    LocationDiaryModeSession,
    /// Whenever Linux is running; remembered across launches.
    LocationDiaryModeAlways,
};

/// One position from the last five minutes.
@interface LocationDiaryEntry : NSObject
@property (readonly, nonatomic) NSDate *timestamp;
@property (readonly, nonatomic) CLLocationCoordinate2D coordinate;
/// Metres; negative when unknown.
@property (readonly, nonatomic) CLLocationAccuracy horizontalAccuracy;
@end

/// Keeps the app active in the background while Linux is running, by using
/// location services, and records where the device has been for the last five
/// minutes. Everything here is used on the main thread only.
///
/// Posted on the main thread when the status, the entries or the latest
/// position changed, and only while the app is in the foreground (a table that
/// reloads itself on every background update has cost rootshell watchdog kills
/// on resume).
extern NSNotificationName const LocationDiaryDidChangeNotification;

@interface LocationDiaryManager : NSObject <CLLocationManagerDelegate>

+ (instancetype)shared;

@property (nonatomic) LocationDiaryMode mode;
/// Whether location updates are being received right now.
@property (readonly, nonatomic) BOOL isTracking;
/// Whether the Linux system has booted; tracking only runs while it has.
@property (nonatomic) BOOL linuxIsRunning;
/// Newest last. Never kept for more than five minutes, never stored.
@property (readonly, nonatomic) NSArray<LocationDiaryEntry *> *entries;
@property (readonly, nonatomic, nullable) LocationDiaryEntry *latestEntry;

/// Called by the app delegate once the Linux system has booted.
- (void)linuxDidStart;

/// Shows the system prompt if the choice has not been made yet.
- (void)requestAuthorization;

/// Adds a block called on the main thread after every location update, while
/// tracking: the background execution time the diary buys, for a Live Activity.
- (void)addUpdateObserver:(void (^)(void))observer;

@end

/// Settings screen: mode, location access, status and the diary itself.
@interface LocationDiaryViewController : UITableViewController
@end

NS_ASSUME_NONNULL_END
#endif
