// SPDX-License-Identifier: GPL-3.0-or-later
// Adapted from vphone-cli's VPhoneGuestComponents/SystemHook/SystemHook-vphone.c (MIT License).

#include "InjectionEnvironment.h"
#include "RootHideLoaderLinks.h"
#include <crt_externs.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

static int idroidInXPCProxy;
static int idroidInBootstrap;

extern int idroid_posix_spawn(pid_t *restrict, const char *restrict,
                              const posix_spawn_file_actions_t *restrict,
                              const posix_spawnattr_t *restrict,
                              char *const[restrict], char *const[restrict]) __asm__("_posix_spawn");
extern int idroid_posix_spawnp(pid_t *restrict, const char *restrict,
                               const posix_spawn_file_actions_t *restrict,
                               const posix_spawnattr_t *restrict,
                               char *const[restrict], char *const[restrict]) __asm__("_posix_spawnp");
extern int idroid_execve(const char *, char *const[], char *const[]) __asm__("_execve");

static const char *idroidJBRootEnv(void) {
    const char *root = getenv("IDROID_JB_ROOT");
    if (!root || !*root)
        root = getenv("VPHONE_JB_ROOT");
    return root;
}

static int idroidIsBootstrapPath(const char *path, const char *root) {
    if (path && strncmp(path, "/var/jb/", 8) == 0)
        return 1;
    if (path && root && strncmp(root, "/private/var/", 13) == 0 &&
        strncmp(path, "/var/", 5) == 0)
        root += 8;
    size_t length = root ? strlen(root) : 0;
    return path && length && strncmp(path, root, length) == 0 && path[length] == '/';
}

static int idroidIsAppPath(const char *path) {
    return path && path[0] == '/' && strstr(path, ".app/") != NULL;
}

static IDroidInjectionEnvironment idroidPrepareChild(const char *path, char *const envp[]) {
    const char *root = idroidJBRootEnv();
    const IDroidInsertedLibraries libraries = idroidInsertedLibrariesFor(path);
    IDroidInjectionEnvironment injected = idroidInsertHooksFor(envp, root, &libraries);
    if (path && root && *root && (idroidIsBootstrapPath(path, root) || idroidIsAppPath(path))) {
        idroidEnsureRootHideLoaderLink(path, root);
    }
    return injected;
}

static int idroidSpawnP(pid_t *restrict pid, const char *restrict path,
                        const posix_spawn_file_actions_t *restrict actions,
                        const posix_spawnattr_t *restrict attributes,
                        char *const argv[restrict], char *const envp[restrict]) {
    IDroidInjectionEnvironment injected = idroidPrepareChild(path, envp);
    int status = idroid_posix_spawnp(pid, path, actions, attributes, argv,
                                     injected.values ? injected.values : envp);
    idroidFreeEnvironment(&injected);
    return status;
}

static int idroidSpawn(pid_t *restrict pid, const char *restrict path,
                       const posix_spawn_file_actions_t *restrict actions,
                       const posix_spawnattr_t *restrict attributes,
                       char *const argv[restrict], char *const envp[restrict]) {
    IDroidInjectionEnvironment injected = idroidPrepareChild(path, envp);
    int status = idroid_posix_spawn(pid, path, actions, attributes, argv,
                                    injected.values ? injected.values : envp);
    idroidFreeEnvironment(&injected);
    return status;
}

static int idroidExecve(const char *path, char *const argv[], char *const envp[]) {
    IDroidInjectionEnvironment injected = idroidPrepareChild(path, envp);
    int status = idroid_execve(path, argv, injected.values ? injected.values : envp);
    int savedErrno = errno;
    idroidFreeEnvironment(&injected);
    errno = savedErrno;
    return status;
}

static int idroidTweaksEnabledByKernel(void) {
    int enabled = 0;
    size_t size = sizeof(enabled);
    if (sysctlbyname("kern.idroid.tweaks", &enabled, &size, NULL, 0) != 0)
        return 0;
    return size == sizeof(enabled) && enabled == 1;
}

static int idroidSafeModeFilePresent(const char *root) {
    if (access("/var/mobile/.eksafemode", F_OK) == 0)
        return 1;
    if (!root || !*root)
        return 0;
    char probe[PATH_MAX];
    if (snprintf(probe, sizeof(probe), "%s/var/mobile/.eksafemode", root) < (int)sizeof(probe) &&
        access(probe, F_OK) == 0)
        return 1;
    if (snprintf(probe, sizeof(probe), "%s/usr/lib/ellekit/.safemode", root) < (int)sizeof(probe) &&
        access(probe, F_OK) == 0)
        return 1;
    return 0;
}

static int idroidDirHasDylib(const char *root, const char *subdir) {
    char dirpath[PATH_MAX];
    int used = snprintf(dirpath, sizeof(dirpath), "%s%s", root, subdir);
    if (used <= 0 || (size_t)used >= sizeof(dirpath))
        return 0;
    DIR *dir = opendir(dirpath);
    if (!dir)
        return 0;
    int found = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        size_t len = strlen(entry->d_name);
        if (len > 6 && strcmp(entry->d_name + len - 6, ".dylib") == 0) {
            found = 1;
            break;
        }
    }
    closedir(dir);
    return found;
}

__attribute__((constructor)) static void idroidSystemHookInit(void) {
    char path[PATH_MAX];
    uint32_t length = sizeof(path);
    if (_NSGetExecutablePath(path, &length) != 0)
        return;

    const char *root = idroidJBRootEnv();
    idroidInXPCProxy = strcmp(path, "/usr/libexec/xpcproxy") == 0;
    idroidInBootstrap = idroidIsBootstrapPath(path, root);

    if (idroidInXPCProxy || getpid() == 1 || idroidInjectionDisabled(*_NSGetEnviron()))
        return;

    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    if (idroidNeverLoadsTweaks(name))
        return;

    if (!idroidTweaksEnabledByKernel())
        return;

    if (!root || !*root)
        return;
    if (idroidSafeModeFilePresent(root))
        return;

    // Avoid loading the tweak injector into system daemons unless at least one tweak dylib
    // is actually installed; the injector itself then filters targets via Filter.Executables.
    if (!idroidInBootstrap && !idroidIsAppPath(path) &&
        !idroidDirHasDylib(root, "/Library/MobileSubstrate/DynamicLibraries") &&
        !idroidDirHasDylib(root, "/usr/lib/TweakInject"))
        return;

    static const char *const kLoaders[] = {
        "/usr/lib/TweakLoader.dylib",
        "/usr/lib/TweakInject.dylib",
        "/usr/lib/ellekit/libinjector.dylib",
    };
    char loader[PATH_MAX];
    for (size_t i = 0; i < sizeof(kLoaders) / sizeof(kLoaders[0]); i++) {
        int used = snprintf(loader, sizeof(loader), "%s%s", root, kLoaders[i]);
        if (used <= 0 || (size_t)used >= sizeof(loader))
            continue;
        if (access(loader, R_OK) != 0)
            continue;
        idroidEnsureRootHideLoaderLink(loader, root);
        dlopen(loader, RTLD_NOW | RTLD_LOCAL);
        break;
    }
}

int idroid_systemhook_version(void) { return 1; }

__attribute__((used, section("__DATA,__interpose"))) static const struct {
    const void *replacement;
    const void *replacee;
} idroidSystemInterpose[] = {
    {(const void *)idroidSpawnP, (const void *)idroid_posix_spawnp},
    {(const void *)idroidSpawn, (const void *)idroid_posix_spawn},
    {(const void *)idroidExecve, (const void *)idroid_execve},
};
