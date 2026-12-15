//
//  Roots.m
//  iSH
//
//  Created by Theodore Dubois on 6/7/20.
//

#import "Roots.h"
#import "NSObject+SaneKVO.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include "tools/hostfs-archive.h"

static NSURL *RootsDir(void) {
    static NSURL *rootsDir;
    static dispatch_once_t token;
    dispatch_once(&token, ^{
        NSURL *documents = [NSFileManager.defaultManager URLsForDirectory:NSDocumentDirectory inDomains:NSUserDomainMask].firstObject;
        rootsDir = [documents URLByAppendingPathComponent:@"Filesystems" isDirectory:YES];
        NSFileManager *manager = [NSFileManager defaultManager];
        [manager createDirectoryAtURL:rootsDir
          withIntermediateDirectories:YES
                           attributes:@{}
                                error:nil];
    });
    return rootsDir;
}

static NSString *kDefaultRoot = @"Default Root";

@interface Roots ()
@property NSMutableOrderedSet<NSString *> *roots;
@property BOOL wantsVersionFile;
// Redeclared readwrite for internal assignment; documented in Roots.h.
@property (nullable) NSError *importError;
@end

@implementation Roots

- (instancetype)init {
    if (self = [super init]) {
        NSError *error = nil;
        NSMutableArray<NSString *> *rootNames = [[NSFileManager.defaultManager contentsOfDirectoryAtPath:RootsDir().path error:&error] mutableCopy] ?: [NSMutableArray new];
        [rootNames filterUsingPredicate:[NSPredicate predicateWithBlock:^BOOL(NSString *name, NSDictionary *bindings) {
            return ![name hasPrefix:@"."];
        }]];
        if (error != nil) {
            // Listing the roots directory failed. Previously an NSAssert (compiled
            // out in Release), after which rootNames was nil and the app imported
            // the default root over whatever was actually there. Treat it as a
            // hard error instead: never guess with the user's filesystem.
            self.importError = error;
            NSLog(@"[Roots] couldn't list roots: %@", error);
            rootNames = @[];
        }
        self.roots = [rootNames mutableCopy];
        if (!self.roots.count) {
            // Import the default root. On a fresh install this is the first
            // thing the app ever does, and a failure here used to be an
            // NSAssert — compiled out in Release — after which the app
            // silently continued with zero roots and the kernel booted
            // against a path that does not exist: a launch crash with no
            // diagnostics that only a fresh install (i.e. App Review) hits.
            // Retry once (the realistic failures here are transient: a busy
            // temporary directory, a sandbox still being provisioned), then
            // record the failure so the app can show it instead of crashing.
            NSURL *archive = [NSBundle.mainBundle URLForResource:@"root" withExtension:@"tar.gz"];
            NSError *error = nil;
            BOOL ok = [self importRootFromArchive:archive name:@"default" error:&error progressReporter:nil];
            if (!ok) {
                NSLog(@"[Roots] default root import failed: %@ — retrying", error);
                error = nil;
                ok = [self importRootFromArchive:archive name:@"default" error:&error progressReporter:nil];
            }
            if (!ok) {
                // Do not proceed into the kernel with no filesystem. Keep the
                // error so the UI can explain the state; the app will refuse
                // to boot rather than crash in the guest init path.
                self.importError = error ?: [NSError errorWithDomain:NSPOSIXErrorDomain code:EIO
                    userInfo:@{NSLocalizedDescriptionKey: @"default root import failed"}];
                NSLog(@"[Roots] default root import FAILED: %@", self.importError);
            }
            _wantsVersionFile = YES;
        }
        [self observe:@[@"roots"] options:0 owner:self usingBlock:^(typeof(self) self) {
            if (self.defaultRoot == nil && self.roots.count)
                self.defaultRoot = self.roots[0];
        }];

        if ((!self.defaultRoot || ![self.roots containsObject:self.defaultRoot]) && self.roots.count)
            self.defaultRoot = self.roots.firstObject;
    }
    return self;
}

- (NSString *)defaultRoot {
    return [NSUserDefaults.standardUserDefaults stringForKey:kDefaultRoot];
}
- (void)setDefaultRoot:(NSString *)defaultRoot {
    [NSUserDefaults.standardUserDefaults setObject:defaultRoot forKey:kDefaultRoot];
}

- (NSURL *)rootUrl:(NSString *)name {
    // Never let a nil name reach NSURL (it throws NSInvalidArgumentException).
    // Callers that can run before a root exists get nil back and must cope.
    if (name == nil)
        return nil;
    return [RootsDir() URLByAppendingPathComponent:name isDirectory:YES];
}

- (BOOL)accessInstanceVariablesDirectly {
    return YES;
}

void root_progress_callback(void *cookie, double progress, const char *message, bool *should_cancel) {
    id <ProgressReporter> reporter = (__bridge id<ProgressReporter>) cookie;
    [reporter updateProgress:progress message:[NSString stringWithUTF8String:message]];
    if ([reporter shouldCancel])
        *should_cancel = true;
}

- (BOOL)importRootFromArchive:(NSURL *)archive name:(NSString *)name error:(NSError **)error progressReporter:(id<ProgressReporter> _Nullable)progress {
    NSAssert(![self.roots containsObject:name], @"root already exists: %@", name);
    struct hostfs_archive_error fs_err;
    // The name does not exist yet, so it is spelled out here and not looked up.
    NSURL *destination = [RootsDir() URLByAppendingPathComponent:name isDirectory:YES];
    NSURL *tempDestination = [NSFileManager.defaultManager.temporaryDirectory
                              URLByAppendingPathComponent:[NSProcessInfo.processInfo globallyUniqueString]];
    if (tempDestination == nil)
        return NO;
    if (!hostfs_import(archive.fileSystemRepresentation,
                       tempDestination.fileSystemRepresentation,
                       &fs_err, (struct progress) {(__bridge void *) progress, root_progress_callback})) {
        *error = [NSError errorWithDomain:NSPOSIXErrorDomain
                                     code:fs_err.code
                                 userInfo:@{NSLocalizedDescriptionKey:
                                                [NSString stringWithFormat:@"%s, line %d", fs_err.message, fs_err.line]}];
        if (fs_err.type == ERR_CANCELLED)
            *error = nil;
        free(fs_err.message);
        [NSFileManager.defaultManager removeItemAtURL:tempDestination error:nil];
        return NO;
    }
    if (![NSFileManager.defaultManager moveItemAtURL:tempDestination toURL:destination error:error]) {
        [NSFileManager.defaultManager removeItemAtURL:tempDestination error:nil];
        return NO;
    }

    void (^addRoot)(void) = ^{
        [[self mutableOrderedSetValueForKey:@"roots"] addObject:name];
    };
    if (!NSThread.isMainThread)
        dispatch_sync(dispatch_get_main_queue(), addRoot);
    else
        addRoot();
    return YES;
}

- (BOOL)exportRootNamed:(NSString *)name toArchive:(NSURL *)archive error:(NSError **)error progressReporter:(id<ProgressReporter> _Nullable)progress {
    NSAssert([self.roots containsObject:name], @"trying to export a root that doesn't exist: %@", name);
    struct hostfs_archive_error fs_err;
    struct progress p = {(__bridge void *) progress, root_progress_callback};
    if (!hostfs_export([self rootUrl:name].fileSystemRepresentation,
                       archive.fileSystemRepresentation, &fs_err, p)) {
        // TODO: dedup with above method
        *error = [NSError errorWithDomain:NSPOSIXErrorDomain
                                     code:fs_err.code
                                 userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithUTF8String:fs_err.message]}];
        if (fs_err.type == ERR_CANCELLED)
            *error = nil;
        free(fs_err.message);
        return NO;
    }
    return YES;
}

- (BOOL)destroyRootNamed:(NSString *)name error:(NSError **)error {
    if ([name isEqualToString:self.defaultRoot]) {
        *error = [NSError errorWithDomain:@"ios-linuxkit" code:0 userInfo:@{NSLocalizedDescriptionKey: @"Cannot delete the default filesystem"}];
        return NO;
    }
    NSAssert([self.roots containsObject:name], @"root does not exist: %@", name);
    if (![NSFileManager.defaultManager removeItemAtURL:[self rootUrl:name] error:error])
        return NO;
    [[self mutableOrderedSetValueForKey:@"roots"] removeObject:name];
    return YES;
}

- (BOOL)renameRoot:(NSString *)name toName:(NSString *)newName error:(NSError **)error {
    if (name.length == 0) {
        *error = [NSError errorWithDomain:@"ios-linuxkit" code:0 userInfo:@{NSLocalizedDescriptionKey: @"Filesystem name can't be empty"}];
        return NO;
    }
    if ([name containsString:@"/"]) {
        *error = [NSError errorWithDomain:@"ios-linuxkit" code:0 userInfo:@{NSLocalizedDescriptionKey: @"Filesystem name can't contain /"}];
        return NO;
    }
    if ([name isEqualToString:@"."] || [name isEqualToString:@".."]) {
        *error = [NSError errorWithDomain:@"ios-linuxkit" code:0 userInfo:@{NSLocalizedDescriptionKey: @"Filesystem name can't be . or .."}];
        return NO;
    }
    if ([name isEqualToString:self.defaultRoot]) {
        *error = [NSError errorWithDomain:@"ios-linuxkit" code:0 userInfo:@{NSLocalizedDescriptionKey: @"Cannot rename the default filesystem"}];
        return NO;
    }
    NSAssert([self.roots containsObject:name], @"root does not exist: %@", name);
    if ([self.roots containsObject:newName] || [newName hasPrefix:@"."]) {
        *error = [NSError errorWithDomain:@"ios-linuxkit" code:0 userInfo:@{NSLocalizedDescriptionKey: @"That filesystem name is already taken"}];
        return NO;
    }
    
    // The new name does not exist yet, so it is spelled out here and not looked up.
    if (![NSFileManager.defaultManager moveItemAtURL:[self rootUrl:name]
                                              toURL:[RootsDir() URLByAppendingPathComponent:newName isDirectory:YES]
                                              error:error])
        return NO;
    NSUInteger index = [self.roots indexOfObject:name];
    [[self mutableOrderedSetValueForKey:@"roots"] replaceObjectAtIndex:index withObject:newName];
    return YES;
}

+ (instancetype)instance {
    static Roots *instance;
    static dispatch_once_t token;
    dispatch_once(&token, ^{
        instance = [Roots new];
    });
    return instance;
}

@end
