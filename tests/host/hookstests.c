// SPDX-License-Identifier: GPL-3.0-or-later
// Host unit tests for guest/hooks (BootRoot, RootHideLoaderLinks, InjectionEnvironment).
#define IDROID_TEST_LIBRARY_DIR 1
#include "../../guest/hooks/BootRoot.h"
#include "../../guest/hooks/InjectionEnvironment.h"
#include "../../guest/hooks/RootHideLoaderLinks.h"
#include <assert.h>
#include <errno.h>
#include <mach-o/loader.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/time.h>

static char g_record[PATH_MAX], g_rootless[PATH_MAX], g_roothide[PATH_MAX];

static void makeDir(const char *base, const char *name) {
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s%s", base, name);
    assert(mkdir(path, 0755) == 0);
}

static void addRoot(const char *root) {
    makeDir(root, "");
    makeDir(root, "/usr");
    makeDir(root, "/usr/lib");
}

static void removeRoot(const char *root) {
    const char *const names[] = {"/usr/lib", "/usr", ""};
    for (size_t i = 0; i < 3; i++) {
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s%s", root, names[i]);
        assert(rmdir(path) == 0);
    }
}

static void writeRecord(const char *contents) {
    FILE *file = fopen(g_record, "w");
    assert(file && fputs(contents, file) >= 0 && fclose(file) == 0);
}

static void writeLayout(const char *layout) {
    char contents[256];
    snprintf(contents, sizeof(contents),
             "<plist version=\"1.0\"><dict><key>layout</key><string>%s</string></dict></plist>", layout);
    writeRecord(contents);
}

static void rewriteLayout(const char *layout) {
    static int offset;
    writeLayout(layout);
    struct timeval times[2];
    gettimeofday(&times[0], NULL);
    times[0].tv_sec += 10 * ++offset;
    times[1] = times[0];
    assert(utimes(g_record, times) == 0);
}

static void testBootRoot(void) {
    char scratch[] = "/tmp/idroid-boot-root.XXXXXX";
    char base[PATH_MAX];
    assert(mkdtemp(scratch) && realpath(scratch, base));
    snprintf(g_record, sizeof(g_record), "%s/bootstrap.plist", base);
    snprintf(g_rootless, sizeof(g_rootless), "%s/jb", base);
    snprintf(g_roothide, sizeof(g_roothide), "%s/jbroot", base);

    char root[PATH_MAX] = {};
    assert(!idroidFindBootRoot(g_record, g_rootless, g_roothide, root, NULL));
    addRoot(g_rootless);
    assert(idroidFindBootRoot(g_record, g_rootless, g_roothide, root, NULL));
    assert(strcmp(root, g_rootless) == 0);

    addRoot(g_roothide);
    assert(!idroidFindBootRoot(g_record, g_rootless, g_roothide, root, NULL));

    rewriteLayout("roothide");
    int isNew = 0;
    assert(idroidCurrentBootRoot(g_record, g_rootless, g_roothide, root, &isNew));
    assert(strcmp(root, g_roothide) == 0 && isNew == 1);
    assert(idroidCurrentBootRoot(g_record, g_rootless, g_roothide, root, &isNew));
    assert(strcmp(root, g_roothide) == 0 && isNew == 0);

    rewriteLayout("rootless");
    assert(idroidCurrentBootRoot(g_record, g_rootless, g_roothide, root, &isNew));
    assert(strcmp(root, g_rootless) == 0 && isNew == 1);

    writeRecord("<plist version=\"1.0\"><dict><key>installed</key><false/>"
                "<key>layout</key><string>roothide</string></dict></plist>");
    assert(!idroidFindBootRoot(g_record, g_rootless, g_roothide, root, NULL));

    assert(!idroidIsBootstrapProgram("/var/jb/bin/sh", IDROID_ROOTHIDE_ROOT));
    assert(idroidIsBootstrapProgram(IDROID_ROOTHIDE_ROOT "/bin/sh", IDROID_ROOTHIDE_ROOT));
    assert(idroidIsBootstrapProgram("/var/jb/bin/sh", "/private/var/jb"));

    assert(unlink(g_record) == 0);
    removeRoot(g_rootless);
    removeRoot(g_roothide);
    assert(rmdir(base) == 0);
}

static void writeMachO(const char *path, const char *rpath, const char *dep) {
    uint8_t commands[1024] = {0};
    uint32_t size = 0, count = 0;
    if (rpath) {
        struct rpath_command *cmd = (struct rpath_command *)(commands + size);
        uint32_t len = (uint32_t)((sizeof(*cmd) + strlen(rpath) + 8) & ~7ul);
        cmd->cmd = LC_RPATH;
        cmd->cmdsize = len;
        cmd->path.offset = sizeof(*cmd);
        strcpy((char *)cmd + sizeof(*cmd), rpath);
        size += len;
        count++;
    }
    struct dylib_command *cmd = (struct dylib_command *)(commands + size);
    uint32_t len = (uint32_t)((sizeof(*cmd) + strlen(dep) + 8) & ~7ul);
    cmd->cmd = LC_LOAD_DYLIB;
    cmd->cmdsize = len;
    cmd->dylib.name.offset = sizeof(*cmd);
    strcpy((char *)cmd + sizeof(*cmd), dep);
    size += len;
    count++;
    struct mach_header_64 hdr = {
        .magic = MH_MAGIC_64, .cputype = CPU_TYPE_ARM64, .filetype = MH_EXECUTE,
        .ncmds = count, .sizeofcmds = size,
    };
    FILE *f = fopen(path, "w");
    assert(f && fwrite(&hdr, sizeof(hdr), 1, f) == 1 && fwrite(commands, size, 1, f) == 1 && fclose(f) == 0);
}

static void testLoaderLinks(void) {
    char scratch[] = "/tmp/idroid-loader-links.XXXXXX";
    assert(mkdtemp(scratch));
    char root[PATH_MAX], usr[PATH_MAX], bin[PATH_MAX], libexec[PATH_MAX], tool[PATH_MAX];
    snprintf(root, sizeof(root), "%s/.jbroot-000114514191980C", scratch);
    snprintf(usr, sizeof(usr), "%s/usr", root);
    snprintf(bin, sizeof(bin), "%s/usr/bin", root);
    snprintf(libexec, sizeof(libexec), "%s/usr/libexec", root);
    snprintf(tool, sizeof(tool), "%s/usr/libexec/sudo", root);
    assert(mkdir(root, 0700) == 0 && mkdir(usr, 0700) == 0 && mkdir(bin, 0700) == 0 &&
           mkdir(libexec, 0700) == 0 && mkdir(tool, 0700) == 0);

    char exe[PATH_MAX], dylib[PATH_MAX];
    snprintf(exe, sizeof(exe), "%s/sudo", bin);
    snprintf(dylib, sizeof(dylib), "%s/libsudo_util.dylib", tool);
    writeMachO(exe, "@loader_path/.jbroot/usr/libexec/sudo", "@rpath/libsudo_util.dylib");
    FILE *f = fopen(dylib, "w");
    assert(f && fclose(f) == 0);

    assert(idroidEnsureRootHideLoaderLink(exe, root) == 0);

    char link[PATH_MAX], text[PATH_MAX];
    snprintf(link, sizeof(link), "%s/.jbroot", bin);
    ssize_t n = readlink(link, text, sizeof(text) - 1);
    assert(n > 0);
    text[n] = '\0';
    assert(strcmp(text, "../..") == 0);
    assert(unlink(link) == 0);

    snprintf(link, sizeof(link), "%s/.jbroot", tool);
    n = readlink(link, text, sizeof(text) - 1);
    assert(n > 0);
    text[n] = '\0';
    assert(strcmp(text, "../../..") == 0);
    assert(unlink(link) == 0);

    assert(unlink(exe) == 0 && unlink(dylib) == 0);
    assert(rmdir(tool) == 0 && rmdir(libexec) == 0 && rmdir(bin) == 0 &&
           rmdir(usr) == 0 && rmdir(root) == 0 && rmdir(scratch) == 0);
}

static void testInjectionEnvironment(void) {
    char *disabled1[] = {"DISABLE_TWEAKS=1", NULL};
    char *disabled2[] = {"_SafeMode=1", NULL};
    char *disabled3[] = {"_MSSafeMode=1", NULL};
    char *enabled[] = {"PATH=/usr/bin", NULL};
    assert(idroidInjectionDisabled(disabled1));
    assert(idroidInjectionDisabled(disabled2));
    assert(idroidInjectionDisabled(disabled3));
    assert(!idroidInjectionDisabled(enabled));

    const char *extras[] = {"/usr/libexec/idroid-status-bar.dylib"};
    IDroidInjectionEnvironment env = idroidInsertHookLibraries(enabled, IDROID_ROOTHIDE_ROOT, extras, 1);
    assert(env.values != NULL);
    assert(strcmp(idroidEnvValue(env.values, "DYLD_INSERT_LIBRARIES"),
                  "/usr/lib/SystemHook-idroid.dylib:/usr/libexec/idroid-status-bar.dylib") == 0);
    assert(strcmp(idroidEnvValue(env.values, "IDROID_JB_ROOT"), IDROID_ROOTHIDE_ROOT) == 0);

    // Idempotent second pass produces no changes.
    IDroidInjectionEnvironment again = idroidInsertHookLibraries(env.values, IDROID_ROOTHIDE_ROOT, extras, 1);
    assert(again.values == NULL);
    idroidFreeEnvironment(&env);

    // Without a package environment nothing is inserted.
    const IDroidInsertedLibraries none = {{0}, 0};
    assert(idroidInsertHooksFor(enabled, NULL, &none).values == NULL);
    assert(idroidInsertHooksFor(enabled, "", &none).values == NULL);
    env = idroidInsertHooksFor(enabled, IDROID_ROOTHIDE_ROOT, &none);
    assert(env.values != NULL);
    assert(strcmp(idroidEnvValue(env.values, "DYLD_INSERT_LIBRARIES"), IDROID_SYSTEM_HOOK) == 0);
    idroidFreeEnvironment(&env);
}

static void testProgramsWithoutTweaks(void) {
    // Both use os_log_set_client_type(), which aborts in a process that has logged.
    assert(idroidNeverLoadsTweaks("GSSCred"));
    assert(idroidNeverLoadsTweaks("usermanagerd"));
    assert(idroidNeverLoadsTweaks("logd"));
    assert(!idroidNeverLoadsTweaks("SpringBoard"));
    assert(!idroidNeverLoadsTweaks("GSSCredential"));
}

int main(void) {
    testProgramsWithoutTweaks();
    testBootRoot();
    testLoaderLinks();
    testInjectionEnvironment();
    puts("idroid guest hooks tests passed");
    return 0;
}
