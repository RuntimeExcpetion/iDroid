// SPDX-License-Identifier: GPL-3.0-or-later

//go:build darwin

package main

import "golang.org/x/sys/unix"

func exchangeDirs(a, b string) error {
	return unix.RenamexNp(a, b, unix.RENAME_SWAP)
}
