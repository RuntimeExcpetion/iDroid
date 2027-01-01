// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"encoding/binary"
	"strings"
	"testing"
)

func sparseHeaderBytes(bandSectors, diskSectors uint32, ids ...uint32) []byte {
	head := make([]byte, sparseHeader+int64(len(ids))*int64(bandSectors)*512)
	copy(head, "sprs")
	binary.BigEndian.PutUint32(head[4:], 3)
	binary.BigEndian.PutUint32(head[8:], bandSectors)
	binary.BigEndian.PutUint32(head[16:], diskSectors)
	for i, id := range ids {
		binary.BigEndian.PutUint32(head[64+4*i:], id)
	}
	return head
}

func TestSparseImageRejectsDuplicateBand(t *testing.T) {
	data := sparseHeaderBytes(1, 2, 1, 1)
	if _, err := openSparseImage(bytes.NewReader(data), int64(len(data))); err == nil || !strings.Contains(err.Error(), "repeats band") {
		t.Fatalf("duplicate band table accepted: %v", err)
	}
	data = sparseHeaderBytes(1, 2, 1, 2)
	if s, err := openSparseImage(bytes.NewReader(data), int64(len(data))); err != nil || s.Size() != 1024 {
		t.Fatalf("valid sparse image rejected: %v", err)
	}
}

func TestSparseImageFullSingleHeader(t *testing.T) {
	const slots = (sparseHeader - 64) / 4
	ids := make([]uint32, slots)
	for i := range ids {
		ids[i] = uint32(i + 1)
	}
	data := sparseHeaderBytes(1, uint32(slots), ids...)
	// Mark the final band (slot 1007) with a known pattern so we verify it reads back intact.
	lastBandOff := sparseHeader + (slots-1)*512
	for i := 0; i < 512; i++ {
		data[lastBandOff+i] = byte(0x5a ^ (i & 0xff))
	}
	s, err := openSparseImage(bytes.NewReader(data), int64(len(data)))
	if err != nil {
		t.Fatalf("full single-header sparse image rejected: %v", err)
	}
	got := make([]byte, 512)
	if n, err := s.ReadAt(got, int64(slots-1)*512); err != nil || n != 512 {
		t.Fatalf("reading final band failed: n=%d err=%v", n, err)
	}
	if !bytes.Equal(got, data[lastBandOff:lastBandOff+512]) {
		t.Fatalf("final band content mismatch")
	}

	// Extra bytes past the single header's 1008 bands indicate a chained header and stay rejected.
	twoHdr := append(append([]byte(nil), data...), make([]byte, sparseHeader)...)
	copy(twoHdr[len(data):], "sprs")
	if _, err := openSparseImage(bytes.NewReader(twoHdr), int64(len(twoHdr))); err == nil || !strings.Contains(err.Error(), "more than one header") {
		t.Fatalf("multi-header sparse image accepted: %v", err)
	}
}
