// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"crypto/sha256"
	"debug/macho"
	"encoding/hex"
	"encoding/json"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"testing"

	"github.com/blacktop/go-plist"
)

func TestVisionHome(t *testing.T) {
	v := t.TempDir()
	dir := filepath.Join(v, "mobile/Library/Preferences")
	if err := os.MkdirAll(dir, 0o755); err != nil {
		t.Fatal(err)
	}
	path := filepath.Join(dir, "com.apple.RealityLauncher.plist")
	if err := seedVisionHome(v); err != nil {
		t.Fatal(err)
	}
	b, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	var prefs struct{ ApplicationArrangement []byte }
	if _, err := plist.Unmarshal(b, &prefs); err != nil {
		t.Fatal(err)
	}
	var home struct {
		Pages []struct {
			Elements []struct {
				Application map[string]string
				Folder      map[string]struct {
					Pages []struct {
						Elements []struct{ Application map[string]string }
					}
				}
			}
		}
	}
	if err := json.Unmarshal(prefs.ApplicationArrangement, &home); err != nil {
		t.Fatal(err)
	}
	if len(home.Pages) != 1 || len(home.Pages[0].Elements) > 13 {
		t.Fatal("Home requires paging")
	}
	seen := map[string]bool{}
	check := func(id string) {
		if !strings.HasPrefix(id, "com.apple.") || seen[id] {
			t.Fatalf("missing or repeated app %q", id)
		}
		seen[id] = true
	}
	for _, icon := range home.Pages[0].Elements {
		if icon.Application != nil {
			check(icon.Application["_0"])
			continue
		}
		pages := icon.Folder["_0"].Pages
		if len(pages) != 1 || len(pages[0].Elements) > 7 {
			t.Fatal("folder requires paging")
		}
		for _, item := range pages[0].Elements {
			check(item.Application["_0"])
		}
	}
	if len(seen) != 29 || !seen["com.apple.Preferences"] {
		t.Fatal("incomplete Home")
	}
	custom := []byte("user preferences")
	if err := os.WriteFile(path, custom, 0o644); err != nil {
		t.Fatal(err)
	}
	if err := seedVisionHome(v); err != nil {
		t.Fatal(err)
	}
	if after, err := os.ReadFile(path); err != nil || !bytes.Equal(after, custom) {
		t.Fatal("overwrote existing preferences")
	}
}

func TestVisionRoot(t *testing.T) {
	root := t.TempDir()
	cache := filepath.Join(root, iosCacheDir, "dyld_shared_cache_arm64e")
	sv := filepath.Join(root, "System/Library/CoreServices/SystemVersion.plist")
	for _, name := range []string{cache, sv} {
		if err := os.MkdirAll(filepath.Dir(name), 0o755); err != nil {
			t.Fatal(err)
		}
	}
	put := func(product, build string) {
		t.Helper()
		if err := writePlist(sv, map[string]any{"ProductName": product, "ProductBuildVersion": build}); err != nil {
			t.Fatal(err)
		}
	}
	put("xrOS", visionBuild)
	if err := checkVisionRoot(root); err == nil {
		t.Fatal("accepted missing cache")
	}
	if err := os.WriteFile(cache, make([]byte, 0x68), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := checkVisionRoot(root); err == nil {
		t.Fatal("accepted foreign cache")
	}
	id, err := hex.DecodeString(visionCacheUUID)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(cache, append(make([]byte, 0x58), id...), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := checkVisionRoot(root); err != nil {
		t.Fatal(err)
	}
	put("xrOS", "24N000")
	if err := jobCmd([]string{"-vision", "-root", root}); err == nil || !strings.Contains(err.Error(), visionBuild) {
		t.Fatalf("unrecognized build should be refused before updating the root: %v", err)
	}
	put("iPhone OS", visionBuild)
	if err := jobCmd([]string{"-vision", "-root", root}); err == nil {
		t.Fatal("accepted wrong platform")
	}
}

func TestVisionRegistry(t *testing.T) {
	prop := func(key, value string) dtProp { return dtProp{name: key, value: []byte(value + "\x00")} }
	dt := &dtNode{props: []dtProp{prop("model", visionDevice), prop("compatible", "N301AP"), prop("target-type", "N301")},
		children: []*dtNode{{props: []dtProp{prop("name", "arm-io")}}, {props: []dtProp{prop("name", "chosen")}}}}
	dir := t.TempDir()
	if err := writeIdentity(dir, dt); err != nil {
		t.Fatal(err)
	}
	identity, err := os.ReadFile(filepath.Join(dir, "identity"))
	if err != nil {
		t.Fatal(err)
	}
	for _, want := range []string{"machine=RealityDevice14,1", "board=N301AP", "panel_width=1920",
		"panel_height=1080", "panel_ppi=264"} {
		if !strings.Contains(string(identity), want+"\n") {
			t.Errorf("missing identity property %q", want)
		}
	}
	counts := map[string]int{}
	var visit func(*regNode)
	visit = func(n *regNode) {
		counts[n.class+"/"+n.name]++
		if n.class == "IOHIDEventDriver" && n.name == "keyboard" {
			for key, want := range map[string]vBool{"Built-In": false, "KeyboardEnabled": false, "KeyboardEnabledByEvent": true} {
				if got, _ := n.props.get(key); got != want {
					t.Errorf("keyboard/%s = %v, want %v for the virtual keyboard", key, got, want)
				}
			}
		}
		if n.name == "disp0-service" {
			if role, _ := n.props.get("role"); role != vStr("bora-dcps") || n.planes&1 == 0 {
				t.Errorf("display endpoint is not matchable by CoreBrightness")
			}
		}
		if n.name == "chosen" {
			for key, want := range map[string]uint32{"display-scale": 2, "board-id": 0x42, "chip-id": 0x8112} {
				got, _ := n.props.get(key)
				if !bytes.Equal(serializeRegistry(got), serializeRegistry(vData(u32(want)))) {
					t.Errorf("bad chosen/%s: %v", key, got)
				}
			}
			if _, i := n.props.get("certificate-production-status"); i >= 0 {
				t.Error("inherited phone-specific boot properties")
			}
		}
		for _, child := range n.children {
			visit(child)
		}
	}
	visit(buildRegistry(dt, false))
	for _, want := range []string{"IOMobileFramebufferShim/disp0", "AFKEndpointInterface/disp0-service", "IOHIDEventDriver/touchscreen",
		"IOHIDEventDriver/buttons", "IOHIDEventDriver/keyboard", "IOHIDEventDriver/pointer"} {
		if counts[want] != 1 {
			t.Errorf("%s: got %d services", want, counts[want])
		}
	}
	if counts["IOHIDEventDriver/stylus"] > 0 {
		t.Fatal("unexpected Pencil on virtual headset")
	}
}

func TestVisionJobs(t *testing.T) {
	ui := []string{"com.apple.SurfBoard", "com.apple.backboardd", "com.apple.wakeboardd", "com.apple.polarisd"}
	missing := "com.apple.realitycoprocessorloaderd"
	jobs := map[string]any{}
	for _, label := range append(ui, missing) {
		jobs[label] = map[string]any{"Label": label, "KeepAlive": true, "RunAtLoad": true}
	}
	pruneSystemJobs(map[string]any{"LaunchDaemons": jobs}, false, false, false, true)
	for _, label := range ui {
		job, ok := jobs[label].(map[string]any)
		if !ok || job["KeepAlive"] != true || job["RunAtLoad"] != true || slices.Contains(systemDisabledLabels(false, false, true), label) {
			t.Errorf("missing startup policy for %s", label)
		}
	}
	if _, ok := jobs[missing]; ok || slices.Contains(disabledLabels(true), missing) || slices.Contains(disabledLabels(false), missing) {
		t.Fatal("hardware jobs must be scoped to visionOS")
	}
}

func TestVisionGraphics(t *testing.T) {
	from, to := t.TempDir(), t.TempDir()
	info := []byte("<plist><string>iPhoneOS</string></plist>")
	signed := signedMachO(platformIOS, info)
	if err := os.Mkdir(filepath.Join(from, "vision"), 0o755); err != nil {
		t.Fatal(err)
	}
	tiles := signedMachO(platformXROS, nil)
	le.PutUint32(tiles[8:], 0)
	le.PutUint32(tiles[12:], uint32(macho.TypeDylib))
	le.PutUint32(tiles[16:], 3)
	le.PutUint32(tiles[20:], 40+152)
	seg := tiles[72:]
	le.PutUint32(seg, uint32(macho.LoadCmdSegment64))
	le.PutUint32(seg[4:], 152)
	le.PutUint32(seg[64:], 1)
	copy(seg[72:], "__vision_abi")
	le.PutUint64(seg[72+40:], 4)
	le.PutUint32(seg[72+48:], 256)
	if finishVisionTiles(tiles) == nil {
		t.Fatal("accepted an extension without the arm64e marker")
	}
	le.PutUint32(tiles[256:], 0x80000002)
	for name, b := range map[string][]byte{"Info.plist": info, "reims-graphics": signed, "vision/tiles.dylib": tiles} {
		if err := os.WriteFile(filepath.Join(from, name), b, 0o600); err != nil {
			t.Fatal(err)
		}
	}
	for i := 0; i < 2; i++ {
		if err := visionGraphics(from, to); err != nil {
			t.Fatal(err)
		}
	}
	b, err := os.ReadFile(filepath.Join(to, "reims-graphics"))
	want := signedMachO(platformXROS, []byte("<plist><string>XROS</string></plist>"))
	if err != nil {
		t.Fatal(err)
	}
	m, err := macho.NewFile(bytes.NewReader(b))
	if err != nil {
		t.Fatal(err)
	}
	deps, err := m.ImportedLibraries()
	if err != nil || !slices.Equal(deps, []string{"@loader_path/vision/tiles.dylib"}) {
		t.Errorf("visionOS client dependencies: %v (%v)", deps, err)
	}
	page := sha256.Sum256(b[:4096])
	slot := 8192 + 28 + 44 + 2*32
	if le.Uint32(b[40:]) != platformXROS || !bytes.Equal(page[:], b[slot:slot+32]) || !bytes.Equal(b[4096:slot], want[4096:slot]) {
		t.Errorf("visionOS Metal client or Info.plist hash mismatch: %v", err)
	}
	if b, err := os.ReadFile(filepath.Join(from, "reims-graphics")); err != nil || !bytes.Equal(b, signed) {
		t.Fatal("source client was modified")
	}
	ext, err := os.ReadFile(filepath.Join(to, "vision/tiles.dylib"))
	if err != nil || le.Uint32(ext[8:]) != 0x80000002 {
		t.Fatalf("tile extension subtype: %v", err)
	}
	page = sha256.Sum256(ext[:4096])
	if !bytes.Equal(page[:], ext[slot:slot+32]) {
		t.Error("tile extension page hash mismatch")
	}
}
