// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"math"
	"os"
	"path/filepath"
	"strings"
	"syscall"

	"github.com/blacktop/go-plist"
	"golang.org/x/sys/unix"
)

const (
	padAudioTuningsDir    = "Library/Audio/Tunings"
	padAudioStageDir      = "Library/Audio/.Tunings.idroid-stage"
	padAudioBackupDir     = "Library/Audio/.Tunings.idroid-backup"
	padStereoAudioStamp   = "Library/Audio/Tunings/.idroid-stereo-speaker"
	padStereoAudioVersion = "stereo-1\n"
)

var audioExchangeDirs = exchangeDirs

// isPadRoot reports whether root belongs to an iPad firmware (matching phoneRoot and
// kernel/identity.cpp: iPadOS reports ProductName "iPhone OS", so check identity's machine).
func isPadRoot(root string) bool {
	switch productName(root) {
	case "", "iPhone OS", "iOS":
	default:
		return false
	}
	b, err := os.ReadFile(filepath.Join(root, "System/Library/Caches/idroid", identityFile))
	if err != nil {
		return false
	}
	for line := range strings.SplitSeq(string(b), "\n") {
		if model, ok := strings.CutPrefix(line, "machine="); ok {
			return strings.HasPrefix(model, "iPad")
		}
	}
	return false
}

type padSpeakerGraphSpec struct {
	inChannels uint64
	volCmd     string
}

func validTuningName(name string) bool {
	return name != "" && name != "." && name != ".." && !strings.ContainsAny(name, "/\\")
}

func asUint64(v any) (uint64, bool) {
	switch n := v.(type) {
	case uint64:
		return n, true
	case int64:
		if n < 0 {
			return 0, false
		}
		return uint64(n), true
	case int:
		if n < 0 {
			return 0, false
		}
		return uint64(n), true
	case uint32:
		return uint64(n), true
	case int32:
		if n < 0 {
			return 0, false
		}
		return uint64(n), true
	default:
		return 0, false
	}
}

func isRegularNoSymlink(guest *os.Root, rel string) (bool, error) {
	info, err := guest.Lstat(rel)
	if errors.Is(err, os.ErrNotExist) {
		return false, nil
	}
	if err != nil {
		return false, err
	}
	if info.Mode()&os.ModeSymlink != 0 {
		return false, fmt.Errorf("unexpected symlink at %s", rel)
	}
	return info.Mode().IsRegular(), nil
}

func isDirNoSymlink(guest *os.Root, rel string) (bool, error) {
	info, err := guest.Lstat(rel)
	if errors.Is(err, os.ErrNotExist) {
		return false, nil
	}
	if err != nil {
		return false, err
	}
	if info.Mode()&os.ModeSymlink != 0 {
		return false, fmt.Errorf("unexpected symlink at %s", rel)
	}
	return info.IsDir(), nil
}

// passthroughDSPGraph builds a flat 2-channel speaker DSP graph replacing the multi-driver
// tweeter/woofer crossover, rotation shading, and crosstalk/EQ stages that only match Apple's
// physical multi-speaker arrays.
func passthroughDSPGraph(name string, spec padSpeakerGraphSpec) string {
	var b strings.Builder
	fmt.Fprintf(&b, "graphName %s\n\nin in\nout out\n\n", name)
	if spec.inChannels == 4 {
		b.WriteString("box InSplit split 1 4\n")
		b.WriteString("box InJoin join 2 1\n")
	}
	b.WriteString("box NFP nfnp 1 1 ; Non Finite Protection\n")
	useVugd := spec.volCmd == "vugd"
	if useVugd {
		b.WriteString("box AUVolume ( aufx voli appl ) 1 1\n\n")
	} else {
		b.WriteString("box AUVolumeTaper ( aufx volt appl ) 1 1\n\n")
	}
	if spec.inChannels == 4 {
		b.WriteString("format inputFormatFixedChannelCount4 ( 48000 4 )\n")
		b.WriteString("format outputFormatFixedChannelCount1 ( 48000 1 )\n")
		b.WriteString("format outputFormatFixedChannelCount2 ( 48000 2 )\n\n")
		b.WriteString("wire ( in 0 ) ( InSplit 0 ) inputFormatFixedChannelCount4\n")
		b.WriteString("wire ( InSplit 0 ) ( InJoin 0 ) outputFormatFixedChannelCount1\n")
		b.WriteString("wire ( InSplit 1 ) ( InJoin 1 ) outputFormatFixedChannelCount1\n")
		b.WriteString("wire ( InJoin 0 ) ( NFP 0 ) outputFormatFixedChannelCount2\n")
		if useVugd {
			b.WriteString("wire ( NFP 0 ) ( AUVolume 0 ) outputFormatFixedChannelCount2\n")
			b.WriteString("wire ( AUVolume 0 ) ( out 0 ) outputFormatFixedChannelCount2\n\n")
		} else {
			b.WriteString("wire ( NFP 0 ) ( AUVolumeTaper 0 ) outputFormatFixedChannelCount2\n")
			b.WriteString("wire ( AUVolumeTaper 0 ) ( out 0 ) outputFormatFixedChannelCount2\n\n")
		}
	} else {
		b.WriteString("format inputFormatFixedChannelCount2 ( 48000 2 )\n\n")
		b.WriteString("wire ( in 0 ) ( NFP 0 ) inputFormatFixedChannelCount2\n")
		if useVugd {
			b.WriteString("wire ( NFP 0 ) ( AUVolume 0 ) inputFormatFixedChannelCount2\n")
			b.WriteString("wire ( AUVolume 0 ) ( out 0 ) inputFormatFixedChannelCount2\n\n")
		} else {
			b.WriteString("wire ( NFP 0 ) ( AUVolumeTaper 0 ) inputFormatFixedChannelCount2\n")
			b.WriteString("wire ( AUVolumeTaper 0 ) ( out 0 ) inputFormatFixedChannelCount2\n\n")
		}
	}
	if useVugd {
		b.WriteString("param vugd 0\n")
		b.WriteString("wireGraphParam vugd (AUVolume 1601402742 0 0)\n\n")
		b.WriteString("property byvl\n")
		b.WriteString("wireGraphProperty byvl (AUVolume 21 0 0)\n")
	} else {
		b.WriteString("param vtvs 0\n")
		b.WriteString("wireGraphParam vtvs (AUVolumeTaper 4 0 0)\n\n")
		b.WriteString("property vtpc in\n")
		b.WriteString("wireGraphProperty vtpc (AUVolumeTaper 1987342435 0 0)\n\n")
		b.WriteString("property byvt\n")
		b.WriteString("wireGraphProperty byvt (AUVolumeTaper 21 0 0)\n")
	}
	return b.String()
}

// patchVolumeTaperData zeroes AUVolumeTaper's gain steps 1..16 (1025..1040) and loudness
// taper trims (3072..3076) in its big-endian CoreAudio parameter table so Android's
// VolumeLink owns volume scaling without double attenuation. Step 0 (1024, mute) stays intact.
func patchVolumeTaperData(raw []byte) []byte {
	if len(raw) < 12 {
		return raw
	}
	out := bytes.Clone(raw)
	count := int(binary.BigEndian.Uint32(out[8:12]))
	for i := 0; i < count; i++ {
		off := 12 + i*8
		if off+8 > len(out) {
			break
		}
		id := binary.BigEndian.Uint32(out[off : off+4])
		if (id >= 1025 && id <= 1040) || (id >= 3072 && id <= 3076) {
			binary.BigEndian.PutUint32(out[off+4:off+8], math.Float32bits(0))
		}
	}
	return out
}

func rewriteSpeakerAustrip(raw []byte) ([]byte, error) {
	var doc map[string]any
	if _, err := plist.Unmarshal(raw, &doc); err != nil {
		return nil, err
	}
	strips, _ := doc["strips"].([]any)
	for _, s := range strips {
		strip, ok := s.(map[string]any)
		if !ok {
			continue
		}
		effects, ok := strip["effects"].([]any)
		if !ok {
			continue
		}
		kept := make([]any, 0, len(effects))
		for _, item := range effects {
			eff, ok := item.(map[string]any)
			if !ok {
				continue
			}
			name, _ := eff["displayname"].(string)
			switch name {
			case "NFP":
				kept = append(kept, eff)
			case "AUVolumeTaper":
				eff["bypass"] = uint64(1)
				if preset, ok := eff["aupreset"].(map[string]any); ok {
					if data, ok := preset["data"].([]byte); ok {
						preset["data"] = patchVolumeTaperData(data)
					}
				}
				kept = append(kept, eff)
			case "AUVolume":
				eff["bypass"] = uint64(1)
				kept = append(kept, eff)
			}
		}
		strip["effects"] = kept
	}
	return plist.Marshal(doc, plist.BinaryFormat)
}

type pendingAudioWrite struct {
	rel    string // relative to padAudioTuningsDir
	data   []byte
	orig   []byte
	mode   os.FileMode
	xattrs map[string][]byte
}

func readGuestFileWithMeta(guest *os.Root, rel string) ([]byte, os.FileMode, map[string][]byte, error) {
	f, err := guest.Open(rel)
	if err != nil {
		return nil, 0, nil, err
	}
	defer f.Close()
	info, err := f.Stat()
	if err != nil {
		return nil, 0, nil, err
	}
	xattrs := readGuestMetaXattrs(int(f.Fd()))
	raw, err := io.ReadAll(f)
	if err != nil {
		return nil, 0, nil, err
	}
	return raw, info.Mode().Perm(), xattrs, nil
}

func setDirXattrs(dir string, xattrs map[string][]byte) error {
	for name, val := range xattrs {
		if err := unix.Setxattr(dir, name, val, 0); err != nil &&
			err != unix.ENOTSUP && err != unix.EOPNOTSUPP && err != unix.ENOSYS {
			return err
		}
	}
	return nil
}

func stageTuningsDir(guest *os.Root, stagePath string, rewrites map[string]pendingAudioWrite) error {
	if err := os.RemoveAll(stagePath); err != nil {
		return err
	}
	srcRoot := filepath.Join(guest.Name(), padAudioTuningsDir)
	err := filepath.WalkDir(srcRoot, func(src string, d fs.DirEntry, walkErr error) error {
		if walkErr != nil {
			return walkErr
		}
		rel, err := filepath.Rel(srcRoot, src)
		if err != nil {
			return err
		}
		if d.Type()&os.ModeSymlink != 0 {
			return fmt.Errorf("unexpected symlink at %s", filepath.Join(padAudioTuningsDir, rel))
		}
		dst := stagePath
		if rel != "." {
			dst = filepath.Join(stagePath, rel)
		}
		if d.IsDir() {
			info, err := os.Lstat(src)
			if err != nil {
				return err
			}
			var xattrs map[string][]byte
			if f, err := os.Open(src); err == nil {
				xattrs = readGuestMetaXattrs(int(f.Fd()))
				f.Close()
			}
			if err := os.MkdirAll(dst, info.Mode().Perm()); err != nil {
				return err
			}
			if err := os.Chmod(dst, info.Mode().Perm()); err != nil {
				return err
			}
			return setDirXattrs(dst, xattrs)
		}
		if !d.Type().IsRegular() {
			return nil
		}
		if w, ok := rewrites[rel]; ok {
			return writeFileAtomicWithXattrs(dst, w.data, w.mode, w.xattrs)
		}
		raw, mode, xattrs, err := readGuestFileWithMeta(guest, filepath.Join(padAudioTuningsDir, rel))
		if err != nil {
			return err
		}
		return writeFileAtomicWithXattrs(dst, raw, mode, xattrs)
	})
	if err != nil {
		_ = os.RemoveAll(stagePath)
		return err
	}
	if err := writeFileAtomic(filepath.Join(stagePath, filepath.Base(padStereoAudioStamp)), []byte(padStereoAudioVersion)); err != nil {
		_ = os.RemoveAll(stagePath)
		return err
	}
	return nil
}

func restoreAudioBackup(livePath, backupPath string) error {
	var restoreErr error
	walkErr := filepath.WalkDir(backupPath, func(src string, d fs.DirEntry, err error) error {
		if err != nil {
			return err
		}
		if d.IsDir() {
			return nil
		}
		if !d.Type().IsRegular() {
			return nil
		}
		rel, err := filepath.Rel(backupPath, src)
		if err != nil {
			return err
		}
		f, err := os.Open(src)
		if err != nil {
			return err
		}
		info, statErr := f.Stat()
		xattrs := readGuestMetaXattrs(int(f.Fd()))
		raw, readErr := io.ReadAll(f)
		f.Close()
		if statErr != nil {
			return statErr
		}
		if readErr != nil {
			return readErr
		}
		dst := filepath.Join(livePath, rel)
		if err := os.MkdirAll(filepath.Dir(dst), 0o755); err != nil {
			return err
		}
		if err := writeFileAtomicWithXattrs(dst, raw, info.Mode().Perm(), xattrs); err != nil {
			restoreErr = err
		}
		return nil
	})
	if walkErr != nil {
		return walkErr
	}
	if restoreErr != nil {
		return restoreErr
	}
	return os.RemoveAll(backupPath)
}

func speakerNeedsDownmix(cfg map[string]any) bool {
	bcc, ok := cfg["busChannelCounts"].([]any)
	if !ok {
		return false
	}
	for _, rawPair := range bcc {
		pair, ok := rawPair.([]any)
		if !ok || len(pair) < 2 {
			continue
		}
		if outCh, ok := asUint64(pair[1]); ok && outCh > 2 {
			return true
		}
	}
	return false
}

// preparePadSpeakerAudio rewrites iPad speaker DSP graphs under Library/Audio/Tunings/*/VAD/
// into clean 2-channel stereo passthroughs while preserving chainType (e.g. "clhs", required by
// VirtualAudio's speaker playback routing handler), avoiding:
//   - 8-channel tweeter/woofer crossover splitting and rotation shading onto missing speakers
//   - double attenuation from AUVolumeTaper alongside Android VolumeLink
//
// Phase 1 validates every board and prepares all replacements in memory; if any board requiring
// downmix lacks a regular .dspg graph, the entire root is left untouched and unstamped.
// Phase 2 stages the complete tuning tree with the stamp and swaps it in atomically via
// RENAME_EXCHANGE (Linux) / RENAME_SWAP (Darwin). On filesystems without atomic directory
// exchange, originals are persisted to a sibling backup directory before modifying live files
// and recovered automatically on startup if interrupted.
func preparePadSpeakerAudio(root string) error {
	if !isPadRoot(root) {
		return nil
	}
	livePath := filepath.Join(root, padAudioTuningsDir)
	stagePath := filepath.Join(root, padAudioStageDir)
	backupPath := filepath.Join(root, padAudioBackupDir)
	stampPath := filepath.Join(root, padStereoAudioStamp)
	prevStamp, stampErr := os.ReadFile(stampPath)
	if stampErr == nil && string(prevStamp) == padStereoAudioVersion {
		_ = os.RemoveAll(stagePath)
		_ = os.RemoveAll(backupPath)
		return nil
	}
	// Discard any incomplete staging copy left by a previous interrupted run.
	_ = os.RemoveAll(stagePath)
	// Recover any interrupted non-exchange fallback migration before scanning live files.
	if _, err := os.Lstat(backupPath); err == nil {
		if err := restoreAudioBackup(livePath, backupPath); err != nil {
			return err
		}
	} else if !errors.Is(err, os.ErrNotExist) {
		return err
	}

	guest, err := os.OpenRoot(root)
	if err != nil {
		return err
	}
	defer guest.Close()

	ok, err := isDirNoSymlink(guest, padAudioTuningsDir)
	if err != nil {
		return err
	}
	if !ok {
		return nil
	}
	dir, err := guest.Open(padAudioTuningsDir)
	if err != nil {
		return err
	}
	entries, err := dir.ReadDir(-1)
	dir.Close()
	if err != nil {
		return err
	}

	emptyPropstrip, err := plist.Marshal(map[string]any{"Boxes": []any{}}, plist.BinaryFormat)
	if err != nil {
		return err
	}

	// Phase 1: validate and prepare all replacements in memory (no writes to disk).
	rewrites := map[string]pendingAudioWrite{}
	convertedAny := false
	for _, entry := range entries {
		if !entry.IsDir() || !validTuningName(entry.Name()) {
			continue
		}
		boardRel := filepath.Join(padAudioTuningsDir, entry.Name())
		if ok, err := isDirNoSymlink(guest, boardRel); err != nil {
			return err
		} else if !ok {
			continue
		}
		vadRel := filepath.Join(boardRel, "VAD")
		if ok, err := isDirNoSymlink(guest, vadRel); err != nil {
			return err
		} else if !ok {
			continue
		}
		cfgRel := filepath.Join(vadRel, "graph_configurations.plist")
		if ok, err := isRegularNoSymlink(guest, cfgRel); err != nil {
			return err
		} else if !ok {
			continue
		}
		rawCfg, cfgMode, cfgXattrs, err := readGuestFileWithMeta(guest, cfgRel)
		if err != nil {
			return err
		}
		var doc map[string]any
		if _, err := plist.Unmarshal(rawCfg, &doc); err != nil {
			return fmt.Errorf("%s: %w", cfgRel, err)
		}
		configs, ok := doc["Configurations"].(map[string]any)
		if !ok {
			continue
		}

		graphs := map[string]padSpeakerGraphSpec{}
		austrips := map[string]bool{}
		propstrips := map[string]bool{}

		for key, rawEntry := range configs {
			if !strings.HasPrefix(key, "speaker_") {
				continue
			}
			cfg, ok := rawEntry.(map[string]any)
			if !ok {
				continue
			}
			needsDownmix := speakerNeedsDownmix(cfg)
			graphName, hasGraphName := cfg["graph"].(string)
			graphOK := false
			if hasGraphName && validTuningName(graphName) {
				gRel := filepath.Join(vadRel, graphName+".dspg")
				exists, err := isRegularNoSymlink(guest, gRel)
				if err != nil {
					return err
				}
				graphOK = exists
			}
			if !graphOK {
				if needsDownmix {
					// Never stamp the root if any board needing downmix lacks a convertible graph.
					return nil
				}
				continue
			}
			var inCh uint64 = 2
			if bcc, ok := cfg["busChannelCounts"].([]any); ok {
				for i, rawPair := range bcc {
					pair, ok := rawPair.([]any)
					if !ok || len(pair) < 2 {
						continue
					}
					if parsed, ok := asUint64(pair[0]); ok && i == 0 && parsed > 0 {
						inCh = parsed
					}
					pair[1] = uint64(2)
					bcc[i] = pair
				}
				cfg["busChannelCounts"] = bcc
			}
			if props, ok := cfg["properties"].([]any); ok {
				filtered := make([]any, 0, len(props))
				for _, rp := range props {
					pm, ok := rp.(map[string]any)
					if ok && pm["ID"] == "iods" {
						continue
					}
					filtered = append(filtered, rp)
				}
				if len(filtered) == 0 {
					delete(cfg, "properties")
				} else {
					cfg["properties"] = filtered
				}
			}
			volCmd := "vtvs"
			if vcs, ok := cfg["volumeCommands"].([]any); ok {
				for _, vc := range vcs {
					if s, ok := vc.(string); ok && s == "vugd" {
						volCmd = "vugd"
						break
					}
				}
			}
			prev, exists := graphs[graphName]
			if !exists || (prev.volCmd != "vugd" && volCmd == "vugd") {
				graphs[graphName] = padSpeakerGraphSpec{inChannels: inCh, volCmd: volCmd}
			}
			if a, ok := cfg["austrip"].(string); ok && validTuningName(a) {
				austrips[a] = true
			}
			if p, ok := cfg["propstrip"].(string); ok && validTuningName(p) {
				propstrips[p] = true
			}
		}
		if len(graphs) == 0 {
			continue
		}

		subBoard := filepath.Join(entry.Name(), "VAD")
		for g, spec := range graphs {
			gRel := filepath.Join(vadRel, g+".dspg")
			orig, mode, xattrs, err := readGuestFileWithMeta(guest, gRel)
			if err != nil {
				return err
			}
			rel := filepath.Join(subBoard, g+".dspg")
			rewrites[rel] = pendingAudioWrite{
				rel:    rel,
				data:   []byte(passthroughDSPGraph(g, spec)),
				orig:   orig,
				mode:   mode,
				xattrs: xattrs,
			}
		}
		for a := range austrips {
			aRel := filepath.Join(vadRel, a+".austrip")
			if ok, err := isRegularNoSymlink(guest, aRel); err != nil {
				return err
			} else if !ok {
				continue
			}
			raw, mode, xattrs, err := readGuestFileWithMeta(guest, aRel)
			if err != nil {
				return err
			}
			out, err := rewriteSpeakerAustrip(raw)
			if err != nil {
				return fmt.Errorf("%s: %w", aRel, err)
			}
			rel := filepath.Join(subBoard, a+".austrip")
			rewrites[rel] = pendingAudioWrite{
				rel:    rel,
				data:   out,
				orig:   raw,
				mode:   mode,
				xattrs: xattrs,
			}
		}
		for p := range propstrips {
			pRel := filepath.Join(vadRel, p+".propstrip")
			if ok, err := isRegularNoSymlink(guest, pRel); err != nil {
				return err
			} else if !ok {
				continue
			}
			orig, mode, xattrs, err := readGuestFileWithMeta(guest, pRel)
			if err != nil {
				return err
			}
			rel := filepath.Join(subBoard, p+".propstrip")
			rewrites[rel] = pendingAudioWrite{
				rel:    rel,
				data:   emptyPropstrip,
				orig:   orig,
				mode:   mode,
				xattrs: xattrs,
			}
		}
		outCfg, err := plist.Marshal(doc, plist.BinaryFormat)
		if err != nil {
			return fmt.Errorf("%s: %w", cfgRel, err)
		}
		rel := filepath.Join(subBoard, "graph_configurations.plist")
		rewrites[rel] = pendingAudioWrite{
			rel:    rel,
			data:   outCfg,
			orig:   rawCfg,
			mode:   cfgMode,
			xattrs: cfgXattrs,
		}
		convertedAny = true
	}

	if !convertedAny || len(rewrites) == 0 {
		return nil
	}

	// Phase 2A: stage complete migrated tree + stamp and swap atomically.
	if err := stageTuningsDir(guest, stagePath, rewrites); err != nil {
		return err
	}
	err = audioExchangeDirs(stagePath, livePath)
	if err == nil {
		_ = os.RemoveAll(stagePath)
		return nil
	}
	_ = os.RemoveAll(stagePath)
	if !errors.Is(err, syscall.ENOSYS) && !errors.Is(err, syscall.EINVAL) && !errors.Is(err, syscall.EOPNOTSUPP) {
		return err
	}

	// Phase 2B: fallback when atomic directory exchange is unsupported.
	// Persist every original file to backupPath before modifying any live file.
	if err := os.RemoveAll(backupPath); err != nil {
		return err
	}
	for _, w := range rewrites {
		dst := filepath.Join(backupPath, w.rel)
		if err := os.MkdirAll(filepath.Dir(dst), 0o755); err != nil {
			_ = os.RemoveAll(backupPath)
			return err
		}
		if err := writeFileAtomicWithXattrs(dst, w.orig, w.mode, w.xattrs); err != nil {
			_ = os.RemoveAll(backupPath)
			return err
		}
	}
	for _, w := range rewrites {
		if err := writeFileAtomicWithXattrs(filepath.Join(livePath, w.rel), w.data, w.mode, w.xattrs); err != nil {
			if rerr := restoreAudioBackup(livePath, backupPath); rerr != nil {
				return fmt.Errorf("%w (rollback failed: %v)", err, rerr)
			}
			return err
		}
	}
	if err := writeFileAtomic(stampPath, []byte(padStereoAudioVersion)); err != nil {
		if rerr := restoreAudioBackup(livePath, backupPath); rerr != nil {
			return fmt.Errorf("%w (rollback failed: %v)", err, rerr)
		}
		return err
	}
	_ = os.RemoveAll(backupPath)
	return nil
}
