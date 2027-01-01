// SPDX-License-Identifier: GPL-3.0-or-later
// Which installed copy an update reads its keychain group from, decided without Foundation so
// that the decision is built and tested on a Linux host (tests/host/installchoicetest.cpp).
//
// idroid-installd.m finds the bundles where an installed copy would be (LaunchServices, the app's
// bundle container) and asks this. Nothing here reads a file or a framework: a caller says what it
// found, and the answer is one of three.
#ifndef IDROID_INSTALL_CHOICE_H
#define IDROID_INSTALL_CHOICE_H

#ifdef __cplusplus
extern "C" {
#endif

enum idroid_installed_choice {
  // No installed copy: the payload is a fresh install, and the installer's set is the whole set.
  IDROID_INSTALLED_NONE = 0,
  // The bundle that matches is the installed copy: its keychain group is the one to keep.
  IDROID_INSTALLED_FOUND = 1,
  // It cannot be told: the install must stop rather than sign with a group the app never had.
  IDROID_INSTALLED_REFUSE = 2
};

// What a caller found where an installed copy would be. Every bundle it looked at is counted once.
struct idroid_installed_facts {
  int bundles;            // .app bundles in the container that was looked in
  int matching;           // those whose CFBundleIdentifier is the payload's
  int container_existed;  // a bundle container was there and was looked in
  int container_listed;   // and its contents could be listed
};

// A container that was looked in and holds no bundle is not an installed copy: an install that
// failed part way leaves its container behind, and a retry is a fresh install. Every other answer
// is the one the installer gave before this decision was its own: the first matching bundle is the
// installed copy, a container that holds bundles but none of them the payload's refuses, and so
// does one whose contents could not be listed.
static inline enum idroid_installed_choice idroid_installed_choose(
    const struct idroid_installed_facts* facts) {
  if (!facts) return IDROID_INSTALLED_REFUSE;
  if (facts->matching >= 1) return IDROID_INSTALLED_FOUND;
  if (!facts->container_existed) return IDROID_INSTALLED_NONE;
  if (!facts->container_listed) return IDROID_INSTALLED_REFUSE;
  if (facts->bundles == 0) return IDROID_INSTALLED_NONE;
  return IDROID_INSTALLED_REFUSE;
}

// Whether an installed copy is looked for in the containing app's bundle container: the payload is
// an extension, LaunchServices named no bundle for it, and the payload's own app names the app that
// contains it. An extension is registered under that app, and that app need not be registered in
// LaunchServices for its container to be there.
static inline int idroid_installed_look_in_owner(int is_extension, int bundle_found,
                                                 int owner_named) {
  return is_extension && !bundle_found && owner_named;
}

#ifdef __cplusplus
}
#endif

#endif  // IDROID_INSTALL_CHOICE_H
