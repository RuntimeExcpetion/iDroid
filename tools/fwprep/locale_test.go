// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"encoding/json"
	"os"
	"path/filepath"
	"testing"

	"github.com/blacktop/go-plist"
)

func readDict(t *testing.T, path string) map[string]any {
	t.Helper()
	raw, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	doc := map[string]any{}
	if _, err := plist.Unmarshal(raw, &doc); err != nil {
		t.Fatal(err)
	}
	return doc
}

func TestApplyLocale(t *testing.T) {
	root := t.TempDir()
	prefs := filepath.Join(root, "private/var/mobile/Library/Preferences")
	global := filepath.Join(prefs, ".GlobalPreferences.plist")
	if err := os.MkdirAll(prefs, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := writePlist(global, map[string]any{"Other": "kept"}); err != nil {
		t.Fatal(err)
	}
	want := localeSettings{Locale: "en_US", Languages: []string{"en-US", "de-DE"}, Hour24: "yes", Dark: "yes",
		TextSize: "UICTContentSizeCategoryXL", ReduceMotion: "yes", BoldText: "no",
		// Distinct Android locales (e.g. de-DE and de-DE-u-nu-latn) can request the same keyboard.
		Keyboards: []string{"en_US", "de_DE", "de_DE"}}
	if err := applyLocale(root, want); err != nil {
		t.Fatal(err)
	}
	doc := readDict(t, global)
	langs, _ := doc["AppleLanguages"].([]any)
	if doc["Other"] != "kept" || doc["AppleLocale"] != "en_US" || len(langs) != 2 || langs[1] != "de-DE" ||
		doc["AppleICUForce24HourTime"] != true || doc["AppleICUForce12HourTime"] != false {
		t.Fatalf("global preferences %#v", doc)
	}
	style := readDict(t, filepath.Join(prefs, "com.apple.uikitservices.userInterfaceStyleMode.plist"))
	if v, ok := style["UserInterfaceStyleMode"].(uint64); !ok || v != 2 {
		t.Fatalf("style %#v", style)
	}
	if kbs, _ := readDict(t, global)["AppleKeyboards"].([]any); len(kbs) != 3 || kbs[0] != "en_US" || kbs[1] != "emoji@sw=Emoji" || kbs[2] != "de_DE" {
		t.Fatalf("keyboards %#v", kbs)
	}
	if ui := readDict(t, filepath.Join(prefs, "com.apple.UIKit.plist")); ui["UIPreferredContentSizeCategoryName"] != "UICTContentSizeCategoryXL" {
		t.Fatalf("text size %#v", ui)
	}
	if ax := readDict(t, filepath.Join(prefs, "com.apple.Accessibility.plist")); ax["ReduceMotionEnabled"] != true ||
		ax["EnhancedTextLegibilityEnabled"] != false {
		t.Fatalf("accessibility %#v", ax)
	}

	// A change made in iOS stays while Android's settings are the same.
	if err := writePlist(global, map[string]any{"AppleLocale": "fr_FR"}); err != nil {
		t.Fatal(err)
	}
	if err := applyLocale(root, want); err != nil {
		t.Fatal(err)
	}
	if doc := readDict(t, global); doc["AppleLocale"] != "fr_FR" {
		t.Fatalf("iOS's choice overwritten: %#v", doc)
	}
	// Android's change is written.
	want.Locale = "de_DE"
	if err := applyLocale(root, want); err != nil {
		t.Fatal(err)
	}
	if doc := readDict(t, global); doc["AppleLocale"] != "de_DE" {
		t.Fatalf("Android's change not written: %#v", doc)
	}
}

func TestApplyLocaleRejects(t *testing.T) {
	for _, s := range []localeSettings{{Locale: "en US"},
		{Languages: []string{"en-US", "x;y"}}, {Hour24: "maybe"}, {Dark: "sometimes"}, {Hour24: "auto"}, {TextSize: "huge"}, {BoldText: "1"}, {Keyboards: []string{"de-DE"}}} {
		if err := applyLocale(t.TempDir(), s); err == nil {
			t.Errorf("%#v accepted", s)
		}
	}
}

// A run that names only some settings keeps the others' stamp: a choice made in iOS
// afterwards stays when the next run names them again with Android's unchanged values.
func TestApplyLocalePartialKeepsStamp(t *testing.T) {
	root := t.TempDir()
	prefs := filepath.Join(root, "private/var/mobile/Library/Preferences")
	style := filepath.Join(prefs, "com.apple.uikitservices.userInterfaceStyleMode.plist")
	if err := applyLocale(root, localeSettings{Dark: "yes"}); err != nil {
		t.Fatal(err)
	}
	if err := writePlist(style, map[string]any{"UserInterfaceStyleMode": 1}); err != nil { // light, chosen in iOS
		t.Fatal(err)
	}
	if err := applyLocale(root, localeSettings{Locale: "de_DE"}); err != nil {
		t.Fatal(err)
	}
	if err := applyLocale(root, localeSettings{Locale: "de_DE", Dark: "yes"}); err != nil {
		t.Fatal(err)
	}
	if v, ok := readDict(t, style)["UserInterfaceStyleMode"].(uint64); !ok || v != 1 {
		t.Fatalf("iOS's appearance overwritten: %#v", v)
	}
}

// Android's appearance on a schedule is iOS's Automatic: written once, over a fixed light or
// dark, and an Automatic iOS already has (with its own schedule) is kept.
func TestApplyLocaleDarkAuto(t *testing.T) {
	mode := func(t *testing.T, style string) uint64 {
		t.Helper()
		v, _ := readDict(t, style)["UserInterfaceStyleMode"].(uint64)
		return v
	}
	root := t.TempDir()
	style := filepath.Join(root, "private/var/mobile/Library/Preferences/com.apple.uikitservices.userInterfaceStyleMode.plist")
	if err := applyLocale(root, localeSettings{Dark: "auto"}); err != nil {
		t.Fatal(err)
	}
	if v := mode(t, style); v != 100 {
		t.Fatalf("no preference: %d", v)
	}

	// Fixed dark from an earlier Android, Automatic chosen before it: Automatic again, as chosen.
	root = t.TempDir()
	style = filepath.Join(root, "private/var/mobile/Library/Preferences/com.apple.uikitservices.userInterfaceStyleMode.plist")
	if err := applyLocale(root, localeSettings{Dark: "yes"}); err != nil {
		t.Fatal(err)
	}
	if err := writePlist(style, map[string]any{"UserInterfaceStyleMode": 2, "MostRecentAutomaticMode": 102}); err != nil {
		t.Fatal(err)
	}
	if err := applyLocale(root, localeSettings{Dark: "auto"}); err != nil {
		t.Fatal(err)
	}
	if v := mode(t, style); v != 102 {
		t.Fatalf("over fixed dark: %d", v)
	}
	// Written once: light chosen in iOS afterwards stays while Android stays on its schedule.
	if err := writePlist(style, map[string]any{"UserInterfaceStyleMode": 1, "MostRecentAutomaticMode": 102}); err != nil {
		t.Fatal(err)
	}
	if err := applyLocale(root, localeSettings{Dark: "auto"}); err != nil {
		t.Fatal(err)
	}
	if v := mode(t, style); v != 1 {
		t.Fatalf("iOS's light overwritten: %d", v)
	}

	// An Automatic already in iOS is left as it is.
	root = t.TempDir()
	style = filepath.Join(root, "private/var/mobile/Library/Preferences/com.apple.uikitservices.userInterfaceStyleMode.plist")
	if err := applyLocale(root, localeSettings{Dark: "no"}); err != nil {
		t.Fatal(err)
	}
	if err := writePlist(style, map[string]any{"UserInterfaceStyleMode": 101, "MostRecentAutomaticMode": 100}); err != nil {
		t.Fatal(err)
	}
	if err := applyLocale(root, localeSettings{Dark: "auto"}); err != nil {
		t.Fatal(err)
	}
	if v := mode(t, style); v != 101 {
		t.Fatalf("iOS's Automatic overwritten: %d", v)
	}
}

// A preference file that cannot be read as a dictionary is left as it is.
func TestApplyLocaleUndecodableKept(t *testing.T) {
	root := t.TempDir()
	prefs := filepath.Join(root, "private/var/mobile/Library/Preferences")
	if err := os.MkdirAll(prefs, 0o755); err != nil {
		t.Fatal(err)
	}
	global := filepath.Join(prefs, ".GlobalPreferences.plist")
	bad := []byte("bplist00 not really")
	if err := os.WriteFile(global, bad, 0o644); err != nil {
		t.Fatal(err)
	}
	if err := applyLocale(root, localeSettings{Locale: "en_US"}); err == nil {
		t.Error("an undecodable file was taken")
	}
	if raw, _ := os.ReadFile(global); string(raw) != string(bad) {
		t.Errorf("file changed: %q", raw)
	}
}

func TestApplyReduceTransparency(t *testing.T) {
	root := t.TempDir()
	ax := filepath.Join(root, "private/var/mobile/Library/Preferences/com.apple.Accessibility.plist")
	apply := func(v string) {
		t.Helper()
		if err := applyLocale(root, localeSettings{ReduceTransparency: v}); err != nil {
			t.Fatal(err)
		}
	}
	// A first boot on the GPU leaves iOS's own choice alone.
	if err := os.MkdirAll(filepath.Dir(ax), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := writePlist(ax, map[string]any{"EnhancedBackgroundContrastEnabled": true}); err != nil {
		t.Fatal(err)
	}
	apply("no")
	if doc := readDict(t, ax); doc["EnhancedBackgroundContrastEnabled"] != true {
		t.Fatalf("iOS's choice overwritten: %#v", doc)
	}
	// On the CPU it is turned on, once: turned off in iOS, it stays off.
	if err := writePlist(ax, map[string]any{}); err != nil {
		t.Fatal(err)
	}
	apply("yes")
	if doc := readDict(t, ax); doc["EnhancedBackgroundContrastEnabled"] != true {
		t.Fatalf("not turned on: %#v", doc)
	}
	if err := writePlist(ax, map[string]any{"EnhancedBackgroundContrastEnabled": false}); err != nil {
		t.Fatal(err)
	}
	apply("yes")
	if doc := readDict(t, ax); doc["EnhancedBackgroundContrastEnabled"] != false {
		t.Fatalf("iOS's choice overwritten: %#v", doc)
	}
	// Back on the GPU, what the CPU turned on is undone.
	if err := writePlist(ax, map[string]any{"EnhancedBackgroundContrastEnabled": true}); err != nil {
		t.Fatal(err)
	}
	apply("no")
	if doc := readDict(t, ax); doc["EnhancedBackgroundContrastEnabled"] != false {
		t.Fatalf("not undone: %#v", doc)
	}
}

func TestUKLocale(t *testing.T) {
	for _, locale := range []string{"en_GB", "cy-GB", "gd_Latn_GB", "en_gb@calendar=gregorian"} {
		if !ukLocale(locale) {
			t.Errorf("missed %s", locale)
		}
	}
	for _, locale := range []string{"en", "GB", "en_US", "en_IE", "en_GBR", "en_US@rg=GB", "en-US-u-rg-gbzzzz"} {
		if ukLocale(locale) {
			t.Errorf("unexpected match for %s", locale)
		}
	}
}

func TestPhoneSalesRegion(t *testing.T) {
	root := t.TempDir()
	path := filepath.Join(root, registryDir, registryFile)
	cache := filepath.Join(root, "private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist")
	write := func(path string, data []byte) {
		t.Helper()
		if err := os.MkdirAll(filepath.Dir(path), 0755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(path, data, 0644); err != nil {
			t.Fatal(err)
		}
	}
	registry := func(model, region, number string) []byte {
		tree := identityTree(map[string]string{"model": model})
		for _, key := range []string{"model-number", "region-info", "regulatory-model-number", "serial-number"} {
			tree.props = append(tree.props, dtProp{name: key, placeholder: true})
		}
		reg := buildRegistry(tree, false)
		props := &reg.children[1].props
		props.set("region-info", vData(region+"\x00"))
		props.set("regulatory-model-number", vData(number+"\x00"))
		return serializeRegistry(nodeValue(reg))
	}
	check := func(want []byte, invalidated bool) {
		t.Helper()
		got, err := os.ReadFile(path)
		if err != nil || !bytes.Equal(got, want) {
			t.Fatalf("unexpected registry (%v)", err)
		}
		if _, err := os.Stat(cache); invalidated && !os.IsNotExist(err) || !invalidated && err != nil {
			t.Fatalf("cache invalidation wanted %v, stat returned %v", invalidated, err)
		}
	}
	apply := func(locale string) {
		t.Helper()
		if err := applyLocale(root, localeSettings{Locale: locale}); err != nil {
			t.Fatal(err)
		}
	}
	stock := registry(phoneModel, "CH/A", "A2649")
	uk := registry(phoneModel, "B/A", "A2882")
	apply("en_GB") // already set on an older install, without a registry yet
	write(path, stock)
	write(cache, []byte("old"))
	apply("en_GB")
	check(uk, true)
	write(cache, []byte("rebuilt"))
	apply("en_GB")
	apply("")
	check(uk, false)
	write(path, stock) // fwprep rebuilt from the retained tree
	apply("en_GB")
	check(uk, true)
	write(cache, []byte("UK"))
	apply("en_US")
	check(stock, true)
	// Rebuilding the registry and leaving GB in one boot must also clear the cache.
	apply("en_GB")
	write(cache, []byte("UK"))
	write(path, stock)
	apply("en_US")
	check(stock, true)

	// Interrupt the switch after ownership is recorded, before registry
	// replacement. A nonempty directory makes cache invalidation fail.
	blocker := filepath.Join(cache, "keep")
	write(blocker, []byte("block"))
	if err := applyLocale(root, localeSettings{Locale: "en_GB"}); err == nil {
		t.Fatal("expected cache invalidation failure")
	}
	check(stock, false)
	stamp := filepath.Join(root, localeStamp)
	raw, err := os.ReadFile(stamp)
	var pending localeSettings
	if err != nil || json.Unmarshal(raw, &pending) != nil || !pending.UKPhone || pending.Locale != "en_GB" {
		t.Fatalf("ownership was not recorded before the switch: %s (%v)", raw, err)
	}
	if err := os.Remove(blocker); err != nil {
		t.Fatal(err)
	}
	if err := os.Remove(cache); err != nil {
		t.Fatal(err)
	}
	// The preferences were already applied. Switching straight back to
	// the previous locale must restore them, even without a GB retry.
	apply("en_US")
	check(stock, true)
	global := filepath.Join(root, "private/var/mobile/Library/Preferences/.GlobalPreferences.plist")
	if got := readDict(t, global)["AppleLocale"]; got != "en_US" {
		t.Fatalf("locale after interrupted UK switch = %v", got)
	}
	write(stamp, raw)
	if err := mergePlist(global, map[string]any{"AppleLocale": "en_GB"}); err != nil {
		t.Fatal(err)
	}
	// Also model interruption after the registry was replaced but before
	// committing the new locale stamp. Retry must retain ownership.
	write(path, uk)
	apply("en_GB")
	check(uk, true)
	apply("en_US")
	check(stock, true)
	for _, other := range [][]byte{
		uk, // A UK registry that fwprep did not set.
		registry("iPad14,1", "CH/A", "A2649"),
		registry(phoneModel, "LL/A", "A2649"),
		registry(phoneModel, "CH/A", "A2884"),
	} {
		write(path, other)
		write(cache, []byte("keep"))
		apply("cy_GB")
		apply("zh_CN")
		check(other, false)
	}
}

func TestApplyLocaleAfterAccessibilityFailure(t *testing.T) {
	for _, action := range []string{"revert", "retry"} {
		t.Run(action, func(t *testing.T) {
			root := t.TempDir()
			prefs := filepath.Join(root, "private/var/mobile/Library/Preferences")
			global := filepath.Join(prefs, ".GlobalPreferences.plist")
			ax := filepath.Join(prefs, "com.apple.Accessibility.plist")
			old := localeSettings{Locale: "en_US", Hour24: "yes", BoldText: "no", ReduceTransparency: "yes"}
			if err := applyLocale(root, old); err != nil {
				t.Fatal(err)
			}
			if err := mergePlist(global, map[string]any{"AppleLocale": "fr_FR"}); err != nil {
				t.Fatal(err)
			}
			if err := os.WriteFile(ax, []byte("bplist00 not really"), 0o644); err != nil {
				t.Fatal(err)
			}
			update := localeSettings{Hour24: "no", BoldText: "yes", ReduceTransparency: "no"}
			if err := applyLocale(root, update); err == nil {
				t.Fatal("expected accessibility merge to fail")
			}
			if got := readDict(t, global)["AppleICUForce24HourTime"]; got != false {
				t.Fatalf("clock change did not reach global preferences: %v", got)
			}
			if err := writePlist(ax, map[string]any{"EnhancedTextLegibilityEnabled": false, "EnhancedBackgroundContrastEnabled": true}); err != nil {
				t.Fatal(err)
			}
			want := old
			if action == "retry" {
				// The guest changed the clock after the successful global merge.
				if err := mergePlist(global, map[string]any{"AppleICUForce24HourTime": true, "AppleICUForce12HourTime": false}); err != nil {
					t.Fatal(err)
				}
				want = update
				want.Locale = old.Locale
			}
			if err := applyLocale(root, want); err != nil {
				t.Fatal(err)
			}
			if doc := readDict(t, global); doc["AppleICUForce24HourTime"] != true || doc["AppleICUForce12HourTime"] != false || doc["AppleLocale"] != "fr_FR" {
				t.Errorf("global preferences after %s: %#v", action, doc)
			}
			if doc := readDict(t, ax); doc["EnhancedTextLegibilityEnabled"] != (want.BoldText == "yes") ||
				doc["EnhancedBackgroundContrastEnabled"] != (want.ReduceTransparency == "yes") {
				t.Errorf("accessibility after %s: %#v", action, doc)
			}
		})
	}
}

func TestApplyLocaleLegacyMigrationKeepsOverride(t *testing.T) {
	cases := []struct {
		name      string
		oldStamp  string
		iosChoice string
		wantLoc   string
		expectLoc string
	}{
		{"iw to he keeps override", "iw_IL", "fr_FR", "he_IL", "fr_FR"},
		{"ji to yi keeps override", "ji_001", "de_DE", "yi_001", "de_DE"},
		{"in to id keeps override", "in_ID", "ja_JP", "id_ID", "ja_JP"},
		{"he to iw keeps override", "he_IL", "fr_FR", "iw_IL", "fr_FR"},
		{"iw to he migrates unchanged", "iw_IL", "iw_IL", "he_IL", "he_IL"},
		{"ji to yi migrates unchanged", "ji_001", "ji_001", "yi_001", "yi_001"},
		{"in to id migrates unchanged", "in_ID", "in_ID", "id_ID", "id_ID"},
		{"he to iw does not downgrade", "he_IL", "he_IL", "iw_IL", "he_IL"},
		{"iw to he_US writes region change", "iw_IL", "fr_FR", "he_US", "he_US"},
		{"iw to de writes lang change", "iw_IL", "fr_FR", "de_DE", "de_DE"},
		{"empty stamp writes he", "", "fr_FR", "he_IL", "he_IL"},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			root := t.TempDir()
			prefs := filepath.Join(root, "private/var/mobile/Library/Preferences")
			global := filepath.Join(prefs, ".GlobalPreferences.plist")
			if err := os.MkdirAll(prefs, 0o755); err != nil {
				t.Fatal(err)
			}
			if tc.oldStamp != "" {
				if err := applyLocale(root, localeSettings{Locale: tc.oldStamp}); err != nil {
					t.Fatal(err)
				}
			}
			if err := writePlist(global, map[string]any{"AppleLocale": tc.iosChoice}); err != nil {
				t.Fatal(err)
			}
			if err := applyLocale(root, localeSettings{Locale: tc.wantLoc}); err != nil {
				t.Fatal(err)
			}
			if got := readDict(t, global)["AppleLocale"]; got != tc.expectLoc {
				t.Fatalf("AppleLocale = %v, want %v", got, tc.expectLoc)
			}
			raw, err := os.ReadFile(filepath.Join(root, localeStamp))
			if err != nil {
				t.Fatal(err)
			}
			var saved localeSettings
			if err := json.Unmarshal(raw, &saved); err != nil {
				t.Fatal(err)
			}
			if saved.Locale != tc.wantLoc {
				t.Fatalf("stamp locale = %q, want %q", saved.Locale, tc.wantLoc)
			}
		})
	}
	t.Run("corrupt plist preserves file and stamp", func(t *testing.T) {
		root := t.TempDir()
		prefs := filepath.Join(root, "private/var/mobile/Library/Preferences")
		global := filepath.Join(prefs, ".GlobalPreferences.plist")
		if err := os.MkdirAll(prefs, 0o755); err != nil {
			t.Fatal(err)
		}
		if err := applyLocale(root, localeSettings{Locale: "iw_IL"}); err != nil {
			t.Fatal(err)
		}
		bad := []byte("bplist00 not really")
		if err := os.WriteFile(global, bad, 0o644); err != nil {
			t.Fatal(err)
		}
		if err := applyLocale(root, localeSettings{Locale: "he_IL"}); err == nil {
			t.Fatal("expected corrupt plist error during legacy migration")
		}
		if raw, _ := os.ReadFile(global); !bytes.Equal(raw, bad) {
			t.Fatalf("corrupt plist modified: %q", raw)
		}
		raw, err := os.ReadFile(filepath.Join(root, localeStamp))
		if err != nil {
			t.Fatal(err)
		}
		var saved localeSettings
		if err := json.Unmarshal(raw, &saved); err != nil {
			t.Fatal(err)
		}
		if saved.Locale != "iw_IL" {
			t.Fatalf("stamp locale advanced on corrupt plist: %q", saved.Locale)
		}
	})
}
