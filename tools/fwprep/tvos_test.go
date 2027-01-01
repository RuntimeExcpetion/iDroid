// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"encoding/hex"
	"os"
	"path/filepath"
	"slices"
	"testing"
)

func TestTVRegistry(t *testing.T) {
	dt := &dtNode{props: []dtProp{{name: "name", value: []byte("device-tree")}, {name: "model", value: []byte("AppleTV14,1")}},
		children: []*dtNode{{props: []dtProp{{name: "name", value: []byte("arm-io")}},
			children: []*dtNode{{props: []dtProp{{name: "name", value: []byte("dispext0")}}}}}}}
	var frames, keys, pads, buttons int
	var visit func(*regNode)
	visit = func(n *regNode) {
		switch n.name {
		case "dispext0", "touchscreen":
			t.Errorf("unexpected %s", n.name)
		case "keyboard":
			keys++
			if v, _ := n.props.get("Built-In"); v != vBool(true) {
				t.Error("panel keyboard would be hidden as a hotplug slot")
			}
		case "touchpad":
			pads++
			if v, _ := n.props.get("PrimaryUsagePage"); v != vNum(0x0D) {
				t.Errorf("touchpad usage page = %v", v)
			}
			if v, _ := n.props.get("PrimaryUsage"); v != vNum(0x05) {
				t.Errorf("touchpad usage = %v", v)
			}
			if v, _ := n.props.get("DisplayIntegrated"); v != vBool(false) {
				t.Errorf("touchpad DisplayIntegrated = %v", v)
			}
			for key, want := range map[string]value{
				"Built-In":               vBool(false),
				"VendorID":               vNum(0x004C),
				"ProductID":              vNum(0x0314),
				"Transport":              vStr("BluetoothLowEnergy"),
				"PhysicalDeviceUniqueID": vStr("IDROID-SIRI-REMOTE-001"),
			} {
				if v, _ := n.props.get(key); v != want {
					t.Errorf("touchpad %s = %v, want %v", key, v, want)
				}
			}
		case "buttons":
			buttons++
			if v, _ := n.props.get("PrimaryUsagePage"); v != vNum(0x0C) {
				t.Errorf("buttons usage page = %v", v)
			}
			if v, _ := n.props.get("PrimaryUsage"); v != vNum(0x01) {
				t.Errorf("buttons usage = %v", v)
			}
			for key, want := range map[string]value{
				"Built-In":               vBool(false),
				"VendorID":               vNum(0x004C),
				"ProductID":              vNum(0x0314),
				"Transport":              vStr("BluetoothLowEnergy"),
				"PhysicalDeviceUniqueID": vStr("IDROID-SIRI-REMOTE-001"),
			} {
				if v, _ := n.props.get(key); v != want {
					t.Errorf("buttons %s = %v, want %v", key, v, want)
				}
			}
		}
		if n.class == "IOMobileFramebufferShim" {
			frames++
			if v, _ := n.props.get("AppleTV"); v != vBool(true) {
				t.Errorf("AppleTV = %v, want true", v)
			}
			if v, _ := n.props.get("IOMFBDisplayExternal"); v != vBool(true) {
				t.Errorf("IOMFBDisplayExternal = %v, want true", v)
			}
			if tr, _ := n.props.get("Transport"); tr == nil {
				t.Error("missing Transport dict")
			} else {
				if d, _ := tr.(vDict).get("Downstream"); d != vStr("HDMI") {
					t.Errorf("Transport.Downstream = %v", d)
				}
				if u, _ := tr.(vDict).get("Upstream"); u != vStr("HDMI") {
					t.Errorf("Transport.Upstream = %v", u)
				}
			}
			if colors, idx := n.props.get("ColorElements"); idx < 0 || len(colors.(vArray)) != 7 {
				t.Errorf("ColorElements = %v, want 7 SDR+HDR10 entries", colors)
			}
			modes, _ := n.props.get("TimingElements")
			if len(modes.(vArray)) != 1 {
				t.Errorf("TimingElements len = %d, want 1 active mode", len(modes.(vArray)))
			}
			timing := modes.(vArray)[0].(vDict)
			if cm, _ := timing.get("ColorModes"); len(cm.(vArray)) != 7 {
				t.Errorf("TimingElements[0].ColorModes len = %d, want 7", len(cm.(vArray)))
			} else if _, ok := cm.(vArray)[0].(vDict); !ok {
				t.Errorf("TimingElements[0].ColorModes[0] must be a ColorElement dict")
			}
			pref, _ := n.props.get("PreferredTimingElements")
			if len(pref.(vArray)) != 1 {
				t.Errorf("PreferredTimingElements len = %d, want 1", len(pref.(vArray)))
			}
			for axis, want := range map[string]vU32{"HorizontalAttributes": 3840, "VerticalAttributes": 2160} {
				attrs, _ := timing.get(axis)
				if v, _ := attrs.(vDict).get("Active"); v != want {
					t.Errorf("%s active = %v", axis, v)
				}
			}
		}
		for _, child := range n.children {
			visit(child)
		}
	}
	var avCtrl, avSvc, avVid int
	var checkAV func(*regNode)
	checkAV = func(n *regNode) {
		switch n.class {
		case "IOAVController":
			avCtrl++
		case "IOAVService":
			avSvc++
		case "IOAVVideoInterface":
			avVid++
		}
		for _, child := range n.children {
			checkAV(child)
		}
	}
	reg := buildRegistry(dt, false)
	visit(reg)
	checkAV(reg)
	if frames != 1 || keys != 1 || pads != 1 || buttons != 1 {
		t.Fatalf("got %d displays, %d keyboards, %d touchpads and %d buttons", frames, keys, pads, buttons)
	}
	if avCtrl != 1 || avSvc != 1 || avVid != 1 {
		t.Fatalf("got IOAV services ctrl=%d svc=%d vid=%d, want 1 each", avCtrl, avSvc, avVid)
	}
	if got := stampFor(dt); got != "tv-4\n" {
		t.Fatalf("AppleTV14,1 stamp = %q, want %q", got, "tv-4\n")
	}
}

func TestTVCacheSelection(t *testing.T) {
	dir := t.TempDir()
	old := activePatches
	defer func() { activePatches = old }()
	for _, id := range []string{phoneCacheUUID, "ea61f97a47773ae1b13f1679d66c1aba", "547d8c2fd4093c43925b559e06c4c148", padCacheUUID} {
		uuid, err := hex.DecodeString(id)
		if err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(dir, "dyld_shared_cache_arm64e"), append(make([]byte, 0x58), uuid...), 0600); err != nil {
			t.Fatal(err)
		}
		selectCodePatches(dir)
		if (len(activePatches) > 0) != (id == phoneCacheUUID || id == padCacheUUID) {
			t.Errorf("wrong patch selection for %s", id)
		}
	}
}

func TestTVStartup(t *testing.T) {
	for _, board := range []string{"PineBoard", "BreadBoard"} {
		for _, tv := range []bool{true, false} {
			job := map[string]any{"Label": "com.apple." + board, "RunAtLoad": true, "KeepAlive": true}
			jobs := map[string]any{board: job}
			pruneLaunchdDocWith(map[string]any{"LaunchDaemons": jobs}, false, false, tv)
			if _, ok := jobs[board]; !ok {
				t.Fatalf("removed %s", board)
			}
			for _, key := range []string{"RunAtLoad", "KeepAlive"} {
				if (job[key] == true) != tv {
					t.Errorf("%s tv=%t: %s=%v", board, tv, key, job[key])
				}
			}
		}
	}
}

func TestHomeViewRegistry(t *testing.T) {
	dt := &dtNode{props: []dtProp{{name: "name", value: []byte("device-tree")}, {name: "model", value: []byte("HomeAccessory17,1")}},
		children: []*dtNode{{props: []dtProp{{name: "name", value: []byte("arm-io")}},
			children: []*dtNode{{props: []dtProp{{name: "name", value: []byte("disp0")}}}}}}}
	var frames, touches, guests int
	var media, scheme bool
	var visit func(*regNode)
	visit = func(n *regNode) {
		switch n.name {
		case "Guest":
			guests++
			bsd, _ := n.props.get("BSD Name")
			role, _ := n.props.get("RoleValue")
			if n.class != "AppleAPFSVolume" || bsd != vStr("disk0s1s8") || role != vNum(2) {
				t.Errorf("wrong guest volume %s %v %v", n.class, bsd, role)
			}
		case "AppleAPFSContainer":
			scheme = slices.Equal(n.chain, []string{"AppleAPFSContainer", "AppleAPFSContainerScheme", "IOPartitionScheme",
				"IOStorage", "IOService", "IORegistryEntry", "OSObject"})
		case "Container":
			media = slices.Contains(n.chain, "AppleAPFSMedia")
		case "keyboard":
			t.Error("unexpected TV remote keyboard")
		case "touchscreen":
			touches++
		}
		if n.class == "IOAVController" || n.class == "IOAVService" || n.class == "IOAVVideoInterface" {
			t.Errorf("unexpected Apple TV HDMI service %s on HomeView", n.class)
		}
		if n.class == "AppleM2ScalerCSCDriver" {
			if caps, _ := n.props.get("IOSurfaceAcceleratorCapabilitiesDict"); caps != nil {
				if hv, j := caps.(vDict).get("IOSurfaceAcceleratorCapabilitiesHDR"); j >= 0 && hv == vBool(true) {
					t.Error("unexpected HDR scaler capability on HomeView")
				}
			}
		}
		if n.class == "IOMobileFramebufferShim" {
			frames++
			if v, _ := n.props.get("AppleTV"); v == vBool(true) {
				t.Error("unexpected AppleTV flag on HomeView framebuffer")
			}
			if v, _ := n.props.get("IOMFBDisplayExternal"); v == vBool(true) {
				t.Error("unexpected IOMFBDisplayExternal=true on HomeView framebuffer")
			}
			if colors, idx := n.props.get("ColorElements"); idx >= 0 && len(colors.(vArray)) > 1 {
				t.Errorf("HomeView got %d ColorElements, want <= 1", len(colors.(vArray)))
			}
		}
		for _, child := range n.children {
			visit(child)
		}
	}
	visit(buildRegistry(dt, false))
	if guests != 1 || !media || !scheme {
		t.Errorf("guest volumes=%d media=%t scheme=%t", guests, media, scheme)
	}
	if frames != 1 || touches != 1 {
		t.Fatalf("got %d displays and %d touchscreens", frames, touches)
	}
	if p := panels["HomeAccessory17,1"]; p[0] != 1088 || p[1] != 1088 {
		t.Errorf("panel = %v", p)
	}
	if got := stampFor(dt); got != "homeview-3\n" {
		t.Fatalf("HomeAccessory17,1 stamp = %q, want %q", got, "homeview-3\n")
	}
}

func TestTVInstallerJob(t *testing.T) {
	root := t.TempDir()
	svDir := filepath.Join(root, "System/Library/CoreServices")
	xpcDir := filepath.Join(root, "System/Library/xpc")
	if err := os.MkdirAll(svDir, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(xpcDir, 0o755); err != nil {
		t.Fatal(err)
	}
	sv := "<?xml version=\"1.0\" encoding=\"UTF-8\"?><plist version=\"1.0\"><dict><key>ProductName</key><string>Apple TVOS</string></dict></plist>"
	if err := os.WriteFile(filepath.Join(svDir, "SystemVersion.plist"), []byte(sv), 0o644); err != nil {
		t.Fatal(err)
	}
	lds := map[string]any{}
	if ownJobs(root, lds) {
		t.Fatal("tvOS root without idroid-installd should not add installer job")
	}
	if _, ok := lds[installerJobKey]; ok {
		t.Fatal("unexpected installer job without binary")
	}
	bin := filepath.Join(root, "usr/libexec/idroid-installd")
	if err := os.MkdirAll(filepath.Dir(bin), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(bin, []byte("stub"), 0o755); err != nil {
		t.Fatal(err)
	}
	if !ownJobs(root, lds) {
		t.Fatal("tvOS root with idroid-installd should add installer job")
	}
	if _, ok := lds[installerJobKey]; !ok {
		t.Fatal("installer job missing when binary exists")
	}
	if ownJobs(root, lds) {
		t.Fatal("second ownJobs call should be a no-op")
	}
	// Staging idroid-dns hands com.apple.dnssd.service from mDNSResponder to dev.idroid.dns.
	mdnsServices := map[string]any{"com.apple.dnssd.service": true, "com.apple.mDNSResponder.control": true}
	lds[mdnsJobKey] = map[string]any{"Label": "com.apple.mDNSResponder", "MachServices": mdnsServices}
	dnsBin := filepath.Join(root, "usr/libexec/idroid-dns")
	if err := os.WriteFile(dnsBin, []byte("stub"), 0o755); err != nil {
		t.Fatal(err)
	}
	if !ownJobs(root, lds) {
		t.Fatal("tvOS root with idroid-dns should add dns job")
	}
	if _, ok := lds[dnsJobKey]; !ok {
		t.Fatal("dns job missing when idroid-dns exists")
	}
	if mdnsServices["com.apple.dnssd.service"] != nil {
		t.Fatal("mDNSResponder still owns com.apple.dnssd.service")
	}
	// Staging unified idroid-daemon replaces legacy jobs and keeps com.apple.dnssd.service.
	daemonBin := filepath.Join(root, "usr/libexec/idroid-daemon")
	if err := os.WriteFile(daemonBin, []byte("stub"), 0o755); err != nil {
		t.Fatal(err)
	}
	if !ownJobs(root, lds) {
		t.Fatal("tvOS root with idroid-daemon should replace legacy jobs")
	}
	job, ok := lds[daemonJobKey].(map[string]any)
	if !ok {
		t.Fatal("unified daemon job missing when idroid-daemon exists")
	}
	if job["UserName"] != "root" {
		t.Fatalf("daemon UserName = %v, want root", job["UserName"])
	}
	if _, ok := lds[installerJobKey]; ok {
		t.Fatal("legacy installer job not removed after idroid-daemon staged")
	}
	if _, ok := lds[dnsJobKey]; ok {
		t.Fatal("legacy dns job not removed after idroid-daemon staged")
	}
	if ownJobs(root, lds) {
		t.Fatal("second ownJobs call with idroid-daemon should be a no-op")
	}
}

func TestDisableTVEnhanceDialogue(t *testing.T) {
	writeSysVer := func(root, product string) {
		t.Helper()
		p := filepath.Join(root, "System/Library/CoreServices/SystemVersion.plist")
		if err := os.MkdirAll(filepath.Dir(p), 0o755); err != nil {
			t.Fatal(err)
		}
		body := `<?xml version="1.0" encoding="UTF-8"?><plist version="1.0"><dict><key>ProductName</key><string>` + product + `</string></dict></plist>`
		if err := os.WriteFile(p, []byte(body), 0o644); err != nil {
			t.Fatal(err)
		}
	}

	t.Run("removes board EnhanceDialogue on tvOS and keeps sibling tunings", func(t *testing.T) {
		root := t.TempDir()
		writeSysVer(root, "Apple TVOS")
		edFile := filepath.Join(root, "Library/Audio/Tunings/J255/EnhanceDialogue/enhance_dialogue.dspg")
		admFile := filepath.Join(root, "Library/Audio/Tunings/J255/ADM/config.plist")
		for _, f := range []string{edFile, admFile} {
			if err := os.MkdirAll(filepath.Dir(f), 0o755); err != nil {
				t.Fatal(err)
			}
			if err := os.WriteFile(f, []byte("test"), 0o644); err != nil {
				t.Fatal(err)
			}
		}

		if err := disableTVEnhanceDialogue(root); err != nil {
			t.Fatalf("disableTVEnhanceDialogue: %v", err)
		}
		if _, err := os.Lstat(filepath.Dir(edFile)); !os.IsNotExist(err) {
			t.Fatalf("EnhanceDialogue still present: %v", err)
		}
		if _, err := os.Stat(admFile); err != nil {
			t.Fatalf("sibling tuning removed: %v", err)
		}
		// Idempotent on subsequent boots.
		if err := disableTVEnhanceDialogue(root); err != nil {
			t.Fatalf("second disableTVEnhanceDialogue: %v", err)
		}
	})

	t.Run("no-op on non-tvOS roots", func(t *testing.T) {
		root := t.TempDir()
		writeSysVer(root, "iPhone OS")
		edFile := filepath.Join(root, "Library/Audio/Tunings/Generic/EnhanceDialogue/enhance_dialogue.dspg")
		if err := os.MkdirAll(filepath.Dir(edFile), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(edFile, []byte("test"), 0o644); err != nil {
			t.Fatal(err)
		}

		if err := disableTVEnhanceDialogue(root); err != nil {
			t.Fatalf("disableTVEnhanceDialogue: %v", err)
		}
		if _, err := os.Stat(edFile); err != nil {
			t.Fatalf("iPhone EnhanceDialogue should not be removed: %v", err)
		}
	})

	t.Run("rejects symlinked EnhanceDialogue directory", func(t *testing.T) {
		root := t.TempDir()
		outside := t.TempDir()
		victim := filepath.Join(outside, "keep.txt")
		if err := os.WriteFile(victim, []byte("keep"), 0o644); err != nil {
			t.Fatal(err)
		}
		writeSysVer(root, "Apple TVOS")
		boardDir := filepath.Join(root, "Library/Audio/Tunings/J255")
		if err := os.MkdirAll(boardDir, 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.Symlink(outside, filepath.Join(boardDir, "EnhanceDialogue")); err != nil {
			t.Fatal(err)
		}

		if err := disableTVEnhanceDialogue(root); err == nil {
			t.Fatal("expected symlink error")
		}
		if _, err := os.Stat(victim); err != nil {
			t.Fatalf("outside file was touched: %v", err)
		}
	})
}
