// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"encoding/binary"
	"errors"
	"io"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"sync"
	"syscall"
	"testing"
	"time"

	apfs "github.com/blacktop/go-apfs"
	"github.com/blacktop/go-apfs/types"
	"golang.org/x/sys/unix"
)

func TestInstallEntries(t *testing.T) {
	const cache = "dyld_shared_cache_arm64e"
	regular := func(name string) apfs.Entry {
		return apfs.Entry{Name: name, Type: uint16(types.DT_REG)}
	}
	main, large := regular(cache), regular(cache+".81.dyldlinkedit")
	other := regular("other.symbols")
	entries := []apfs.Entry{main, regular(cache + ".atlas"), large, regular(cache + ".symbols"), regular(cache + ".map"), other}
	for _, dir := range []string{iosCacheDir, macCacheDir} {
		filter := installEntries(false, dir)
		if got := filter(dir, slices.Clone(entries)); !slices.Equal(got, []apfs.Entry{large, main, other}) {
			t.Errorf("cache in %s: %v", dir, got)
		}
		if got := filter(dir+"/nested", slices.Clone(entries)); !slices.Equal(got, entries) {
			t.Errorf("filtered another directory: %v", got)
		}
	}
	if got := installEntries(true, "")(iosCacheDir, slices.Clone(entries)); !slices.Equal(got, entries) {
		t.Errorf("filtered the wrong volume: %v", got)
	}
	watch := installEntries(true, iosCacheDir)
	if got := watch("", []apfs.Entry{regular(".file"), other}); !slices.Equal(got, []apfs.Entry{other}) {
		t.Errorf("system root: %v", got)
	}
	if got := watch(iosCacheDir, slices.Clone(entries)); !slices.Equal(got, []apfs.Entry{large, main, other}) {
		t.Errorf("system cache: %v", got)
	}
}

// The System volume's links decide where a cryptex goes, but not out of the root.
func TestCryptexStaysInRoot(t *testing.T) {
	for _, tc := range []struct {
		name, link, at string
		ok             bool
	}{
		{"no link", "", "private/preboot/Cryptexes/OS", true},
		{"a link in the root", "System/Volumes/Preboot", "System/Volumes/Preboot/Cryptexes/OS", true},
		{"a link out of it", "", "", false},
	} {
		t.Run(tc.name, func(t *testing.T) {
			root, outside := t.TempDir(), t.TempDir()
			if err := os.MkdirAll(filepath.Join(root, "private"), 0o755); err != nil {
				t.Fatal(err)
			}
			link := filepath.Join(root, "private/preboot")
			if tc.link != "" {
				if err := os.MkdirAll(filepath.Join(root, tc.link), 0o755); err != nil {
					t.Fatal(err)
				}
				if err := os.Symlink("../"+tc.link, link); err != nil {
					t.Fatal(err)
				}
			} else if !tc.ok {
				if err := os.Symlink(outside, link); err != nil {
					t.Fatal(err)
				}
			}
			err := mkdirInRoot(root, filepath.Join(root, "private/preboot/Cryptexes/OS"))
			if (err == nil) != tc.ok {
				t.Error(err)
			}
			if tc.ok {
				if st, err := os.Stat(filepath.Join(root, tc.at)); err != nil || !st.IsDir() {
					t.Error("no directory at", tc.at, err)
				}
			}
			if entries, err := os.ReadDir(outside); err != nil || len(entries) != 0 {
				t.Errorf("outside the root: %v, %v", entries, err)
			}
		})
	}
}

// A small volume exercises the worker ordering without any firmware fixtures.
type testVolume struct {
	dirs  map[uint64][]apfs.Entry
	files map[uint64]*apfs.File
	links map[uint64]string
}

func (v testVolume) ReadDirID(id uint64) ([]apfs.Entry, error) { return v.dirs[id], nil }
func (v testVolume) Readlink(id uint64) (string, error) {
	if t, ok := v.links[id]; ok {
		return t, nil
	}
	return "first", nil
}
func (v testVolume) OpenFileID(id uint64) (*apfs.File, error) { return v.files[id], nil }

// A subcache can finish before the main file. Its rebase is not idempotent,
// and only the final patch step knows which UUID's patches to apply.
func TestInstallSubcache(t *testing.T) {
	root := t.TempDir()
	dir := filepath.Join(root, iosCacheDir)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		t.Fatal(err)
	}
	b := patchCacheFile(0x1000)
	le.PutUint32(b[0x138:], 0x200)
	le.PutUint32(b[0x13c:], 1)
	le.PutUint64(b[0x200+8:], 0x1000)
	le.PutUint64(b[0x200+16:], 0x1000)
	le.PutUint64(b[0x200+24:], 0x300)
	le.PutUint64(b[0x200+32:], 26)
	le.PutUint32(b[0x300:], 5)
	le.PutUint32(b[0x304:], 0x1000)
	le.PutUint32(b[0x308:], 1)
	le.PutUint64(b[0x310:], 0x10000)
	le.PutUint16(b[0x318:], 0x88)
	le.PutUint64(b[0x1088:], 0x123)
	v := testVolume{files: map[uint64]*apfs.File{1: {ReaderAt: bytes.NewReader(b), Size: int64(len(b))}}}
	e := &extractor{extractOptions: installOptions(root, false, iosCacheDir)}
	const main = "dyld_shared_cache_arm64e"
	first := &fileTarget{path: filepath.Join(dir, main+".01.dylddata")}
	alias := filepath.Join(root, "alias")
	for _, path := range []string{alias, first.path} {
		if err := e.unpack(v, make([]byte, 1024), fileJob{id: 1, path: path, first: first}); err != nil {
			t.Fatal(err)
		}
	}
	check := func(want uint32) {
		t.Helper()
		got, err := os.ReadFile(alias)
		if err != nil {
			t.Fatal(err)
		}
		if rebased := le.Uint64(got[0x1088:]); rebased != 0x10123 {
			t.Fatalf("rebase: got %#x", rebased)
		}
		if word := le.Uint32(got[0x1040:]); word != want {
			t.Fatalf("patch: got %#x, want %#x", word, want)
		}
	}
	check(0x11111111)
	const id = "00000000000000000000000000000000"
	old := activePatches
	patchesByCache[id] = []codePatch{{addr: 0x10040, words: []uint32{0x22222222}}}
	defer func() { delete(patchesByCache, id); activePatches = old }()
	if err := os.WriteFile(filepath.Join(dir, main), make([]byte, 0x100), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := patchCache(dir); err != nil {
		t.Fatal(err)
	}
	check(0x22222222)
}

func TestExtractWorkers(t *testing.T) {
	root := t.TempDir()
	mask := syscall.Umask(extractMask)
	defer syscall.Umask(mask)
	const data = "the same file"
	v := testVolume{
		dirs: map[uint64][]apfs.Entry{
			1: {
				{ID: 2, Name: "first", Type: uint16(types.DT_REG)},
				{ID: 3, Name: "parent", Type: uint16(types.DT_DIR)},
				{ID: 4, Name: "sym", Type: uint16(types.DT_LNK)},
			},
			3: {
				{ID: 2, Name: "alias", Type: uint16(types.DT_REG)},
				{ID: 2, Name: "another", Type: uint16(types.DT_REG)},
				{ID: 5, Name: "empty", Type: uint16(types.DT_DIR)},
				{ID: 6, Name: "exec", Type: uint16(types.DT_REG)},
			},
		},
		files: map[uint64]*apfs.File{
			2: {Mode: 0o464, ReaderAt: strings.NewReader(data), Size: int64(len(data))},
			3: {Mode: os.ModeDir | os.ModeSticky | 0o777},
			5: {Mode: os.ModeDir | 0o555},
			6: {Mode: 0o555},
		},
	}
	path := func(name string) string { return filepath.Join(root, name) }
	if err := os.WriteFile(path("first"), []byte("old contents to truncate"), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := os.Mkdir(path("parent"), 0o700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path("parent/alias"), []byte("stale"), 0o600); err != nil {
		t.Fatal(err)
	}
	e := &extractor{jobs: make(chan fileJob, 8), first: map[uint64]*fileTarget{}}
	if err := e.dir(v, 1, root, "", nil); err != nil {
		t.Fatal(err)
	}
	close(e.jobs)
	// Process both aliases before the original name. Either worker can win the write.
	original := <-e.jobs
	if original.path != path("first") {
		t.Fatalf("first job: %+v", original)
	}
	var wg sync.WaitGroup
	for j := range e.jobs {
		wg.Go(func() {
			if err := e.unpack(v, make([]byte, 3), j); err != nil {
				t.Error(err)
			}
		})
	}
	wg.Wait()
	if err := e.unpack(v, make([]byte, 3), original); err != nil {
		t.Fatal(err)
	}
	if err := e.finish(); err != nil {
		t.Fatal(err)
	}
	if e.files.Load() != 2 || e.bytes.Load() != int64(len(data)) {
		t.Fatalf("progress counted aliases or directories: %d files, %d bytes", e.files.Load(), e.bytes.Load())
	}
	for name, mode := range map[string]os.FileMode{
		"first": 0o664, "parent": os.ModeDir | os.ModeSticky | 0o777,
		"parent/empty": os.ModeDir | 0o755, "parent/exec": 0o755,
	} {
		info, err := os.Stat(path(name))
		if err != nil || info.Mode() != mode {
			t.Errorf("%s: got %v, %v, want mode %v", name, info, err, mode)
		}
	}
	first, err := os.Stat(path("first"))
	if err != nil {
		t.Fatal(err)
	}
	for _, name := range []string{"parent/alias", "parent/another"} {
		alias, err := os.Stat(path(name))
		if err != nil || !os.SameFile(first, alias) {
			t.Fatalf("missing hard link %s: %v", name, err)
		}
	}
	if b, err := os.ReadFile(path("sym")); err != nil || string(b) != data {
		t.Errorf("symlink read %q, %v", b, err)
	}
}

func TestExtractFailedWriteDoesNotLink(t *testing.T) {
	root := t.TempDir()
	v := testVolume{files: map[uint64]*apfs.File{1: {ReaderAt: strings.NewReader("x"), Size: 2}}}
	e := new(extractor)
	first := &fileTarget{path: filepath.Join(root, "first")}
	for _, name := range []string{"first", "alias"} {
		job := fileJob{id: 1, path: filepath.Join(root, name), rel: name, first: first}
		if err := e.unpack(v, make([]byte, 2), job); !errors.Is(err, io.ErrUnexpectedEOF) {
			t.Fatalf("%s: %v", name, err)
		}
	}
	if _, err := os.Stat(filepath.Join(root, "alias")); !os.IsNotExist(err) {
		t.Fatalf("linked an incomplete file: %v", err)
	}
}

func TestExtractPreservesSetuidAndSetgid(t *testing.T) {
	root := t.TempDir()
	mode := os.ModeSetuid | os.ModeSetgid | 0o4555
	v := testVolume{
		dirs: map[uint64][]apfs.Entry{
			1: {{ID: 2, Name: "sudo", Type: uint16(types.DT_REG)}},
		},
		files: map[uint64]*apfs.File{
			2: {Mode: mode, UID: 0, GID: 80, ReaderAt: strings.NewReader("x"), Size: 1},
		},
	}
	e := &extractor{jobs: make(chan fileJob, 1), first: map[uint64]*fileTarget{}}
	if err := e.dir(v, 1, root, "", nil); err != nil {
		t.Fatal(err)
	}
	close(e.jobs)
	for j := range e.jobs {
		if err := e.unpack(v, make([]byte, 1), j); err != nil {
			t.Fatal(err)
		}
	}
	if err := e.finish(); err != nil {
		t.Fatal(err)
	}
	path := filepath.Join(root, "sudo")
	info, err := os.Stat(path)
	if err != nil {
		t.Fatal(err)
	}
	if info.Mode()&os.ModeSetuid == 0 {
		t.Fatalf("extracted mode %v lost setuid bit", info.Mode())
	}
	if info.Mode()&os.ModeSetgid == 0 {
		t.Fatalf("extracted mode %v lost setgid bit", info.Mode())
	}
	if info.Mode().Perm() != 0o755 {
		t.Fatalf("extracted perm = %#o, want 0755", info.Mode().Perm())
	}
	var owner [8]byte
	n, err := unix.Getxattr(path, "user.idroid.owner", owner[:])
	if err != nil {
		t.Fatal(err)
	}
	if n != len(owner) {
		t.Fatalf("owner xattr size = %d, want %d", n, len(owner))
	}
	if uid, gid := binary.LittleEndian.Uint32(owner[0:4]), binary.LittleEndian.Uint32(owner[4:8]); uid != 0 || gid != 80 {
		t.Fatalf("owner xattr = %d:%d, want 0:80", uid, gid)
	}
}

// Where names differ only in case to the volume but not to the host, a link can meet a folder
// whose files are still queued: they must not follow it.
func TestExtractLinkDoesNotReplaceDirectory(t *testing.T) {
	outside, dest := t.TempDir(), t.TempDir()
	v := testVolume{
		dirs: map[uint64][]apfs.Entry{
			1: {{ID: 3, Name: "x", Type: uint16(types.DT_DIR)}},
			2: {{ID: 4, Name: "x", Type: uint16(types.DT_LNK)}},
			3: {{ID: 5, Name: "file", Type: uint16(types.DT_REG)}},
		},
		links: map[uint64]string{4: outside},
		files: map[uint64]*apfs.File{3: {Mode: 0o755}, 5: {Mode: 0o644}},
	}
	e := &extractor{jobs: make(chan fileJob, 1), first: map[uint64]*fileTarget{}}
	if err := e.dir(v, 1, dest, "", nil); err != nil {
		t.Fatal(err)
	}
	if err := e.dir(v, 2, dest, "", nil); err == nil {
		t.Error("a link replaced a directory")
	}
	if err := e.unpack(v, make([]byte, 64), <-e.jobs); err != nil {
		t.Error(err)
	}
	if _, err := os.Lstat(filepath.Join(outside, "file")); err == nil {
		t.Error("wrote through the link")
	}
}

// 40 directories, each with the next under two names: refused, not walked 2^40 times.
func TestAPFSDirectoryInTwoPlaces(t *testing.T) {
	v := testVolume{dirs: map[uint64][]apfs.Entry{}, files: map[uint64]*apfs.File{}}
	for id := uint64(2); id < 42; id++ {
		v.dirs[id] = []apfs.Entry{{ID: id + 1, Name: "a", Type: uint16(types.DT_DIR)}, {ID: id + 1, Name: "b", Type: uint16(types.DT_DIR)}}
		v.files[id] = &apfs.File{Mode: 0o755}
	}
	for name, walk := range map[string]func() error{
		"apfsNeed": func() error { _, _, err := apfsNeed(v, 2); return err },
		"extract": func() error {
			e := &extractor{jobs: make(chan fileJob, 64), first: map[uint64]*fileTarget{}}
			return e.dir(v, 2, t.TempDir(), "", nil)
		},
	} {
		done := make(chan error, 1)
		go func() { done <- walk() }()
		select {
		case err := <-done:
			if err == nil {
				t.Errorf("%s: no error", name)
			}
		case <-time.After(20 * time.Second):
			t.Fatalf("%s: still walking after 20 seconds", name)
		}
	}
}

func TestExtractAPFSSafety(t *testing.T) {
	outside := t.TempDir()
	outsideFile := filepath.Join(t.TempDir(), "target.txt")
	if err := os.WriteFile(outsideFile, []byte("original"), 0o644); err != nil {
		t.Fatal(err)
	}

	makeExtractor := func() *extractor {
		return &extractor{
			jobs:  make(chan fileJob, 16),
			first: map[uint64]*fileTarget{},
		}
	}

	// 1. Cyclic directories fail cleanly instead of recursing infinitely.
	cyclic := testVolume{
		dirs: map[uint64][]apfs.Entry{
			1: {{ID: 2, Name: "a", Type: uint16(types.DT_DIR)}},
			2: {{ID: 1, Name: "back", Type: uint16(types.DT_DIR)}},
		},
		files: map[uint64]*apfs.File{
			2: {Mode: 0o755},
		},
	}
	stop := make(chan struct{})
	if err := makeExtractor().dir(cyclic, 1, t.TempDir(), "", stop); err == nil || !strings.Contains(err.Error(), "cycle") {
		t.Fatalf("expected cycle error, got %v", err)
	}

	// 2. Empty entry name is rejected.
	emptyName := testVolume{
		dirs: map[uint64][]apfs.Entry{
			1: {{ID: 2, Name: "", Type: uint16(types.DT_REG)}},
		},
	}
	if err := makeExtractor().dir(emptyName, 1, t.TempDir(), "", stop); err == nil || !strings.Contains(err.Error(), "unsafe name") {
		t.Fatalf("expected unsafe name error, got %v", err)
	}

	// 3. Duplicate sibling name (symlink followed by folder) is skipped, preventing escape.
	dup := testVolume{
		dirs: map[uint64][]apfs.Entry{
			1: {
				{ID: 2, Name: "escape", Type: uint16(types.DT_LNK)},
				{ID: 3, Name: "escape", Type: uint16(types.DT_DIR)},
			},
			3: {{ID: 4, Name: "pwned.txt", Type: uint16(types.DT_REG)}},
		},
		links: map[uint64]string{2: outside},
		files: map[uint64]*apfs.File{
			3: {Mode: 0o755},
			4: {Mode: 0o644, ReaderAt: strings.NewReader("bad"), Size: 3},
		},
	}
	dest := t.TempDir()
	dupExt := makeExtractor()
	if err := dupExt.dir(dup, 1, dest, "", stop); err != nil {
		t.Fatalf("duplicate sibling dir failed unexpectedly: %v", err)
	}
	close(dupExt.jobs)
	queued := 0
	for job := range dupExt.jobs {
		queued++
		_ = dupExt.unpack(dup, make([]byte, 64), job)
	}
	if queued != 0 {
		t.Fatalf("duplicate sibling dir queued %d file job(s), want 0", queued)
	}
	if target, err := os.Readlink(filepath.Join(dest, "escape")); err != nil || target != outside {
		t.Fatalf("first symlink sibling changed: target=%q err=%v", target, err)
	}
	if _, err := os.Stat(filepath.Join(outside, "pwned.txt")); err == nil {
		t.Fatal("duplicate sibling folder wrote outside destination through symlink")
	}

	// 4. Pre-existing directory symlink on disk fails mkdir with "not a directory".
	destSym := t.TempDir()
	if err := os.Symlink(outside, filepath.Join(destSym, "sub")); err != nil {
		t.Fatal(err)
	}
	symVol := testVolume{
		dirs: map[uint64][]apfs.Entry{
			1: {{ID: 2, Name: "sub", Type: uint16(types.DT_DIR)}},
			2: {{ID: 3, Name: "pwned.txt", Type: uint16(types.DT_REG)}},
		},
		files: map[uint64]*apfs.File{
			2: {Mode: 0o755},
			3: {Mode: 0o644, ReaderAt: strings.NewReader("bad"), Size: 3},
		},
	}
	if err := makeExtractor().dir(symVol, 1, destSym, "", stop); err == nil || !strings.Contains(err.Error(), "not a directory") {
		t.Fatalf("expected not a directory error, got %v", err)
	}

	// 5. Pre-existing file symlink on disk is refused via O_NOFOLLOW.
	linkPath := filepath.Join(t.TempDir(), "filelink")
	if err := os.Symlink(outsideFile, linkPath); err != nil {
		t.Fatal(err)
	}
	fileVol := testVolume{
		files: map[uint64]*apfs.File{
			1: {Mode: 0o644, ReaderAt: strings.NewReader("overwrite"), Size: 9},
		},
	}
	if err := makeExtractor().file(fileVol, make([]byte, 64), 1, linkPath); err == nil {
		t.Fatal("expected O_NOFOLLOW error when writing over symlink")
	}
	if got, err := os.ReadFile(outsideFile); err != nil || string(got) != "original" {
		t.Fatalf("outsideFile modified: %q, %v", got, err)
	}

	// 6. Negative file size is rejected cleanly.
	negVol := testVolume{
		files: map[uint64]*apfs.File{
			1: {Mode: 0o644, ReaderAt: strings.NewReader(""), Size: -1},
		},
	}
	if err := makeExtractor().file(negVol, make([]byte, 64), 1, filepath.Join(t.TempDir(), "neg")); err == nil {
		t.Fatal("expected error for negative APFS file size")
	}
}

func TestLinkOrCopyFallbackPreservesXattrsModeAndMtime(t *testing.T) {
	dir := t.TempDir()
	src := filepath.Join(dir, "first")
	dst := filepath.Join(dir, "second")
	if err := os.WriteFile(src, []byte("payload"), 0o600); err != nil {
		t.Fatal(err)
	}
	var owner [8]byte
	binary.LittleEndian.PutUint32(owner[0:4], 0)
	binary.LittleEndian.PutUint32(owner[4:8], 80)
	var wantMode [2]byte
	binary.LittleEndian.PutUint16(wantMode[:], 0o444)
	if err := unix.Setxattr(src, "user.idroid.owner", owner[:], 0); err != nil {
		if err == unix.ENOTSUP || err == unix.EOPNOTSUPP {
			t.Skip("filesystem does not support user xattrs")
		}
		t.Fatal(err)
	}
	if err := unix.Setxattr(src, "user.idroid.mode", wantMode[:], 0); err != nil {
		t.Fatal(err)
	}
	if err := unix.Setxattr(src, "user.com.apple.FinderInfo", []byte("finder-info"), 0); err != nil {
		t.Fatal(err)
	}
	if err := unix.Setxattr(src, "user.empty", []byte{}, 0); err != nil {
		t.Fatal(err)
	}
	wantTime := time.Unix(1700000000, 0)
	if err := os.Chtimes(src, wantTime, wantTime); err != nil {
		t.Fatal(err)
	}
	// Read-only mode verifies Fsetxattr runs before Chmod on Linux/Android.
	if err := os.Chmod(src, 0o444); err != nil {
		t.Fatal(err)
	}

	denyLink := func(string, string) error { return syscall.EACCES }
	if err := linkOrCopyWith(src, dst, denyLink); err != nil {
		t.Fatalf("linkOrCopyWith fallback failed: %v", err)
	}
	data, err := os.ReadFile(dst)
	if err != nil || string(data) != "payload" {
		t.Fatalf("copied data = %q, err = %v; want payload", data, err)
	}
	info, err := os.Stat(dst)
	if err != nil {
		t.Fatal(err)
	}
	if info.Mode().Perm() != 0o444 {
		t.Fatalf("copied mode = %#o, want 0444", info.Mode().Perm())
	}
	if !info.ModTime().Equal(wantTime) {
		t.Fatalf("copied mtime = %v, want %v", info.ModTime(), wantTime)
	}
	var buf [64]byte
	n, err := unix.Getxattr(dst, "user.idroid.owner", buf[:])
	if err != nil {
		t.Fatalf("get user.idroid.owner: %v", err)
	}
	if !bytes.Equal(buf[:n], owner[:]) {
		t.Fatalf("user.idroid.owner = %x, want %x", buf[:n], owner)
	}
	n, err = unix.Getxattr(dst, "user.idroid.mode", buf[:])
	if err != nil {
		t.Fatalf("get user.idroid.mode: %v", err)
	}
	if !bytes.Equal(buf[:n], wantMode[:]) {
		t.Fatalf("user.idroid.mode = %x, want %x", buf[:n], wantMode)
	}
	n, err = unix.Getxattr(dst, "user.com.apple.FinderInfo", buf[:])
	if err != nil {
		t.Fatalf("get user.com.apple.FinderInfo: %v", err)
	}
	if string(buf[:n]) != "finder-info" {
		t.Fatalf("user.com.apple.FinderInfo = %q, want finder-info", buf[:n])
	}
	if n, err := unix.Getxattr(dst, "user.empty", buf[:]); err != nil || n != 0 {
		t.Fatalf("user.empty = %d bytes (err=%v), want 0", n, err)
	}

	otaDst := filepath.Join(dir, "ota-second")
	if err := otaLinkWith(src, otaDst, denyLink, copyFileMeta); err != nil {
		t.Fatalf("otaLinkWith fallback failed: %v", err)
	}
	otaData, err := os.ReadFile(otaDst)
	if err != nil || string(otaData) != "payload" {
		t.Fatalf("ota copied data = %q, err = %v; want payload", otaData, err)
	}
	otaInfo, err := os.Stat(otaDst)
	if err != nil {
		t.Fatal(err)
	}
	if otaInfo.Mode().Perm() != 0o444 {
		t.Fatalf("ota copied mode = %#o, want 0444", otaInfo.Mode().Perm())
	}
	if !otaInfo.ModTime().Equal(wantTime) {
		t.Fatalf("ota copied mtime = %v, want %v", otaInfo.ModTime(), wantTime)
	}
	n, err = unix.Getxattr(otaDst, "user.idroid.owner", buf[:])
	if err != nil {
		t.Fatalf("ota get user.idroid.owner: %v", err)
	}
	if !bytes.Equal(buf[:n], owner[:]) {
		t.Fatalf("ota user.idroid.owner = %x, want %x", buf[:n], owner)
	}
	n, err = unix.Getxattr(otaDst, "user.idroid.mode", buf[:])
	if err != nil {
		t.Fatalf("ota get user.idroid.mode: %v", err)
	}
	if !bytes.Equal(buf[:n], wantMode[:]) {
		t.Fatalf("ota user.idroid.mode = %x, want %x", buf[:n], wantMode)
	}

	failDst := filepath.Join(dir, "fail-dst")
	wantErr := errors.New("boom")
	err = copyFileMetaWith(src, failDst, func(int, int) error { return wantErr })
	if !errors.Is(err, wantErr) {
		t.Fatalf("copyFileMetaWith err = %v, want %v", err, wantErr)
	}
	if _, statErr := os.Lstat(failDst); !os.IsNotExist(statErr) {
		t.Fatalf("expected failed copyFileMetaWith destination to be removed, stat err = %v", statErr)
	}
}
