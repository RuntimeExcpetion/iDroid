// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"encoding/binary"
	"math"
	"os"
	"path/filepath"
	"strings"
	"syscall"
	"testing"

	"github.com/blacktop/go-plist"
)

func makeTestVolumeTaperData() []byte {
	type param struct {
		id  uint32
		val float32
	}
	params := []param{
		{0, 0},
		{1024, -70},
		{1025, -48.26},
		{1032, -18.5},
		{1040, 0.86},
		{2048, 0},
		{2049, -7},
		{3072, -7.12},
		{3076, -5.0},
	}
	buf := make([]byte, 12+len(params)*8)
	binary.BigEndian.PutUint32(buf[8:12], uint32(len(params)))
	for i, p := range params {
		off := 12 + i*8
		binary.BigEndian.PutUint32(buf[off:off+4], p.id)
		binary.BigEndian.PutUint32(buf[off+4:off+8], math.Float32bits(p.val))
	}
	return buf
}

func readTestVolumeTaperParams(t *testing.T, raw []byte) map[uint32]float32 {
	t.Helper()
	if len(raw) < 12 {
		t.Fatalf("taper data too short: %d", len(raw))
	}
	count := int(binary.BigEndian.Uint32(raw[8:12]))
	out := make(map[uint32]float32, count)
	for i := 0; i < count; i++ {
		off := 12 + i*8
		id := binary.BigEndian.Uint32(raw[off : off+4])
		val := math.Float32frombits(binary.BigEndian.Uint32(raw[off+4 : off+8]))
		out[id] = val
	}
	return out
}

func seedIdentity(t *testing.T, root, product, machine string) {
	t.Helper()
	svDir := filepath.Join(root, "System/Library/CoreServices")
	if err := os.MkdirAll(svDir, 0o755); err != nil {
		t.Fatal(err)
	}
	sv, err := plist.Marshal(map[string]any{"ProductName": product}, plist.BinaryFormat)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(svDir, "SystemVersion.plist"), sv, 0o644); err != nil {
		t.Fatal(err)
	}
	if machine != "" {
		idDir := filepath.Join(root, "System/Library/Caches/idroid")
		if err := os.MkdirAll(idDir, 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(idDir, identityFile), []byte("machine="+machine+"\n"), 0o644); err != nil {
			t.Fatal(err)
		}
	}
}

func TestPreparePadSpeakerAudio(t *testing.T) {
	t.Run("ignores non-iPad roots", func(t *testing.T) {
		for _, tc := range []struct {
			name, product, machine string
		}{
			{"iPhone", "iPhone OS", "iPhone14,7"},
			{"AppleTV", "Apple TVOS", "AppleTV14,1"},
			{"missing identity", "iPhone OS", ""},
		} {
			t.Run(tc.name, func(t *testing.T) {
				root := t.TempDir()
				seedIdentity(t, root, tc.product, tc.machine)
				vad := filepath.Join(root, padAudioTuningsDir, "AID2021/VAD")
				if err := os.MkdirAll(vad, 0o755); err != nil {
					t.Fatal(err)
				}
				orig := []byte("untouched")
				if err := os.WriteFile(filepath.Join(vad, "graph_configurations.plist"), orig, 0o644); err != nil {
					t.Fatal(err)
				}
				if err := preparePadSpeakerAudio(root); err != nil {
					t.Fatalf("unexpected error: %v", err)
				}
				if _, err := os.Stat(filepath.Join(root, padStereoAudioStamp)); !os.IsNotExist(err) {
					t.Fatalf("stamp should not be created for %s", tc.name)
				}
				got, _ := os.ReadFile(filepath.Join(vad, "graph_configurations.plist"))
				if string(got) != "untouched" {
					t.Fatalf("file modified for %s: %q", tc.name, got)
				}
			})
		}
	})

	t.Run("rewrites iPad speaker configs, graphs, austrips, and propstrips", func(t *testing.T) {
		root := t.TempDir()
		seedIdentity(t, root, "iPhone OS", "iPad16,3")
		vad := filepath.Join(root, padAudioTuningsDir, "AID2021/VAD")
		if err := os.MkdirAll(vad, 0o755); err != nil {
			t.Fatal(err)
		}

		cfgDoc := map[string]any{
			"CommonData": map[string]any{"tuningPath": "/Library/Audio/Tunings/AID2021/VAD"},
			"Configurations": map[string]any{
				"speaker_general": map[string]any{
					"graph":            "speaker_general",
					"austrip":          "speaker_general",
					"propstrip":        "speaker_general",
					"busChannelCounts": []any{[]any{uint64(2), uint64(8)}},
					"chainType":        "clhs",
					"properties":       []any{map[string]any{"ID": "iods", "Info": map[string]any{}}},
					"volumeCommands":   []any{"vtvs"},
				},
				"speaker_movie": map[string]any{
					"graph":            "speaker_general",
					"austrip":          "speaker_general",
					"propstrip":        "speaker_general",
					"busChannelCounts": []any{[]any{uint64(2), uint64(8)}},
					"chainType":        "clhs",
					"properties":       []any{map[string]any{"ID": "iods"}, map[string]any{"ID": "keep"}},
					"volumeCommands":   []any{"vtvs"},
				},
				"speaker_raw": map[string]any{
					"graph":            "speaker_raw",
					"austrip":          "speaker_raw",
					"propstrip":        "speaker_raw",
					"busChannelCounts": []any{[]any{uint64(2), uint64(8)}},
					"chainType":        "clhs",
					"volumeCommands":   []any{"vugd"},
				},
				"speaker_localized": map[string]any{
					"graph":            "speaker_localized",
					"austrip":          "speaker_general",
					"propstrip":        "speaker_raw",
					"busChannelCounts": []any{[]any{uint64(4), uint64(8)}},
					"chainType":        "clhs",
					"volumeCommands":   []any{"vtvs"},
				},
				"beamformed_mic_general": map[string]any{
					"graph":            "beam_mic_general",
					"busChannelCounts": []any{[]any{uint64(4), uint64(1)}},
					"chainType":        "dflt",
					"properties":       []any{map[string]any{"ID": "bidx"}},
				},
			},
		}
		rawCfg, err := plist.Marshal(cfgDoc, plist.BinaryFormat)
		if err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(vad, "graph_configurations.plist"), rawCfg, 0o644); err != nil {
			t.Fatal(err)
		}

		for _, g := range []string{"speaker_general", "speaker_raw", "speaker_localized"} {
			if err := os.WriteFile(filepath.Join(vad, g+".dspg"), []byte("old"), 0o644); err != nil {
				t.Fatal(err)
			}
		}

		austripDoc := map[string]any{
			"strips": []any{
				map[string]any{
					"effects": []any{
						map[string]any{"displayname": "NFP", "bypass": uint64(0)},
						map[string]any{
							"displayname": "AUVolumeTaper",
							"bypass":      uint64(0),
							"aupreset":    map[string]any{"data": makeTestVolumeTaperData()},
						},
						map[string]any{"displayname": "AURotationShading", "bypass": uint64(0)},
						map[string]any{"displayname": "AUXTC", "bypass": uint64(0)},
						map[string]any{"displayname": "AUChannelSpecificDelayHF", "bypass": uint64(0)},
					},
				},
			},
		}
		rawAu, err := plist.Marshal(austripDoc, plist.BinaryFormat)
		if err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(vad, "speaker_general.austrip"), rawAu, 0o644); err != nil {
			t.Fatal(err)
		}
		rawAuVol, err := plist.Marshal(map[string]any{
			"strips": []any{
				map[string]any{
					"effects": []any{
						map[string]any{"displayname": "NFP", "bypass": uint64(0)},
						map[string]any{"displayname": "AUVolume", "bypass": uint64(0)},
						map[string]any{"displayname": "AUXTC", "bypass": uint64(0)},
					},
				},
			},
		}, plist.BinaryFormat)
		if err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(vad, "speaker_raw.austrip"), rawAuVol, 0o644); err != nil {
			t.Fatal(err)
		}

		rawProp, err := plist.Marshal(map[string]any{"Boxes": []any{map[string]any{"Name": "AUMeisterStueck"}}}, plist.BinaryFormat)
		if err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(vad, "speaker_general.propstrip"), rawProp, 0o644); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(vad, "speaker_raw.propstrip"), rawProp, 0o644); err != nil {
			t.Fatal(err)
		}

		if err := preparePadSpeakerAudio(root); err != nil {
			t.Fatalf("preparePadSpeakerAudio failed: %v", err)
		}

		// Verify stamp.
		stamp, err := os.ReadFile(filepath.Join(root, padStereoAudioStamp))
		if err != nil || string(stamp) != padStereoAudioVersion {
			t.Fatalf("stamp = %q (err=%v), want %q", stamp, err, padStereoAudioVersion)
		}

		// Verify graph_configurations.plist.
		gotCfgBytes, _ := os.ReadFile(filepath.Join(vad, "graph_configurations.plist"))
		var gotCfg map[string]any
		if _, err := plist.Unmarshal(gotCfgBytes, &gotCfg); err != nil {
			t.Fatal(err)
		}
		cfgs := gotCfg["Configurations"].(map[string]any)
		for _, k := range []string{"speaker_general", "speaker_movie", "speaker_raw", "speaker_localized"} {
			c := cfgs[k].(map[string]any)
			if c["chainType"] != "clhs" {
				t.Errorf("%s chainType = %v, want clhs", k, c["chainType"])
			}
			pair := c["busChannelCounts"].([]any)[0].([]any)
			outCh, ok := asUint64(pair[1])
			if !ok || outCh != 2 {
				t.Errorf("%s busChannelCounts out = %v, want 2", k, pair[1])
			}
		}
		if _, hasProps := cfgs["speaker_general"].(map[string]any)["properties"]; hasProps {
			t.Errorf("speaker_general should have empty properties removed")
		}
		movieProps := cfgs["speaker_movie"].(map[string]any)["properties"].([]any)
		if len(movieProps) != 1 || movieProps[0].(map[string]any)["ID"] != "keep" {
			t.Errorf("speaker_movie properties = %v, want only ID=keep", movieProps)
		}
		mic := cfgs["beamformed_mic_general"].(map[string]any)
		micOut, _ := asUint64(mic["busChannelCounts"].([]any)[0].([]any)[1])
		if micOut != 1 {
			t.Errorf("beamformed_mic_general output channels changed to %d", micOut)
		}

		// Verify .dspg files.
		genDSPG, _ := os.ReadFile(filepath.Join(vad, "speaker_general.dspg"))
		for _, want := range []string{"graphName speaker_general", "AUVolumeTaper", "param vtvs 0", "property vtpc in", "property byvt"} {
			if !strings.Contains(string(genDSPG), want) {
				t.Errorf("speaker_general.dspg missing %q:\n%s", want, genDSPG)
			}
		}
		rawDSPG, _ := os.ReadFile(filepath.Join(vad, "speaker_raw.dspg"))
		for _, want := range []string{"graphName speaker_raw", "AUVolume", "param vugd 0", "property byvl"} {
			if !strings.Contains(string(rawDSPG), want) {
				t.Errorf("speaker_raw.dspg missing %q:\n%s", want, rawDSPG)
			}
		}
		locDSPG, _ := os.ReadFile(filepath.Join(vad, "speaker_localized.dspg"))
		for _, want := range []string{"graphName speaker_localized", "box InSplit split 1 4", "box InJoin join 2 1", "outputFormatFixedChannelCount2"} {
			if !strings.Contains(string(locDSPG), want) {
				t.Errorf("speaker_localized.dspg missing %q:\n%s", want, locDSPG)
			}
		}

		// Verify .austrip filtering and AUVolumeTaper parameter patching.
		gotAuBytes, _ := os.ReadFile(filepath.Join(vad, "speaker_general.austrip"))
		var gotAu map[string]any
		if _, err := plist.Unmarshal(gotAuBytes, &gotAu); err != nil {
			t.Fatal(err)
		}
		effs := gotAu["strips"].([]any)[0].(map[string]any)["effects"].([]any)
		if len(effs) != 2 {
			t.Fatalf("speaker_general.austrip effects count = %d, want 2", len(effs))
		}
		vt := effs[1].(map[string]any)
		if vt["displayname"] != "AUVolumeTaper" {
			t.Fatalf("effect[1] = %v, want AUVolumeTaper", vt["displayname"])
		}
		if bp, _ := asUint64(vt["bypass"]); bp != 1 {
			t.Errorf("AUVolumeTaper bypass = %v, want 1", vt["bypass"])
		}
		params := readTestVolumeTaperParams(t, vt["aupreset"].(map[string]any)["data"].([]byte))
		if params[1024] != -70 {
			t.Errorf("step 0 mute (1024) = %v, want -70", params[1024])
		}
		for _, id := range []uint32{1025, 1032, 1040, 3072, 3076} {
			if params[id] != 0 {
				t.Errorf("param %d = %v, want 0", id, params[id])
			}
		}
		if params[2049] != -7 {
			t.Errorf("unrelated param 2049 = %v, want -7", params[2049])
		}

		gotRawAuBytes, _ := os.ReadFile(filepath.Join(vad, "speaker_raw.austrip"))
		var gotRawAu map[string]any
		if _, err := plist.Unmarshal(gotRawAuBytes, &gotRawAu); err != nil {
			t.Fatal(err)
		}
		rawEffs := gotRawAu["strips"].([]any)[0].(map[string]any)["effects"].([]any)
		if len(rawEffs) != 2 {
			t.Fatalf("speaker_raw.austrip effects count = %d, want 2", len(rawEffs))
		}
		if bp, _ := asUint64(rawEffs[1].(map[string]any)["bypass"]); bp != 1 {
			t.Errorf("AUVolume bypass = %v, want 1", rawEffs[1].(map[string]any)["bypass"])
		}

		// Verify .propstrip cleared.
		gotPropBytes, _ := os.ReadFile(filepath.Join(vad, "speaker_general.propstrip"))
		var gotProp map[string]any
		if _, err := plist.Unmarshal(gotPropBytes, &gotProp); err != nil {
			t.Fatal(err)
		}
		if boxes := gotProp["Boxes"].([]any); len(boxes) != 0 {
			t.Errorf("speaker_general.propstrip Boxes = %v, want empty", boxes)
		}

		// Verify idempotency when stamp is present.
		marker := []byte("keep-me")
		if err := os.WriteFile(filepath.Join(vad, "speaker_general.dspg"), marker, 0o644); err != nil {
			t.Fatal(err)
		}
		if err := preparePadSpeakerAudio(root); err != nil {
			t.Fatalf("second preparePadSpeakerAudio failed: %v", err)
		}
		after, _ := os.ReadFile(filepath.Join(vad, "speaker_general.dspg"))
		if string(after) != "keep-me" {
			t.Fatalf("second run rewrote files despite stamp: %q", after)
		}
	})

	t.Run("preserves original dflt chainType on fresh root", func(t *testing.T) {
		root := t.TempDir()
		seedIdentity(t, root, "iPhone OS", "iPad14,1")
		vad := filepath.Join(root, padAudioTuningsDir, "AID1234/VAD")
		if err := os.MkdirAll(vad, 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(vad, "speaker_dflt.dspg"), []byte("orig dspg"), 0o644); err != nil {
			t.Fatal(err)
		}
		cfgDoc := map[string]any{
			"Configurations": map[string]any{
				"speaker_general": map[string]any{
					"busChannelCounts": []any{[]any{uint64(2), uint64(4)}},
					"chainType":        "dflt",
					"graph":            "speaker_dflt",
				},
			},
		}
		rawCfg, err := plist.Marshal(cfgDoc, plist.BinaryFormat)
		if err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(vad, "graph_configurations.plist"), rawCfg, 0o644); err != nil {
			t.Fatal(err)
		}
		if err := preparePadSpeakerAudio(root); err != nil {
			t.Fatalf("preparePadSpeakerAudio failed: %v", err)
		}
		gotCfgBytes, _ := os.ReadFile(filepath.Join(vad, "graph_configurations.plist"))
		var gotCfg map[string]any
		if _, err := plist.Unmarshal(gotCfgBytes, &gotCfg); err != nil {
			t.Fatal(err)
		}
		cfgs := gotCfg["Configurations"].(map[string]any)
		if got := cfgs["speaker_general"].(map[string]any)["chainType"]; got != "dflt" {
			t.Errorf("speaker_general chainType = %v, want dflt", got)
		}
		if stamp, err := os.ReadFile(filepath.Join(root, padStereoAudioStamp)); err != nil || string(stamp) != padStereoAudioVersion {
			t.Errorf("expected stereo stamp after converting speaker_dflt.dspg, got %q err=%v", stamp, err)
		}
	})

	t.Run("leaves live files untouched and unstamped on malformed austrip", func(t *testing.T) {
		root := t.TempDir()
		seedIdentity(t, root, "iPhone OS", "iPad16,3")
		vad := filepath.Join(root, padAudioTuningsDir, "AID2021/VAD")
		if err := os.MkdirAll(vad, 0o755); err != nil {
			t.Fatal(err)
		}
		origDSPG := []byte("original-valid-dspg")
		if err := os.WriteFile(filepath.Join(vad, "speaker_general.dspg"), origDSPG, 0o644); err != nil {
			t.Fatal(err)
		}
		origAustrip := []byte("not-a-valid-plist")
		if err := os.WriteFile(filepath.Join(vad, "speaker_general.austrip"), origAustrip, 0o644); err != nil {
			t.Fatal(err)
		}
		cfgDoc := map[string]any{
			"Configurations": map[string]any{
				"speaker_general": map[string]any{
					"busChannelCounts": []any{[]any{uint64(4), uint64(8)}},
					"graph":            "speaker_general",
					"austrip":          "speaker_general",
				},
			},
		}
		rawCfg, err := plist.Marshal(cfgDoc, plist.BinaryFormat)
		if err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(vad, "graph_configurations.plist"), rawCfg, 0o644); err != nil {
			t.Fatal(err)
		}
		if err := preparePadSpeakerAudio(root); err == nil {
			t.Fatalf("expected error on malformed austrip, got nil")
		}
		gotDSPG, _ := os.ReadFile(filepath.Join(vad, "speaker_general.dspg"))
		if !bytes.Equal(gotDSPG, origDSPG) {
			t.Errorf("dspg modified after failed migration: %q", gotDSPG)
		}
		gotCfg, _ := os.ReadFile(filepath.Join(vad, "graph_configurations.plist"))
		if !bytes.Equal(gotCfg, rawCfg) {
			t.Errorf("graph_configurations.plist modified after failed migration")
		}
		if _, err := os.Stat(filepath.Join(root, padStereoAudioStamp)); !os.IsNotExist(err) {
			t.Errorf("expected no stamp after failed migration, err=%v", err)
		}
	})

	t.Run("leaves graphless speaker configuration untouched and unstamped", func(t *testing.T) {
		root := t.TempDir()
		seedIdentity(t, root, "iPhone OS", "iPad14,1")
		vad := filepath.Join(root, padAudioTuningsDir, "AID1234/VAD")
		if err := os.MkdirAll(vad, 0o755); err != nil {
			t.Fatal(err)
		}
		cfgDoc := map[string]any{
			"Configurations": map[string]any{
				"speaker_general": map[string]any{
					"busChannelCounts": []any{[]any{uint64(2), uint64(4)}},
					"chainType":        "dflt",
				},
			},
		}
		rawCfg, err := plist.Marshal(cfgDoc, plist.BinaryFormat)
		if err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(vad, "graph_configurations.plist"), rawCfg, 0o644); err != nil {
			t.Fatal(err)
		}
		if err := preparePadSpeakerAudio(root); err != nil {
			t.Fatalf("preparePadSpeakerAudio failed: %v", err)
		}
		gotCfg, _ := os.ReadFile(filepath.Join(vad, "graph_configurations.plist"))
		if !bytes.Equal(gotCfg, rawCfg) {
			t.Errorf("graphless configuration was unexpectedly modified")
		}
		if _, err := os.Stat(filepath.Join(root, padStereoAudioStamp)); !os.IsNotExist(err) {
			t.Errorf("expected no stamp for graphless configuration, err=%v", err)
		}
	})

	t.Run("leaves missing referenced graph untouched and unstamped", func(t *testing.T) {
		root := t.TempDir()
		seedIdentity(t, root, "iPhone OS", "iPad16,3")
		vad := filepath.Join(root, padAudioTuningsDir, "AID2021/VAD")
		if err := os.MkdirAll(vad, 0o755); err != nil {
			t.Fatal(err)
		}
		cfgDoc := map[string]any{
			"Configurations": map[string]any{
				"speaker_general": map[string]any{
					"busChannelCounts": []any{[]any{uint64(4), uint64(8)}},
					"graph":            "missing_graph",
				},
			},
		}
		rawCfg, err := plist.Marshal(cfgDoc, plist.BinaryFormat)
		if err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(vad, "graph_configurations.plist"), rawCfg, 0o644); err != nil {
			t.Fatal(err)
		}
		if err := preparePadSpeakerAudio(root); err != nil {
			t.Fatalf("preparePadSpeakerAudio failed: %v", err)
		}
		gotCfg, _ := os.ReadFile(filepath.Join(vad, "graph_configurations.plist"))
		if !bytes.Equal(gotCfg, rawCfg) {
			t.Errorf("configuration with missing graph was unexpectedly modified")
		}
		if _, err := os.Stat(filepath.Join(root, padStereoAudioStamp)); !os.IsNotExist(err) {
			t.Errorf("expected no stamp for missing referenced graph, err=%v", err)
		}
	})

	t.Run("aborts without stamp when one of two boards is missing required graph", func(t *testing.T) {
		root := t.TempDir()
		seedIdentity(t, root, "iPhone OS", "iPad16,3")
		vad1 := filepath.Join(root, padAudioTuningsDir, "AID2021/VAD")
		vad2 := filepath.Join(root, padAudioTuningsDir, "AID2022/VAD")
		if err := os.MkdirAll(vad1, 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.MkdirAll(vad2, 0o755); err != nil {
			t.Fatal(err)
		}
		origDSPG := []byte("original-board1-dspg")
		if err := os.WriteFile(filepath.Join(vad1, "speaker_general.dspg"), origDSPG, 0o644); err != nil {
			t.Fatal(err)
		}
		cfg1, err := plist.Marshal(map[string]any{
			"Configurations": map[string]any{
				"speaker_general": map[string]any{
					"busChannelCounts": []any{[]any{uint64(4), uint64(8)}},
					"graph":            "speaker_general",
				},
			},
		}, plist.BinaryFormat)
		if err != nil {
			t.Fatal(err)
		}
		cfg2, err := plist.Marshal(map[string]any{
			"Configurations": map[string]any{
				"speaker_general": map[string]any{
					"busChannelCounts": []any{[]any{uint64(4), uint64(8)}},
					"graph":            "missing_graph",
				},
			},
		}, plist.BinaryFormat)
		if err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(vad1, "graph_configurations.plist"), cfg1, 0o644); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(vad2, "graph_configurations.plist"), cfg2, 0o644); err != nil {
			t.Fatal(err)
		}
		if err := preparePadSpeakerAudio(root); err != nil {
			t.Fatalf("preparePadSpeakerAudio failed: %v", err)
		}
		if got, _ := os.ReadFile(filepath.Join(vad1, "speaker_general.dspg")); !bytes.Equal(got, origDSPG) {
			t.Errorf("board 1 dspg modified despite board 2 missing graph: %q", got)
		}
		if got, _ := os.ReadFile(filepath.Join(vad1, "graph_configurations.plist")); !bytes.Equal(got, cfg1) {
			t.Errorf("board 1 plist modified despite board 2 missing graph")
		}
		if got, _ := os.ReadFile(filepath.Join(vad2, "graph_configurations.plist")); !bytes.Equal(got, cfg2) {
			t.Errorf("board 2 plist modified despite missing graph")
		}
		if _, err := os.Stat(filepath.Join(root, padStereoAudioStamp)); !os.IsNotExist(err) {
			t.Errorf("expected no stamp when any board is unsupported, err=%v", err)
		}
	})

	t.Run("atomic exchange cleans stale stage directory", func(t *testing.T) {
		root := t.TempDir()
		seedIdentity(t, root, "iPhone OS", "iPad16,3")
		stale := filepath.Join(root, padAudioStageDir)
		if err := os.MkdirAll(stale, 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(stale, "leftover"), []byte("stale"), 0o644); err != nil {
			t.Fatal(err)
		}
		vad := filepath.Join(root, padAudioTuningsDir, "AID2021/VAD")
		if err := os.MkdirAll(vad, 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(vad, "speaker_general.dspg"), []byte("orig"), 0o644); err != nil {
			t.Fatal(err)
		}
		cfg, err := plist.Marshal(map[string]any{
			"Configurations": map[string]any{
				"speaker_general": map[string]any{
					"busChannelCounts": []any{[]any{uint64(4), uint64(8)}},
					"graph":            "speaker_general",
				},
			},
		}, plist.BinaryFormat)
		if err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(vad, "graph_configurations.plist"), cfg, 0o644); err != nil {
			t.Fatal(err)
		}
		if err := preparePadSpeakerAudio(root); err != nil {
			t.Fatalf("preparePadSpeakerAudio failed: %v", err)
		}
		if _, err := os.Stat(stale); !os.IsNotExist(err) {
			t.Errorf("expected staging dir to be removed after exchange, err=%v", err)
		}
		if stamp, err := os.ReadFile(filepath.Join(root, padStereoAudioStamp)); err != nil || string(stamp) != padStereoAudioVersion {
			t.Errorf("expected stereo stamp after atomic exchange, got %q err=%v", stamp, err)
		}
	})

	t.Run("recovers live files after interrupted fallback migration", func(t *testing.T) {
		origExchange := audioExchangeDirs
		audioExchangeDirs = func(_, _ string) error { return syscall.ENOSYS }
		t.Cleanup(func() { audioExchangeDirs = origExchange })

		root := t.TempDir()
		seedIdentity(t, root, "iPhone OS", "iPad16,3")
		vad := filepath.Join(root, padAudioTuningsDir, "AID2021/VAD")
		backupVad := filepath.Join(root, padAudioBackupDir, "AID2021/VAD")
		if err := os.MkdirAll(vad, 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.MkdirAll(backupVad, 0o755); err != nil {
			t.Fatal(err)
		}
		// Simulate partial live state interrupted mid-migration (no stamp, backup intact).
		if err := os.WriteFile(filepath.Join(vad, "speaker_general.dspg"), []byte("partial-2ch"), 0o644); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(backupVad, "speaker_general.dspg"), []byte("orig-8ch"), 0o644); err != nil {
			t.Fatal(err)
		}
		origCfg, err := plist.Marshal(map[string]any{
			"Configurations": map[string]any{
				"speaker_general": map[string]any{
					"busChannelCounts": []any{[]any{uint64(4), uint64(8)}},
					"graph":            "missing_after_restore",
				},
			},
		}, plist.BinaryFormat)
		if err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(vad, "graph_configurations.plist"), []byte("corrupt-partial"), 0o644); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(backupVad, "graph_configurations.plist"), origCfg, 0o644); err != nil {
			t.Fatal(err)
		}
		if err := preparePadSpeakerAudio(root); err != nil {
			t.Fatalf("preparePadSpeakerAudio recovery failed: %v", err)
		}
		if got, _ := os.ReadFile(filepath.Join(vad, "speaker_general.dspg")); string(got) != "orig-8ch" {
			t.Errorf("expected original dspg restored from backup, got %q", got)
		}
		if got, _ := os.ReadFile(filepath.Join(vad, "graph_configurations.plist")); !bytes.Equal(got, origCfg) {
			t.Errorf("expected original plist restored from backup")
		}
		if _, err := os.Stat(filepath.Join(root, padAudioBackupDir)); !os.IsNotExist(err) {
			t.Errorf("expected backup dir removed after recovery, err=%v", err)
		}
		if _, err := os.Stat(filepath.Join(root, padStereoAudioStamp)); !os.IsNotExist(err) {
			t.Errorf("expected no stamp after restoring unconvertible backup, err=%v", err)
		}
	})

	t.Run("rejects symlinks under Tunings", func(t *testing.T) {
		root := t.TempDir()
		seedIdentity(t, root, "iPhone OS", "iPad16,3")
		outside := filepath.Join(t.TempDir(), "graph_configurations.plist")
		if err := os.WriteFile(outside, []byte("outside"), 0o644); err != nil {
			t.Fatal(err)
		}
		vad := filepath.Join(root, padAudioTuningsDir, "AID2021/VAD")
		if err := os.MkdirAll(vad, 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.Symlink(outside, filepath.Join(vad, "graph_configurations.plist")); err != nil {
			t.Fatal(err)
		}
		if err := preparePadSpeakerAudio(root); err == nil {
			t.Fatalf("expected symlink error, got nil")
		}
	})
}
