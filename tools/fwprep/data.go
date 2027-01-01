// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"crypto/rand"
	"errors"
	"flag"
	"fmt"
	"io"
	"io/fs"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"time"

	"github.com/blacktop/go-plist"
	"golang.org/x/sys/unix"
)

// prepareData makes what the restore process makes on a device and the firmware image does
// not carry, in the Data volume (/private/var) of root and beside it. It may run again on
// a root that has booted (scripts/prepare-data.sh runs it before every boot from a
// computer): what the system has made since is kept, except where it says otherwise.
// lockscreen leaves the phone's lock screen as the firmware has it.
func prepareData(root, ikernel string, lockscreen bool, islandFill string) error {
	vision := isVision(root)
	if vision {
		if err := checkVisionRoot(root); err != nil {
			return err
		}
	}
	v := filepath.Join(root, "private/var")
	devID, err := ensureDeviceIdentity(root)
	if err != nil {
		return fmt.Errorf("device identity: %w", err)
	}
	// The xART gigalocker SEP makes at restore, named after the platform UUID (gethostuuid).
	if err := os.MkdirAll(filepath.Join(root, "private/xarts"), 0o755); err != nil {
		return err
	}
	if err := touch(filepath.Join(root, "private/xarts", devID.UUID+".gl")); err != nil {
		return err
	}
	for _, d := range []string{"tmp", "vm", "boot", "containers/Shared/SystemGroup", "containers/Data/System",
		"containers/Bundle/Application", "mobile/Library/Preferences", "mobile/Library/Caches", "mobile/Media",
		"root/Library/Preferences", "root/Library/Caches", "db/timezone", "run/lockdown", "logs/CrashReporter",
		"installd/Library/Caches", "keybags"} {
		if err := os.MkdirAll(filepath.Join(v, d), 0o755); err != nil {
			return err
		}
	}
	if err := os.Chmod(filepath.Join(v, "tmp"), 0o777|os.ModeSticky); err != nil {
		return err
	}
	if err := os.Chmod(filepath.Join(v, "keybags"), 0o700); err != nil {
		return err
	}
	localtime := filepath.Join(v, "db/timezone/localtime")
	os.Remove(localtime)
	if err := os.Symlink("/usr/share/zoneinfo/UTC", localtime); err != nil {
		return err
	}

	if err := makeDisk(root, ikernel); err != nil {
		return err
	}

	// The persona manifest restore leaves for usermanagerd: version 1, no users yet (it
	// treats that as a first boot after erase install). Kept where it is.
	persona := filepath.Join(v, "keybags/persona.kb")
	if _, err := os.Lstat(persona); os.IsNotExist(err) {
		if err := writePlist(persona, map[string]any{
			"UsePersonaManifestVersion": 1, "UsePersonaGenerationID": 1, "UserPersonaDictionary": map[string]any{}}); err != nil {
			return err
		}
	}
	// The Setup Assistant has run: what a device looks like after its first-boot setup
	// (SetupDone and friends in com.apple.purplebuddy), so SpringBoard goes to the Home
	// Screen instead of launching Setup. ForceNoBuddy is the firmware's own switch for the
	// mini buddies an update would queue. Written every time (the migrators rewrite this file).
	if err := writePlist(filepath.Join(v, "mobile/Library/Preferences/com.apple.purplebuddy.plist"), map[string]any{
		"SetupDone": true, "SetupFinishedAllSteps": true, "SetupState": "SetupUsingAssistant", "SetupVersion": 11,
		"ForceNoBuddy": true, "SetupLastExit": time.Date(2026, 12, 1, 0, 0, 0, 0, time.UTC), "setupMigratorVersion": 13,
		"HSA2UpgradeMiniBuddy3Ran": true, "PaymentMiniBuddy4Ran": true, "Language": "en-US", "Locale": "en_US"}); err != nil {
		return err
	}
	// A watch's setup is pairing with a phone, which there is none of here. ForceNoBuddy in
	// com.apple.nanobuddy is the firmware's own switch for it ("PSSetupAssistantNeedsToRun
	// is NO due to ForceNoBuddy", and the same for NanoRegistry's wish to pair and for the
	// paired sync): Carousel goes to the watch face.
	if isWatch(root) {
		if err := writePlist(filepath.Join(v, "mobile/Library/Preferences/com.apple.nanobuddy.plist"), map[string]any{
			"ForceNoBuddy": true, "SetupDone": true}); err != nil {
			return err
		}
		if err := seedWatchRestore(root); err != nil {
			return err
		}
	}
	if isTV(root) {
		if _, err := os.Stat(filepath.Join(root, "System/Library/CoreServices/BreadBoard.app")); os.IsNotExist(err) {
			// A new TV button goes Home. Preserve any subsequent choice in Settings.
			if err := writePlistIfMissing(filepath.Join(v, "mobile/Library/Preferences/com.apple.PineBoardServices.plist"),
				map[string]any{"WatchListButtonEnabled": false}); err != nil {
				return err
			}
			// Never auto-sleep tvOS: Android owns screen power, and PineBoard's HDMI/CEC
			// idle sleep overlay can stall input on wake. Preserve any choice in Settings.
			if err := ensureTVNoAutoSleep(root); err != nil {
				return err
			}
		}
		if err := disableTVEnhanceDialogue(root); err != nil {
			fmt.Fprintf(os.Stderr, "fwprep: cannot disable TV EnhanceDialogue DSP: %v\n", err)
		}
	} else if vision {
		if err := seedVisionHome(v); err != nil {
			return fmt.Errorf("visionOS Home: %w", err)
		}
	} else if !isWatch(root) {
		seedScreenRecording(root)
		if err := preparePadSpeakerAudio(root); err != nil {
			fmt.Fprintf(os.Stderr, "fwprep: cannot prepare iPad speaker audio: %v\n", err)
		}
	}
	// No lock screen: the phone is a window on an Android device, which has its own. With
	// SpringBoard's SBDontLockEver the boot ends at the Home Screen, the screen stays on (no
	// auto-lock) and the side button does not lock. Set as a managed preference of the user
	// (what a configuration profile would leave), not in com.apple.springboard.plist, which
	// SpringBoard rewrites.
	managed := filepath.Join(v, "Managed Preferences/mobile")
	if err := os.MkdirAll(managed, 0o755); err != nil {
		return err
	}
	if !vision { // SurfBoard has no SpringBoard or Dynamic Island preferences.
		disableHomeDoublePress := !isWatch(root) && !isTV(root)
		if islandFill == "keep" {
			if _, err := os.Lstat(filepath.Join(root, springBoardManagedRelPath)); !os.IsNotExist(err) {
				if err != nil {
					fmt.Fprintf(os.Stderr, "fwprep: cannot stat SpringBoard managed preferences: %v\n", err)
				}
			} else if err := syncSpringBoardManagedPrefs(root, true, lockscreen, boolPtr(false), disableHomeDoublePress); err != nil {
				fmt.Fprintf(os.Stderr, "fwprep: cannot update SpringBoard managed preferences: %v\n", err)
			}
		} else if err := syncSpringBoardManagedPrefs(root, true, lockscreen, boolPtr(islandFill == "yes" && !isWatch(root)), disableHomeDoublePress); err != nil {
			fmt.Fprintf(os.Stderr, "fwprep: cannot update SpringBoard managed preferences: %v\n", err)
		}
	}
	if err := seedManagedGlobalPrefs(root, isWatch(root)); err != nil {
		if !errors.Is(err, errMalformedManagedGlobalPrefs) {
			return err
		}
		fmt.Fprintf(os.Stderr, "fwprep: keeping damaged managed global preferences: %v\n", err)
	}
	// The privacy indicators (the camera's and the microphone's dots) are Core Animation's own
	// layers. Where the chip has Medina (an iPhone Duo's T8160) they are the exclave's instead:
	// SILManager looks them up in the ExclaveOS cryptex's assets and draws them through its
	// display pipe, none of which is here, so SpringBoard's first commit throws "Invalid
	// indicator name Camera". The firmware's own switch for it, CAEnableMedina in
	// com.apple.coreanimation, keeps them Core Animation's; a chip without Medina has none to turn off.
	if err := seedManagedCoreAnimationPrefs(root); err != nil {
		if !errors.Is(err, errMalformedManagedCoreAnimationPrefs) {
			return err
		}
		fmt.Fprintf(os.Stderr, "fwprep: keeping damaged managed Core Animation preferences: %v\n", err)
	}
	if err := stageSystemApps(root); err != nil {
		if !errors.Is(err, errLaunchIndex) {
			return err
		}
		fmt.Fprintln(os.Stderr, "fwprep: LaunchServices index unavailable, deferring legacy app migration")
	}
	if err := markMigrated(root, v); err != nil {
		return err
	}
	if vision {
		return prepareVisionServices(root)
	}
	if err := pruneLaunchdCache(root); err != nil {
		return err
	}
	if err := ensureOwnJobs(root); err != nil {
		return err
	}
	return disableSystemDaemons(filepath.Join(v, "db/com.apple.xpc.launchd"), isWatch(root), isTV(root), false, nil)
}

const (
	deepFramebufferKey = "CAEnableDeepFramebuffer"
	arkitPlaneMLKey    = "com.apple.arkit.planeEstimation.mlOnANEDevices"
)

var (
	errMalformedManagedGlobalPrefs        = errors.New("malformed managed global preferences")
	errMalformedManagedCoreAnimationPrefs = errors.New("malformed managed Core Animation preferences")
)

// seedManagedCoreAnimationPrefs sets CAEnableMedina=false in
// /private/var/Managed Preferences/mobile/com.apple.coreanimation.plist while keeping any
// unrelated managed preferences and file metadata. Malformed or non-dictionary files are
// left untouched and reported as errMalformedManagedCoreAnimationPrefs so scripted boots
// can continue.
func seedManagedCoreAnimationPrefs(root string) error {
	path := filepath.Join(root, "private/var/Managed Preferences/mobile/com.apple.coreanimation.plist")
	if raw, err := os.ReadFile(path); err == nil {
		var doc any
		if _, err := plist.Unmarshal(raw, &doc); err != nil {
			return fmt.Errorf("%w: %s: %v", errMalformedManagedCoreAnimationPrefs, path, err)
		}
		if _, ok := doc.(map[string]any); !ok {
			return fmt.Errorf("%w: %s: not a dictionary", errMalformedManagedCoreAnimationPrefs, path)
		}
	} else if !os.IsNotExist(err) {
		return err
	}
	return mergePlist(path, map[string]any{"CAEnableMedina": false})
}

// seedManagedGlobalPrefs writes the managed global preferences a root needs, keeping any
// values already set in /private/var/Managed Preferences/mobile/.GlobalPreferences.plist:
//
//   - CAEnableDeepFramebuffer=false: an 8-bit framebuffer (BGRA). The firmware's display has
//     extended colour (HasExtendedColorDisplay), so without this Core Animation composites
//     into a deep one, RGB10A8_2P_XR10 with its alpha in a plane of its own ('b3a8';
//     CADeviceUseCIF10), whose pipelines read that plane in place and whose 10-bit words the
//     display shows as 8-bit ones. Also written by the app at every boot (GuestFiles.java)
//     for a Data volume made before.
//   - com.apple.arkit.planeEstimation.mlOnANEDevices=false (iPhone/iPad):
//     -[ARWorldTrackingConfiguration init] defaults ML plane estimation to true even when
//     HasAppleNeuralEngine is false. With no ANE, ARSISemanticSegmentationTechnique aborts in
//     _prepareOnce: when SISceneUnderstandingAlgorithm cannot create an ANE Espresso context.
//     ARKitUserDefaults reads NSGlobalDomain ("Apple Global Domain"), which resolves to this
//     managed preferences file.
func seedManagedGlobalPrefs(root string, watch bool) error {
	path := filepath.Join(root, "private/var/Managed Preferences/mobile/.GlobalPreferences.plist")
	want := map[string]any{deepFramebufferKey: false}
	if !watch {
		want[arkitPlaneMLKey] = false
	}
	missing := map[string]any{}
	if raw, err := os.ReadFile(path); err == nil {
		var doc any
		if _, err := plist.Unmarshal(raw, &doc); err != nil {
			return fmt.Errorf("%w: %s: %v", errMalformedManagedGlobalPrefs, path, err)
		}
		prefs, ok := doc.(map[string]any)
		if !ok {
			return fmt.Errorf("%w: %s: not a dictionary", errMalformedManagedGlobalPrefs, path)
		}
		for k, v := range want {
			if _, ok := prefs[k]; !ok {
				missing[k] = v
			}
		}
		if len(missing) == 0 {
			return nil
		}
	} else if !os.IsNotExist(err) {
		return err
	} else {
		missing = want
	}
	return mergePlist(path, missing)
}

// Auto-removable optional wallpaper proxy apps (no Home Screen icons) that PosterBoard
// wakes up during boot and itself tries to offload via DownloadablePosterManager. Moved
// aside into /private/var/staged_system_apps/.pruned instead of living in /Applications.
var prunedPosterApps = map[string]bool{
	"AegirProxyApp.app":         true,
	"EmojiPoster.app":           true,
	"GradientPoster.app":        true,
	"KaleidoscopePosterApp.app": true,
	"PridePosterApp.app":        true,
	"UnityPosterApp.app":        true,
	"WeatherPosterApp.app":      true,
}

func moveReplace(src, dst string) error {
	if err := os.MkdirAll(filepath.Dir(dst), 0o755); err != nil {
		return err
	}
	if _, err := os.Lstat(dst); err == nil {
		if err := os.RemoveAll(dst); err != nil {
			return err
		}
	}
	return os.Rename(src, dst)
}

const mcmMetadataFile = ".com.apple.mobile_container_manager.metadata.plist"

func randomUUID() (string, error) {
	var b [16]byte
	if _, err := rand.Read(b[:]); err != nil {
		return "", err
	}
	b[6] = (b[6] & 0x0f) | 0x40
	b[8] = (b[8] & 0x3f) | 0x80
	return fmt.Sprintf("%08X-%04X-%04X-%04X-%012X", b[0:4], b[4:6], b[6:8], b[8:10], b[10:16]), nil
}

func appBundleID(appDir string) (string, error) {
	b, err := os.ReadFile(filepath.Join(appDir, "Info.plist"))
	if err != nil {
		return "", err
	}
	var info map[string]any
	if _, err := plist.Unmarshal(b, &info); err != nil {
		return "", err
	}
	id, _ := info["CFBundleIdentifier"].(string)
	if id == "" {
		return "", fmt.Errorf("missing CFBundleIdentifier")
	}
	return id, nil
}

// existingBundleContainers indexes bundle containers under /private/var/containers/Bundle/Application
// by their MCMMetadataIdentifier so re-staging an app updates its container instead of duplicating it.
func existingBundleContainers(bundlesDir string) map[string]string {
	existing := map[string]string{}
	entries, err := os.ReadDir(bundlesDir)
	if err != nil {
		return existing
	}
	for _, e := range entries {
		if !e.IsDir() {
			continue
		}
		dir := filepath.Join(bundlesDir, e.Name())
		b, err := os.ReadFile(filepath.Join(dir, mcmMetadataFile))
		if err != nil {
			continue
		}
		var meta map[string]any
		if _, err := plist.Unmarshal(b, &meta); err == nil {
			if id, _ := meta["MCMMetadataIdentifier"].(string); id != "" {
				existing[id] = dir
			}
		}
	}
	return existing
}

func hasMatchingAppBundle(dir, bundleID string) (bool, error) {
	entries, err := os.ReadDir(dir)
	if err != nil {
		return false, err
	}
	// Only a matching installed bundle makes the legacy copy redundant.
	// Keep both paths intact if all we found was an incomplete or unrelated app.
	var invalid error
	for _, e := range entries {
		if !e.IsDir() || !strings.HasSuffix(e.Name(), ".app") {
			continue
		}
		app := filepath.Join(dir, e.Name())
		id, err := appBundleID(app)
		if err != nil {
			invalid = fmt.Errorf("read installed bundle %s: %w", app, err)
		} else if id != bundleID {
			invalid = fmt.Errorf("installed bundle %s has identifier %q, want %q", app, id, bundleID)
		} else {
			return true, nil
		}
	}
	return false, invalid
}

func stageIntoBundleContainer(src, bundlesDir, bundleID string, existing map[string]string) error {
	name := filepath.Base(src)
	if dir, ok := existing[bundleID]; ok {
		if err := moveReplace(src, filepath.Join(dir, name)); err != nil {
			return err
		}
		_ = os.Remove(filepath.Join(dir, "SerializedPlaceholder.ipa"))
		return nil
	}
	uuid, err := randomUUID()
	if err != nil {
		return err
	}
	dir := filepath.Join(bundlesDir, uuid)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return err
	}
	meta := map[string]any{
		"MCMMetadataActiveDPClass": -1,
		"MCMMetadataContentClass":  1,
		"MCMMetadataCreator":       "com.apple.mobile.installd",
		"MCMMetadataIdentifier":    bundleID,
		"MCMMetadataInfo": map[string]any{
			"com.apple.MobileInstallation.ContentProtectionClass": -1,
		},
		"MCMMetadataOwnership": map[string]any{
			"gid":     33,
			"mode":    "u+rwx,g+rx,o+rx",
			"uid":     33,
			"version": 1,
		},
		"MCMMetadataSchemaVersion": 1,
		"MCMMetadataUUID":          uuid,
		"MCMMetadataVersion":       11,
	}
	raw, err := plist.Marshal(meta, plist.BinaryFormat)
	if err != nil {
		_ = os.RemoveAll(dir)
		return err
	}
	if err := writeFileAtomic(filepath.Join(dir, mcmMetadataFile), raw); err != nil {
		_ = os.RemoveAll(dir)
		return err
	}
	if err := os.Rename(src, filepath.Join(dir, name)); err != nil {
		_ = os.RemoveAll(dir)
		return err
	}
	existing[bundleID] = dir
	return nil
}

var errLaunchIndex = errors.New("invalidate LaunchServices caches")

func clearLaunchServicesCaches(root string) error {
	guest, err := os.OpenRoot(root)
	if err != nil {
		return err
	}
	defer guest.Close()
	tree := guest.FS()
	for _, parent := range []string{
		"private/var/mobile/Containers/Data/InternalDaemon",
		"private/var/containers/Data/InternalDaemon",
		"private/var/containers/Data/System",
	} {
		dirs, err := fs.ReadDir(tree, parent)
		if err != nil && !os.IsNotExist(err) {
			return err
		}
		for _, dir := range dirs {
			if !dir.IsDir() {
				continue
			}
			cache := parent + "/" + dir.Name() + "/Library/Caches"
			files, err := fs.ReadDir(tree, cache)
			if err != nil && !os.IsNotExist(err) {
				return err
			}
			for _, file := range files {
				name := strings.TrimPrefix(file.Name(), "SystemDataOnly-")
				if !file.Type().IsRegular() || !strings.HasPrefix(name, "com.apple.LaunchServices-") ||
					!strings.HasSuffix(name, ".csstore") {
					continue
				}
				if err := guest.Remove(cache + "/" + file.Name()); err != nil && !os.IsNotExist(err) {
					return err
				}
			}
		}
	}
	return nil
}

// stageSystemApps moves removable system apps out of /private/var/staged_system_apps into
// bundle containers under /private/var/containers/Bundle/Application/<UUID>/ (matching how
// SystemAppMigrator installs them, but in O(1) via rename without copying ~1 GB through
// installd). Placing them in bundle containers instead of /Applications lets installd
// recognise them as removable system apps rather than built-in ones, so deleting them from
// the Home Screen destroys their containers, records SystemAppInstallState.plist, and
// persists across reboots (#403).
//
// Auto-removable wallpaper proxy apps in prunedPosterApps are moved aside into
// staged_system_apps/.pruned so PosterBoard does not spawn a boot-time extension burst.
// On roots staged by an older fwprep (which placed removable system apps in /Applications),
// placeholder-backed apps still in /Applications are migrated into bundle containers once
// and stale LaunchServices caches are cleared so lsd picks up their new container paths.
func stageSystemApps(root string) error {
	staged := filepath.Join(root, "private/var/staged_system_apps")
	pruned := filepath.Join(staged, ".pruned")
	apps := filepath.Join(root, "Applications")
	bundles := filepath.Join(root, "private/var/containers/Bundle/Application")
	placeholders := filepath.Join(root, "System/Library/AppPlaceholders")

	var existing map[string]string
	var indexErr error
	indexChecked := false
	stage := func(src string, replace bool) error {
		bundleID, err := appBundleID(src)
		if err != nil {
			return fmt.Errorf("read %s Info.plist: %w", filepath.Base(src), err)
		}
		if existing == nil {
			existing = existingBundleContainers(bundles)
		}
		var installed bool
		if dir, ok := existing[bundleID]; !replace && ok {
			installed, err = hasMatchingAppBundle(dir, bundleID)
			if err != nil {
				// Retry this app later without invalidating the index on every boot.
				fmt.Fprintf(os.Stderr, "fwprep: keeping %s: %v\n", src, err)
				return nil
			}
		}
		// Invalidate once before the first legacy path disappears. If blocked,
		// still check each remaining Info.plist but move no legacy bundles.
		if !replace && !indexChecked {
			if err := clearLaunchServicesCaches(root); err != nil {
				indexErr = fmt.Errorf("%w: %w", errLaunchIndex, err)
			}
			indexChecked = true
		}
		if indexErr != nil {
			return nil
		}
		if installed {
			return os.RemoveAll(src)
		}
		return stageIntoBundleContainer(src, bundles, bundleID, existing)
	}

	if entries, err := os.ReadDir(staged); err == nil {
		for _, e := range entries {
			if !strings.HasSuffix(e.Name(), ".app") {
				continue
			}
			src := filepath.Join(staged, e.Name())
			if prunedPosterApps[e.Name()] {
				if err := moveReplace(src, filepath.Join(pruned, e.Name())); err != nil {
					return err
				}
				continue
			}
			if err := stage(src, true); err != nil {
				return err
			}
		}
	} else if !os.IsNotExist(err) {
		return err
	}

	for name := range prunedPosterApps {
		src := filepath.Join(apps, name)
		if _, err := os.Lstat(src); err == nil {
			if err := moveReplace(src, filepath.Join(pruned, name)); err != nil {
				return err
			}
		}
	}

	if entries, err := os.ReadDir(placeholders); err == nil {
		for _, e := range entries {
			name := e.Name()
			if !strings.HasSuffix(name, ".app") || prunedPosterApps[name] {
				continue
			}
			src := filepath.Join(apps, name)
			if fi, err := os.Lstat(src); err != nil || !fi.IsDir() {
				continue
			}
			if err := stage(src, false); err != nil {
				return err
			}
		}
	} else if !os.IsNotExist(err) {
		return err
	}
	return indexErr
}

// markMigrated records the current firmware build as already migrated when no migration
// record exists yet. On a fresh install there is no prior user data to migrate; skipping
// DataMigrator avoids both SystemAppMigrator (the apps are already in /Applications) and
// SpringBoard.migrator's upfront snapshot rendering, while lsd builds its database and
// containermanagerd creates app containers on demand.
func markMigrated(root, v string) error {
	path := filepath.Join(v, "mobile/Library/Preferences/com.apple.migration.plist")
	if _, err := os.Lstat(path); err == nil {
		return nil
	}
	sysVer := filepath.Join(root, "System/Library/CoreServices/SystemVersion.plist")
	b, err := os.ReadFile(sysVer)
	if err != nil {
		return fmt.Errorf("read SystemVersion.plist: %w", err)
	}
	var sv struct {
		ProductBuildVersion string `plist:"ProductBuildVersion"`
	}
	if _, err := plist.Unmarshal(b, &sv); err != nil {
		return fmt.Errorf("parse SystemVersion.plist: %w", err)
	}
	if sv.ProductBuildVersion == "" {
		return fmt.Errorf("SystemVersion.plist: missing ProductBuildVersion")
	}
	build := sv.ProductBuildVersion
	return writePlist(path, map[string]any{
		"DMLastMigrationResults": map[string]any{
			"buildVersion": build,
			"success":      true,
		},
		"DMUserDataDisposition": map[string]any{
			"EraseIsRapidReturnToService": false,
			"SyntheticDidUpgrade":         false,
			"buildVersion":                build,
		},
		"LastSystemVersion": build,
	})
}

// makeDisk makes the disk. IOKit publishes the phone's storage (disk0, its APFS container
// disk0s1 and the volumes), and devfs has its nodes; what disk0s1 holds is the image
// disks/disk0s1 beside the root. Restore formats the container: here the firmware's own
// newfs_apfs does, once (an image that is there is kept). The files live in the host
// directory, not in the image: the image is what a raw read of the disk sees, which is what
// the boot-time fsck checks.
func makeDisk(root, ikernel string) error {
	disks := filepath.Join(filepath.Dir(root), "disks")
	image := filepath.Join(disks, "disk0s1")
	// An interrupted run can leave a full-size sparse image before newfs_apfs runs.
	if info, err := os.Lstat(image); err == nil {
		if !info.Mode().IsRegular() {
			return fmt.Errorf("%s is not a regular disk image", image)
		}
		if checkDiskHeader(image) == nil {
			return nil
		}
		if err := os.Remove(image); err != nil {
			return err
		}
	} else if !os.IsNotExist(err) {
		return err
	}
	if err := os.MkdirAll(disks, 0o755); err != nil {
		return err
	}
	f, err := os.Create(image)
	if err != nil {
		return err
	}
	err = f.Truncate(128 << 30) // sparse
	f.Close()
	if err != nil {
		os.Remove(image)
		return err
	}
	// A scratch directory of its own: a system booted on this root keeps its state in the
	// root's directory, and this run must not touch it.
	scratch := filepath.Join(filepath.Dir(root), "fwprep-scratch")
	os.RemoveAll(scratch)
	if err := os.MkdirAll(scratch, 0o755); err != nil {
		return err
	}
	cmd := exec.Command(ikernel, "--root", root, "--scratch", scratch, "--panel-port", "0",
		"/sbin/newfs_apfs", "-C", "-v", "System", "/dev/disk0s1")
	cmd.Dir = filepath.Dir(root)
	out, err := cmd.CombinedOutput()
	os.RemoveAll(scratch)
	if checkDiskHeader(image) != nil {
		os.Remove(image)
		return fmt.Errorf("newfs_apfs did not format disk0s1 (%v): %s", err, lastLines(out, 10))
	}
	return nil
}

func checkDiskHeader(image string) error {
	f, err := os.Open(image)
	if err != nil {
		return err
	}
	defer f.Close()
	var magic [4]byte
	if _, err := f.ReadAt(magic[:], 32); err != nil {
		return fmt.Errorf("reading APFS container magic: %w", err)
	}
	if string(magic[:]) != "NXSB" {
		return errors.New("missing APFS container magic (NXSB)")
	}
	return nil
}

// disableDaemons turns off daemons backed by hardware drivers or sockets that do not exist
// here (SEP FairPlay DRM, IOWatchdog, NVMe panic log, CoreDevice TCP pairing): leaving them
// enabled makes launchd hold their MachServices while respawning them every 10 s, stalling
// clients such as appstored (45 s SystemAppMigrator timeout) and generating crash loops
// during boot. Labels the system has disabled itself are kept.
func disableDaemons(dir string, watch bool) error { return disableDaemonsBut(dir, watch, nil) }

// disableDaemonsBut leaves enabled the jobs a package's IOKit service brings back
// (iokitsvc.go, restoredJobs).
func disableDaemonsBut(dir string, watch bool, restored map[string]bool) error {
	return disableSystemDaemons(dir, watch, false, false, restored)
}

func disableSystemDaemons(dir string, watch, tv, vision bool, restored map[string]bool) error {
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return err
	}
	path := filepath.Join(dir, "disabled.plist")
	disabled := map[string]any{}
	var old []byte
	if b, err := os.ReadFile(path); err == nil {
		old = b
		if _, err := plist.Unmarshal(b, &disabled); err != nil || disabled == nil {
			disabled = map[string]any{}
		}
	} else if !os.IsNotExist(err) {
		return err
	}
	// What an earlier prune disabled, back on; then this device's, which a watch keeps of them.
	for _, label := range launchdReenabledLabels {
		delete(disabled, label)
	}
	if vision {
		// Restore the buffer service on roots prepared by the first preview.
		delete(disabled, "com.apple.polarisd")
	}
	if watch {
		// Older watch roots disabled healthlited because it requires a
		// 125/3 Mach timebase. ikernel now scales host ticks to 24 MHz.
		delete(disabled, "com.apple.healthlited")
	}
	for _, label := range systemDisabledLabels(watch, tv, vision) {
		if restored[label] {
			delete(disabled, label)
			continue
		}
		disabled[label] = true
	}
	b, err := plist.MarshalIndent(disabled, plist.XMLFormat, "\t")
	if err != nil {
		return err
	}
	migrated := filepath.Join(dir, "disabled.migrated")
	// `fwprep job` runs before every boot: a current root is left as it is.
	if old != nil && bytes.Equal(old, b) {
		if _, err := os.Stat(migrated); err == nil {
			return nil
		}
	}
	if err := writeFileAtomic(path, b); err != nil {
		return err
	}
	return touch(migrated)
}

// touch makes an empty file where there is none, and gives it the time now.
func touch(path string) error {
	f, err := os.OpenFile(path, os.O_CREATE|os.O_WRONLY, 0o644)
	if err != nil {
		return err
	}
	f.Close()
	now := time.Now()
	return os.Chtimes(path, now, now)
}

// clearSetAside deletes what earlier boots left in dirs_cleaner. At every boot launchd has
// /usr/libexec/dirs_cleaner put new directories in the place of /tmp, /var/run, /var/mobile/tmp
// and /var/boot and move the old ones there; deleting them is left to CacheDelete's
// deleted_helper, when space runs short. A phone starts again every few weeks, iDroid's
// system whenever the app does, and each start added four directories that stayed. Only from
// before a boot: nothing in them is of use by then. What cannot be deleted is said on stderr and
// left for the next time: the system boots with it as well.
func clearSetAside(root string) {
	var errs []error
	for _, d := range []string{"private/var/dirs_cleaner", "private/var/mobile/dirs_cleaner"} {
		dir := filepath.Join(root, d)
		// A link is not followed: its target is a path of the guest's, not the host's.
		if st, err := os.Lstat(dir); err != nil || !st.IsDir() {
			continue
		}
		old, err := os.ReadDir(dir)
		if err != nil {
			errs = append(errs, err)
		}
		for _, e := range old {
			if err := os.RemoveAll(filepath.Join(dir, e.Name())); err != nil {
				errs = append(errs, err)
			}
		}
	}
	if err := errors.Join(errs...); err != nil {
		fmt.Fprintln(os.Stderr, "fwprep: dirs_cleaner not emptied:", err)
	}
}

const (
	springBoardManagedRelPath = "private/var/Managed Preferences/mobile/com.apple.springboard.plist"
	islandFillKey             = "SBAlwaysRenderSystemApertureFillOnGPU"
	disableHomeDoublePressKey = "SBDisableHomeButtonDoublePress"
)

var guestMetaXattrs = [...]string{"user.idroid.mode", "user.idroid.owner"}

func readGuestMetaXattrs(fd int) map[string][]byte {
	var saved map[string][]byte
	var buf [64]byte
	for _, name := range guestMetaXattrs {
		n, err := unix.Fgetxattr(fd, name, buf[:])
		if err != nil || n <= 0 {
			continue
		}
		if saved == nil {
			saved = make(map[string][]byte, len(guestMetaXattrs))
		}
		saved[name] = append([]byte(nil), buf[:n]...)
	}
	return saved
}

// syncSpringBoardIslandFill updates SBAlwaysRenderSystemApertureFillOnGPU for `fwprep job`.
func syncSpringBoardIslandFill(root string, fill bool) error {
	return syncSpringBoardManagedPrefs(root, false, false, &fill, false)
}

func boolPtr(b bool) *bool { return &b }

// syncSpringBoardManagedPrefs updates SpringBoard's managed preferences in place,
// preserving unrelated keys, plist format, host mode, and guest xattrs (user.idroid.mode,
// user.idroid.owner). With an explicit Lock Screen setting (data or job -lockscreen),
// SBDontLockEver tracks !lockscreen and we retire the legacy plain clock override.
// Island-only jobs recover SBDontLockEver for missing, empty or fill-only files left
// by an earlier build so existing app roots do not stay on the Lock Screen.
// When disableHomeDoublePress is true, SBDisableHomeButtonDoublePress is enabled so
// SpringBoard triggers single Home presses immediately instead of waiting 300 ms for a
// second press.
// Corrupt, symlinked, or non-dictionary files are left untouched and reported.
// A nil fill leaves the Dynamic Island key as it is, so changing only the
// lock-screen preference does not clear it.
func syncSpringBoardManagedPrefs(root string, setLockscreen, lockscreen bool, fill *bool, disableHomeDoublePress bool) error {
	path := filepath.Join(root, springBoardManagedRelPath)
	info, err := os.Lstat(path)
	if err != nil {
		if !os.IsNotExist(err) {
			return err
		}
		doc := map[string]any{}
		if setLockscreen {
			if !lockscreen {
				doc["SBDontLockEver"] = true
			}
		} else if fill != nil {
			doc["SBDontLockEver"] = true
		}
		if fill != nil && *fill {
			doc[islandFillKey] = true
		}
		if disableHomeDoublePress {
			doc[disableHomeDoublePressKey] = true
		}
		if len(doc) == 0 {
			return nil
		}
		if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
			return err
		}
		data, err := plist.Marshal(doc, plist.BinaryFormat)
		if err != nil {
			return err
		}
		return writeFileAtomicMode(path, data, 0o644)
	}
	if !info.Mode().IsRegular() {
		return fmt.Errorf("%s: not a regular file", springBoardManagedRelPath)
	}
	f, err := os.OpenFile(path, os.O_RDONLY|unix.O_NOFOLLOW, 0)
	if err != nil {
		return err
	}
	finfo, err := f.Stat()
	if err != nil {
		f.Close()
		return err
	}
	if !finfo.Mode().IsRegular() {
		f.Close()
		return fmt.Errorf("%s: not a regular file", springBoardManagedRelPath)
	}
	xattrs := readGuestMetaXattrs(int(f.Fd()))
	raw, err := io.ReadAll(f)
	f.Close()
	if err != nil {
		return err
	}
	var rootVal any
	format, err := plist.Unmarshal(raw, &rootVal)
	if err != nil {
		return fmt.Errorf("%s: %w", springBoardManagedRelPath, err)
	}
	doc, ok := rootVal.(map[string]any)
	if !ok {
		return fmt.Errorf("%s: not a dictionary", springBoardManagedRelPath)
	}
	_, hasFill := doc[islandFillKey]
	changed := false
	if setLockscreen {
		// Older roots forced plain digits even after the user chose a glass
		// clock. Retire that override when syncing the Lock Screen on upgrade.
		if plain, _ := doc["SBDisallowGlassTime"].(bool); plain {
			delete(doc, "SBDisallowGlassTime")
			changed = true
		}
		if lockscreen {
			if _, ok := doc["SBDontLockEver"]; ok {
				delete(doc, "SBDontLockEver")
				changed = true
			}
		} else if v, ok := doc["SBDontLockEver"].(bool); !ok || !v {
			doc["SBDontLockEver"] = true
			changed = true
		}
	} else if fill != nil && (len(doc) == 0 || (len(doc) == 1 && hasFill)) {
		// Earlier builds overwrote this plist with only SBAlwaysRenderSystemApertureFillOnGPU.
		doc["SBDontLockEver"] = true
		changed = true
	}
	if fill != nil && *fill {
		if v, ok := doc[islandFillKey].(bool); !ok || !v {
			doc[islandFillKey] = true
			changed = true
		}
	} else if fill != nil && hasFill {
		delete(doc, islandFillKey)
		changed = true
	}
	if disableHomeDoublePress {
		if v, ok := doc[disableHomeDoublePressKey].(bool); !ok || !v {
			doc[disableHomeDoublePressKey] = true
			changed = true
		}
	}
	if !changed {
		return nil
	}
	if len(doc) == 0 {
		if err := os.Remove(path); err != nil && !os.IsNotExist(err) {
			return err
		}
		return nil
	}
	if format != plist.BinaryFormat && format != plist.XMLFormat {
		format = plist.BinaryFormat
	}
	data, err := plist.Marshal(doc, format)
	if err != nil {
		return err
	}
	mode := finfo.Mode().Perm()
	if mode == 0 {
		mode = 0o644
	}
	return writeFileAtomicWithXattrs(path, data, mode, xattrs)
}

func dataCmd(args []string) error {
	fl := flag.NewFlagSet("data", flag.ExitOnError)
	root := fl.String("root", "", "the root")
	ikernel := fl.String("ikernel", "", "ikernel, which runs the firmware's newfs_apfs for the disk")
	lockscreen := fl.Bool("lockscreen", false, "keep the phone's lock screen")
	islandFill := fl.String("island-fill", "no", "yes, no, or keep: draw the idle Dynamic Island pill in SpringBoard")
	fl.Parse(args)
	if *root == "" || fl.NArg() != 0 {
		usage()
	}
	if *islandFill != "yes" && *islandFill != "no" && *islandFill != "keep" {
		usage()
	}
	if b, err := os.ReadFile(filepath.Join(*root, "System/Library/CoreServices/SystemVersion.plist")); err == nil &&
		bytes.Contains(b, []byte("macOS")) {
		if err := prepareMacOSData(*root); err != nil {
			return err
		}
		clearSetAside(*root)
		return nil
	}
	if *ikernel == "" {
		usage()
	}
	if err := prepareData(*root, *ikernel, *lockscreen, *islandFill); err != nil {
		return err
	}
	clearSetAside(*root)
	return nil
}

// ReplayKit otherwise asks for HEVC at the first sample, which the guest
// cannot encode (AVFoundation -11834). Its SDR H.264 writer is available.
// Keep explicit choices, and never make a bad override prevent a boot.
// ensureTVNoAutoSleep seeds SleepTimeoutInSeconds=-1 in com.apple.PineBoard.plist when the key
// is absent, preserving unrelated preferences, file permissions, guest metadata xattrs, and any
// explicit sleep timeout chosen in Settings. Leaves malformed or non-dictionary preference files
// untouched with a warning, skips HomeView (BreadBoard.app) roots, and rejects symlinks.
func ensureTVNoAutoSleep(root string) error {
	if _, err := os.Stat(filepath.Join(root, "System/Library/CoreServices/BreadBoard.app")); err == nil {
		return nil
	} else if !errors.Is(err, os.ErrNotExist) {
		return err
	}
	path := filepath.Join(root, "private/var/mobile/Library/Preferences/com.apple.PineBoard.plist")
	doc := map[string]any{}
	var info os.FileInfo
	var xattrs map[string][]byte
	linfo, lerr := os.Lstat(path)
	if lerr == nil {
		if linfo.Mode()&os.ModeSymlink != 0 {
			return fmt.Errorf("refusing symlink at %s", path)
		}
		f, err := os.Open(path)
		if err != nil {
			return err
		}
		info, err = f.Stat()
		if err != nil {
			f.Close()
			return err
		}
		xattrs = readGuestMetaXattrs(int(f.Fd()))
		raw, err := io.ReadAll(f)
		f.Close()
		if err != nil {
			return err
		}
		if _, err := plist.Unmarshal(raw, &doc); err != nil {
			fmt.Fprintf(os.Stderr, "fwprep: skipping malformed %s: %v\n", path, err)
			return nil
		}
		if doc == nil {
			fmt.Fprintf(os.Stderr, "fwprep: skipping non-dictionary %s\n", path)
			return nil
		}
		if _, exists := doc["SleepTimeoutInSeconds"]; exists {
			return nil
		}
	} else if !errors.Is(lerr, os.ErrNotExist) {
		return lerr
	}
	doc["SleepTimeoutInSeconds"] = -1
	data, err := plist.Marshal(doc, plist.BinaryFormat)
	if err != nil {
		return err
	}
	if info != nil {
		return writeFileAtomicWithXattrs(path, data, info.Mode().Perm(), xattrs)
	}
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		return err
	}
	return writeFileAtomic(path, data)
}

func seedScreenRecording(root string) {
	if err := seedRecordingCodec(root); err != nil {
		fmt.Fprintf(os.Stderr, "fwprep: cannot set the screen recording codec: %v\n", err)
	}
}

const replayKitFlags = "private/var/preferences/FeatureFlags/Domain/ReplayKit.plist"

func seedRecordingCodec(root string) error {
	guest, err := os.OpenRoot(root)
	if err != nil {
		return err
	}
	defer guest.Close()
	flags := map[string]any{}
	mode := os.FileMode(0644)
	var meta map[string][]byte
	info, err := guest.Lstat(replayKitFlags)
	if err == nil {
		if !info.Mode().IsRegular() {
			return fmt.Errorf("unexpected file type at %s", replayKitFlags)
		}
		mode = info.Mode().Perm()
		src, err := guest.OpenFile(replayKitFlags, os.O_RDONLY|unix.O_NOFOLLOW, 0)
		if err != nil {
			return err
		}
		b, err := io.ReadAll(src)
		meta = readGuestMetaXattrs(int(src.Fd()))
		src.Close()
		if err != nil {
			return err
		}
		var doc any
		if _, err := plist.Unmarshal(b, &doc); err != nil {
			return err
		}
		var ok bool
		flags, ok = doc.(map[string]any)
		if !ok || flags == nil {
			return fmt.Errorf("%s: expected a dictionary", replayKitFlags)
		}
		if _, ok := flags["recordingHEVC"]; ok {
			return nil
		}
	} else if !os.IsNotExist(err) {
		return err
	}
	flags["recordingHEVC"] = map[string]any{"Enabled": false}
	b, err := plist.Marshal(flags, plist.XMLFormat)
	if err != nil {
		return err
	}
	if err := guest.MkdirAll(filepath.Dir(replayKitFlags), 0755); err != nil {
		return err
	}
	id, err := randomUUID()
	if err != nil {
		return err
	}
	tmp := replayKitFlags + "." + id
	f, err := guest.OpenFile(tmp, os.O_CREATE|os.O_EXCL|os.O_WRONLY, mode)
	if err != nil {
		return err
	}
	defer guest.Remove(tmp)
	if err := f.Chmod(mode); err != nil {
		f.Close()
		return err
	}
	for name, value := range meta {
		if err := unix.Fsetxattr(int(f.Fd()), name, value, 0); err != nil {
			f.Close()
			return err
		}
	}
	_, writeErr := f.Write(b)
	if err := errors.Join(writeErr, f.Close()); err != nil {
		return err
	}
	return guest.Rename(tmp, replayKitFlags)
}

// seedWatchRestore finishes local setup on an unpaired watch. On Watch7,1
// (24S118), MTSystemStateListener reads the pairedsync progress even after
// Carousel has finished startup. With no restore from a paired phone it stays
// unready and MTTimerServer times out. Never replace an existing sync domain.
func seedWatchRestore(root string) error {
	if !isWatch(root) {
		return nil
	}
	dir := filepath.Join(root, "private/var/mobile/Library/Preferences")
	path := filepath.Join(dir, "com.apple.pairedsync.plist")
	if _, err := os.Lstat(path); !os.IsNotExist(err) {
		return err
	}
	var setup struct{ ForceNoBuddy, SetupDone bool }
	b, err := os.ReadFile(filepath.Join(dir, "com.apple.nanobuddy.plist"))
	if err != nil || len(b) == 0 {
		return nil
	}
	if _, err := plist.Unmarshal(b, &setup); err != nil || !setup.ForceNoBuddy || !setup.SetupDone {
		return nil
	}
	b, err = plist.Marshal(map[string]any{
		"PSYWatchSyncState": map[string]any{"version": 1, "syncProgressState": 3, "globalProgress": 1.0},
	}, plist.BinaryFormat)
	if err != nil {
		return err
	}
	return writeFileAtomic(path, b)
}

const tvAudioTuningsDir = "Library/Audio/Tunings"

// disableTVEnhanceDialogue removes board EnhanceDialogue DSP graphs on tvOS.
// On AppleTV14,1 (J255), VirtualAudio loads J255/EnhanceDialogue/enhance_dialogue.dspg
// (SoundIsolation -> vi-nnet-high-quality-voice.mil via BNNS) onto the real-time HDMI
// IO thread at playback start even when Enhance Dialogue is off. Without Apple's AMX
// coprocessor, BNNS CPU fallback takes ~18-27 ms per 21.3 ms IO cycle, causing ~20
// consecutive CoreAudio IO overloads and audible popping for the first ~2.3 s until
// AudioDSP auto-bypasses the graph. Without the graph directory, VirtualAudio skips
// the EnhanceDialogue chain cleanly.
func disableTVEnhanceDialogue(root string) error {
	if !isTV(root) {
		return nil
	}
	guest, err := os.OpenRoot(root)
	if err != nil {
		return err
	}
	defer guest.Close()
	info, err := guest.Lstat(tvAudioTuningsDir)
	if errors.Is(err, os.ErrNotExist) {
		return nil
	}
	if err != nil {
		return err
	}
	if !info.IsDir() {
		return nil
	}
	dir, err := guest.Open(tvAudioTuningsDir)
	if err != nil {
		return err
	}
	entries, err := dir.ReadDir(-1)
	dir.Close()
	if err != nil {
		return err
	}
	for _, entry := range entries {
		if !entry.IsDir() {
			continue
		}
		target := filepath.Join(tvAudioTuningsDir, entry.Name(), "EnhanceDialogue")
		ti, err := guest.Lstat(target)
		if errors.Is(err, os.ErrNotExist) {
			continue
		}
		if err != nil {
			return err
		}
		if ti.Mode()&os.ModeSymlink != 0 {
			return fmt.Errorf("unexpected symlink at %s", target)
		}
		if err := guest.RemoveAll(target); err != nil {
			return err
		}
	}
	return nil
}
