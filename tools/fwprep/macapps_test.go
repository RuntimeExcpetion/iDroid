// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"encoding/binary"
	"errors"
	"hash/crc32"
	"os"
	"os/exec"
	"path/filepath"
	"syscall"
	"testing"
	"unicode/utf16"

	"golang.org/x/sys/unix"
)

// A synthetic catalog (TN1150). Leave an Applications link outside the
// bundle and split both the catalog and a file across discontiguous extents.
func appFixture(t *testing.T, app, link string, damage func([]byte)) []byte {
	t.Helper()
	const block = 4096
	be := binary.BigEndian
	raw := make([]byte, 12*block)
	h := raw[1024:1536]
	copy(h, "H+")
	be.PutUint32(h[40:], block)
	be.PutUint32(h[44:], uint32(len(raw)/block))
	fork := func(desc []byte, size int, indexes ...int) {
		be.PutUint64(desc, uint64(size))
		be.PutUint32(desc[12:], uint32(len(indexes)))
		for i, index := range indexes {
			be.PutUint32(desc[16+8*i:], uint32(index))
			be.PutUint32(desc[20+8*i:], 1)
		}
	}
	fork(h[272:], block*3, 1, 4, 2)
	head := raw[block:]
	head[8] = 1
	be.PutUint32(head[24:], 1)
	be.PutUint32(head[28:], 2)
	be.PutUint16(head[32:], block)
	be.PutUint32(head[36:], 3)
	count := 0
	a, b := raw[4*block:5*block], raw[2*block:3*block]
	be.PutUint32(a, 2)
	be.PutUint32(b[4:], 1)
	cursor, n := 14, 0
	leaf := a
	add := func(parent, id uint32, name string, mode uint16, data string, indexes ...int) {
		leaf[8] = 0xff
		be.PutUint16(leaf[block-2*(n+1):], uint16(cursor))
		units := utf16.Encode([]rune(name))
		r := leaf[cursor:]
		be.PutUint16(r, uint16(6+2*len(units)))
		be.PutUint32(r[2:], parent)
		be.PutUint16(r[6:], uint16(len(units)))
		for i, u := range units {
			be.PutUint16(r[8+2*i:], u)
		}
		r = r[8+2*len(units):]
		be.PutUint32(r[8:], id)
		be.PutUint16(r[42:], mode)
		cursor += 8 + 2*len(units)
		if mode == 0 {
			be.PutUint16(r, 1)
			cursor += 88
		} else {
			be.PutUint16(r, 2)
			fork(r[88:], len(data), indexes...)
			for i, index := range indexes {
				copy(raw[index*block:(index+1)*block], data[i*block:])
			}
			cursor += 248
		}
		count++
		n++
		be.PutUint16(leaf[10:], uint16(n))
		be.PutUint16(leaf[block-2*(n+1):], uint16(cursor))
	}
	add(1, 2, "Volume", 0, "")
	add(2, 16, "Applications", 0120777, "/Applications", 3)
	add(2, 17, app, 0, "")
	add(17, 18, "Contents", 0, "")
	leaf, cursor, n = b, 14, 0
	add(18, 19, "Info.plist", 0100644, "test", 5)
	add(18, 20, "MacOS", 0, "")
	add(18, 21, "Alias", 0120777, link, 6)
	add(20, 22, "Test", 0106755, string(bytes.Repeat([]byte("abc"), 1800)), 9, 7)
	add(20, 23, "Empty", 0100644, "")
	be.PutUint32(head[20:], uint32(count))
	if damage != nil {
		damage(raw)
	}
	img := buildSyntheticUDIF(t, []synthChunk{{kind: udifZlib, sectors: uint64(len(raw) / 512), payload: compressZlib(t, raw)}})
	trailer := img[len(img)-512:]
	end := be.Uint64(trailer[216:])
	be.PutUint64(trailer[32:], end)
	be.PutUint32(trailer[80:], 2)
	be.PutUint32(trailer[84:], 32)
	be.PutUint32(trailer[88:], crc32.ChecksumIEEE(img[:end]))
	return img
}

func appDownloads(t *testing.T) (string, string) {
	t.Helper()
	home := t.TempDir()
	dir := filepath.Join(home, "root/Users/darwin/Downloads")
	if err := os.MkdirAll(dir, 0755); err != nil {
		t.Fatal(err)
	}
	return home, dir
}

func TestMacApps(t *testing.T) {
	home, dir := appDownloads(t)
	src := dir + "/Test.DMG"
	image := appFixture(t, "示例.app", "MacOS/Test", nil)
	if err := os.WriteFile(src, image, 0600); err != nil {
		t.Fatal(err)
	}
	q := []byte("0081;12345678;test;")
	attrErr := unix.Setxattr(src, quarantineAttr, q, 0)
	if attrErr != nil && attrErr != unix.ENOTSUP {
		t.Fatal(attrErr)
	}
	if err := unpackMacApps(home, "Test.DMG"); err != nil {
		t.Fatal(err)
	}
	app := dir + "/Test/示例.app"
	p := app + "/Contents/MacOS/Test"
	for _, name := range []string{app, p, app + "/Contents/Alias"} {
		meta, err := os.Stat(name)
		if err != nil || meta.Mode().Perm()&0100 == 0 || meta.Mode()&(os.ModeSetuid|os.ModeSetgid) != 0 {
			t.Fatalf("wrong permissions on %q: %v %v", name, meta, err)
		}
		if attrErr == nil {
			var buf [64]byte
			n, err := unix.Getxattr(name, quarantineAttr, buf[:])
			if err != nil || !bytes.Equal(buf[:n], q) {
				t.Fatalf("quarantine lost on %s: %v", name, err)
			}
		}
	}
	if got, err := os.Readlink(app + "/Contents/Alias"); err != nil || got != "MacOS/Test" {
		t.Fatal(got, err)
	}
	if data, err := os.ReadFile(p); err != nil || !bytes.Equal(data, bytes.Repeat([]byte("abc"), 1800)) {
		t.Fatal("bad contents", err)
	}
	if info, err := os.Stat(app + "/Contents/MacOS/Empty"); err != nil || info.Size() != 0 {
		t.Fatal("empty file", err)
	}
	if _, err := os.Lstat(dir + "/Test/Applications"); !os.IsNotExist(err) {
		t.Fatal("copied external link")
	}
	if err := unpackMacApps(home, "Test.DMG"); !errors.Is(err, os.ErrExist) {
		t.Fatal("replaced existing application", err)
	}
	if data, err := os.ReadFile(src); err != nil || !bytes.Equal(data, image) {
		t.Fatal("source changed", err)
	}
}

// Android starts the panel under umask 0077. The guest sees the host mode, so
// a bundle left at 0700 cannot be read by the guest user once it is moved to
// /Applications (root:admin), and e.g. secinitd's access(R_OK) fails (#5367).
// Entries must keep the modes the unpacker names.
func TestMacAppsUmask(t *testing.T) {
	old := syscall.Umask(0o077)
	defer syscall.Umask(old)
	home, dir := appDownloads(t)
	if err := os.WriteFile(dir+"/Test.DMG", appFixture(t, "示例.app", "MacOS/Test", nil), 0600); err != nil {
		t.Fatal(err)
	}
	if err := unpackMacApps(home, "Test.DMG"); err != nil {
		t.Fatal(err)
	}
	app := dir + "/Test/示例.app"
	for name, want := range map[string]os.FileMode{
		app:                           0755,
		app + "/Contents":             0755,
		app + "/Contents/Info.plist":  0644,
		app + "/Contents/MacOS":       0755,
		app + "/Contents/MacOS/Test":  0755,
		app + "/Contents/MacOS/Empty": 0644,
	} {
		info, err := os.Stat(name)
		if err != nil {
			t.Fatal(err)
		}
		if got := info.Mode().Perm(); got != want {
			t.Errorf("%s: mode %04o, want %04o", name, got, want)
		}
	}
}

// Files compressed by HFS+ keep their contents in an attribute (type 3) or the
// resource fork (type 8).
func TestMacAppsCompressedFiles(t *testing.T) {
	const block = 4096
	be := binary.BigEndian
	text := bytes.Repeat([]byte("compressible "), 6000) // two chunks
	rsrc := tableFork([][]byte{lzvnBytes(t, text[:decmpfsChunk]), lzvnBytes(t, text[decmpfsChunk:])})
	want := map[string][]byte{"MacOS/Test": text, "MacOS/Empty": []byte("in the attribute")}
	compress := func(attrs, extra bool) func([]byte) {
		return func(raw []byte) {
			record := func(name string) []byte {
				leaf := raw[2*block : 3*block] // where appFixture puts both files
				at := bytes.Index(leaf, utf16BE(name)) + 2*len(name)
				return leaf[at : at+248]
			}
			fork := func(desc []byte, size, start, blocks int) {
				be.PutUint64(desc, uint64(size))
				be.PutUint32(desc[12:], uint32(blocks))
				be.PutUint32(desc[16:], uint32(start))
				be.PutUint32(desc[20:], uint32(blocks))
			}
			for _, name := range []string{"Test", "Empty"} {
				r := record(name)
				r[41] = hfsCompressed
				clear(r[88:168])
			}
			copy(raw[8*block:], rsrc)
			fork(record("Test")[168:], len(rsrc), 8, 1)
			if extra {
				fork(record("Empty")[168:], len(rsrc), 8, 1)
			}
			if !attrs {
				return
			}
			// The attributes file: a header node and a leaf.
			fork(raw[1024+352:], 2*block, 10, 2)
			head, leaf := raw[10*block:], raw[11*block:]
			head[8] = 1
			be.PutUint32(head[24:], 1)
			be.PutUint32(head[28:], 1)
			be.PutUint16(head[32:], block)
			be.PutUint32(head[36:], 2)
			leaf[8] = 0xff
			be.PutUint16(leaf[10:], 2)
			at := 14
			for i, a := range []struct {
				id    uint32
				value []byte
			}{
				{22, decmpfsAttr(8, len(text), nil)},
				{23, decmpfsAttr(3, len(want["MacOS/Empty"]), zlibBytes(want["MacOS/Empty"]))},
			} {
				be.PutUint16(leaf[block-2*(i+1):], uint16(at))
				name := utf16BE(decmpfsName)
				be.PutUint16(leaf[at:], uint16(12+len(name)))
				be.PutUint32(leaf[at+4:], a.id)
				be.PutUint16(leaf[at+12:], uint16(len(name)/2))
				copy(leaf[at+14:], name)
				at += 14 + len(name)
				be.PutUint32(leaf[at:], 0x10)
				be.PutUint32(leaf[at+12:], uint32(len(a.value)))
				copy(leaf[at+16:], a.value)
				at += 16 + (len(a.value)+1)&^1
			}
			be.PutUint16(leaf[block-6:], uint16(at))
		}
	}
	for _, tc := range []struct {
		name         string
		attrs, extra bool
	}{
		{"compressed files", true, false},
		{"compressed files without their attribute", false, false},
		{"a resource fork next to contents in the attribute", true, true},
	} {
		home, dir := appDownloads(t)
		image := appFixture(t, "Test.app", "MacOS/Test", compress(tc.attrs, tc.extra))
		if err := os.WriteFile(dir+"/Test.dmg", image, 0600); err != nil {
			t.Fatal(err)
		}
		err := unpackMacApps(home, "Test.dmg")
		if !tc.attrs || tc.extra {
			if !errors.Is(err, errDMGFormat) {
				t.Fatal(tc.name, "accepted", err)
			}
			continue
		}
		if err != nil {
			t.Fatal(err)
		}
		for name, data := range want {
			p := dir + "/Test/Test.app/Contents/" + name
			if got, err := os.ReadFile(p); err != nil || !bytes.Equal(got, data) {
				t.Fatalf("%s: %d bytes, want %d: %v", name, len(got), len(data), err)
			}
		}
		if info, err := os.Stat(dir + "/Test/Test.app/Contents/MacOS/Test"); err != nil || info.Mode().Perm()&0100 == 0 {
			t.Fatal("compressed program is not executable", err)
		}
	}
}

func TestMacAppsRecoverInterruptedExtraction(t *testing.T) {
	home, dir := appDownloads(t)
	stage := filepath.Join(home, "mac-apps.new")
	if err := os.MkdirAll(stage+"/Partial.app", 0700); err != nil {
		t.Fatal(err)
	}
	image := appFixture(t, "Sample.app", "MacOS/Test", nil)
	if err := os.WriteFile(dir+"/Test.dmg", image, 0600); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink(dir, stage+"/Partial.app/link"); err != nil {
		t.Fatal(err)
	}
	active, err := os.Open(home)
	if err != nil {
		t.Fatal(err)
	}
	defer active.Close()
	if err := unix.Flock(int(active.Fd()), unix.LOCK_EX|unix.LOCK_NB); err != nil {
		t.Fatal(err)
	}
	if err := unpackMacApps(home, "Test.dmg"); !errors.Is(err, unix.EWOULDBLOCK) {
		t.Fatal("another extractor entered the staging area", err)
	}
	if _, err := os.Lstat(stage + "/Partial.app/link"); err != nil {
		t.Fatal("removed active extraction", err)
	}
	if err := active.Close(); err != nil {
		t.Fatal(err)
	}
	if err := unpackMacApps(home, "Test.dmg"); err != nil {
		t.Fatal(err)
	}
	for _, name := range []string{stage, dir + "/Test/Partial.app"} {
		if _, err := os.Lstat(name); !os.IsNotExist(err) {
			t.Fatalf("left interrupted extraction at %s: %v", name, err)
		}
	}
	if _, err := os.Stat(dir + "/Test/Sample.app/Contents/MacOS/Test"); err != nil {
		t.Fatal(err)
	}
}

func TestMacAppsRejectsPartialCopies(t *testing.T) {
	be := binary.BigEndian
	for _, tc := range []struct {
		name, app, link string
		damage          func([]byte)
	}{
		{"no apps", "Folder", "MacOS/Test", nil},
		{"traversal", "../Outside.app", "MacOS/Test", nil},
		{"outside link", "Test.app", "../../Test.dmg", nil},
		{"absolute link", "Test.app", "/Applications", nil},
		{"nul link", "Test.app", "MacOS/Te\x00st", nil},
		{"loop", "Test.app", "Alias", nil},
		{"missing target", "Test.app", "missing", nil},
		{"bad offset", "Test.app", "MacOS/Test", func(b []byte) { be.PutUint16(b[3*4096-2:], 4095) }},
		{"cycle", "Test.app", "MacOS/Test", func(b []byte) { be.PutUint32(b[4*4096:], 1) }},
		{"bad extent", "Test.app", "MacOS/Test", func(b []byte) { be.PutUint32(b[1024+272+16:], 99) }},
		{"checksum", "Test.app", "MacOS/Test", nil},
	} {
		t.Run(tc.name, func(t *testing.T) {
			home, dir := appDownloads(t)
			img := appFixture(t, tc.app, tc.link, tc.damage)
			if tc.name == "checksum" {
				img[0] ^= 1
			}
			if err := os.WriteFile(dir+"/Test.dmg", img, 0600); err != nil {
				t.Fatal(err)
			}
			err := unpackMacApps(home, "Test.dmg")
			if err == nil {
				t.Fatal("image accepted")
			}
			if tc.name == "nul link" && !errors.Is(err, errDMGFormat) {
				t.Fatalf("expected errDMGFormat for nul link, got %v", err)
			}
			for _, where := range []string{home, dir} {
				if files, err := os.ReadDir(where); err != nil || len(files) != 1 {
					t.Fatalf("left files at %s: %v %v", where, files, err)
				}
			}
		})
	}
}

func TestMacAppsDuplicateEntryReportsFormatError(t *testing.T) {
	be := binary.BigEndian
	home, dir := appDownloads(t)
	// Append a duplicate "Test" catalog record with a distinct CNID so the
	// directory yields two entries with the same name.
	image := appFixture(t, "Test.app", "MacOS/Test", func(b []byte) {
		head := b[4096:]
		be.PutUint32(head[20:], be.Uint32(head[20:])+1)
		leaf := b[2*4096 : 3*4096]
		count := int(be.Uint16(leaf[10:]))
		testOff := int(be.Uint16(leaf[4096-2*4:]))
		testEnd := int(be.Uint16(leaf[4096-2*5:]))
		freeOff := int(be.Uint16(leaf[4096-2*(count+1):]))
		rec := append([]byte(nil), leaf[testOff:testEnd]...)
		keyLen := int(be.Uint16(rec)) + 2
		be.PutUint32(rec[keyLen+8:], 24)
		copy(leaf[freeOff:], rec)
		be.PutUint16(leaf[10:], uint16(count+1))
		be.PutUint16(leaf[4096-2*(count+2):], uint16(freeOff+len(rec)))
	})
	if err := os.WriteFile(dir+"/Test.dmg", image, 0600); err != nil {
		t.Fatal(err)
	}
	err := unpackMacApps(home, "Test.dmg")
	if !errors.Is(err, errDMGFormat) {
		t.Fatalf("duplicate entry returned %v, want errDMGFormat", err)
	}
	if errors.Is(err, os.ErrExist) {
		t.Fatalf("duplicate entry must not look like destination os.ErrExist: %v", err)
	}
}

func TestMacAppsRejectsLinksToDownloads(t *testing.T) {
	home, dir := appDownloads(t)
	moved := dir + "-moved"
	if err := os.Rename(dir, moved); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink(moved, dir); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(moved+"/Test.dmg", appFixture(t, "Test.app", "MacOS/Test", nil), 0600); err != nil {
		t.Fatal(err)
	}
	if err := unpackMacApps(home, "Test.dmg"); err == nil {
		t.Fatal("followed relocated Downloads")
	}
	if err := os.Remove(dir); err != nil {
		t.Fatal(err)
	}
	if err := os.Rename(moved, dir); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink("Test.dmg", dir+"/Link.dmg"); err != nil {
		t.Fatal(err)
	}
	if err := unpackMacApps(home, "Link.dmg"); err == nil {
		t.Fatal("followed a download link")
	}
}

func TestMacAppsHdiutil(t *testing.T) {
	if _, err := exec.LookPath("hdiutil"); err != nil {
		t.Skip("no hdiutil")
	}
	for _, fs := range []string{"HFS+", "APFS"} {
		t.Run(fs, func(t *testing.T) {
			home, dir := appDownloads(t)
			base := filepath.Join(home, "source")
			src := filepath.Join(base, "Test.app/Contents")
			if err := os.MkdirAll(src, 0755); err != nil {
				t.Fatal(err)
			}
			if err := os.WriteFile(src+"/Info.plist", []byte("test"), 0644); err != nil {
				t.Fatal(err)
			}
			if err := os.Symlink("Info.plist", src+"/alias"); err != nil {
				t.Fatal(err)
			}
			out, err := exec.Command("hdiutil", "create", "-quiet", "-fs", fs, "-volname", "Test", "-srcfolder", base, "-format", "UDZO", dir+"/Test.dmg").CombinedOutput()
			if err != nil {
				t.Skipf("hdiutil create: %v: %s", err, out)
			}
			if err := unpackMacApps(home, "Test.dmg"); err != nil {
				t.Fatal(err)
			}
			if b, err := os.ReadFile(dir + "/Test/Test.app/Contents/alias"); err != nil || string(b) != "test" {
				t.Fatal(err)
			}
		})
	}
}
