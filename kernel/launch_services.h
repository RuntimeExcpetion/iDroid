// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// What an iOS that was ended, not shut down, leaves in LaunchServices' folder.
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>

#include <string>

namespace idroid::launch_services {

// lsd puts com.apple.LaunchServices.error beside its database before it loads it and takes it
// away once it has: a mark still there means the load ended the last lsd, and the next one
// starts from an empty database. All of iOS ends at any moment here (Android ends the app, or
// its user does), also in between the two, and the mark then says nothing about the database,
// which lsd only ever replaces whole (a new file, renamed over it). Registering every app
// again takes over a minute, all of it before the home screen: most daemons, SpringBoard
// among them, wait for lsd's database.
//
// Called once as a boot begins, before any guest program runs. It removes the mark, but not
// at two boots in a row: a load that never ends (rather than crash lsd, which launchd starts
// again in the same boot, to find its mark) still gets its new database at the next boot.
// Returns how many were removed.
inline int forget_interrupted_load(const char* root) {
  constexpr const char* kMark = "com.apple.LaunchServices.error";
  constexpr const char* kForgiven = ".idroid-launchservices-error-removed";
  const std::string base = std::string(root) + "/private/var/mobile/Containers/Data/InternalDaemon";
  DIR* d = opendir(base.c_str());
  if (!d) return 0;
  int removed = 0;
  while (dirent* e = readdir(d)) {
    if (e->d_name[0] == '.') continue;
    const std::string caches = std::string(e->d_name) + "/Library/Caches";
    const int fd = openat(dirfd(d), caches.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) continue;
    const bool forgiven = unlinkat(fd, kForgiven, 0) == 0;
    if (!forgiven && faccessat(fd, kMark, F_OK, 0) == 0) {
      // The record first: without one the mark stays, and lsd does as it always did.
      const int note = openat(fd, kForgiven, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
      if (note >= 0) {
        close(note);
        if (unlinkat(fd, kMark, 0) == 0) ++removed;
      }
    }
    close(fd);
  }
  closedir(d);
  return removed;
}

}  // namespace idroid::launch_services
