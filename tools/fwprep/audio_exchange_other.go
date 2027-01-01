// SPDX-License-Identifier: GPL-3.0-or-later

//go:build !linux && !darwin

package main

import "syscall"

func exchangeDirs(a, b string) error {
	return syscall.ENOSYS
}
