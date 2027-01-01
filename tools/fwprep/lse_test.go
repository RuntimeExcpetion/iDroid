// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bufio"
	"bytes"
	"fmt"
	"os"
	"path/filepath"
	"testing"
)

// What effect says of instructions with x16, x17 and x30 in them. Encodings from llvm-mc.
func TestLseEffect(t *testing.T) {
	const x16, x17, x30 = regX16, regX17, regX30
	for _, c := range []struct {
		name          string
		word          uint32
		reads, writes uint8
		next          flow
	}{
		{"ret", 0xD65F03C0, x30, x16 | x17, flowEnd},
		{"bl", 0x94000001, 0, regsAll, flowEnd},
		{"blr x16", 0xD63F0200, x16, x17 | x30, flowEnd},
		{"br x16", 0xD61F0200, regsAll, 0, flowEnd},
		{"ldp x29, x30, [sp], #16", 0xA8C17BFD, 0, x30, flowNext},
		{"stp x29, x30, [sp, #-16]!", 0xA9BF7BFD, x30, 0, flowNext},
		{"ldp x17, x16, [x16]", 0xA9404211, x16, x17, flowNext},
		{"mov x16, x17", 0xAA1103F0, x17, x16, flowNext},
		{"movk x16, #1", 0xF2800030, x16, 0, flowNext},
		{"movz x16, #1", 0xD2800030, 0, x16, flowNext},
		{"adrp x17", 0x90000011, 0, x17, flowNext},
		{"add x16, x16, #1", 0x91000610, x16, 0, flowNext},
		{"ldr x16, [x0]", 0xF9400010, 0, x16, flowNext},
		{"str x16, [x0]", 0xF9000010, x16, 0, flowNext},
		{"ldr q16, [x0]", 0x3DC00010, 0, 0, flowNext},
		{"ldr q16, [x17]", 0x3DC00230, x17, 0, flowNext},
		{"fmov x16, d0", 0x9E660010, x16, 0, flowNext}, // a doubt
		{"bfi x16, x0, #0, #8", 0xB3401C10, x16, 0, flowNext},
		{"cbz x17", 0xB4000051, x17, 0, flowBranch},
		{"ccmp x16, x0, #0, eq", 0xFA400200, x16, 0, flowNext},
		{"casp x16, x17, x0, x1, [x2]", 0x48307C40, regsAll, 0, flowNext},
		{"svc #0x80", 0xD4001001, regsAll, 0, flowEnd},
		{"brk #1", 0xD4200020, 0, regsAll, flowEnd},
		{"paciasp", 0xD503233F, regsAll, 0, flowNext},
		{"nop", 0xD503201F, 0, 0, flowNext},
	} {
		if r, w, n, _ := effect(c.word, false); r != c.reads || w&^r != c.writes&^r || n != c.next {
			t.Errorf("%s: reads %#b writes %#b next %d, want %#b %#b %d", c.name, r, w, n, c.reads, c.writes, c.next)
		}
	}
	// Written by hand, a call may be given values in x16 and x17.
	if r, _, _, _ := effect(0x94000001, true); r != x16|x17 {
		t.Errorf("bl by hand reads %#b", r)
	}
}

func TestLseInCode(t *testing.T) {
	for _, c := range []struct {
		name  string
		words []uint32
		want  bool
	}{
		{"SHA-512's constants (FIPS 180-4)", []uint32{0x78A5636F, 0x84C87814, 0x8CC70208}, false},
		{"before a word that is not allocated", []uint32{0xF8E20021, 0xD503201F, 0x00000001}, false},
		{"before no operation of two sources", []uint32{0xF8E20021, 0xD503201F, 0x9AC2FC20}, false},
		{"before no vector instruction", []uint32{0xF8E20021, 0x3E000000}, false},
		{"a table behind a call", []uint32{0xF8E20021, 0x94000010, 0x00000001}, true},
		{"a section's end", []uint32{0xF8E20021}, true},
	} {
		var b []byte
		for _, w := range c.words {
			b = le.AppendUint32(b, w)
		}
		if !isLse(c.words[0]) || inCode(b, 0, uint64(len(b))) != c.want {
			t.Errorf("%s: in code: %v", c.name, !c.want)
		}
	}
}

func TestLseLiveness(t *testing.T) {
	const (
		nop = 0xD503201F
		bl  = 0x94000100
		pop = 0xA8C17BFD // ldp x29, x30, [sp], #16
		use = 0xF9000010 // str x16, [x0]
	)
	for _, c := range []struct {
		name  string
		words []uint32
		live  uint8
	}{
		{"a leaf", []uint32{nop, insnRet}, regX30},
		{"before a call", []uint32{nop, bl}, 0},
		{"a frame's end", []uint32{nop, pop, insnRet}, 0},
		{"a branch to a use", []uint32{nop, 0x54000040 /* b.eq +8 */, bl, use, bl}, regX16},
		{"a loop", []uint32{nop, 0xB5FFFFE0 /* cbnz x0, -4 */, bl}, 0},
		{"a loop with no end", []uint32{nop, 0x14000000}, 0},
		{"past the mapping's end", []uint32{nop, nop}, regsAll},
		{"out of the mapping", []uint32{nop, 0x17FFFF00}, regsAll},
	} {
		var b []byte
		for _, w := range c.words {
			b = le.AppendUint32(b, w)
		}
		l := liveness{words: b}
		if got := l.after(0, false); got != c.live {
			t.Errorf("%s: live %#b, want %#b", c.name, got, c.live)
		}
	}
}

// lseCache is a cache of one file in dir: an image with the code words, and data 32 MiB on.
func lseCache(t *testing.T, dir string, code []uint32) (string, uint64) {
	t.Helper()
	b, m := pauthImage("/usr/lib/libexample.dylib")
	copy(b, "dyld_v1  arm64e")
	copy(b[0x58:], "0123456789abcdef")
	le.PutUint32(b[0x10:], 0x200)
	le.PutUint32(b[0x14:], 2)
	for i, x := range []mapping{m, {addr: m.addr + 32<<20, size: 0x1000, foff: 0, initp: 3}} {
		p := b[0x200+32*i:]
		le.PutUint64(p, x.addr)
		le.PutUint64(p[8:], x.size)
		le.PutUint64(p[16:], x.foff)
		le.PutUint32(p[28:], x.initp)
	}
	le.PutUint64(b[m.foff+32+72+40:], uint64(4*len(code))) // __text's size
	for i, w := range code {
		le.PutUint32(b[m.foff+0x1000+4*uint64(i):], w)
	}
	path := filepath.Join(dir, "dyld_shared_cache_arm64e")
	if err := os.WriteFile(path, b, 0o600); err != nil {
		t.Fatal(err)
	}
	return path, m.foff + 0x1000
}

func TestRewriteLse(t *testing.T) {
	const (
		ldadd = 0xF8E20021 // ldaddal x2, x1, [x1]
		casal = 0xC8E3FC24 // casal x3, x4, [x1]
		bl    = 0x94000010
		ret   = 0xD65F03C0
		nop   = 0xD503201F
	)
	// The first two are where x30 is not needed any more, the third just before a RET.
	code := []uint32{ldadd, bl, ldadd, bl, casal, ret}
	dir := t.TempDir()
	path, at := lseCache(t, dir, code)
	read := func() []byte {
		t.Helper()
		b, err := os.ReadFile(path)
		if err != nil {
			t.Fatal(err)
		}
		return b
	}
	files := func() lseFiles {
		t.Helper()
		f, err := readLse(dir, []byte("0123456789abcdef"))
		if err != nil {
			t.Fatal(err)
		}
		return f
	}
	before := read()
	restored := func() []byte {
		b := read()
		files().original(b[at:at+uint64(4*len(code))], 0x180001000)
		return b
	}
	run := func() {
		t.Helper()
		if err := rewriteLse(dir); err != nil {
			t.Fatal(err)
		}
	}

	// A file of an earlier install, which nothing branches to, goes.
	stale := make([]byte, lseHeader)
	copy(stale, lseMagic)
	copy(stale[8:], "0123456789abcdef")
	le.PutUint64(stale[24:], 0x180000000)
	stalePath := filepath.Join(dir, "idroid-lse-181000000")
	if err := os.WriteFile(stalePath, stale, 0o600); err != nil {
		t.Fatal(err)
	}
	run()
	if _, err := os.Stat(stalePath); !os.IsNotExist(err) {
		t.Error("a file that nothing uses is still there")
	}
	once := read()
	w := words(once, at, at+8, at+16)
	if w[0]>>26 != 0x25 || w[1]>>26 != 0x25 || w[2]>>26 != 5 {
		t.Errorf("sites are %#x: not BL, BL and B", w)
	}
	f := files()
	if len(f) != 1 {
		t.Fatalf("%d files, not one", len(f))
	}
	if a, b := w[0]&0x3FFFFFF, w[1]&0x3FFFFFF; a != b+2 {
		t.Error("the same atomic twice has two loops")
	}
	if got := restored(); !bytes.Equal(got, before) {
		t.Error("the atomics did not come back")
	}

	// Again: nothing to do. With one more: a second file, and the first one stays as it was.
	run()
	if !bytes.Equal(read(), once) || len(files()) != 1 {
		t.Error("a second run changed something")
	}
	b := read()
	le.PutUint32(b[at+8:], ldadd)
	if err := os.WriteFile(path, b, 0o600); err != nil {
		t.Fatal(err)
	}
	run()
	now := files()
	if len(now) != 2 || now[0].at == now[1].at {
		t.Fatalf("not two files: %v", len(now))
	}
	for _, n := range now {
		if n.at == f[0].at && !bytes.Equal(n.b, f[0].b) {
			t.Error("the first file changed")
		}
	}
	if got := restored(); !bytes.Equal(got, before) {
		t.Error("the atomics of two files did not come back")
	}

	// A code patch finds the firmware's words, once; one that is made leaves the rest alone.
	old := activePatches
	defer func() { activePatches = old }()
	activePatches = []codePatch{{addr: 0x180001010, expect: []uint32{casal, ret}, words: []uint32{nop, ret}}}
	for range 2 {
		b := read()
		if err := unpatchedAtomics(dir, b); err != nil {
			t.Fatal(err)
		}
		if n, err := applyCodePatches(b); err != nil || n != 1 {
			t.Fatalf("%d patches, %v", n, err)
		}
		if got := words(b, at+16, at+20); got[0] != nop || got[1] != ret {
			t.Errorf("patched to %#x", got)
		}
		if err := os.WriteFile(path, b, 0o600); err != nil {
			t.Fatal(err)
		}
	}
	if w := words(read(), at); w[0]>>26 != 0x25 {
		t.Error("the patch undid another atomic")
	}
}

// An atomic that is left before one that has its loop: that one's operands are still wanted.
func TestRewriteLseGoesOn(t *testing.T) {
	const (
		ldadd = 0xF8E20021 // ldaddal x2, x1, [x1]
		add16 = 0xF8F00001 // ldaddal x16, x1, [x0]
		bl    = 0x94000010
		ret   = 0xD65F03C0
		nop   = 0xD503201F
	)
	dir := t.TempDir()
	path, at := lseCache(t, dir, []uint32{nop, add16, bl, ret})
	if err := rewriteLse(dir); err != nil {
		t.Fatal(err)
	}
	b, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	if w := le.Uint32(b[at+4:]); w>>26 != 0x25 {
		t.Fatalf("the atomic became %#x, not a BL", w)
	}
	le.PutUint32(b[at:], ldadd)
	files, err := readLse(dir, b[0x58:0x68])
	if err != nil {
		t.Fatal(err)
	}
	maps, err := plainMappings(b)
	if err != nil {
		t.Fatal(err)
	}
	sites, _ := lseSites(b, maps[0], files)
	if len(sites) != 1 || sites[0].live != regX16 {
		t.Errorf("%+v: not one site with x16 live", sites)
	}
}

// Writes the loops of every atomic of a cache, for tests/host/lsetest.cpp to hold against the
// processor's own instructions:
//
//	IDROID_LSE_CACHE=DIR IDROID_LSE_VECTORS=FILE go test -run TestLseVectors .
func TestLseVectors(t *testing.T) {
	dir, out := os.Getenv("IDROID_LSE_CACHE"), os.Getenv("IDROID_LSE_VECTORS")
	if out == "" {
		t.Skip("no IDROID_LSE_VECTORS")
	}
	type key struct {
		word uint32
		live uint8
	}
	seen := map[key]bool{}
	names, _ := filepath.Glob(filepath.Join(dir, "dyld_shared_cache_arm64e*"))
	for _, p := range names {
		if !cacheFileName.MatchString(filepath.Base(p)) {
			continue
		}
		if err := readMapped(p, func(b []byte) error {
			plain, err := plainMappings(b)
			for _, m := range plain {
				if m.initp&4 != 0 {
					sites, _ := lseSites(b, m, nil)
					for _, s := range sites {
						seen[key{s.word, s.live | lseRegs(s.word)}] = true
					}
				}
			}
			return err
		}); err != nil {
			t.Fatal(err)
		}
	}
	// And every form with registers in all the ways they can coincide.
	add := func(w uint32) {
		for _, live := range []uint8{0, regX16, regX17, regX16 | regX17, regX30, regsAll} {
			seen[key{w, live | lseRegs(w)}] = true
		}
	}
	for size := uint32(0); size < 4; size++ {
		for order := uint32(0); order < 4; order++ {
			for _, r := range [][3]uint32{{1, 2, 3}, {1, 2, 31}, {1, 2, 1}, {1, 2, 2}, {2, 2, 3}, {31, 2, 3}, {1, 31, 3}, {1, 31, 1}, {30, 2, 3}, {1, 2, 30}, {16, 17, 3}, {1, 17, 16}, {2, 2, 2}} {
				s, n, x := r[0], r[1], r[2]
				for op := uint32(0); op <= 8; op++ {
					add(size<<30 | 0x38200000 | order<<22 | s<<16 | op<<12 | n<<5 | x)
				}
				add(size<<30 | 0x08A07C00 | order&1<<22 | order>>1<<15 | s<<16 | n<<5 | x)
				if size < 2 && s%2 == 0 && x%2 == 0 {
					add(size<<30 | 0x08207C00 | order&1<<22 | order>>1<<15 | s<<16 | n<<5 | x)
				}
			}
			if size < 2 {
				for _, r := range [][3]uint32{{4, 2, 6}, {4, 31, 6}, {4, 5, 6}, {4, 2, 4}, {4, 6, 6}, {30, 2, 4}, {4, 2, 30}, {16, 2, 4}} {
					add(size<<30 | 0x08207C00 | order&1<<22 | order>>1<<15 | r[0]<<16 | r[1]<<5 | r[2])
				}
			}
		}
	}
	f, err := os.Create(out)
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	w := bufio.NewWriter(f)
	defer w.Flush()
	for k := range seen {
		loop := llsc(k.word, freeRegs(k.live))
		fmt.Fprintf(w, "%08x %x %d", k.word, k.live, len(loop))
		for _, x := range loop {
			fmt.Fprintf(w, " %08x", x)
		}
		fmt.Fprintln(w)
	}
	t.Logf("%d loops", len(seen))
}
