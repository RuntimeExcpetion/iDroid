// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"crypto/sha256"
	"debug/macho"
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"slices"

	"github.com/blacktop/go-plist"
)

// Only the N301AP customer System from this build has the display and input
// entry points in cache.go. The recovery image uses a different identity.
const visionCacheUUID = "d988ee54d97735d7b68a9a4ee133d0d0"

// RealityLauncher stores its user arrangement as JSON data inside a plist.
// A flat pointer can select icons and folders, but a horizontal pinch-flick
// on Home often selects an icon instead. Give a fresh 24N124 installation
// a single page, including Settings, with at most seven items per folder.
// Leave the user's entire preferences file alone on subsequent preparations.
func seedVisionHome(v string) error {
	path := filepath.Join(v, "mobile/Library/Preferences/com.apple.RealityLauncher.plist")
	if _, err := os.Lstat(path); !os.IsNotExist(err) {
		return err
	}
	type object = map[string]any
	app := func(name string) object {
		return object{"application": object{"_0": "com.apple." + name}}
	}
	id, err := randomUUID()
	if err != nil {
		return err
	}
	icons := []object{
		app("tv"), app("Music"), app("Mind"), app("RealityWidgets"),
		app("Preferences"), app("mobilesafari"), app("mobileslideshow"), app("SpatialGallery"), app("AppStore"),
		app("mobilenotes"),
	}
	for _, folder := range []struct {
		name string
		apps []string
	}{
		{"Tools", []string{"DocumentsApp", "mobilecal", "mobiletimer", "reminders", "shortcuts", "VoiceMemos", "Passwords"}},
		{"More", []string{"mobilemail", "MobileSMS", "Home", "Maps", "tips", "SiriApp"}},
		{"Media", []string{"iBooks", "news", "podcasts", "stocks", "freeform", "GenerativePlaygroundApp"}},
	} {
		fid, err := randomUUID()
		if err != nil {
			return err
		}
		pid, err := randomUUID()
		if err != nil {
			return err
		}
		var items []object
		for _, name := range folder.apps {
			items = append(items, app(name))
		}
		page := object{"id": pid, "elements": items}
		body := object{"id": fid, "name": folder.name, "pages": []object{page}}
		icons = append(icons, object{"folder": object{"_0": body}})
	}
	data, err := json.Marshal(object{"pages": []object{{"id": id, "elements": icons}}})
	if err != nil {
		return err
	}
	return writePlistIfMissing(path, object{"ApplicationArrangement": data})
}

// Complete the header of the small arm64e library built by build-apk.sh.
// LLVM 21's Mach-O linker writes CPU_SUBTYPE_ARM64_ALL even for -arch
// arm64e. Only accept our own arm64e compiler marker and the device ABI.
func finishVisionTiles(b []byte) error {
	f, err := macho.NewFile(bytes.NewReader(b))
	if err != nil {
		return err
	}
	abi := f.Section("__vision_abi")
	const arm64e = 0x80000002
	if f.Cpu != macho.CpuArm64 || f.Type != macho.TypeDylib || (f.SubCpu != 0 && f.SubCpu != arm64e) ||
		abi == nil || abi.Size != 4 || int(abi.Offset) > len(b)-4 || le.Uint32(b[abi.Offset:]) != arm64e {
		return fmt.Errorf("expected arm64e tile extension")
	}
	var sig []byte
	var platform uint32
	for _, load := range f.Loads {
		raw := load.Raw()
		if len(raw) < 16 {
			continue
		}
		switch le.Uint32(raw) {
		case lcBuildVersion:
			platform = le.Uint32(raw[8:])
		case lcCodeSignature:
			off, size := uint64(le.Uint32(raw[8:])), uint64(le.Uint32(raw[12:]))
			if off+size <= uint64(len(b)) {
				sig = b[off : off+size]
			}
		}
	}
	if platform != platformXROS || sig == nil {
		return fmt.Errorf("expected signed visionOS tile extension")
	}
	le.PutUint32(b[8:], arm64e)
	return resign(b, sig, 0, nil)
}

func checkVisionRoot(root string) error {
	b, err := os.ReadFile(filepath.Join(root, "System/Library/CoreServices/SystemVersion.plist"))
	if err != nil {
		return fmt.Errorf("visionOS SystemVersion: %w", err)
	}
	var sv struct{ ProductName, ProductBuildVersion string }
	if _, err := plist.Unmarshal(b, &sv); err != nil {
		return fmt.Errorf("visionOS SystemVersion: %w", err)
	}
	if sv.ProductName != "xrOS" || sv.ProductBuildVersion != visionBuild {
		return fmt.Errorf("need visionOS %s, found %q %q", visionBuild, sv.ProductName, sv.ProductBuildVersion)
	}
	f, err := os.Open(filepath.Join(root, iosCacheDir, "dyld_shared_cache_arm64e"))
	if err != nil {
		return fmt.Errorf("visionOS shared cache: %w", err)
	}
	defer f.Close()
	var id [16]byte
	if _, err := f.ReadAt(id[:], 0x58); err != nil {
		return fmt.Errorf("visionOS shared cache UUID: %w", err)
	}
	if fmt.Sprintf("%x", id) != visionCacheUUID {
		return fmt.Errorf("unexpected visionOS shared cache UUID %x", id)
	}
	return nil
}

// Preserve the firmware's startup and restart policy. The window server sets
// up an AudioSession from RealitySimulation. Both audiomxd and the experience
// manager wait for PolarisBufferService before that call can return.
func visionUIJob(label string) bool {
	switch label {
	case "com.apple.SurfBoard", "com.apple.backboardd", "com.apple.wakeboardd", "com.apple.polarisd":
		return true
	}
	return false
}

// These jobs expect the R1, physical tracking cameras, or other missing
// hardware. Keep the list local to visionOS, including in disabled.plist.
// Device-specific observations from Dennis Aleynikov, tiann/iDroid#3576.
var visionDisabledLabels = []string{
	callServicesLabel,
	"com.apple.realitycoprocessorloaderd",
	"com.apple.ve.cvcalibrationd",
	"com.apple.cvcalibrationd",
	"com.apple.cvcalibration_postfactoryfix",
	"com.apple.realitycamerad",
	"com.apple.realityenrolld",
	"com.apple.applevisioncamerad",
	"com.apple.personacamerad",
	"com.apple.applecamerad",
	"com.apple.appleh13camerad",
	"com.apple.cameracaptured",
	"com.apple.arkitd",
	"com.apple.arkitd_objecttracking",
	"com.apple.displaycompensationd",
	"com.apple.aned",
	"com.apple.uarphidd",
	"com.apple.makod",
	"com.apple.flickermodecontrolhost",
	"com.apple.healthlited",
	"com.apple.soundanalysisd",
}

func systemDisabledLabels(watch, tv, vision bool) []string {
	if tv {
		return slices.Concat(launchdDisabledLabels, []string{callServicesLabel})
	}
	if !vision {
		return disabledLabels(watch)
	}
	out := make([]string, 0, len(launchdDisabledLabels)+len(visionDisabledLabels))
	for _, label := range launchdDisabledLabels {
		if !visionUIJob(label) && !launchdCoreKeepLabels[label] {
			out = append(out, label)
		}
	}
	return append(out, visionDisabledLabels...)
}

func prepareVisionServices(root string) error {
	tmp := filepath.Join(root, "private/tmp")
	if err := os.MkdirAll(tmp, 0o755); err != nil {
		return err
	}
	if err := os.Chmod(tmp, os.ModeSticky|0o777); err != nil {
		return err
	}
	if err := prepareVisionCompositor(root); err != nil {
		return err
	}
	if err := pruneLaunchdCache(root); err != nil {
		return err
	}
	return disableSystemDaemons(filepath.Join(root, "private/var/db/com.apple.xpc.launchd"), false, false, true, nil)
}

// Wakeboard's V201 compositor targets a single IOMobileFramebuffer at 60 Hz.
// Dispatch the portable driver's shared events via their Objective-C methods
// and composite the selected layer's alpha. File offsets in the 24N124 main
// executable, independent of the shared cache. Verify ALL sites before writing.
// Adapted from Dennis Aleynikov, tiann/iDroid#3576 (GPL-3.0-or-later).
func prepareVisionCompositor(root string) error {
	path := filepath.Join(root, "usr/libexec/wakeboardd")
	st, err := os.Lstat(path)
	if err != nil {
		return err
	}
	if !st.Mode().IsRegular() {
		return fmt.Errorf("visionOS: expected regular file at %s", path)
	}
	b, err := os.ReadFile(path)
	if err != nil {
		return err
	}
	changed := false
	for _, p := range visionDisplayPatches {
		end := p.addr + uint64(len(p.words))*4
		if end < p.addr || end > uint64(len(b)) {
			return fmt.Errorf("visionOS compositor offset %#x is out of range", p.addr)
		}
		site := b[p.addr:end]
		same := true
		for i, w := range p.words {
			same = same && le.Uint32(site[4*i:]) == w
		}
		if same {
			continue
		}
		if fmt.Sprintf("%x", sha256.Sum256(site)) != p.sum {
			return fmt.Errorf("unexpected visionOS compositor at %#x for %s", p.addr, visionBuild)
		}
		for i, w := range p.words {
			le.PutUint32(site[4*i:], w)
		}
		changed = true
	}
	if !changed {
		return nil
	}
	return writeFileAtomicMode(path, b, st.Mode().Perm())
}
