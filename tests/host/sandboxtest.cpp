// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of kernel/sandbox.h: RFC 4231 HMAC-SHA256, sandbox extension token signing
// and verification, path canonicalization, ExtensionTable lifecycle, cross-app Data
// container isolation, Keychains/keybags protection, and container-manager authorization.
//   scripts/test-host.sh
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>
#include <cstdio>
#include <cstring>
#include <string>

#include "../../kernel/sandbox.h"

namespace sb = idroid::sandbox;

static int failures;

static void check(const char* what, bool ok) {
  if (ok) {
    printf("ok   %s\n", what);
  } else {
    printf("FAIL %s\n", what);
    ++failures;
  }
}

static std::string to_hex(const uint8_t* p, size_t n) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out(n * 2, '\0');
  for (size_t i = 0; i < n; ++i) {
    out[i * 2] = kHex[p[i] >> 4];
    out[i * 2 + 1] = kHex[p[i] & 0xf];
  }
  return out;
}

static void test_hmac_rfc4231() {
  uint8_t mac[32];

  // RFC 4231 Test Case 1
  uint8_t key1[20];
  memset(key1, 0x0b, sizeof key1);
  const char* msg1 = "Hi There";
  sb::hmac_sha256(key1, sizeof key1, reinterpret_cast<const uint8_t*>(msg1), strlen(msg1), mac);
  check("RFC 4231 TC1",
        to_hex(mac, 32) == "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");

  // RFC 4231 Test Case 2
  const char* key2 = "Jefe";
  const char* msg2 = "what do ya want for nothing?";
  sb::hmac_sha256(reinterpret_cast<const uint8_t*>(key2), strlen(key2),
                  reinterpret_cast<const uint8_t*>(msg2), strlen(msg2), mac);
  check("RFC 4231 TC2",
        to_hex(mac, 32) == "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");

  // RFC 4231 Test Case 6 (key longer than 64-byte block)
  uint8_t key6[131];
  memset(key6, 0xaa, sizeof key6);
  const char* msg6 = "Test Using Larger Than Block-Size Key - Hash Key First";
  sb::hmac_sha256(key6, sizeof key6, reinterpret_cast<const uint8_t*>(msg6), strlen(msg6), mac);
  check("RFC 4231 TC6",
        to_hex(mac, 32) == "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");
}

static void test_tokens() {
  uint8_t key_a[sb::kKeyLen], key_b[sb::kKeyLen];
  for (size_t i = 0; i < sb::kKeyLen; ++i) {
    key_a[i] = static_cast<uint8_t>(0x10 + i);
    key_b[i] = static_cast<uint8_t>(0x80 + i);
  }

  sb::TokenFields f{};
  f.target_pid = 0;
  f.type = 0;
  f.flags = 0x1a;
  snprintf(f.ext_class, sizeof f.ext_class, "com.apple.app-sandbox.read");
  snprintf(f.subject, sizeof f.subject, "/private/var/mobile/Containers/Data/Application/UUID-B/doc;1.txt");

  char tok[sb::kMaxTokenLen];
  check("issue generic token", sb::issue_token(key_a, f, tok, sizeof tok));

  sb::TokenFields out{};
  check("verify generic token with NUL len",
        sb::verify_token(key_a, tok, strlen(tok) + 1, 99, &out) &&
            out.target_pid == 0 && out.type == 0 && out.flags == 0x1a &&
            strcmp(out.ext_class, f.ext_class) == 0 && strcmp(out.subject, f.subject) == 0);
  check("verify generic token without NUL len",
        sb::verify_token(key_a, tok, strlen(tok), 123, &out));
  check("reject generic token under wrong boot key",
        !sb::verify_token(key_b, tok, strlen(tok) + 1, 99, &out));

  // Single-character tampering across every part of the token must fail.
  bool any_tamper_accepted = false;
  const size_t tlen = strlen(tok);
  for (size_t i = 0; i < tlen; ++i) {
    char bad[sb::kMaxTokenLen];
    memcpy(bad, tok, tlen + 1);
    bad[i] = (bad[i] == 'a') ? 'b' : 'a';
    if (sb::verify_token(key_a, bad, tlen + 1, 99, &out)) {
      any_tamper_accepted = true;
      break;
    }
  }
  check("reject single-char tamper at every offset", !any_tamper_accepted);

  // Legacy unsigned all-zero MAC token must be rejected.
  const char* legacy =
      "0000000000000000000000000000000000000000000000000000000000000000;"
      "00;00000000;00000000;00000000;000000000000001a;com.apple.app-sandbox.read-write;01;0;/private/var/Keychains";
  check("reject unsigned legacy zero-MAC token",
        !sb::verify_token(key_a, legacy, strlen(legacy) + 1, 99, &out));

  // Targeted PID token: only consumer_pid == target_pid may consume it.
  sb::TokenFields targeted = f;
  targeted.target_pid = 42;
  snprintf(targeted.ext_class, sizeof targeted.ext_class, "com.apple.sandbox.container");
  snprintf(targeted.subject, sizeof targeted.subject, "/Users/mobile/Library/Containers/com.demo.app/Data");
  check("issue PID-targeted token", sb::issue_token(key_a, targeted, tok, sizeof tok));
  check("accept PID-targeted token for matching PID",
        sb::verify_token(key_a, tok, strlen(tok) + 1, 42, &out) && out.target_pid == 42);
  check("reject PID-targeted token for wrong PID",
        !sb::verify_token(key_a, tok, strlen(tok) + 1, 43, &out));

  // Negative target_pid (-1) is generic/untargeted.
  sb::TokenFields neg = f;
  neg.target_pid = -1;
  check("issue -1 untargeted token", sb::issue_token(key_a, neg, tok, sizeof tok));
  check("accept -1 untargeted token for any PID",
        sb::verify_token(key_a, tok, strlen(tok) + 1, 777, &out) && out.target_pid == -1);

  // Interior NUL smuggling must be rejected.
  char nul_tok[sb::kMaxTokenLen];
  memcpy(nul_tok, tok, strlen(tok) + 1);
  size_t full_len = strlen(tok) + 1;
  nul_tok[full_len] = 'x';
  check("reject interior NUL smuggling",
        !sb::verify_token(key_a, nul_tok, full_len + 1, 777, &out));

  // Semicolon in ext_class must be rejected at issue time.
  sb::TokenFields bad_cls = f;
  snprintf(bad_cls.ext_class, sizeof bad_cls.ext_class, "com.apple.bad;01;0;/");
  check("reject semicolon in ext_class", !sb::issue_token(key_a, bad_cls, tok, sizeof tok));
}

static void test_paths_and_containers() {
  char out[sb::kMaxPathLen];

  check("normalize /var -> /private/var",
        sb::normalize_guest_path("/var/mobile//Containers/../Containers/Data/Application/A/", out, sizeof out) &&
            strcmp(out, "/private/var/mobile/Containers/Data/Application/A") == 0);
  check("normalize /tmp -> /private/tmp",
        sb::normalize_guest_path("/tmp/foo/./bar", out, sizeof out) &&
            strcmp(out, "/private/tmp/foo/bar") == 0);
  check("normalize root /.. clamps at /",
        sb::normalize_guest_path("/../../etc/hosts", out, sizeof out) &&
            strcmp(out, "/private/etc/hosts") == 0);
  check("normalize rejects relative path", !sb::normalize_guest_path("relative/path", out, sizeof out));

  check("path_within exact", sb::path_within("/a/b", "/a/b"));
  check("path_within child", sb::path_within("/a/b/c", "/a/b"));
  check("path_within rejects sibling prefix collision", !sb::path_within("/a/b2", "/a/b"));
  check("path_within trailing slash", sb::path_within("/a/b/c/", "/a/b/"));

  check("extract iOS app container",
        sb::extract_app_container_root("/var/mobile/Containers/Data/Application/UUID-1/Documents/f", out, sizeof out) &&
            strcmp(out, "/private/var/mobile/Containers/Data/Application/UUID-1") == 0);
  check("extract macOS app container",
        sb::extract_app_container_root("/Users/mobile/Library/Containers/com.apple.TextEdit/Data/Documents/a",
                                       out, sizeof out) &&
            strcmp(out, "/Users/mobile/Library/Containers/com.apple.TextEdit") == 0);
  check("parent Application dir is not an app container",
        !sb::extract_app_container_root("/private/var/mobile/Containers/Data/Application", out, sizeof out));
  check("parent macOS Containers dir is not an app container",
        !sb::extract_app_container_root("/Users/mobile/Library/Containers/", out, sizeof out));
  check("AppGroup is not an app Data container",
        !sb::extract_app_container_root("/private/var/mobile/Containers/Shared/AppGroup/G1/file", out, sizeof out));
  check("PluginKitPlugin is not an app Data container",
        !sb::extract_app_container_root("/private/var/mobile/Containers/Data/PluginKitPlugin/P1/x", out, sizeof out));

  check("classify read-only extension",
        sb::classify_extension("com.apple.app-sandbox.read", 0, "/a") == sb::Access::kReadOnly);
  check("classify read-write extension",
        sb::classify_extension("com.apple.app-sandbox.read-write", 0, "/a") == sb::Access::kReadWrite);
  check("classify user-selected read-only",
        sb::classify_extension("com.apple.security.files.user-selected.read-only", 0, "/a") == sb::Access::kReadOnly);
  check("classify container extension",
        sb::classify_extension("com.apple.sandbox.container", 0, "/a") == sb::Access::kReadWrite);
  check("classify mach extension as non-file",
        sb::classify_extension("com.apple.app-sandbox.mach", 2, "/fake/path") == sb::Access::kNone);
  check("classify non-path subject as non-file",
        sb::classify_extension("com.apple.app-sandbox.read-write", 0, "not-a-path") == sb::Access::kNone);
}

static void test_extension_table_and_policy() {
  sb::ExtensionTable exts;
  const char* app_a = "/private/var/mobile/Containers/Data/Application/UUID-A";
  const char* app_b = "/private/var/mobile/Containers/Data/Application/UUID-B";
  const char* app_a2 = "/private/var/mobile/Containers/Data/Application/UUID-A2";

  sb::PolicyContext ctx{};
  ctx.euid = 501;
  ctx.bypass_entitlement = false;
  ctx.self_container = app_a;
  ctx.extensions = &exts;

  // Own container, parent dir, AppGroups, and system paths are allowed.
  check("own container read allowed", !sb::should_deny_path(ctx, "/private/var/mobile/Containers/Data/Application/UUID-A/Documents/a", false));
  check("own container via /var allowed", !sb::should_deny_path(ctx, "/var/mobile/Containers/Data/Application/UUID-A/tmp/x", true));
  check("parent Application dir stat allowed", !sb::should_deny_path(ctx, "/private/var/mobile/Containers/Data/Application", false));
  check("AppGroup allowed", !sb::should_deny_path(ctx, "/private/var/mobile/Containers/Shared/AppGroup/GRP/db", true));
  check("System path allowed", !sb::should_deny_path(ctx, "/System/Library/Frameworks/Foundation.framework", false));

  // Cross-app containers and Keychains/keybags are denied without extensions.
  check("other app container read denied", sb::should_deny_path(ctx, "/private/var/mobile/Containers/Data/Application/UUID-B/Documents/secret", false));
  check("other app container write denied", sb::should_deny_path(ctx, "/private/var/mobile/Containers/Data/Application/UUID-B/Documents/secret", true));
  check("other app container root denied", sb::should_deny_path(ctx, app_b, false));
  check("sibling prefix collision UUID-A2 denied", sb::should_deny_path(ctx, app_a2, false));
  check("dot-dot traversal into UUID-B denied",
        sb::should_deny_path(ctx, "/private/var/mobile/Containers/Data/Application/UUID-A/../UUID-B/secret", false));
  check("Keychains dir denied", sb::should_deny_path(ctx, "/private/var/Keychains/keychain-2.db", false));
  check("Keychains via /var denied", sb::should_deny_path(ctx, "/var/Keychains", false));
  check("keybags denied", sb::should_deny_path(ctx, "/private/var/keybags/systembag.kb", false));

  // An app's bundle is the app's own: its executable and the frameworks it loads are not another
  // app's to write, though a bundle is not a Data container.
  ctx.self_bundle = "/private/var/containers/Bundle/Application/UUID-A";
  check("own bundle executable allowed",
        !sb::should_deny_path(ctx, "/private/var/containers/Bundle/Application/UUID-A/App.app/App", true));
  check("own bundle framework allowed",
        !sb::should_deny_path(ctx,
                              "/private/var/containers/Bundle/Application/UUID-A/App.app/Frameworks/Kit.dylib",
                              true));
  check("other app's bundle executable denied",
        sb::should_deny_path(ctx, "/private/var/containers/Bundle/Application/UUID-B/Other.app/Other", true));
  check("other app's bundle plist denied",
        sb::should_deny_path(ctx, "/private/var/containers/Bundle/Application/UUID-B/Other.app/Info.plist", false));
  check("other app's bundle via /var denied",
        sb::should_deny_path(ctx, "/var/containers/Bundle/Application/UUID-B/Other.app/Other", true));
  check("other app's bundle itself denied",
        sb::should_deny_path(ctx, "/private/var/containers/Bundle/Application/UUID-B", true));
  check("Bundle/Application dir itself allowed",
        !sb::should_deny_path(ctx, "/private/var/containers/Bundle/Application", false));
  check("RootHide's shared bootstrap stays readable",
        !sb::should_deny_path(
            ctx, "/private/var/containers/Bundle/Application/.jbroot-000114514191980C/usr/lib/TweakLoader.dylib",
            false));
  {
    char root[sb::kMaxPathLen];
    check("RootHide's bootstrap is not an app bundle",
          !sb::extract_app_bundle_root(
              "/private/var/containers/Bundle/Application/.jbroot-000114514191980C/usr/lib/TweakLoader.dylib",
              root, sizeof root));
    check("bundle directory extracted",
          sb::extract_app_bundle_root("/private/var/containers/Bundle/Application/UUID-B/Other.app/Other",
                                      root, sizeof root) &&
              !strcmp(root, "/private/var/containers/Bundle/Application/UUID-B"));
    check("a bundle is not a Data container",
          !sb::extract_app_container_root("/private/var/containers/Bundle/Application/UUID-B/Other.app/Other",
                                          root, sizeof root));
    check("a Data container is not a bundle", !sb::extract_app_bundle_root(app_a, root, sizeof root));
  }

  // Root, uncontainerized processes, and bypass-entitled processes are never denied.
  sb::PolicyContext root_ctx = ctx;
  root_ctx.euid = 0;
  check("root allowed other container", !sb::should_deny_path(root_ctx, app_b, true));
  check("root allowed Keychains", !sb::should_deny_path(root_ctx, "/private/var/Keychains/keychain-2.db", true));

  sb::PolicyContext daemon_ctx = ctx;
  daemon_ctx.self_container = nullptr;
  check("uncontainerized daemon allowed other container", !sb::should_deny_path(daemon_ctx, app_b, true));

  sb::PolicyContext entitled_ctx = ctx;
  entitled_ctx.bypass_entitlement = true;
  check("bypass-entitled app allowed other container", !sb::should_deny_path(entitled_ctx, app_b, true));

  // Consumed read-only extension grants read (and only read) inside its subtree.
  int64_t h_ro = exts.add(sb::Access::kReadOnly, "/var/mobile/Containers/Data/Application/UUID-B/Shared");
  check("consume read-only extension", h_ro > 0 && exts.count() == 1);
  check("RO extension allows read inside subtree",
        !sb::should_deny_path(ctx, "/private/var/mobile/Containers/Data/Application/UUID-B/Shared/file.txt", false));
  check("RO extension still denies write inside subtree",
        sb::should_deny_path(ctx, "/private/var/mobile/Containers/Data/Application/UUID-B/Shared/file.txt", true));
  check("RO extension does not leak to sibling prefix Shared2",
        sb::should_deny_path(ctx, "/private/var/mobile/Containers/Data/Application/UUID-B/Shared2/file.txt", false));
  check("RO extension does not leak to rest of UUID-B",
        sb::should_deny_path(ctx, "/private/var/mobile/Containers/Data/Application/UUID-B/Private/key", false));

  // Release revokes access and double-release fails cleanly.
  check("release RO extension", exts.release(h_ro) && exts.count() == 0);
  check("double-release returns false", !exts.release(h_ro));
  check("release invalid handle 0 returns false", !exts.release(0));
  check("after release read is denied again",
        sb::should_deny_path(ctx, "/private/var/mobile/Containers/Data/Application/UUID-B/Shared/file.txt", false));

  // Consumed read-write extension grants both read and write.
  int64_t h_rw = exts.add(sb::Access::kReadWrite, app_b);
  check("RW extension allows read", !sb::should_deny_path(ctx, "/private/var/mobile/Containers/Data/Application/UUID-B/a", false));
  check("RW extension allows write", !sb::should_deny_path(ctx, "/private/var/mobile/Containers/Data/Application/UUID-B/a", true));
  check("release RW extension", exts.release(h_rw));

  // macOS container isolation: own metadata + Data allowed, sibling container denied,
  // macOS ~/Library/Keychains allowed for legacy Security.framework compatibility.
  sb::PolicyContext mac_ctx{};
  mac_ctx.euid = 501;
  mac_ctx.self_container = "/Users/mobile/Library/Containers/com.apple.TextEdit/Data";
  mac_ctx.extensions = &exts;
  check("macOS own container metadata allowed",
        !sb::should_deny_path(mac_ctx, "/Users/mobile/Library/Containers/com.apple.TextEdit/.com.apple.containermanagerd.metadata.plist", false));
  check("macOS own container Data allowed",
        !sb::should_deny_path(mac_ctx, "/Users/mobile/Library/Containers/com.apple.TextEdit/Data/Documents/a.txt", true));
  check("macOS other container denied",
        sb::should_deny_path(mac_ctx, "/Users/mobile/Library/Containers/com.apple.Notes/Data/Library/notes.db", false));
  check("macOS sibling prefix collision denied",
        sb::should_deny_path(mac_ctx, "/Users/mobile/Library/Containers/com.apple.TextEdit2/Data/a", false));
  check("macOS user Library/Keychains allowed",
        !sb::should_deny_path(mac_ctx, "/Users/mobile/Library/Keychains/login.keychain-db", false));

  // App Sandbox temporary-exception path entitlements: NotificationCenter's "/" (read-only and
  // read-write) lets it read the timelines widget extensions keep in their containers' SystemData.
  // They open other containers, not /private/var/{Keychains,keybags}; read-only stays read-only.
  sb::ExtensionTable grants;
  sb::PolicyContext nc_ctx = mac_ctx;
  nc_ctx.self_container = "/Users/mobile/Library/Containers/com.apple.notificationcenterui/Data";
  nc_ctx.grants = &grants;
  const char* timeline =
      "/Users/mobile/Library/Containers/com.apple.weather.widget/Data/SystemData/com.apple.chrono/timelines/com.apple.weather/x.chrono-timeline";
  check("no grant: another container's SystemData denied", sb::should_deny_path(nc_ctx, timeline, false));
  check("read-only grant of / added", grants.add(sb::Access::kReadOnly, "/") > 0);
  check("read-only / grant reads another container's SystemData", !sb::should_deny_path(nc_ctx, timeline, false));
  check("read-only / grant does not write it", sb::should_deny_path(nc_ctx, timeline, true));
  check("read-only / grant does not open the Keychains", sb::should_deny_path(nc_ctx, "/private/var/Keychains/keychain-2.db", false));
  check("read-write grant of a widget's SystemData added",
        grants.add(sb::Access::kReadWrite, "/Users/mobile/Library/Containers/com.apple.weather.widget/Data/SystemData") > 0);
  check("read-write grant writes inside its subtree", !sb::should_deny_path(nc_ctx, timeline, true));
  check("read-write grant does not write outside it",
        sb::should_deny_path(nc_ctx, "/Users/mobile/Library/Containers/com.apple.weather.widget/Data/Library/a", true));
  check("another process's grants open nothing to an app without them", sb::should_deny_path(mac_ctx, timeline, false));

  // Table exhaustion and slot reuse.
  int64_t handles[sb::kMaxExtensions];
  bool all_added = true;
  for (int i = 0; i < sb::kMaxExtensions; ++i) {
    handles[i] = exts.add(sb::Access::kNone, nullptr);
    if (handles[i] <= 0) all_added = false;
  }
  check("fill ExtensionTable to capacity", all_added && exts.count() == sb::kMaxExtensions);
  check("overflow ExtensionTable returns -1", exts.add(sb::Access::kNone, nullptr) == -1);
  check("release frees slot for reuse", exts.release(handles[0]) && exts.add(sb::Access::kNone, nullptr) > 0);
  exts.clear();
  check("clear empties ExtensionTable", exts.count() == 0);
  // Clearing an already-empty table is a fast no-op and subsequent add/clear still works.
  exts.clear();
  check("clear on empty ExtensionTable remains empty", exts.count() == 0);
  int64_t h_one = exts.add(sb::Access::kReadOnly, app_b);
  check("re-add after clear succeeds", h_one > 0 && exts.count() == 1);
  exts.clear();
  check("selective clear revokes active entry",
        exts.count() == 0 && !exts.allows(app_b, false) && !exts.release(h_one));

  // ExtensionTable::grant upgrades a no-access entry and rejects invalid/inactive handles or paths.
  int64_t h_grant = exts.add(sb::Access::kNone, nullptr);
  check("grant rejects invalid handles (0, -1)",
        !exts.grant(0, sb::Access::kReadWrite, app_b) &&
            !exts.grant(-1, sb::Access::kReadWrite, app_b));
  check("grant rejects unknown handle", !exts.grant(h_grant + 1000, sb::Access::kReadWrite, app_b));
  check("grant rejects invalid paths",
        !exts.grant(h_grant, sb::Access::kReadWrite, nullptr) &&
            !exts.grant(h_grant, sb::Access::kReadWrite, "") &&
            !exts.grant(h_grant, sb::Access::kReadWrite, "relative/path") &&
            !exts.allows(app_b, false));
  check("grant succeeds on active no-access entry",
        exts.grant(h_grant, sb::Access::kReadWrite, app_b) &&
            exts.allows(app_b, false) && exts.allows(app_b, true) && !exts.allows(app_a2, false));
  check("release revokes granted entry",
        exts.release(h_grant) && !exts.allows(app_b, false) && !exts.allows(app_b, true) &&
            !exts.release(h_grant));
  check("grant rejects released handle", !exts.grant(h_grant, sb::Access::kReadWrite, app_b));

  // Long path (>511 bytes) and kMaxPathLen boundary in ExtensionTable::grant.
  std::string long_path = std::string(app_b) + "/";
  long_path.append(600 - long_path.size(), 'x');
  std::string prefix_511 = long_path.substr(0, 511);
  std::string sibling_511 = prefix_511;
  sibling_511.back() = 'y';
  int64_t h_long = exts.add(sb::Access::kNone, nullptr);
  check("grant succeeds for >511-byte path without prefix leak",
        exts.grant(h_long, sb::Access::kReadWrite, long_path.c_str()) &&
            exts.allows(long_path.c_str(), true) && !exts.allows(prefix_511.c_str(), false) &&
            !exts.allows(sibling_511.c_str(), false));
  check("release revokes >511-byte granted entry",
        exts.release(h_long) && !exts.allows(long_path.c_str(), false));

  std::string too_long = std::string(app_b) + "/";
  too_long.append(sb::kMaxPathLen - too_long.size(), 'z');
  std::string too_long_var = "/var/mobile/Containers/Data/Application/UUID-B/";
  too_long_var.append(sb::kMaxPathLen - 4 - too_long_var.size(), 'v');  // expands past kMaxPathLen
  std::string expanded_var = "/private" + too_long_var;
  std::string expanded_prefix_1023 = expanded_var.substr(0, sb::kMaxPathLen - 1);
  std::string prefix_var_511 = expanded_var.substr(0, 511);
  std::string prefix_var_raw_511 = too_long_var.substr(0, 511);
  std::string sibling_var = too_long_var;
  sibling_var.back() = 'w';
  int64_t h_over = exts.add(sb::Access::kNone, nullptr);
  check("grant rejects >=kMaxPathLen path without granting prefix",
        !exts.grant(h_over, sb::Access::kReadWrite, too_long.c_str()) &&
            !exts.allows(too_long.substr(0, sb::kMaxPathLen - 1).c_str(), false) &&
            !exts.allows(prefix_511.c_str(), false));
  // normalize_guest_path falls through to unexpanded /var/... when /private/var/... exceeds
  // kMaxPathLen (pre-existing); verify no truncated prefix or sibling is ever granted.
  (void)exts.grant(h_over, sb::Access::kReadWrite, too_long_var.c_str());
  check("expanding /var path grants no truncated prefix or sibling",
        !exts.allows(prefix_var_511.c_str(), false) &&
            !exts.allows(prefix_var_raw_511.c_str(), false) &&
            !exts.allows(expanded_prefix_1023.c_str(), false) &&
            !exts.allows(sibling_var.c_str(), false));
  check("release over-limit test handle", exts.release(h_over));
}

// The storage class is read from the directory itself, by path and by descriptor, whatever its
// length (rootless_set_storage_class sets no limit).
static void test_profile_vault_xattr() {
  char dir[] = "/data/local/tmp/sandboxtest-vault.XXXXXX";
  char* base = mkdtemp(dir);
  if (!base) base = mkdtemp(strcpy(dir, "/tmp/sandboxtest-vault.XXXXXX"));
  check("vault test directory", base != nullptr);
  if (!base) return;
  std::string vault = std::string(base) + "/vault", other = std::string(base) + "/other", plain = std::string(base) + "/plain";
  mkdir(vault.c_str(), 0755);
  mkdir(other.c_str(), 0755);
  mkdir(plain.c_str(), 0755);
  const std::string long_class = std::string(200, 'x') + "_sandbox_profile";
  const char* thumbs = "com.apple.QuickLook.thumbnailcache";
  bool set = !setxattr(vault.c_str(), "user.com.apple.rootless", long_class.data(), long_class.size(), 0) &&
             !setxattr(other.c_str(), "user.com.apple.rootless", thumbs, strlen(thumbs), 0);
  check("set storage classes", set);
  if (set) {
    check("a class longer than the first buffer is still a profile vault", sb::profile_vault(vault.c_str(), -1));
    int vfd = open(vault.c_str(), O_RDONLY | O_DIRECTORY);
    check("and by descriptor", vfd >= 0 && sb::profile_vault(nullptr, vfd));
    if (vfd >= 0) close(vfd);
    const char* shortc = "shortcuts_sandbox_profile";
    check("the Shortcuts class is a profile vault",
          !setxattr(vault.c_str(), "user.com.apple.rootless", shortc, strlen(shortc), 0) && sb::profile_vault(vault.c_str(), -1));
    check("another vault is not", !sb::profile_vault(other.c_str(), -1));
    check("a directory without a class is not", !sb::profile_vault(plain.c_str(), -1));
  }
  rmdir(vault.c_str());
  rmdir(other.c_str());
  rmdir(plain.c_str());
  rmdir(base);
}

static void test_container_manager_auth() {
  const char* app_a = "/private/var/mobile/Containers/Data/Application/UUID-A";
  check("root may manage containers", sb::may_manage_containers(0, false, false, app_a, "/usr/local/bin/x"));
  check("container-manager entitlement may manage containers",
        sb::may_manage_containers(501, true, false, nullptr, "/usr/libexec/custom"));
  check("uncontainerized secinitd may manage containers",
        sb::may_manage_containers(501, false, false, nullptr, "/usr/libexec/secinitd"));
  check("uncontainerized containermanagerd may manage containers",
        sb::may_manage_containers(501, false, false, "", "/usr/libexec/containermanagerd"));
  check("uncontainerized containermanagerd_system may manage containers",
        sb::may_manage_containers(501, false, false, "", "/usr/libexec/containermanagerd_system"));
  check("arbitrary uncontainerized non-root denied",
        !sb::may_manage_containers(501, false, false, nullptr, "/usr/local/bin/unpriv"));
  check("containerized non-root app denied",
        !sb::may_manage_containers(501, false, false, app_a, "/var/containers/Bundle/Application/X/App"));
  check("containerized app claiming secinitd path still denied",
        !sb::may_manage_containers(501, false, false, app_a, "/usr/libexec/secinitd"));
}

static void test_macos_sip_protected_paths() {
  {
    const sb::RootlessInstall none, holder = none.after_exec(true, false, true);
    check("system_installd may write to SIP's paths", holder.may_write);
    check("so may a system program it starts", holder.after_exec(true, false, false).may_write);
    check("not a program from elsewhere that it starts", !holder.after_exec(false, false, false).may_write);
    check("nor one that such a program starts",
          !holder.after_exec(false, false, false).after_exec(true, false, false).may_write);
    check("an entitlement in a program's own signature means nothing off the system volume",
          !none.after_exec(false, true, true).may_write);
    const sb::RootlessInstall own = none.after_exec(true, true, false);
    check("the plain entitlement is its holder's alone",
          own.may_write && !own.after_exec(true, false, false).may_write);
  }
  check("XProtect.meta.plist under /Library/Apple is SIP-protected",
        sb::is_macos_sip_protected_path(
            "/Library/Apple/System/Library/CoreServices/XProtect.bundle/Contents/Resources/XProtect.meta.plist"));
  check("/Library/Apple itself is SIP-protected", sb::is_macos_sip_protected_path("/Library/Apple"));
  check("/System/Volumes/Data/Library/Apple is SIP-protected",
        sb::is_macos_sip_protected_path("/System/Volumes/Data/Library/Apple/System/Library/CoreServices/XProtect.bundle"));
  check("/private/var/protected/xprotect is SIP-protected",
        sb::is_macos_sip_protected_path("/private/var/protected/xprotect/XProtect.bundle"));
  check("/var/protected/xprotect is SIP-protected",
        sb::is_macos_sip_protected_path("/var/protected/xprotect/XProtect.bundle"));
  check("/System/Volumes/Data/private/var/protected/xprotect is SIP-protected",
        sb::is_macos_sip_protected_path("/System/Volumes/Data/private/var/protected/xprotect"));
  check("/System/Volumes/Data/var/protected/xprotect is SIP-protected",
        sb::is_macos_sip_protected_path("/System/Volumes/Data/var/protected/xprotect/XProtect.bundle"));
  check("/Library/./Apple normalized is SIP-protected",
        sb::is_macos_sip_protected_path("/Library/./Apple/XProtect.meta.plist"));
  check("/Library/Preferences/../Apple traversal is SIP-protected",
        sb::is_macos_sip_protected_path("/Library/Preferences/../Apple/XProtect.meta.plist"));
  check("/System/Volumes/Data//Library/Apple/ is SIP-protected",
        sb::is_macos_sip_protected_path("/System/Volumes/Data//Library/Apple/"));
  check("/private/var/protected/other is not SIP-protected",
        !sb::is_macos_sip_protected_path("/private/var/protected/other"));
  check("/Library/ApplePie sibling is not SIP-protected", !sb::is_macos_sip_protected_path("/Library/ApplePie"));
  check("/Library/Preferences is not SIP-protected", !sb::is_macos_sip_protected_path("/Library/Preferences"));
  check("/Users/darwin/Downloads is not SIP-protected",
        !sb::is_macos_sip_protected_path("/Users/darwin/Downloads/zoomusInstallerFull.pkg"));
  check("/Applications is not SIP-protected", !sb::is_macos_sip_protected_path("/Applications/zoom.us.app"));
  check("SIP write denied on macOS",
        sb::should_deny_macos_sip_write(true, "/Library/Apple/System/Library/CoreServices/XProtect.bundle", true));
  check("SIP read allowed on macOS",
        !sb::should_deny_macos_sip_write(true, "/Library/Apple/System/Library/CoreServices/XProtect.bundle", false));
  check("SIP write not denied off macOS",
        !sb::should_deny_macos_sip_write(false, "/Library/Apple/System/Library/CoreServices/XProtect.bundle", true));
}

static void test_approval_policy_query() {
  check("approval query 0x10000001 cap=128",
        sb::is_approval_policy_query(0x10000001ull, 0x1000, 0x2000, 128));
  check("approval query 0x10000000 cap=1",
        sb::is_approval_policy_query(0x10000000ull, 0x1000, 0x2000, 1));
  check("approval query 0x10000000 cap=4096",
        sb::is_approval_policy_query(0x10000000ull, 0x1000, 0x2000, 4096));
  check("approval query missing flag 0",
        !sb::is_approval_policy_query(0, 0x1000, 0x2000, 128));
  check("approval query missing flag 1",
        !sb::is_approval_policy_query(1, 0x1000, 0x2000, 128));
  check("approval query null buf",
        !sb::is_approval_policy_query(0x10000001ull, 0, 0x2000, 128));
  check("approval query null len",
        !sb::is_approval_policy_query(0x10000001ull, 0x1000, 0, 128));
  check("approval query cap=0",
        !sb::is_approval_policy_query(0x10000001ull, 0x1000, 0x2000, 0));
  check("approval query cap=4097",
        !sb::is_approval_policy_query(0x10000001ull, 0x1000, 0x2000, 4097));
}

int main() {
  auto cls = [](const char* c) { return sb::sandbox_profile_class(c, strlen(c)); };
  check("Shortcuts profile vault class", cls("shortcuts_sandbox_profile"));
  check("thumbnail cache vault stays open", !cls("com.apple.QuickLook.thumbnailcache"));
  check("WebKit sandbox vault stays open", !cls("WebKitWebContentSandbox"));
  check("class merely containing the word stays open", !cls("sandbox_profile_backup"));
  check("no class", !sb::sandbox_profile_class(nullptr, 0) && !cls(""));
  test_hmac_rfc4231();
  test_profile_vault_xattr();
  test_tokens();
  test_paths_and_containers();
  test_extension_table_and_policy();
  test_container_manager_auth();
  test_macos_sip_protected_paths();
  test_approval_policy_query();
  printf(failures ? "FAILED\n" : "done\n");
  return failures != 0;
}
