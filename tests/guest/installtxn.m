// SPDX-License-Identifier: GPL-3.0-or-later
// xcrun --sdk macosx clang -fobjc-arc -framework Foundation tests/guest/installtxn.m -o /tmp/txn && /tmp/txn
#import "../../guest/installer/install_transaction.h"
#import "../../guest/installer/install_registration.h"
static BOOL failBackup;
static BOOL testMove(NSString *src, NSString *dst) {
  if (failBackup && [dst.stringByDeletingLastPathComponent.lastPathComponent isEqualToString:@".jb-backup"]) {
    failBackup = NO;
    return NO;
  }
  return moveAside(src, dst);
}
#define moveAside testMove
#import "../../guest/installer/jb_sync.h"
#undef moveAside
#include <assert.h>

static void makeDir(NSString *s) {
  assert([NSFileManager.defaultManager createDirectoryAtPath:s withIntermediateDirectories:YES attributes:nil error:nil]);
}
static NSString *at(NSString *path, NSString *leaf) { return [path stringByAppendingPathComponent:leaf]; }
static void exercise(int mode, BOOL renamed) {
  NSString *root = at(NSTemporaryDirectory(),NSUUID.UUID.UUIDString);
  NSString *entry = at(root,@"inbox/job"), *dir = at(root,@"application/UUID");
  NSString *old = at(dir,@"Original.app"), *data = at(root,@"Documents/data");
  NSString *next = renamed ? @"New.app" : @"Original.app";
  NSString *src = at(at(entry,@"input/Payload"),next), *dest = at(dir,next), *backup = at(entry,@".previous");
  makeDir(at(src,@"v2")); makeDir(data); makeDir(dir);
  if (mode != 5) {
    makeDir(at(old,@"v1"));
    NSDictionary *previous = @{@"CFBundleIdentifier":@"local.example", @"CFBundleVersion":@"1"};
    NSData *oldXML = [NSPropertyListSerialization dataWithPropertyList:previous format:NSPropertyListXMLFormat_v1_0
                                                              options:0 error:nil];
    assert([oldXML writeToFile:at(old,@"Info.plist") atomically:YES]);
  }
  NSDictionary *info = @{@"CFBundleIdentifier":@"local.example", @"CFBundleVersion":@"2"};
  NSData *xml = [NSPropertyListSerialization dataWithPropertyList:info format:NSPropertyListXMLFormat_v1_0 options:0 error:nil];
  assert([xml writeToFile:at(src,@"Info.plist") atomically:YES]);
  NSDictionary *parsed = installDictionary(at(src,@"Info.plist"));
  assert([parsed isEqual:info]);
  __block NSString *stage;
  __block BOOL rollback = NO;
  NSString *why = nil;
  @try {
    why = replaceInstall(entry,dir,@"local.example",next,mode != 5 && mode != 9,parsed,
                         ^BOOL(NSString *ident, NSString *path, BOOL required, NSDictionary *metadata){
      if ([stage isEqual:@"registering"]) {
        assert([metadata isEqual:info]);
        assert(required && [path isEqual:dest] && realDirectory(at(dest,@"v2")));
        if (mode == 4) @throw @"stop";
        if (mode == 8) return matchesInstallRecord(dest, @"2", old, renamed ? @"2" : @"1");
        return mode == 0 && matchesInstallRecord(dest, metadata[@"CFBundleVersion"], dest, @"2");
      }
      assert(required == (mode != 5 && mode != 9));
      assert(mode == 5 ? path == nil : [path isEqual:old]);
      assert(mode == 5 ? !metadata : [metadata[@"CFBundleVersion"] isEqual:@"1"]);
      rollback = YES;
      return mode != 6;
    },^(NSString *state, NSString *error){
      stage = state;
      if ([state isEqual:@"moving"]) {
        if (mode == 1) assert(moveAside(src,at(entry,@"lost")));
        if (mode == 2) @throw @"stop";
        if (mode == 3) { assert(moveAside(old,backup)); @throw @"stop"; }
      }
    });
  } @catch (NSString *interruption) {
    assert(mode >= 2 && mode <= 4);
  }
  NSDictionary *j = installDictionary(at(entry,@".install.plist"));
  assert(j && realDirectory(data));
  if (mode == 0) {
    assert(!why && regularMarker(at(entry,@".committed")) && realDirectory(at(dest,@"v2")));
    assert(realDirectory(at(backup,@"v1")) && !rollback);
    assert(!restoreInstall(entry,j,dir,^BOOL(NSString *ident, NSString *path, BOOL required, NSDictionary *metadata){
        assert(required == (mode != 5 && mode != 9));
        return YES;
      }));
    assert(realDirectory(at(dest,@"v2")));
  } else {
    assert(!regularMarker(at(entry,@".committed")));
    if (mode == 1 || mode >= 5) {
      assert(why && rollback);
      assert(regularMarker(at(entry,@".rolled-back")) == (mode != 6));
      assert([stage isEqual:(mode == 5 ? @"failed" : mode == 6 ? @"recovery" : @"restored")]);
    }
    for (int i=0; i<2; i++) {
      assert(restoreInstall(entry,j,dir,^BOOL(NSString *ident, NSString *path, BOOL required, NSDictionary *metadata){
        assert(required == (mode != 5 && mode != 9));
        assert(mode == 5 ? !metadata : [metadata[@"CFBundleVersion"] isEqual:@"1"]);
        return YES;
      }));
      if (mode == 5) assert(absent(dest));
      else assert(realDirectory(at(old,@"v1")));
      assert(absent(backup) && realDirectory(data));
    }
  }
  assert([NSFileManager.defaultManager removeItemAtPath:root error:nil]);
}


static void writeBundle(NSString *appDir, NSString *bid, NSString *exe, NSString *ver, NSString *payload) {
  makeDir(appDir);
  NSDictionary *info = @{
    @"CFBundleIdentifier" : bid,
    @"CFBundleExecutable" : exe,
    @"CFBundleVersion" : ver,
  };
  NSData *xml = [NSPropertyListSerialization dataWithPropertyList:info
                                                           format:NSPropertyListXMLFormat_v1_0
                                                          options:0
                                                            error:nil];
  assert([xml writeToFile:at(appDir, @"Info.plist") atomically:YES]);
  assert([[payload dataUsingEncoding:NSUTF8StringEncoding] writeToFile:at(appDir, exe) atomically:YES]);
  chmod(at(appDir, exe).fileSystemRepresentation, 0755);
}

static void exerciseJBSync(void) {
  NSFileManager *fm = NSFileManager.defaultManager;
  NSString *root = at(NSTemporaryDirectory(), NSUUID.UUID.UUIDString);
  NSString *jbApps = at(root, @"jb/Applications");
  NSString *containers = at(root, @"containers");
  NSString *tracking = at(root, @"idroid/jb-apps.plist");
  makeDir(jbApps);
  makeDir(containers);

  JBContainerLookup lookup = ^NSURL *(NSString *bid, NSError **err) {
    (void)err;
    NSString *dir = at(containers, bid);
    makeDir(dir);
    return [NSURL fileURLWithPath:dir];
  };

  // 1. Initial install: staged parent directory must end in ".app" for main-app entitlements.
  writeBundle(at(jbApps, @"irisin.app"), @"wiki.qaq.irisin", @"irisin", @"1", @"bin-v1");
  // A failed ownership write must never leave an unmanaged bundle behind.
  NSString *appInstalled = at(at(containers, @"wiki.qaq.irisin"), @"irisin.app");
  NSString *blockedTracking = at(root, @"blocked.plist");
  assert(absent(blockedTracking));
  __block BOOL stagedBeforeWrite = NO;
  syncJailbreakApps(jbApps, blockedTracking,
      ^NSURL *(NSString *bid, NSError **err) {
        // The ownership read has succeeded. Make the atomic write fail even as root.
        makeDir(blockedTracking);
        return lookup(bid, err);
      },
      ^enum AdhocSignResult(NSString *path, NSMutableDictionary<NSString *, id> *cache) {
        if ([path.lastPathComponent isEqual:@"irisin"]) stagedBeforeWrite = YES;
        return ADHOC_SIGN_SIGNED;
      }, nil, nil);
  assert(stagedBeforeWrite && realDirectory(blockedTracking) && absent(appInstalled));
  __block NSData *duringRegistration = nil;
  __block BOOL sawAppExtensionOnStage = NO;
  __block NSMutableSet<NSString *> *registered = [NSMutableSet set];
  syncJailbreakApps(
      jbApps, tracking, lookup,
      ^enum AdhocSignResult(NSString *binPath, NSMutableDictionary<NSString *, id> *cache) {
        (void)cache;
        if ([binPath.lastPathComponent isEqualToString:@"irisin"]) {
          assert([binPath.stringByDeletingLastPathComponent.pathExtension isEqualToString:@"app"]);
          sawAppExtensionOnStage = YES;
        }
        return ADHOC_SIGN_SIGNED;
      },
      ^BOOL(NSString *bid, NSString *expected, BOOL required, NSDictionary *info) {
        (void)info;
        duringRegistration = [NSData dataWithContentsOfFile:tracking];
        assert(installDictionary(tracking)[bid]);
        if (required && expected) [registered addObject:bid];
        else [registered removeObject:bid];
        return YES;
      },
      ^BOOL(NSString *bid, NSString *expected, NSDictionary *info) {
        (void)expected;
        (void)info;
        return [registered containsObject:bid];
      });
  assert(sawAppExtensionOnStage);
  assert(realDirectory(appInstalled));
  // Replay the on-disk state from inside the first registration callback.
  assert([duringRegistration writeToFile:tracking atomically:YES]);
  [registered removeAllObjects];
  syncJailbreakApps(jbApps, tracking, lookup, nil,
      ^BOOL(NSString *bid, NSString *path, BOOL required, NSDictionary *info) {
        assert(required && [path isEqual:appInstalled]);
        [registered addObject:bid];
        return YES;
      }, ^BOOL(NSString *bid, NSString *path, NSDictionary *info) {
        return [registered containsObject:bid];
      });
  assert([registered containsObject:@"wiki.qaq.irisin"]);
  // A newer IPA must not receive a success receipt and then be replaced by
  // the next package scan. Retry the same input after uninstalling the package.
  NSString *ipaJob = at(root, @"ipa-job");
  NSString *ipaBundle = at(ipaJob, @"input/Payload/New.app");
  NSString *ident = @"wiki.qaq.irisin";
  writeBundle(ipaBundle, ident, @"New", @"42", @"new-ipa");
  NSString *(^tryIPA)(BOOL) = ^NSString *(BOOL installed) {
    return replaceIPA(tracking, ipaJob, appInstalled.stringByDeletingLastPathComponent,
                      ident, @"New.app", installed, installDictionary(at(ipaBundle, @"Info.plist")),
                      ^BOOL(NSString *bid, NSString *path, BOOL required, NSDictionary *info) {
                        return required && realDirectory(path);
                      }, ^(NSString *stage, NSString *detail) {});
  };
  assert([tryIPA(YES) containsString:@"Remove it in Irisin"]);
  assert(realDirectory(ipaBundle) && absent(at(ipaJob, @".install.plist")));
  assert([installDictionary(at(appInstalled, @"Info.plist"))[@"CFBundleVersion"] isEqual:@"1"]);

  // Resource-only package update, followed by a scan of a signed destination.
  NSString *resource = at(at(jbApps, @"irisin.app"), @"resource");
  assert([@"new" writeToFile:resource atomically:YES encoding:NSUTF8StringEncoding error:nil]);
  JBIsInstalled present = ^BOOL(NSString *bid, NSString *expected, NSDictionary *info) {
    (void)bid; (void)info;
    return realDirectory(expected);
  };
  __block int registrations = 0;
  RegisterBundle restore = ^BOOL(NSString *bid, NSString *expected, BOOL required, NSDictionary *info) {
    (void)bid; (void)info;
    registrations++;
    return required && realDirectory(expected);
  };
  syncJailbreakApps(jbApps, tracking, lookup, nil, restore, present);
  assert(registrations == 1 && [fm fileExistsAtPath:at(appInstalled, @"resource")]);
  NSFileHandle *signedFile = [NSFileHandle fileHandleForWritingAtPath:at(appInstalled, @"irisin")];
  [signedFile seekToEndOfFile];
  [signedFile writeData:[@"-signature" dataUsingEncoding:NSUTF8StringEncoding]];
  [signedFile closeFile];
  syncJailbreakApps(jbApps, tracking, lookup, nil, restore, present);
  assert(registrations == 1);

  // Restart after backup and again after a published replacement was registered.
  NSString *saved = at(appInstalled.stringByDeletingLastPathComponent, @".jb-backup");
  makeDir(saved);
  assert(moveAside(appInstalled, at(saved, @"irisin.app")));
  syncJailbreakApps(jbApps, tracking, lookup, nil, restore, present);
  assert(registrations == 2 && realDirectory(appInstalled) && absent(saved));
  makeDir(saved);
  assert([fm copyItemAtPath:appInstalled toPath:at(saved, @"irisin.app") error:nil]);
  syncJailbreakApps(jbApps, tracking, lookup, nil, restore, present);
  assert(absent(saved) && realDirectory(appInstalled));
  assert([@"bin-v1" writeToFile:at(appInstalled, @"irisin") atomically:YES
                               encoding:NSUTF8StringEncoding error:nil]);

  // Same identifier, renamed directory. Recover on either side of registration.
  NSString *renamed = at(appInstalled.stringByDeletingLastPathComponent, @"New.app");
  makeDir(saved);
  assert(moveAside(appInstalled, at(saved, @"irisin.app")));
  assert([fm copyItemAtPath:at(saved, @"irisin.app") toPath:renamed error:nil]);
  assert(recoverJBBackup(saved, @"wiki.qaq.irisin", restore, present));
  assert(absent(saved) && absent(appInstalled) && realDirectory(renamed));
  makeDir(saved);
  assert([fm copyItemAtPath:renamed toPath:at(saved, @"irisin.app") error:nil]);
  assert(recoverJBBackup(saved, @"wiki.qaq.irisin", restore, nil));
  assert(absent(saved) && realDirectory(appInstalled) && absent(renamed));

  // 2. ADHOC_SIGN_ERROR during an upgrade aborts staging and preserves the working v1 bundle.
  writeBundle(at(jbApps, @"irisin.app"), @"wiki.qaq.irisin", @"irisin", @"2", @"bin-v2-longer");
  syncJailbreakApps(
      jbApps, tracking, lookup,
      ^enum AdhocSignResult(NSString *binPath, NSMutableDictionary<NSString *, id> *cache) {
        (void)binPath;
        (void)cache;
        return ADHOC_SIGN_ERROR;
      },
      ^BOOL(NSString *bid, NSString *expected, BOOL required, NSDictionary *info) {
        (void)bid; (void)expected; (void)required; (void)info;
        return YES;
      },
      ^BOOL(NSString *bid, NSString *expected, NSDictionary *info) {
        (void)bid; (void)expected; (void)info;
        return YES;
      });
  assert([[NSString stringWithContentsOfFile:at(appInstalled, @"irisin")
                                    encoding:NSUTF8StringEncoding
                                       error:nil] isEqualToString:@"bin-v1"]);

  // A failed first rename leaves the working application at the destination.
  failBackup = YES;
  syncJailbreakApps(jbApps, tracking, lookup,
      ^enum AdhocSignResult(NSString *path, NSMutableDictionary<NSString *, id> *cache) {
        (void)path; (void)cache;
        return ADHOC_SIGN_SIGNED;
      }, nil, nil);
  assert(!failBackup);
  assert([[NSString stringWithContentsOfFile:at(appInstalled, @"irisin")
                                    encoding:NSUTF8StringEncoding error:nil] isEqualToString:@"bin-v1"]);

  // 3. Registration failure rolls back to .jb-backup and re-registers v1.
  __block BOOL restoredV1 = NO;
  syncJailbreakApps(
      jbApps, tracking, lookup,
      ^enum AdhocSignResult(NSString *binPath, NSMutableDictionary<NSString *, id> *cache) {
        (void)binPath; (void)cache;
        return ADHOC_SIGN_SIGNED;
      },
      ^BOOL(NSString *bid, NSString *expected, BOOL required, NSDictionary *info) {
        (void)bid;
        if (required && [info[@"CFBundleVersion"] isEqualToString:@"2"]) return NO;
        if (required && [expected isEqualToString:appInstalled] &&
            [info[@"CFBundleVersion"] isEqualToString:@"1"]) {
          restoredV1 = YES;
          return YES;
        }
        return NO;
      },
      ^BOOL(NSString *bid, NSString *expected, NSDictionary *info) {
        (void)bid; (void)expected; (void)info;
        return YES;
      });
  assert(restoredV1);
  assert([[NSString stringWithContentsOfFile:at(appInstalled, @"irisin")
                                    encoding:NSUTF8StringEncoding
                                       error:nil] isEqualToString:@"bin-v1"]);

  // 4. Failed directory enumeration (chmod 0000 on jbApps when non-root) or corrupted Info.plist
  //    must NOT uninstall an existing app whose source directory is still present (not ENOENT).
  assert([@"corrupt-not-plist" writeToFile:at(at(jbApps, @"irisin.app"), @"Info.plist")
                                atomically:YES
                                  encoding:NSUTF8StringEncoding
                                     error:nil]);
  syncJailbreakApps(
      jbApps, tracking, lookup,
      ^enum AdhocSignResult(NSString *binPath, NSMutableDictionary<NSString *, id> *cache) {
        (void)binPath; (void)cache;
        return ADHOC_SIGN_SIGNED;
      },
      ^BOOL(NSString *bid, NSString *expected, BOOL required, NSDictionary *info) {
        (void)bid; (void)expected; (void)required; (void)info;
        return YES;
      },
      ^BOOL(NSString *bid, NSString *expected, NSDictionary *info) {
        (void)bid; (void)expected; (void)info;
        return YES;
      });
  assert(realDirectory(appInstalled));
  if (geteuid() != 0) {
    chmod(jbApps.fileSystemRepresentation, 0000);
    syncJailbreakApps(jbApps, tracking, lookup, nil, nil, nil);
    chmod(jbApps.fileSystemRepresentation, 0755);
    assert(realDirectory(appInstalled));
  }

  // 5. Genuine ENOENT removal unregisters and deletes the container bundle copy.
  assert([fm removeItemAtPath:at(jbApps, @"irisin.app") error:nil]);
  syncJailbreakApps(
      jbApps, tracking, lookup, nil,
      ^BOOL(NSString *bid, NSString *expected, BOOL required, NSDictionary *info) {
        (void)info;
        assert([bid isEqualToString:@"wiki.qaq.irisin"] && !expected && !required);
        [registered removeObject:bid];
        return YES;
      },
      nil);
  assert(absent(appInstalled));
  assert(![registered containsObject:@"wiki.qaq.irisin"]);
  assert(!tryIPA(NO));
  NSString *published = at(appInstalled.stringByDeletingLastPathComponent, @"New.app");
  writeBundle(at(jbApps, @"irisin.app"), ident, @"irisin", @"1", @"old-package");
  syncJailbreakApps(jbApps, tracking, lookup, nil, restore, present);
  assert(absent(appInstalled) && !installDictionary(tracking)[ident]);
  assert([installDictionary(at(published, @"Info.plist"))[@"CFBundleVersion"] isEqual:@"42"]);
  assert([fm removeItemAtPath:root error:nil]);
}

static mode_t modeOf(NSString *path) {
  struct stat st;
  assert(stat(path.fileSystemRepresentation, &st) == 0);
  return st.st_mode & 07777;
}
// An app's files become executable; what a link in it names keeps its mode.
static void exerciseModes(void) {
  NSString *root = at(NSTemporaryDirectory(),NSUUID.UUID.UUIDString);
  NSString *inside = at(root,@"New.app/tool"), *link = at(root,@"New.app/link"), *outside = at(root,@"outside");
  makeDir(at(root,@"New.app"));
  assert(markInstall(root,@"outside") && markInstall(root,@"New.app/tool"));
  assert(chmod(outside.fileSystemRepresentation, 0600) == 0 && chmod(inside.fileSystemRepresentation, 0600) == 0);
  assert(symlink("../outside", link.fileSystemRepresentation) == 0);
  makeExecutable(inside);
  makeExecutable(link);
  assert(modeOf(inside) == 0755 && modeOf(outside) == 0600);
  assert([NSFileManager.defaultManager removeItemAtPath:root error:nil]);
}

int main(void) {
  @autoreleasepool {
    NSString *root = at(NSTemporaryDirectory(),NSUUID.UUID.UUIDString);
    NSString *drop = at(root,@"drop"), *claim = at(root,@"claim");
    makeDir(at(drop,@"Payload"));
    assert(markInstall(drop,@".install.plist") && markInstall(drop,@".committed"));
    assert(claimInstall(drop,claim) && absent(drop) && realDirectory(at(claim,@"input/Payload")));
    assert(absent(at(claim,@".install.plist")) && absent(at(claim,@".committed")));
    makeDir(drop);
    assert(!claimInstall(drop,claim) && realDirectory(drop));
    assert([NSFileManager.defaultManager removeItemAtPath:root error:nil]);
    for (int i=0;i<=9;i++) { exercise(i,NO); exercise(i,YES); }
    assert(!appName(@"../escape.app") && !appName(@"/foo.app") && !appName(@".app"));
    exerciseModes();
    exerciseJBSync();
    puts("20 install cases, JB app sync rollback/scan checks, plus isolated inbox state passed");
    puts("done");
  }
  return 0;
}
