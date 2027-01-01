// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of guest/installer/install_choice.h: which bundle an update reads its keychain group
// from. The decision is what idroid-installd.m asks after it has looked for the installed copy, so
// it is tested here without an iOS SDK.
//   scripts/test-host.sh
#include <cstdio>

#include "../../guest/installer/install_choice.h"

static int failures;

static void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

static struct idroid_installed_facts facts(int bundles, int matching, int container_existed,
                                           int container_listed) {
  struct idroid_installed_facts f;
  f.bundles = bundles;
  f.matching = matching;
  f.container_existed = container_existed;
  f.container_listed = container_listed;
  return f;
}

int main() {
  {
    // The case the review found: a container left behind by an install that failed part way. It
    // holds nothing, and a retry must be a fresh install rather than refused for it.
    struct idroid_installed_facts f = facts(0, 0, 1, 1);
    check(idroid_installed_choose(&f) == IDROID_INSTALLED_NONE,
          "a container that was looked in and holds no bundle is a fresh install");
  }
  {
    // No container at all: unchanged, a fresh install.
    struct idroid_installed_facts f = facts(0, 0, 0, 0);
    check(idroid_installed_choose(&f) == IDROID_INSTALLED_NONE,
          "no container is a fresh install");
  }
  {
    // The installed copy: unchanged.
    struct idroid_installed_facts f = facts(1, 1, 1, 1);
    check(idroid_installed_choose(&f) == IDROID_INSTALLED_FOUND,
          "the bundle that matches is the installed copy");
  }
  {
    // Two bundles that both name the payload: unchanged, the first one is taken.
    struct idroid_installed_facts f = facts(2, 2, 1, 1);
    check(idroid_installed_choose(&f) == IDROID_INSTALLED_FOUND,
          "two bundles that both match are answered with the first, as before");
  }
  {
    // A container that holds a bundle which is not this one: unchanged, refused.
    struct idroid_installed_facts f = facts(1, 0, 1, 1);
    check(idroid_installed_choose(&f) == IDROID_INSTALLED_REFUSE,
          "a container that holds a bundle which is not the payload's refuses, as before");
  }
  {
    // A container whose contents could not be listed: unchanged, refused.
    struct idroid_installed_facts f = facts(0, 0, 1, 0);
    check(idroid_installed_choose(&f) == IDROID_INSTALLED_REFUSE,
          "a container that could not be listed refuses, as before");
  }
  {
    // A matching bundle found where no container was looked in (LaunchServices, an extension's
    // containing app): unchanged.
    struct idroid_installed_facts f = facts(1, 1, 0, 0);
    check(idroid_installed_choose(&f) == IDROID_INSTALLED_FOUND,
          "a matching bundle found outside a container is the installed copy");
  }
  {
    // An extension whose containing app LaunchServices does not know is still looked for in that
    // app's container; an app, or an extension whose containing app cannot be named, is not.
    check(idroid_installed_look_in_owner(1, 0, 1),
          "an extension with no bundle and a named containing app is looked for in its container");
    check(!idroid_installed_look_in_owner(0, 0, 1),
          "an app is not looked for in a containing app's container");
    check(!idroid_installed_look_in_owner(1, 1, 1),
          "an extension LaunchServices named is not looked for again");
    check(!idroid_installed_look_in_owner(1, 0, 0),
          "an extension whose containing app is not named cannot be looked for");
  }
  {
    check(idroid_installed_choose(NULL) == IDROID_INSTALLED_REFUSE,
          "no facts at all refuses rather than sign a fresh install");
  }

  if (failures) {
    printf("%d checks failed\n", failures);
    return 1;
  }
  printf("done\n");
  return 0;
}
