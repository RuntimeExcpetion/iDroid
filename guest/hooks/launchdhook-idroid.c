// SPDX-License-Identifier: GPL-3.0-or-later
// Adapted from vphone-cli's VPhoneGuestComponents/LaunchHook/launchdhook-vphone.c (MIT License).

#include "BootRoot.h"
#include "InjectionEnvironment.h"
#include "RootHideLoaderLinks.h"
#include <limits.h>
#include <spawn.h>
#include <string.h>
#include <unistd.h>

typedef int (*IDroidSpawnFn)(pid_t *restrict, const char *restrict,
                             const posix_spawn_file_actions_t *restrict,
                             const posix_spawnattr_t *restrict,
                             char *const[restrict], char *const[restrict]);

extern int idroid_posix_spawn(pid_t *restrict, const char *restrict,
                              const posix_spawn_file_actions_t *restrict,
                              const posix_spawnattr_t *restrict,
                              char *const[restrict], char *const[restrict]) __asm__("_posix_spawn");
extern int idroid_posix_spawnp(pid_t *restrict, const char *restrict,
                               const posix_spawn_file_actions_t *restrict,
                               const posix_spawnattr_t *restrict,
                               char *const[restrict], char *const[restrict]) __asm__("_posix_spawnp");

static int idroidIsAppProgram(const char *path) {
    if (!path || !strstr(path, ".app/"))
        return 0;
    return strncmp(path, "/Applications/", 14) == 0 ||
           strncmp(path, "/System/Applications/", 21) == 0 ||
           strncmp(path, "/var/containers/Bundle/Application/", 35) == 0 ||
           strncmp(path, "/private/var/containers/Bundle/Application/", 43) == 0 ||
           strncmp(path, "/var/jb/Applications/", 21) == 0 ||
           strncmp(path, "/private/var/jb/Applications/", 29) == 0;
}

static int idroidSpawnWith(IDroidSpawnFn spawn, pid_t *restrict pid, const char *restrict path,
                           const posix_spawn_file_actions_t *restrict actions,
                           const posix_spawnattr_t *restrict attributes,
                           char *const argv[restrict], char *const envp[restrict]) {
    // A bootstrap may be installed or removed while launchd runs; cached by stat identity.
    char root[PATH_MAX];
    idroidCurrentBootRoot(IDROID_BOOTSTRAP_RECORD, IDROID_ROOTLESS_ROOT, IDROID_ROOTHIDE_ROOT, root, NULL);

    int bootstrapProgram = idroidIsBootstrapProgram(path, root);
    int appProgram = idroidIsAppProgram(path);
    if (bootstrapProgram || appProgram) {
        idroidEnsureRootHideLoaderLink(path, root);
    }

    // Only launchd re-executing itself is left alone. With a package environment every other
    // child chain-loads SystemHook-idroid.dylib (idroidInsertHooksFor); SystemHook itself
    // honors DISABLE_TWEAKS, safe mode, and kern.idroid.tweaks.
    if (!path || strcmp(path, "/sbin/launchd") == 0)
        return spawn(pid, path, actions, attributes, argv, envp);

    const IDroidInsertedLibraries libraries = idroidInsertedLibrariesFor(path);
    IDroidInjectionEnvironment injected = idroidInsertHooksFor(envp, root, &libraries);
    int status = spawn(pid, path, actions, attributes, argv,
                       injected.values ? injected.values : envp);
    idroidFreeEnvironment(&injected);
    return status;
}

static int idroidSpawn(pid_t *restrict pid, const char *restrict path,
                       const posix_spawn_file_actions_t *restrict actions,
                       const posix_spawnattr_t *restrict attributes,
                       char *const argv[restrict], char *const envp[restrict]) {
    return idroidSpawnWith(idroid_posix_spawn, pid, path, actions, attributes, argv, envp);
}

static int idroidSpawnP(pid_t *restrict pid, const char *restrict path,
                        const posix_spawn_file_actions_t *restrict actions,
                        const posix_spawnattr_t *restrict attributes,
                        char *const argv[restrict], char *const envp[restrict]) {
    return idroidSpawnWith(idroid_posix_spawnp, pid, path, actions, attributes, argv, envp);
}

// Bootstrap LaunchDaemons are NOT imported here: idroid-daemon loads them after boot
// under their real plist paths so upgrades and `launchctl bootout` match.
__attribute__((used, section("__DATA,__interpose"))) static const struct {
    const void *replacement;
    const void *replacee;
} idroidLaunchInterpose[] = {
    {(const void *)idroidSpawn, (const void *)idroid_posix_spawn},
    {(const void *)idroidSpawnP, (const void *)idroid_posix_spawnp},
};
