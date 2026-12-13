//
//  Roots.m
//  iSH
//
//  Created by Theodore Dubois on 6/7/20.
//

#import <FileProvider/FileProvider.h>
#import "Roots.h"
#import "AppGroup.h"
#import "NSObject+SaneKVO.h"
#include <copyfile.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include "tools/fakefs.h"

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

// Until 2.7.11 a filesystem was a directory with data/ (the files) and
// meta.db (their Linux ownership and modes) in the old container, read by
// fakefs.
static NSURL *LegacyRootsDir(void) {
    return [ContainerURL() URLByAppendingPathComponent:@"roots"];
}

// What is in front of a filesystem's name while it is being moved or converted.
static NSString *const kConvertingPrefix = @".converting-";

static NSString *kDefaultRoot = @"Default Root";

@interface Roots ()
@property NSMutableOrderedSet<NSString *> *roots;
@property BOOL updatingDomains;
@property BOOL domainsNeedUpdate;
@property BOOL wantsVersionFile;
// Redeclared readwrite for internal assignment; documented in Roots.h.
@property (nullable) NSError *importError;
@end

@implementation Roots

- (instancetype)init {
    if (self = [super init]) {
        NSError *error = nil;
        [self convertLegacyRoots];
        // What is still being moved is not listed under its own name.
        NSMutableArray<NSString *> *rootNames = [[NSFileManager.defaultManager contentsOfDirectoryAtPath:RootsDir().path error:&error] mutableCopy] ?: [NSMutableArray new];
        [rootNames filterUsingPredicate:[NSPredicate predicateWithBlock:^BOOL(NSString *name, NSDictionary *bindings) {
            return ![name hasPrefix:@"."];
        }]];
        // A filesystem that could not be moved stays in the old place, readable as before.
        for (NSString *legacy in [NSFileManager.defaultManager contentsOfDirectoryAtPath:LegacyRootsDir().path error:nil]) {
            if (![legacy hasPrefix:@"."] && ![rootNames containsObject:legacy])
                [rootNames addObject:legacy];
        }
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
            [self syncFileProviderDomains];
        }];
        [self syncFileProviderDomains];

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

// Brings every filesystem of the old place and format to Documents.
- (void)convertLegacyRoots {
    NSURL *legacy = LegacyRootsDir();
    if ([legacy.path isEqualToString:RootsDir().path])
        return;
    BOOL isDirectory;
    if (![NSFileManager.defaultManager fileExistsAtPath:legacy.path isDirectory:&isDirectory] || !isDirectory)
        return;
    for (NSString *entry in [NSFileManager.defaultManager contentsOfDirectoryAtPath:legacy.path error:nil]) {
        if ([entry hasPrefix:@"."] && ![entry hasPrefix:kConvertingPrefix])
            continue;
        [self convertLegacyRootNamed:[entry hasPrefix:kConvertingPrefix] ? [entry substringFromIndex:kConvertingPrefix.length] : entry];
    }
}

// Moves the filesystem named name from the old place to Documents, converting
// it on the way. The next launch calls it again when one was interrupted.
- (void)convertLegacyRootNamed:(NSString *)name {
    NSFileManager *fm = NSFileManager.defaultManager;
    NSURL *legacy = LegacyRootsDir();
    NSURL *original = [legacy URLByAppendingPathComponent:name isDirectory:YES];
    NSURL *converting = [legacy URLByAppendingPathComponent:[kConvertingPrefix stringByAppendingString:name] isDirectory:YES];
    NSURL *destination = [RootsDir() URLByAppendingPathComponent:name isDirectory:YES];
    NSURL *copy = [RootsDir() URLByAppendingPathComponent:[kConvertingPrefix stringByAppendingString:name] isDirectory:YES];
    BOOL isDirectory;

    if ([fm fileExistsAtPath:destination.path isDirectory:NULL]) {
        // Moved already; only what was left behind has to go.
        [fm removeItemAtURL:converting error:nil];
        [fm removeItemAtURL:copy error:nil];
        return;
    }
    // A copy that did not get its final name is not a filesystem.
    [fm removeItemAtURL:copy error:nil];

    if (![fm fileExistsAtPath:converting.path isDirectory:&isDirectory]) {
        if (![fm fileExistsAtPath:original.path isDirectory:&isDirectory])
            return;
        if (rename(original.fileSystemRepresentation, converting.fileSystemRepresentation) < 0) {
            NSLog(@"[Roots] could not start converting %@: %s", name, strerror(errno));
            return;
        }
    }

    NSURL *data = [converting URLByAppendingPathComponent:@"data" isDirectory:YES];
    if (![fm fileExistsAtPath:data.path isDirectory:&isDirectory]) {
        NSLog(@"[Roots] %@ is not a filesystem this version knows; it is left alone", name);
        return;
    }
    if ([fm fileExistsAtPath:[converting URLByAppendingPathComponent:@"meta.db"].path]) {
        struct hostfs_upgrade_report report;
        struct fakefsify_error fs_err;
        if (!hostfs_upgrade_from_fakefs(converting.fileSystemRepresentation, &report, &fs_err)) {
            // Nothing on disk has changed: back under its own name, read as before.
            NSLog(@"[Roots] converting %@ failed (%s, line %d); it keeps the old format", name, fs_err.message, fs_err.line);
            free(fs_err.message);
            rename(converting.fileSystemRepresentation, original.fileSystemRepresentation);
            return;
        }
        NSLog(@"[Roots] converted %@: %d entries, %d with new metadata, %d symlinks, %d device nodes, %d left as they were",
              name, report.entries, report.metadata, report.symlinks, report.placeholders, report.skipped);
    }

    // The tree itself becomes the filesystem. Within the app's storage that
    // is a rename; otherwise everything is copied first, and the copy only
    // gets its name once it is complete.
    if (rename(data.fileSystemRepresentation, destination.fileSystemRepresentation) == 0) {
        [fm removeItemAtURL:converting error:nil];
        return;
    }
    int moveError = errno;
    if ((moveError == EXDEV || moveError == EPERM)
            && copyfile(data.fileSystemRepresentation, copy.fileSystemRepresentation, NULL, COPYFILE_ALL | COPYFILE_RECURSIVE) == 0
            && rename(copy.fileSystemRepresentation, destination.fileSystemRepresentation) == 0) {
        [fm removeItemAtURL:converting error:nil];
        return;
    }
    [fm removeItemAtURL:copy error:nil];
    NSLog(@"[Roots] could not move %@ into Documents (%s); it stays where it was", name, strerror(moveError));
    rename(converting.fileSystemRepresentation, original.fileSystemRepresentation);
}

- (NSURL *)rootUrl:(NSString *)name {
    // Never let a nil name reach NSURL (it throws NSInvalidArgumentException).
    // Callers that can run before a root exists get nil back and must cope.
    if (name == nil)
        return nil;
    NSURL *url = [RootsDir() URLByAppendingPathComponent:name isDirectory:YES];
    if ([NSFileManager.defaultManager fileExistsAtPath:url.path isDirectory:NULL])
        return url;
    return [LegacyRootsDir() URLByAppendingPathComponent:name isDirectory:YES];
}

// Whether a filesystem is still read by fakefs: it has a database beside its tree.
- (BOOL)rootIsLegacyFakefs:(NSURL *)root {
    return [NSFileManager.defaultManager fileExistsAtPath:[root URLByAppendingPathComponent:@"meta.db"].path];
}

- (void)syncFileProviderDomains {
    // The File Provider extension is not embedded in ARM64 builds; touching
    // NSFileProviderManager without it only produces boot-time errors. Just
    // try once to remove any stale domains, quietly.
    NSString *extensionPath = [NSBundle.mainBundle.bundlePath stringByAppendingPathComponent:@"PlugIns/iSHFileProvider.appex"];
    if (![[NSFileManager defaultManager] fileExistsAtPath:extensionPath]) {
        [NSFileProviderManager getDomainsWithCompletionHandler:^(NSArray<NSFileProviderDomain *> *domains, NSError *error) {
            for (NSFileProviderDomain *domain in domains)
                [NSFileProviderManager removeDomain:domain completionHandler:nil];
        }];
        return;
    }
    if (self.updatingDomains) {
        self.domainsNeedUpdate = YES;
        return;
    }
    self.updatingDomains = YES;
    self.domainsNeedUpdate = NO;

    [NSFileProviderManager getDomainsWithCompletionHandler:^(NSArray<NSFileProviderDomain *> *domains, NSError *error) {
        void (^onError)(NSError *error) = ^(NSError *error) {
            if (error != nil)
                NSLog(@"error adjusting domains: %@", error);
        };
        onError(error);
        NSMutableOrderedSet<NSString *> *missingRoots = [self.roots mutableCopy];
        for (NSFileProviderDomain *domain in domains) {
            if ([missingRoots containsObject:domain.identifier]) {
                [missingRoots removeObject:domain.identifier];
            } else {
                [NSFileManager.defaultManager removeItemAtURL:
                 [NSFileProviderManager.defaultManager.documentStorageURL
                  URLByAppendingPathComponent:domain.pathRelativeToDocumentStorage]
                                                        error:nil];
                [NSFileProviderManager removeDomain:domain completionHandler:onError];
            }
        }
        for (NSString *rootId in missingRoots) {
            [NSFileProviderManager addDomain:[[NSFileProviderDomain alloc] initWithIdentifier:rootId
                                                                                  displayName:rootId
                                                                pathRelativeToDocumentStorage:rootId]
                           completionHandler:onError];
        }
        if (self.domainsNeedUpdate)
            [self syncFileProviderDomains];
        self.updatingDomains = NO;
    }];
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
    struct fakefsify_error fs_err;
    // The name does not exist yet, so it is spelled out here and not looked up.
    NSURL *destination = [RootsDir() URLByAppendingPathComponent:name isDirectory:YES];
    NSURL *tempDestination = [NSFileManager.defaultManager.temporaryDirectory
                              URLByAppendingPathComponent:[NSProcessInfo.processInfo globallyUniqueString]];
    if (tempDestination == nil)
        return NO;
    if (!hostfs_import(archive.fileSystemRepresentation,
                       tempDestination.fileSystemRepresentation,
                       &fs_err, (struct progress) {(__bridge void *) progress, root_progress_callback})) {
        NSString *domain = NSPOSIXErrorDomain;
        if (fs_err.type == ERR_SQLITE)
            domain = @"SQLite";
        *error = [NSError errorWithDomain:domain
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
    struct fakefsify_error fs_err;
    NSURL *root = [self rootUrl:name];
    // What fakefs reads is the tree beside its database.
    bool legacy = [self rootIsLegacyFakefs:root];
    const char *tree = legacy ? [root URLByAppendingPathComponent:@"data"].fileSystemRepresentation
                              : root.fileSystemRepresentation;
    struct progress p = {(__bridge void *) progress, root_progress_callback};
    bool ok = legacy ? fakefs_export(tree, archive.fileSystemRepresentation, &fs_err, p)
                     : hostfs_export(tree, archive.fileSystemRepresentation, &fs_err, p);
    if (!ok) {
        // TODO: dedup with above method
        NSString *domain = NSPOSIXErrorDomain;
        if (fs_err.type == ERR_SQLITE)
            domain = @"SQLite";
        *error = [NSError errorWithDomain:domain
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
