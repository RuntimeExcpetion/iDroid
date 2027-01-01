// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"cmp"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"slices"
	"sort"
	"strconv"
	"strings"
	"sync"
	"syscall"
)

// LSE atomics (Armv8.1) for a host without them: Cortex-A53, A57, A72 and A73. There is no
// one-instruction plain form as for the PAuth instructions (rewriteCode), and a trap for each
// would be far too slow. So each becomes a branch to an LL/SC loop that does the same:
//
//   - Where nothing reads x30 any more before it is written, the site is a BL to a body that
//     ends in RET, as compilers' outlined atomics are. All sites of a mapping that have the same
//     instruction share it. That is nearly every site: a function that calls others has its
//     return address on the stack.
//   - Elsewhere it is a B to a stub of its own that ends in a B back.
//
// The loop needs one to four registers of its own. x16 and x17 are free wherever a call or a
// return comes before their next read, since a linker may put a veneer into any call. Others are
// kept below the red zone meanwhile.
//
// The code lies in a file for each executable mapping, idroid-lse-ADDRESS, which ikernel maps
// at ADDRESS (kernel/loader.cpp: map_lse_loops), in the hole that follows the mapping within the
// reach of a B. Its pages are the file's in every process, and so are the rewritten ones. The
// word before each loop is the atomic it stands for: what reads or patches the firmware's code
// later finds it there (lseFiles.original).
//
// ikernel does the atomics that are left, in code outside the cache and in images that check
// their own, as they trap (kernel/isa_compat.cpp).
const (
	regX16 = 1 << iota
	regX17
	regX30
	regsAll = regX16 | regX17 | regX30
)

const (
	lseMagic  = "LSE1"
	lseHeader = 64 // magic, size, the cache file's UUID, the mapping's address
	lsePage   = 0x4000
	branchMax = 128 << 20
	// What ikernel puts at the start of a hole itself: stubs for PACGA, TSD reads and calls.
	lseHoleKeep = 768 << 10
)

// isLse reports whether w is an LSE atomic: LD<op>, SWP, CAS or CASP in all their widths.
func isLse(w uint32) bool {
	return w&0x3F200C00 == 0x38200000 && w>>12&0xF <= 8 || // LD<op>, SWP
		w&0x3FA07C00 == 0x08A07C00 || // CAS
		w&0xBFA17C01 == 0x08207C00 // CASP, whose pairs begin with an even register
}

// inCode reports whether the word at off is an instruction as far as what follows tells: tables
// of constants lie between functions written by hand, and one of SHA-512's and three of the
// mathematics library's look like atomics. An atomic is followed by code, up to a jump.
func inCode(b []byte, off, to uint64) bool {
	for n := 0; n < 8; n++ {
		if off += 4; off+4 > to {
			return true
		}
		w := le.Uint32(b[off:])
		switch {
		case w>>27&3 == 0, // SVE, SME and what is not allocated
			w&0x7E000000 == 0x3E000000,                    // nothing
			w&0x5FE00000 == 0x1AC00000 && w>>10&0x3F > 27: // two sources, no operation
			return false
		case w&0x7C000000 == 0x14000000, // B, BL
			w&0xFE000000 == 0xD6000000, // by a register
			w&0xFFE0001F == 0xD4200000: // BRK
			return true
		}
	}
	return true
}

// regBit is the bit of register r, or 0 where it is none of the three.
func regBit(r uint32) uint8 {
	switch r {
	case 16:
		return regX16
	case 17:
		return regX17
	case 30:
		return regX30
	}
	return 0
}

type flow uint8

const (
	flowNext   flow = iota // to the next instruction
	flowJump               // to the target alone
	flowBranch             // to either
	flowEnd                // to nowhere that is looked at: what isn't read by now is dead
)

// effect is what w does with x16, x17 and x30: which it reads, which it writes without reading,
// and where it goes. Every doubt is a read. asm: this image has functions written by hand, which
// may hand each other values in x16 and x17.
func effect(w uint32, asm bool) (reads, writes uint8, next flow, delta int64) {
	rd, rn, ra, rm := w&31, w>>5&31, w>>10&31, w>>16&31
	scratch := uint8(0)
	if asm {
		scratch = regX16 | regX17
	}
	// Whatever has the number of one of them in the place of a register.
	named := regBit(rd) | regBit(rn) | regBit(ra) | regBit(rm)
	put := func(dst uint32, src uint8) (uint8, uint8, flow, int64) {
		return src, regBit(dst) &^ src, flowNext, 0
	}
	switch {
	case w&0xFC000000 == 0x14000000: // B
		return 0, 0, flowJump, int64(int32(w<<6)>>6) * 4
	case w&0xFC000000 == 0x94000000: // BL
		return scratch, regsAll &^ scratch, flowEnd, 0
	case w&0xFF000000 == 0x54000000: // B.cond
		return 0, 0, flowBranch, int64(int32(w<<8)>>13) * 4
	case w&0x7E000000 == 0x34000000: // CBZ, CBNZ
		return regBit(rd), 0, flowBranch, int64(int32(w<<8)>>13) * 4
	case w&0x7E000000 == 0x36000000: // TBZ, TBNZ
		return regBit(rd), 0, flowBranch, int64(int32(w<<13)>>18) * 4
	case w&0xFE000000 == 0xD6000000: // by a register
		switch w >> 21 & 0xF {
		case 1, 9: // BLR, BLRAA
			return scratch | regBit(rn) | regBit(rd), regsAll, flowEnd, 0
		case 2: // RET, RETAA
			return scratch | regX30 | regBit(rn), regsAll, flowEnd, 0
		}
		return regsAll, 0, flowEnd, 0
	case w&0xFFE0001F == 0xD4200000: // BRK
		return 0, regsAll, flowEnd, 0
	case w&0xFFFFF01F == 0xD503201F: // hints
		switch w >> 8 & 0xF {
		case 0: // NOP and its kin; XPACLRI
			if w>>5&7 == 7 {
				return regX30, 0, flowNext, 0
			}
			return 0, 0, flowNext, 0
		case 4: // BTI
			return 0, 0, flowNext, 0
		}
		return regsAll, 0, flowNext, 0 // PACIA1716, PACIASP and their kin
	case w&0xFFFFF000 == 0xD5033000: // barriers
		return 0, 0, flowNext, 0
	case w&0xFFF00000 == 0xD5300000: // MRS
		return put(rd, 0)
	case w&0xFFF00000 == 0xD5100000: // MSR
		return regBit(rd), 0, flowNext, 0

	// Data processing, immediate.
	case w&0x1F000000 == 0x10000000: // ADR, ADRP
		return put(rd, 0)
	case w&0x1F800000 == 0x12800000: // MOVN, MOVZ, MOVK
		if w>>29&3 == 3 {
			return regBit(rd), 0, flowNext, 0
		}
		return put(rd, 0)
	case w&0x1F800000 == 0x11000000, w&0x1F800000 == 0x12000000: // ADD, SUB; AND, ORR, EOR
		return put(rd, regBit(rn))
	case w&0x1F800000 == 0x13000000: // SBFM, BFM, UBFM
		if w>>29&3 == 1 {
			return regBit(rn) | regBit(rd), 0, flowNext, 0
		}
		return put(rd, regBit(rn))
	case w&0x1F800000 == 0x13800000: // EXTR
		return put(rd, regBit(rn)|regBit(rm))

	// Data processing, registers.
	case w&0x1F000000 == 0x0A000000, w&0x1F000000 == 0x0B000000: // logical; ADD, SUB
		return put(rd, regBit(rn)|regBit(rm))
	case w&0x1F000000 == 0x1B000000: // three sources
		return put(rd, regBit(rn)|regBit(rm)|regBit(ra))
	case w&0x1FE00000 == 0x1A800000: // CSEL and its kin
		return put(rd, regBit(rn)|regBit(rm))
	case w&0x5FE00000 == 0x1AC00000: // two sources
		return put(rd, regBit(rn)|regBit(rm))
	case w&0x7FFF0000 == 0x5AC00000: // one source, but for PAuth's
		return put(rd, regBit(rn))
	case w&0x1FE0FC00 == 0x1A000000: // ADC, SBC
		return put(rd, regBit(rn)|regBit(rm))
	case w&0x1FE00000 == 0x1A400000: // CCMP, CCMN
		return regBit(rn) | regBit(rm), 0, flowNext, 0

	// Loads and stores of general registers.
	case w&0x3F000000 == 0x18000000: // LDR of a literal
		if w>>30 == 3 { // PRFM
			return 0, 0, flowNext, 0
		}
		return put(rd, 0)
	case w&0x3E000000 == 0x28000000: // LDP, STP, LDPSW, LDNP, STNP
		if w>>22&1 == 0 {
			return regBit(rd) | regBit(rn) | regBit(ra), 0, flowNext, 0
		}
		src := regBit(rn)
		return src, (regBit(rd) | regBit(ra)) &^ src, flowNext, 0
	case w&0x3F000000 == 0x39000000, // LDR, STR: unsigned offset
		w&0x3F200000 == 0x38000000, // unscaled, post- and pre-indexed
		w&0x3F200C00 == 0x38200800: // a register's offset
		src := regBit(rn)
		if w&0x3F200C00 == 0x38200800 {
			src |= regBit(rm)
		}
		opc := w >> 22 & 3
		if opc == 0 {
			return src | regBit(rd), 0, flowNext, 0
		}
		if w>>30 == 3 && opc == 2 { // PRFM
			return src, 0, flowNext, 0
		}
		return put(rd, src)
	case w&0x3F000000 == 0x3D000000, w&0x3F200000 == 0x3C000000: // the same of vector registers
		return regBit(rn), 0, flowNext, 0
	case w&0x3F200C00 == 0x3C200800:
		return regBit(rn) | regBit(rm), 0, flowNext, 0
	case w&0x3E000000 == 0x2C000000:
		return regBit(rn), 0, flowNext, 0
	case w&0xBFA07C00 == 0x08207C00: // CASP: pairs
		if named != 0 {
			return regsAll, 0, flowNext, 0
		}
		return 0, 0, flowNext, 0
	case w&0x0A000000 == 0x08000000, w&0x0E000000 == 0x0E000000: // other loads and stores; vectors
		return named, 0, flowNext, 0
	}
	return regsAll, 0, flowEnd, 0 // SVC, SVE, data
}

// liveness looks for what of x16, x17 and x30 is read after an instruction of words.
type liveness struct {
	words []byte
	addr  uint64
	files lseFiles // what an earlier run made of some of them
	seen  [2048]struct{ gen, at, mask uint32 }
	gen   uint32
	stack []struct {
		at   int64
		mask uint8
	}
}

const livenessSteps = 512 // instructions looked at for one site

// after is which of the three may be read after the instruction at off before it is written.
func (l *liveness) after(off int64, asm bool) uint8 {
	l.gen++
	l.stack = append(l.stack[:0], struct {
		at   int64
		mask uint8
	}{off + 4, regsAll})
	live, steps := uint8(0), 0
	for len(l.stack) > 0 {
		p := l.stack[len(l.stack)-1]
		l.stack = l.stack[:len(l.stack)-1]
		for mask := p.mask &^ live; mask != 0; {
			if p.at < 0 || p.at+4 > int64(len(l.words)) || steps == livenessSteps {
				live |= mask
				break
			}
			steps++
			// Where this instruction was looked at already, for the same registers.
			s := &l.seen[uint32(p.at/4)*2654435761>>21]
			for s.gen == l.gen && s.at != uint32(p.at) {
				if s = &l.seen[(uint32(p.at/4)*2654435761>>21+1)%uint32(len(l.seen))]; s.gen == l.gen && s.at != uint32(p.at) {
					s = nil // both places are taken: it is looked at again, at worst until the steps end
					break
				}
			}
			if s != nil {
				if s.gen != l.gen {
					s.gen, s.at, s.mask = l.gen, uint32(p.at), 0
				}
				if mask &^= uint8(s.mask); mask == 0 {
					break
				}
				s.mask |= uint32(mask)
			}
			w := le.Uint32(l.words[p.at:])
			// A BL to a loop is no call: x16 and x17 may be the atomic's operands.
			if f, atomic := l.files.find(l.addr+uint64(p.at), w); f != nil {
				w = atomic
			}
			reads, writes, next, delta := effect(w, asm)
			live |= mask & reads
			mask &^= reads | writes
			if mask == 0 || next == flowEnd {
				break
			}
			if next == flowBranch {
				l.stack = append(l.stack, struct {
					at   int64
					mask uint8
				}{p.at + delta, mask})
			}
			if next == flowJump {
				p.at += delta
			} else {
				p.at += 4
			}
			mask &^= live
		}
	}
	return live
}

// llsc writes the loop that does what the atomic w does. free: the registers it may change,
// first of all; any others are kept on the stack. It ends where the RET or the B back goes.
func llsc(w uint32, free []uint32) []uint32 {
	size, s, n, t := w>>30, w>>16&31, w>>5&31, w&31
	pair := w&0xBFA07C00 == 0x08207C00
	cas := pair || w&0x3FA07C00 == 0x08A07C00
	acquire, release := w>>23&1 != 0, w>>22&1 != 0
	if cas {
		acquire, release = w>>22&1 != 0, w>>15&1 != 0
	}
	if pair {
		size = 2 + w>>30&1
	}
	op := w >> 12 & 0xF // of LD<op>: add, clr, eor, set, smax, smin, umax, umin; swp
	sf := uint32(0)
	if size == 3 {
		sf = 1 << 31
	}

	// What the instruction itself has in registers.
	taken := uint32(1<<18 | 1<<29 | 1<<30 | 1<<31 | 1<<s | 1<<n | 1<<t)
	if pair {
		taken |= 1<<((s+1)&31) | 1<<((t+1)&31)
	}
	// The old value may go where the instruction puts it, if that is read by nothing before.
	direct := !cas && t != 31 && t != s && t != n
	need := 2
	switch {
	case pair:
		need = 3
	case cas:
	case op == 8: // swp
		if direct {
			need = 1
		}
	case op >= 4: // the least and the greatest take a comparison, and the flags aren't ours
		need = 4
	case op == 1 || op == 3: // clr, set: the old value can't be made from the new one
		if !direct && t != 31 {
			need = 3
		}
	}

	var regs, saved []uint32
	pick := func() uint32 {
		for _, r := range free {
			if taken>>r&1 == 0 {
				taken |= 1 << r
				return r
			}
		}
		for r := uint32(17); ; r-- {
			if taken>>r&1 == 0 {
				taken |= 1 << r
				saved = append(saved, r)
				return r
			}
		}
	}
	for range need {
		regs = append(regs, pick())
	}
	base := n
	if n == 31 && len(saved) > 0 { // SP, which moves
		base = pick()
	}

	var out []uint32
	put := func(w uint32) { out = append(out, w) }
	const frame = 128 + 48 // the red zone, and room for six registers
	switch len(saved) {
	case 0:
	case 1:
		put(0xF8000C00 | uint32(-frame&0x1FF)<<12 | 31<<5 | saved[0]) // STR X, [SP, #-frame]!
	default:
		put(0xA9800000 | uint32(-frame/8&0x7F)<<15 | saved[1]<<10 | 31<<5 | saved[0]) // STP X, X, [SP, #-frame]!
	}
	if len(saved) > 2 {
		second := saved[2]
		if len(saved) > 3 {
			second = saved[3]
		}
		put(0xA9000000 | 2<<15 | second<<10 | 31<<5 | saved[2]) // STP X, X, [SP, #16]
	}
	if len(saved) > 4 {
		put(0xF9000000 | 4<<10 | 31<<5 | saved[4]) // STR X, [SP, #32]
	}
	if base != n {
		put(0x91000000 | frame<<10 | 31<<5 | base) // ADD base, SP, #frame
	}

	mov := func(d, m uint32) {
		if d != 31 && d != m {
			put(sf | 0x2A0003E0 | m<<16 | d)
		}
	}
	alu := func(op, d, a, b uint32) { put(sf | op | b<<16 | a<<5 | d) }
	const (
		opAdd, opSub, opEor = 0x0B000000, 0x4B000000, 0x4A000000
		opBic, opOrr        = 0x0A200000, 0x2A000000
		dmbIsh              = 0xD5033BBF
	)
	bit := func(on bool, b uint32) uint32 {
		if on {
			return b
		}
		return 0
	}
	both := acquire && release
	// One that acquires and releases orders all before it with all behind it. LDAXR and STLXR
	// let what follows go before the store, so a barrier comes after; it makes the load's
	// acquire needless, but for a CAS that fails.
	load := func(d uint32) {
		put(size<<30 | 0x085F7C00 | bit(acquire && (cas || !both), 0x8000) | base<<5 | d)
	}
	store := func(status, v uint32) {
		put(size<<30 | 0x08007C00 | bit(release, 0x8000) | status<<16 | base<<5 | v)
	}
	again := len(out)
	cbnz := func(wide uint32, r uint32, to int) {
		put(wide | 0x35000000 | uint32(to-len(out))&0x7FFFF<<5 | r)
	}

	switch status := regs[0]; {
	case pair:
		lo, hi := regs[1], regs[2]
		skip := 0
		if both {
			skip = 1
		}
		put(1<<31 | sf>>1 | 0x087F0000 | bit(acquire, 0x8000) | hi<<10 | base<<5 | lo) // LDXP
		alu(opEor, status, lo, s)
		cbnz(sf, status, len(out)+6+skip)
		alu(opEor, status, hi, (s+1)&31)
		cbnz(sf, status, len(out)+4+skip)
		put(1<<31 | sf>>1 | 0x08200000 | bit(release, 0x8000) | status<<16 | (t+1)&31<<10 | base<<5 | t) // STXP
		cbnz(0, status, again)
		if both {
			put(dmbIsh)
		}
		put(0x14000000 | 3)
		// What LDXP read was in memory at once only if a store to it succeeds.
		put(1<<31 | sf>>1 | 0x08200000 | status<<16 | hi<<10 | base<<5 | lo)
		cbnz(0, status, again)
		mov(s, lo)
		mov((s+1)&31, hi)
	case cas:
		old := regs[1]
		load(old)
		alu(opEor, status, old, s)
		words := 3
		if size < 2 { // s counts in the access's width alone
			put(0x53001C00 | bit(size == 1, 0x2000) | status<<5 | status) // UXTB, UXTH
		}
		if both {
			words++
		}
		cbnz(sf, status, len(out)+words)
		store(status, t)
		cbnz(0, status, again)
		if both {
			put(dmbIsh)
		}
		mov(s, old)
	case op == 8:
		old := t
		if !direct {
			old = regs[1]
		}
		load(old)
		store(status, s)
		cbnz(0, status, again)
		if both {
			put(dmbIsh)
		}
		mov(t, old)
	case op >= 4:
		old, value, flags := regs[1], regs[2], regs[3]
		put(0xD53B4200 | flags) // MRS flags, NZCV
		again = len(out)
		load(old)
		signed, left := op < 6, old
		if size < 2 {
			if signed {
				put(0x13001C00 | bit(size == 1, 0x2000) | old<<5 | value) // SXTB, SXTH
				left = value
			}
			put(0x6B20001F | s<<16 | bit(signed, 4)<<13 | size<<13 | left<<5) // CMP left, s, extended
		} else {
			alu(0x6B00001F, 0, left, s)
		}
		cond := []uint32{0xC, 0xB, 0x8, 0x3}[op-4] // GT, LT, HI, LO
		put(sf | 0x1A800000 | s<<16 | cond<<12 | old<<5 | value)
		store(status, value)
		cbnz(0, status, again)
		put(0xD51B4200 | flags) // MSR NZCV, flags
		if both {
			put(dmbIsh)
		}
		mov(t, old)
	default:
		do := []uint32{opAdd, opBic, opEor, opOrr}[op]
		old, value := t, regs[1]
		switch {
		case direct:
		case need == 3:
			old = regs[2]
		default:
			old = value
		}
		load(old)
		alu(do, value, old, s)
		store(status, value)
		cbnz(0, status, again)
		if both {
			put(dmbIsh)
		}
		switch {
		case direct || t == 31:
		case need == 3:
			mov(t, old)
		case op == 0: // the old value, from the new one
			alu(opSub, t, value, s)
		default:
			alu(opEor, t, value, s)
		}
	}

	if len(saved) > 4 {
		put(0xF9400000 | 4<<10 | 31<<5 | saved[4])
	}
	if len(saved) > 2 {
		second := uint32(31)
		if len(saved) > 3 {
			second = saved[3]
		}
		put(0xA9400000 | 2<<15 | second<<10 | 31<<5 | saved[2])
	}
	switch len(saved) {
	case 0:
	case 1:
		put(0xF8400400 | frame<<12 | 31<<5 | saved[0]) // LDR X, [SP], #frame
	default:
		put(0xA8C00000 | frame/8<<15 | saved[1]<<10 | 31<<5 | saved[0]) // LDP X, X, [SP], #frame
	}
	return out
}

// lseSite is an atomic and what may be read after it.
type lseSite struct {
	off  uint64 // in the file
	word uint32
	live uint8
}

// lseMapping is an executable mapping with atomics, and its code.
type lseMapping struct {
	path  string
	uuid  []byte
	m     mapping
	sites []lseSite

	shared, own, kept int // sites by BL, sites by B, those of these that keep registers
	at                uint64
	code              []uint32 // behind the header
	to                []uint32 // where each site's code begins, in words
}

func freeRegs(live uint8) []uint32 {
	var out []uint32
	if live&regX16 == 0 {
		out = append(out, 16)
	}
	if live&regX17 == 0 {
		out = append(out, 17)
	}
	return out
}

// lseRegs is which of the three registers w has itself.
func lseRegs(w uint32) uint8 {
	r := regBit(w&31) | regBit(w>>5&31) | regBit(w>>16&31)
	if w&0xBFA07C00 == 0x08207C00 && r != 0 {
		return regsAll
	}
	return r
}

// build lays out the code: the bodies that sites share, then the stubs of single sites. A
// stub's last word is its B back, which place fills in.
func (l *lseMapping) build() {
	type body struct {
		word uint32
		live uint8
	}
	bodies := map[body]uint32{}
	l.to = make([]uint32, len(l.sites))
	for _, own := range []bool{false, true} {
		for i, s := range l.sites {
			live := s.live | lseRegs(s.word)
			if own != (live&regX30 != 0) {
				continue
			}
			key := body{s.word, live & (regX16 | regX17)}
			at, ok := bodies[key]
			if own || !ok {
				l.code = append(l.code, s.word)
				at = uint32(len(l.code))
				loop := llsc(s.word, freeRegs(live))
				if loop[0]&0xFE0003E0 == 0xA80003E0 || loop[0]&0xFFE00FE0 == 0xF8000FE0 {
					l.kept++
				}
				if own {
					loop = append(loop, 0) // place
				} else {
					loop = append(loop, insnRet)
					bodies[key] = at
				}
				l.code = append(l.code, loop...)
			}
			l.to[i] = at
			if own {
				l.own++
			} else {
				l.shared++
			}
		}
	}
}

func (l *lseMapping) bytes() uint64 { return lseHeader + 4*uint64(len(l.code)) }

// place finds room for the code within reach of the whole mapping, in the holes between all
// that the cache maps, and has the stubs lead back.
func (l *lseMapping) place(used *[][2]uint64) error {
	size := (l.bytes() + lsePage - 1) &^ (lsePage - 1)
	lo, hi := l.m.addr, l.m.addr+l.m.size
	sort.Slice(*used, func(i, j int) bool { return (*used)[i][0] < (*used)[j][0] })
	best := uint64(0)
	for i := 0; i+1 < len(*used); i++ {
		// The hole's end: its start is for ikernel's own stubs.
		from, to := (*used)[i][1]+lseHoleKeep, (*used)[i+1][0]
		if to > lo+branchMax {
			to = lo + branchMax
		}
		if from+size > to || to-size+branchMax < hi {
			continue
		}
		if best = to - size; best > lo {
			break
		}
	}
	if best == 0 {
		return fmt.Errorf("no room for %d KiB of atomics within reach of %#x", size>>10, lo)
	}
	l.at = best
	*used = append(*used, [2]uint64{best, best + size})
	return nil
}

func branchWord(op uint32, from, to uint64) uint32 {
	return op | uint32(int64(to-from)>>2)&0x3FFFFFF
}

// write has the stubs lead back, and writes the code's file and then the sites.
func (l *lseMapping) write() error {
	for i, s := range l.sites {
		if (s.live|lseRegs(s.word))&regX30 == 0 {
			continue
		}
		end := l.to[i]
		for l.code[end] != 0 {
			end++
		}
		l.code[end] = branchWord(0x14000000, l.at+lseHeader+4*uint64(end), l.m.addr+s.off-l.m.foff+4)
	}
	buf := make([]byte, lseHeader, l.bytes())
	copy(buf, lseMagic)
	le.PutUint32(buf[4:], uint32(l.bytes()))
	copy(buf[8:], l.uuid)
	le.PutUint64(buf[24:], l.m.addr)
	for _, w := range l.code {
		buf = le.AppendUint32(buf, w)
	}
	if err := writeFileAtomic(filepath.Join(filepath.Dir(l.path), fmt.Sprintf("idroid-lse-%x", l.at)), buf); err != nil {
		return err
	}
	return mapFile(l.path, func(b []byte) error {
		for i, s := range l.sites {
			if le.Uint32(b[s.off:]) != s.word {
				return fmt.Errorf("%s changed at %#x", filepath.Base(l.path), s.off)
			}
			op := uint32(0x94000000)
			if (s.live|lseRegs(s.word))&regX30 != 0 {
				op = 0x14000000
			}
			le.PutUint32(b[s.off:], branchWord(op, l.m.addr+s.off-l.m.foff, l.at+lseHeader+4*uint64(l.to[i])))
		}
		return nil
	})
}

// eachCodeSection calls fn for each instruction section, as far as it lies in m, of each image
// whose Mach-O header lies in m.
func eachCodeSection(b []byte, m mapping, fn func(image string, from, to uint64)) {
	end := m.foff + m.size
	for h := m.foff; h+32 <= end; h += 0x1000 {
		if le.Uint32(b[h:]) != machMagic64 || le.Uint32(b[h+4:]) != cpuTypeArm64 {
			continue
		}
		ncmds, cmdsEnd := le.Uint32(b[h+16:]), h+32+uint64(le.Uint32(b[h+20:]))
		if cmdsEnd > end {
			continue
		}
		var cmds [][3]uint64
		for i, lc := uint32(0), h+32; i < ncmds && lc+8 <= cmdsEnd; i++ {
			cmd, size := le.Uint32(b[lc:]), uint64(le.Uint32(b[lc+4:]))
			if size < 8 || lc+size > cmdsEnd {
				break
			}
			cmds = append(cmds, [3]uint64{lc, uint64(cmd), size})
			lc += size
		}
		name := installName(b, cmds)
		for _, c := range cmds {
			lc, size := c[0], c[2]
			if c[1] != lcSegment64 || size < 72 {
				continue
			}
			nsects := uint64(le.Uint32(b[lc+64:]))
			for s := lc + 72; s+80 <= lc+size && nsects > 0; s, nsects = s+80, nsects-1 {
				addr, ssize, flags := le.Uint64(b[s+32:]), le.Uint64(b[s+40:]), le.Uint32(b[s+64:])
				if flags&(sectInstrPure|sectInstrSome) == 0 || addr&3 != 0 || addr < m.addr || ssize > m.size || addr-m.addr > m.size-ssize {
					continue
				}
				from := m.foff + addr - m.addr
				fn(name, from, from+ssize&^3)
			}
		}
	}
}

// Images with functions written by hand that may pass values in x16 and x17.
func byHand(image string) bool {
	return image == "/usr/lib/libobjc.A.dylib" || strings.HasPrefix(image, "/usr/lib/system/")
}

// lseSites are the atomics of m, but for those of images that check their own code (codeKeep),
// and which of the files some code of m branches to already.
func lseSites(b []byte, m mapping, files lseFiles) ([]lseSite, map[string]bool) {
	var out []lseSite
	used := map[string]bool{}
	l := liveness{words: b[m.foff : m.foff+m.size], addr: m.addr, files: files}
	eachCodeSection(b, m, func(image string, from, to uint64) {
		if codeKeep[image] {
			return
		}
		asm := byHand(image)
		for off := from; off+4 <= to; off += 4 {
			w := le.Uint32(b[off:])
			if isLse(w) {
				if inCode(b, off, to) {
					out = append(out, lseSite{off, w, l.after(int64(off-m.foff), asm)})
				}
			} else if f, _ := files.find(m.addr+off-m.foff, w); f != nil {
				used[f.path] = true
			}
		}
	})
	return out, used
}

// lseFile is the code that rewriteLse wrote for the mapping at lo.
type lseFile struct {
	path   string
	at, lo uint64
	b      []byte
}

type lseFiles []lseFile

// readLse reads the files that dir has for the cache file with this UUID.
func readLse(dir string, uuid []byte) (lseFiles, error) {
	paths, err := filepath.Glob(filepath.Join(dir, "idroid-lse-*"))
	if err != nil {
		return nil, err
	}
	var out lseFiles
	for _, p := range paths {
		at, err := strconv.ParseUint(strings.TrimPrefix(filepath.Base(p), "idroid-lse-"), 16, 64)
		if err != nil {
			continue // not one of ours, or one half written
		}
		b, err := os.ReadFile(p)
		if err != nil {
			return nil, err
		}
		if len(b) >= lseHeader && string(b[:4]) == lseMagic && bytes.Equal(b[8:24], uuid) {
			out = append(out, lseFile{p, at, le.Uint64(b[24:]), b})
		}
	}
	return out, nil
}

// find is the file that w, at addr, branches to a loop of, and the atomic it stands for.
func (l lseFiles) find(addr uint64, w uint32) (*lseFile, uint32) {
	if w&0x7C000000 != 0x14000000 {
		return nil, 0
	}
	to := addr + uint64(int64(int32(w<<6))>>4)
	for i := range l {
		if f := &l[i]; to > f.at+lseHeader && to < f.at+uint64(len(f.b)) {
			if a := le.Uint32(f.b[to-4-f.at:]); isLse(a) {
				return f, a
			}
		}
	}
	return nil, 0
}

// original puts the atomics back in code, which is the cache's at addr.
func (l lseFiles) original(code []byte, addr uint64) {
	for i := 0; i+4 <= len(code); i += 4 {
		if f, a := l.find(addr+uint64(i), le.Uint32(code[i:])); f != nil {
			le.PutUint32(code[i:], a)
		}
	}
}

// rewriteLse gives a prepared cache's atomics their LL/SC loops. Those that have them keep them:
// a later run is for one that was cut short, and for what the code patches brought since.
func rewriteLse(dir string) error {
	names, err := filepath.Glob(filepath.Join(dir, "dyld_shared_cache_arm64e*"))
	if err != nil {
		return err
	}
	var mu sync.Mutex
	var failed error
	var used [][2]uint64
	var maps []*lseMapping
	var stale []string // files of the same firmware, installed here before
	var wg sync.WaitGroup
	room := make(chan struct{}, workers)
	for _, p := range names {
		if !cacheFileName.MatchString(filepath.Base(p)) {
			continue
		}
		wg.Add(1)
		go func() {
			defer wg.Done()
			room <- struct{}{}
			defer func() { <-room }()
			err := readMapped(p, func(b []byte) error {
				if !strings.HasPrefix(string(b[:7]), "dyld_v1") {
					return nil
				}
				plain, err := plainMappings(b)
				if err != nil {
					return err
				}
				uuid := bytes.Clone(b[0x58:0x68])
				files, err := readLse(dir, uuid)
				if err != nil {
					return err
				}
				for _, m := range plain {
					var l *lseMapping
					var stay map[string]bool
					if m.initp&4 != 0 {
						l = &lseMapping{path: p, uuid: uuid, m: m}
						l.sites, stay = lseSites(b, m, files)
						l.build()
					}
					mu.Lock()
					used = append(used, [2]uint64{m.addr, m.addr + m.size})
					for _, f := range files {
						if stay[f.path] {
							used = append(used, [2]uint64{f.at, f.at + (uint64(len(f.b))+lsePage-1)&^(lsePage-1)})
						} else if m.initp&4 != 0 && f.lo == m.addr {
							stale = append(stale, f.path)
						}
					}
					if l != nil && len(l.sites) > 0 {
						maps = append(maps, l)
					}
					mu.Unlock()
				}
				return nil
			})
			if err != nil {
				mu.Lock()
				failed = errors.Join(failed, fmt.Errorf("%s: %w", filepath.Base(p), err))
				mu.Unlock()
			}
		}()
	}
	wg.Wait()
	if failed != nil {
		return failed
	}
	for _, p := range stale { // all have read them
		if err := os.Remove(p); err != nil {
			return err
		}
	}
	if len(maps) == 0 {
		return nil
	}
	slices.SortFunc(maps, func(a, b *lseMapping) int { return cmp.Compare(a.m.addr, b.m.addr) })
	var shared, own, kept, total int
	for _, l := range maps {
		if err := l.place(&used); err != nil {
			return err
		}
		shared, own, kept, total = shared+l.shared, own+l.own, kept+l.kept, total+int(l.bytes())
	}
	// The code first: a cache whose sites lead nowhere would be worse than one as it was.
	for _, l := range maps {
		if err := l.write(); err != nil {
			return err
		}
	}
	fmt.Fprintf(os.Stderr, "fwprep: no LSE: loops for %d atomics (%d share theirs, %d keep registers on the stack), %d KiB\n",
		shared+own, shared, kept, total>>10)
	return syncCache(dir)
}

// readMapped gives fn the file, mapped and not to be changed.
func readMapped(path string, fn func(b []byte) error) error {
	f, err := os.Open(path)
	if err != nil {
		return err
	}
	defer f.Close()
	info, err := f.Stat()
	if err != nil || info.Size() < 0x200 {
		return err
	}
	b, err := syscall.Mmap(int(f.Fd()), 0, int(info.Size()), syscall.PROT_READ, syscall.MAP_PRIVATE)
	if err != nil {
		return err
	}
	defer syscall.Munmap(b)
	return fn(b)
}
