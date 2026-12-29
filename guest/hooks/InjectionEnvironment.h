// SPDX-License-Identifier: GPL-3.0-or-later
// Adapted from vphone-cli's VPhoneGuestComponents/Shared/InjectionEnvironment.h (MIT License).
#pragma once

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef IDROID_SYSTEM_HOOK
#define IDROID_SYSTEM_HOOK "/usr/lib/SystemHook-idroid.dylib"
#endif

#define IDROID_INSERTED_LIBRARIES_MAX 6

typedef struct {
    const char *paths[IDROID_INSERTED_LIBRARIES_MAX];
    size_t count;
} IDroidInsertedLibraries;

static inline IDroidInsertedLibraries idroidInsertedLibrariesFor(const char *path) {
    // Device-gated iDroid helper dylibs (status bar, camera zoom with com.apple.camera
    // entitlement check, map snapshot, AirDrop, sensors) are injected by ikernel's
    // guest_env() and merged onto SystemHook-idroid.dylib in copy_in_strings() so they
    // never leak onto iPadOS or unauthorized Camera.app lookalikes.
    (void)path;
    IDroidInsertedLibraries result = {{0}, 0};
    return result;
}

typedef struct {
    char **values;
    char *hook;
    char *root;
} IDroidInjectionEnvironment;

static const char *idroidEnvValue(char *const env[], const char *name) {
    if (!env)
        return NULL;
    size_t length = strlen(name);
    for (size_t i = 0; env[i]; i++) {
        if (strncmp(env[i], name, length) == 0 && env[i][length] == '=')
            return env[i] + length + 1;
    }
    return NULL;
}

static int idroidEnvIsOne(char *const env[], const char *name) {
    const char *value = idroidEnvValue(env, name);
    return value && strcmp(value, "1") == 0;
}

static inline int idroidInjectionDisabled(char *const env[]) {
    return idroidEnvIsOne(env, "DISABLE_TWEAKS") ||
           idroidEnvIsOne(env, "_SafeMode") ||
           idroidEnvIsOne(env, "_MSSafeMode");
}

// Programs, by name, that no tweak loader goes into. GSSCred and usermanagerd use
// os_log_set_client_type(), which aborts in a process that has logged or started a thread
// before, as a loader may have. No other program of iOS 27.2.1 is known to use it.
static inline int idroidNeverLoadsTweaks(const char *name) {
    static const char *const kNames[] = {"idroid-daemon", "idroid-installd", "logd", "notifyd",
                                         "usermanagerd", "GSSCred"};
    for (size_t i = 0; i < sizeof(kNames) / sizeof(kNames[0]); i++) {
        if (strcmp(name, kNames[i]) == 0)
            return 1;
    }
    return 0;
}

static int idroidListHasPath(const char *paths, const char *library) {
    if (!paths || !library)
        return 0;
    const size_t length = strlen(library);
    for (const char *start = paths; *start;) {
        const char *end = strchr(start, ':');
        size_t count = end ? (size_t)(end - start) : strlen(start);
        if (count == length && strncmp(start, library, count) == 0)
            return 1;
        if (!end)
            break;
        start = end + 1;
    }
    return 0;
}

static IDroidInjectionEnvironment idroidInsertHookLibraries(char *const env[], const char *root,
                                                            const char *const extras[], size_t extraCount) {
    IDroidInjectionEnvironment result = {0};
    size_t count = 0;
    size_t dyld = (size_t)-1;
    size_t jbRoot = (size_t)-1;
    if (env) {
        while (count < 4096 && env[count]) {
            if (strncmp(env[count], "DYLD_INSERT_LIBRARIES=", 22) == 0)
                dyld = count;
            if (strncmp(env[count], "IDROID_JB_ROOT=", 15) == 0)
                jbRoot = count;
            count++;
        }
        if (count == 4096)
            return result;
    }
    const char *existing = dyld == (size_t)-1 ? NULL : env[dyld] + 22;
    int addHook = !idroidListHasPath(existing, IDROID_SYSTEM_HOOK);
    const char *adding[IDROID_INSERTED_LIBRARIES_MAX];
    size_t addCount = 0;
    for (size_t index = 0; extras && index < extraCount && addCount < IDROID_INSERTED_LIBRARIES_MAX; index++) {
        const char *extra = extras[index];
        if (!extra || !*extra || strcmp(extra, IDROID_SYSTEM_HOOK) == 0 || idroidListHasPath(existing, extra))
            continue;
        int repeated = 0;
        for (size_t earlier = 0; earlier < addCount; earlier++)
            repeated = repeated || strcmp(adding[earlier], extra) == 0;
        if (!repeated)
            adding[addCount++] = extra;
    }
    int addExtra = addCount > 0;
    int addRoot = root && *root &&
                  (jbRoot == (size_t)-1 || strcmp(env[jbRoot] + 15, root) != 0);
    if (!addHook && !addExtra && !addRoot)
        return result;
    if (addHook || addExtra) {
        size_t size = strlen("DYLD_INSERT_LIBRARIES=") + 1;
        if (addHook)
            size += strlen(IDROID_SYSTEM_HOOK) + 1;
        for (size_t index = 0; index < addCount; index++)
            size += strlen(adding[index]) + 1;
        if (existing && *existing)
            size += strlen(existing) + 1;
        result.hook = malloc(size);
        if (!result.hook)
            return result;
        int written = snprintf(result.hook, size, "DYLD_INSERT_LIBRARIES=");
        int listed = 0;
        if (addHook) {
            written += snprintf(result.hook + written, size - (size_t)written, "%s", IDROID_SYSTEM_HOOK);
            listed = 1;
        }
        for (size_t index = 0; index < addCount; index++) {
            written += snprintf(result.hook + written, size - (size_t)written, "%s%s",
                                listed ? ":" : "", adding[index]);
            listed = 1;
        }
        if (existing && *existing)
            snprintf(result.hook + written, size - (size_t)written, ":%s", existing);
    }
    if (addRoot) {
        size_t size = strlen("IDROID_JB_ROOT=") + strlen(root) + 1;
        result.root = malloc(size);
        if (!result.root) {
            free(result.hook);
            return (IDroidInjectionEnvironment){0};
        }
        snprintf(result.root, size, "IDROID_JB_ROOT=%s", root);
    }
    const int addLibraries = addHook || addExtra;
    result.values = calloc(count + (addLibraries && dyld == (size_t)-1) +
                               (addRoot && jbRoot == (size_t)-1) + 1, sizeof(char *));
    if (!result.values) {
        free(result.hook);
        free(result.root);
        return (IDroidInjectionEnvironment){0};
    }
    for (size_t i = 0; i < count; i++)
        result.values[i] = addLibraries && i == dyld ? result.hook :
                           addRoot && i == jbRoot ? result.root : env[i];
    if (addLibraries && dyld == (size_t)-1)
        result.values[count++] = result.hook;
    if (addRoot && jbRoot == (size_t)-1)
        result.values[count] = result.root;
    return result;
}

// SystemHook only serves a package environment: without one (no root) a child is started as iOS
// starts it, with nothing inserted that an app can see or dyld has to load.
static inline IDroidInjectionEnvironment idroidInsertHooksFor(char *const env[], const char *root,
                                                              const IDroidInsertedLibraries *libraries) {
    if (!root || !*root)
        return (IDroidInjectionEnvironment){0};
    return idroidInsertHookLibraries(env, root, libraries ? libraries->paths : NULL,
                                     libraries ? libraries->count : 0);
}

static inline void idroidFreeEnvironment(IDroidInjectionEnvironment *environment) {
    free(environment->values);
    free(environment->hook);
    free(environment->root);
}
