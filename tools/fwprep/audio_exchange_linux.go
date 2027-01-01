// SPDX-License-Identifier: GPL-3.0-or-later

//go:build linux

package main

import "golang.org/x/sys/unix"

func exchangeDirs(a, b string) error {
	return unix.Renameat2(unix.AT_FDCWD, a, unix.AT_FDCWD, b, unix.RENAME_EXCHANGE)
}
