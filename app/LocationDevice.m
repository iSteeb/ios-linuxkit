//
//  LocationDevice.m
//  iSH
//
//  Created by Theodore Dubois on 10/20/19.
//
//  Location Diary, and /dev/location.
//
//  iOS suspends an app soon after you leave it, which stops the Linux system
//  and everything it runs. Location Diary keeps the app active in the
//  background by using location services, as rootshell's Location Diary does
//  (github.com/kitknox/rootshell, MIT): one location manager at about three
//  kilometres' accuracy, started only when the user switches the diary on and
//  only from the foreground (iOS keeps "When In Use" apps updating in the
//  background only if they started there; the Linux system boots from the
//  foreground too), with the system's background location indicator showing.
//  The diary itself is the visible feature: where the device has been for the
//  last five minutes, in memory only. Nothing is geocoded, stored or sent.
//  Upstream iSH's /dev/location gives Linux programs the latest position.
//

#import "LocationDevice.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "util/sync.h"
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "fs/dev.h"

NSNotificationName const LocationDiaryDidChangeNotification = @"LocationDiaryDidChangeNotification";

static NSString *const kAlwaysDefaultsKey = @"locationDiaryAlways";
static const NSTimeInterval kKeepInterval = 5 * 60;
static const NSTimeInterval kEntryInterval = 60;
static const CLLocationDistance kEntryDistance = 100;
static const NSTimeInterval kFreshFixInterval = 2 * 60;

#pragma mark - Latest position, shared with /dev/location

// Written by the location manager's delegate (main thread), read by the Linux
// threads that read /dev/location.
static struct {
    lock_t lock;
    cond_t cond;
    bool tracking;
    bool hasFix;
    unsigned generation; // one per fix; a reader consumes one generation
    CLLocationCoordinate2D coordinate;
} locationState;
static pthread_once_t locationStateOnce = PTHREAD_ONCE_INIT;

static void locationStateInit(void) {
    lock_init(&locationState.lock);
    cond_init(&locationState.cond);
}

#pragma mark - Entries

@implementation LocationDiaryEntry
- (instancetype)initWithTimestamp:(NSDate *)timestamp
                        coordinate:(CLLocationCoordinate2D)coordinate
                 horizontalAccuracy:(CLLocationAccuracy)horizontalAccuracy {
    if ((self = [super init])) {
        _timestamp = timestamp;
        _coordinate = coordinate;
        _horizontalAccuracy = horizontalAccuracy;
    }
    return self;
}
@end

#pragma mark - Manager

@interface LocationDiaryManager ()
@property (readwrite, nonatomic) BOOL isTracking;
@end

@implementation LocationDiaryManager {
    CLLocationManager *_locationManager;
    NSMutableArray<LocationDiaryEntry *> *_entries;
    NSMutableArray<void (^)(void)> *_observers;
}

// Created where it is first used, which is on the main thread: a location
// manager delivers to the run loop of the thread it was made on.
+ (instancetype)shared {
    static LocationDiaryManager *shared;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        shared = [LocationDiaryManager new];
    });
    return shared;
}

- (instancetype)init {
    if ((self = [super init])) {
        pthread_once(&locationStateOnce, locationStateInit);
        _locationManager = [CLLocationManager new];
        _locationManager.delegate = self;
        _locationManager.desiredAccuracy = kCLLocationAccuracyThreeKilometers;
        _locationManager.pausesLocationUpdatesAutomatically = NO;
        _locationManager.showsBackgroundLocationIndicator = YES;
        _locationManager.activityType = CLActivityTypeOther;
        _entries = [NSMutableArray new];
        _observers = [NSMutableArray new];
        _mode = [NSUserDefaults.standardUserDefaults boolForKey:kAlwaysDefaultsKey] ? LocationDiaryModeAlways : LocationDiaryModeOff;

        NSTimer *pruneTimer = [NSTimer timerWithTimeInterval:10 target:self selector:@selector(_prune)
                                                     userInfo:nil repeats:YES];
        [NSRunLoop.mainRunLoop addTimer:pruneTimer forMode:NSDefaultRunLoopMode];
    }
    return self;
}

- (void)setMode:(LocationDiaryMode)mode {
    _mode = mode;
    // Only the Always mode is remembered; Until the app closes is not.
    if (mode != LocationDiaryModeSession)
        [NSUserDefaults.standardUserDefaults setBool:mode == LocationDiaryModeAlways forKey:kAlwaysDefaultsKey];
    [self _updateTracking];
    [self _notify];
}

- (void)setLinuxIsRunning:(BOOL)linuxIsRunning {
    _linuxIsRunning = linuxIsRunning;
    [self _updateTracking];
    [self _notify];
}

- (void)linuxDidStart {
    self.linuxIsRunning = YES;
}

- (NSArray<LocationDiaryEntry *> *)entries {
    return [_entries copy];
}

- (LocationDiaryEntry *)latestEntry {
    return _entries.lastObject;
}

- (CLAuthorizationStatus)authorizationStatus {
    if (@available(iOS 14, *))
        return _locationManager.authorizationStatus;
    return [CLLocationManager authorizationStatus];
}

- (void)requestAuthorization {
    [_locationManager requestWhenInUseAuthorization];
}

- (void)addUpdateObserver:(void (^)(void))observer {
    NSAssert(NSThread.isMainThread, @"LocationDiaryManager is used on the main thread");
    [_observers addObject:observer];
}

#pragma mark Tracking

- (void)_updateTracking {
    NSAssert(NSThread.isMainThread, @"LocationDiaryManager is used on the main thread");
    BOOL shouldTrack = self.linuxIsRunning && self.mode != LocationDiaryModeOff;
    if (!shouldTrack) {
        [self _stopTracking];
        return;
    }
    if (self.isTracking)
        return;

    CLAuthorizationStatus status = self.authorizationStatus;
    if (status == kCLAuthorizationStatusNotDetermined) {
        [_locationManager requestWhenInUseAuthorization];
        return;
    }
    if (status != kCLAuthorizationStatusAuthorizedWhenInUse && status != kCLAuthorizationStatusAuthorizedAlways)
        return;

    _locationManager.allowsBackgroundLocationUpdates = YES;
    [_locationManager startUpdatingLocation];
    self.isTracking = YES;

    lock(&locationState.lock);
    locationState.tracking = YES;
    unlock(&locationState.lock);
}

- (void)_stopTracking {
    if (!self.isTracking)
        return;
    [_locationManager stopUpdatingLocation];
    _locationManager.allowsBackgroundLocationUpdates = NO;
    self.isTracking = NO;
    [_entries removeAllObjects];

    lock(&locationState.lock);
    locationState.tracking = NO;
    locationState.hasFix = NO;
    notify(&locationState.cond);
    unlock(&locationState.lock);
}

- (void)_recordLocation:(CLLocation *)location {
    if (!CLLocationCoordinate2DIsValid(location.coordinate))
        return;
    // The first update after starting can be a fix cached from before.
    if ([location.timestamp timeIntervalSinceNow] < -kFreshFixInterval)
        return;

    // The diary keeps places, not every fix: an entry per hundred metres or
    // per minute, whichever comes first.
    LocationDiaryEntry *last = _entries.lastObject;
    CLLocation *lastLocation = nil;
    if (last != nil)
        lastLocation = [[CLLocation alloc] initWithLatitude:last.coordinate.latitude
                                                  longitude:last.coordinate.longitude];
    if (last == nil || [location.timestamp timeIntervalSinceDate:last.timestamp] >= kEntryInterval ||
        [location distanceFromLocation:lastLocation] >= kEntryDistance) {
        [_entries addObject:[[LocationDiaryEntry alloc] initWithTimestamp:location.timestamp
                                                                coordinate:location.coordinate
                                                         horizontalAccuracy:location.horizontalAccuracy]];
    }
    [self _prune];

    lock(&locationState.lock);
    locationState.coordinate = location.coordinate;
    locationState.hasFix = YES;
    locationState.generation++;
    notify(&locationState.cond);
    unlock(&locationState.lock);

    [self _notify];
}

- (void)_prune {
    NSDate *cutoff = [NSDate dateWithTimeIntervalSinceNow:-kKeepInterval];
    NSUInteger keep = [_entries indexOfObjectPassingTest:^BOOL (LocationDiaryEntry *entry, NSUInteger index, BOOL *stop) {
        return [entry.timestamp compare:cutoff] != NSOrderedAscending;
    }];
    if (keep == NSNotFound)
        keep = _entries.count;
    if (keep == 0)
        return;
    [_entries removeObjectsInRange:NSMakeRange(0, keep)];
    [self _notify];
}

/// Tables reload on this; nothing needs them to while the app is in the
/// background, and rootshell traced resume-time watchdog kills to that.
- (void)_notify {
    if (UIApplication.sharedApplication.applicationState == UIApplicationStateActive)
        [NSNotificationCenter.defaultCenter postNotificationName:LocationDiaryDidChangeNotification object:self];
}

#pragma mark CLLocationManagerDelegate

- (void)locationManagerDidChangeAuthorization:(CLLocationManager *)manager API_AVAILABLE(ios(14.0)) {
    [self _updateTracking];
    [self _notify];
}

- (void)locationManager:(CLLocationManager *)manager didChangeAuthorizationStatus:(CLAuthorizationStatus)status {
    [self _updateTracking];
    [self _notify];
}

- (void)locationManager:(CLLocationManager *)manager didUpdateLocations:(NSArray<CLLocation *> *)locations {
    if (!self.isTracking)
        return;
    CLLocation *location = locations.lastObject;
    if (location != nil)
        [self _recordLocation:location];
    // The background execution time the diary buys, while it is bought.
    for (void (^observer)(void) in _observers)
        observer();
}

- (void)locationManager:(CLLocationManager *)manager didFailWithError:(NSError *)error {
    NSLog(@"location update failed: %@", error);
}

@end

#pragma mark - /dev/location

struct location_file {
    unsigned generation; // the fix this reader has consumed
};

static int location_open(int major, int minor, struct fd *fd) {
    pthread_once(&locationStateOnce, locationStateInit);
    lock(&locationState.lock);
    bool tracking = locationState.tracking;
    unlock(&locationState.lock);
    if (!tracking)
        return _ENXIO;
    fd->data = calloc(1, sizeof(struct location_file));
    if (fd->data == NULL)
        return _ENOMEM;
    return 0;
}

static int location_close(struct fd *fd) {
    free(fd->data);
    return 0;
}

// "lat,lon\n" for every fix newer than the last one this reader has seen, so
// that `while cat /dev/location; do sleep 5; done` follows the device. Waits
// at most a minute for a fix, and stops with ENXIO when the diary is off.
static ssize_t location_read(struct fd *fd, void *buf, size_t size) {
    struct location_file *file = fd->data;
    char line[64];
    for (;;) {
        lock(&locationState.lock);
        while (locationState.tracking && (!locationState.hasFix || locationState.generation == file->generation)) {
            struct timespec timeout = {.tv_sec = 60, .tv_nsec = 0};
            int err = wait_for(&locationState.cond, &locationState.lock, &timeout);
            if (err < 0) {
                unlock(&locationState.lock);
                return err;
            }
        }
        if (!locationState.tracking) {
            unlock(&locationState.lock);
            return _ENXIO;
        }
        int len = snprintf(line, sizeof(line), "%+.6f,%+.6f\n",
                           locationState.coordinate.latitude, locationState.coordinate.longitude);
        file->generation = locationState.generation;
        unlock(&locationState.lock);
        if (len < 0)
            return _EIO;
        if ((size_t) len > size)
            len = (int) size;
        memcpy(buf, line, (size_t) len);
        return len;
    }
}

struct dev_ops location_dev = {
    .open = location_open,
    .fd.close = location_close,
    .fd.read = location_read,
};

#pragma mark - Settings

typedef NS_ENUM(NSInteger, Section) {
    SectionMode,
    SectionAccess,
    SectionStatus,
    SectionDiary,
    SectionCount,
};

@interface LocationDiaryViewController ()
@property (copy, nonatomic) NSArray<LocationDiaryEntry *> *entries;
@property (strong, nonatomic) NSDateFormatter *timeFormatter;
@end

@implementation LocationDiaryViewController

- (instancetype)init {
    return [self initWithStyle:UITableViewStyleInsetGrouped];
}

- (instancetype)initWithStyle:(UITableViewStyle)style {
    // The grouped list is the whole screen; there is no storyboard for it.
    return [super initWithStyle:UITableViewStyleInsetGrouped];
}

- (void)viewDidLoad {
    [super viewDidLoad];
    self.title = @"Location Diary";
    self.timeFormatter = [NSDateFormatter new];
    self.timeFormatter.timeStyle = NSDateFormatterMediumStyle;
    self.timeFormatter.dateStyle = NSDateFormatterNoStyle;
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(_reload)
                                               name:LocationDiaryDidChangeNotification object:nil];
    [self _reload];
}

- (void)viewWillAppear:(BOOL)animated {
    [super viewWillAppear:animated];
    [self _reload];
}

- (void)_reload {
    self.entries = LocationDiaryManager.shared.entries;
    [self.tableView reloadData];
}

- (UITableViewCell *)_cellWithStyle:(UITableViewCellStyle)style title:(NSString *)title detail:(NSString *)detail {
    UITableViewCell *cell = [[UITableViewCell alloc] initWithStyle:style reuseIdentifier:nil];
    cell.textLabel.text = title;
    cell.detailTextLabel.text = detail;
    return cell;
}

#pragma mark Table

- (NSInteger)numberOfSectionsInTableView:(UITableView *)tableView {
    return SectionCount;
}

- (NSInteger)tableView:(UITableView *)tableView numberOfRowsInSection:(NSInteger)section {
    switch (section) {
        case SectionMode:
            return 3;
        case SectionAccess:
            return 1;
        case SectionStatus:
            return 2;
        case SectionDiary:
            return self.entries.count > 0 ? (NSInteger) self.entries.count : 1;
        default:
            return 0;
    }
}

- (NSString *)tableView:(UITableView *)tableView titleForHeaderInSection:(NSInteger)section {
    if (section == SectionDiary)
        return @"Last five minutes";
    return nil;
}

- (NSString *)tableView:(UITableView *)tableView titleForFooterInSection:(NSInteger)section {
    switch (section) {
        case SectionMode:
            return @"iOS suspends the app soon after you leave it, which stops Linux. With Location Diary "
                   @"on, the app uses location services to stay active in the background, so your programs "
                   @"keep running; this costs some battery. Positions are read to about three kilometres.";
        case SectionDiary:
            return @"Entries are kept for five minutes, in memory only. They are never saved and never sent "
                   @"anywhere. Linux programs can read the latest position from /dev/location.";
        default:
            return nil;
    }
}

- (UITableViewCell *)tableView:(UITableView *)tableView cellForRowAtIndexPath:(NSIndexPath *)indexPath {
    LocationDiaryManager *manager = LocationDiaryManager.shared;
    switch (indexPath.section) {
        case SectionMode: {
            NSArray<NSString *> *titles = @[@"Off", @"Until the app closes", @"Always while Linux is running"];
            UITableViewCell *cell = [self _cellWithStyle:UITableViewCellStyleDefault title:titles[indexPath.row] detail:nil];
            cell.accessoryType = (NSInteger) manager.mode == indexPath.row ? UITableViewCellAccessoryCheckmark : UITableViewCellAccessoryNone;
            return cell;
        }
        case SectionAccess: {
            CLAuthorizationStatus status = manager.authorizationStatus;
            if (status == kCLAuthorizationStatusNotDetermined)
                return [self _cellWithStyle:UITableViewCellStyleDefault title:@"Allow location access" detail:nil];
            if (status == kCLAuthorizationStatusDenied || status == kCLAuthorizationStatusRestricted)
                return [self _cellWithStyle:UITableViewCellStyleValue1 title:@"Location access" detail:@"Turn it on in Settings"];
            return [self _cellWithStyle:UITableViewCellStyleValue1 title:@"Location access" detail:@"Allowed"];
        }
        case SectionStatus: {
            if (indexPath.row == 0) {
                NSString *status = manager.isTracking ? @"Running" : manager.mode == LocationDiaryModeOff ? @"Off" : @"Paused";
                return [self _cellWithStyle:UITableViewCellStyleValue1 title:@"Location Diary" detail:status];
            }
            LocationDiaryEntry *latest = manager.latestEntry;
            NSString *when = latest != nil ? [self.timeFormatter stringFromDate:latest.timestamp] : @"Waiting for a fix";
            return [self _cellWithStyle:UITableViewCellStyleValue1 title:@"Last position" detail:when];
        }
        case SectionDiary: {
            if (self.entries.count == 0)
                return [self _cellWithStyle:UITableViewCellStyleDefault title:@"No entries yet" detail:nil];
            LocationDiaryEntry *entry = self.entries[indexPath.row];
            NSString *position = [NSString stringWithFormat:@"%+.4f, %+.4f", entry.coordinate.latitude, entry.coordinate.longitude];
            return [self _cellWithStyle:UITableViewCellStyleValue1 title:[self.timeFormatter stringFromDate:entry.timestamp]
                                                             detail:position];
        }
        default:
            return [self _cellWithStyle:UITableViewCellStyleDefault title:@"" detail:nil];
    }
}

- (void)tableView:(UITableView *)tableView didSelectRowAtIndexPath:(NSIndexPath *)indexPath {
    LocationDiaryManager *manager = LocationDiaryManager.shared;
    if (indexPath.section == SectionMode) {
        manager.mode = (LocationDiaryMode) indexPath.row;
    } else if (indexPath.section == SectionAccess) {
        CLAuthorizationStatus status = manager.authorizationStatus;
        if (status == kCLAuthorizationStatusNotDetermined) {
            [manager requestAuthorization];
        } else if (status == kCLAuthorizationStatusDenied || status == kCLAuthorizationStatusRestricted) {
            [UIApplication.sharedApplication openURL:[NSURL URLWithString:UIApplicationOpenSettingsURLString]
                                               options:@{} completionHandler:nil];
        }
    }
    [tableView deselectRowAtIndexPath:indexPath animated:YES];
}

@end
