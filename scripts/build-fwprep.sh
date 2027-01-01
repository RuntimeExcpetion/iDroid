#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds tools/fwprep (Go, with cgo for LZFSE and zlib), which prepares the firmware: the Android
# program (build/android/fwprep: the app's libfwprep.so, and what scripts/prepare-data.sh
# runs on the device) and this machine's (build/host/fwprep: the cache and the registry).
#   scripts/build-fwprep.sh [android|host]   (both by default)
set -e
cd "$(dirname "$0")/.."
usage() { echo "usage: $0 [android|host]" >&2; exit 2; }
[ "$#" -le 1 ] || usage
if [ "$#" -eq 1 ]; then
  case "$1" in android|host) ;; *) usage ;; esac
fi
command -v go >/dev/null || { echo "build-fwprep.sh: needs Go (tools/fwprep/go.mod)" >&2; exit 1; }
# Keep the log and the new binary on the same filesystem as the final output.
# In particular, filtering warnings must not replace the build's exit status.
work=
trap 'if [ -n "$work" ]; then rm -rf "$work"; fi' EXIT
trap 'exit 1' HUP INT TERM
build() {
  target=$1
  shift
  out="build/$target"
  mkdir -p "$out"
  work=$(mktemp -d "$PWD/$out/.fwprep.XXXXXX")
  if (cd tools/fwprep && "$@" -o "$work/fwprep" .) >"$work/build.log" 2>&1; then
    grep -v -e "__packed" -e "cdefs.h" -e "^# github.com/blacktop/lzfse-cgo" "$work/build.log" || true
    if [ ! -s "$work/fwprep" ]; then
      echo "build-fwprep.sh: the $target build did not produce a binary" >&2
      exit 1
    fi
    if [ -d "$out/fwprep" ]; then
      echo "build-fwprep.sh: output path is a directory: $out/fwprep" >&2
      exit 1
    fi
    mv -f "$work/fwprep" "$out/fwprep"
    rm -rf "$work"
    work=
  else
    status=$?
    cat "$work/build.log" >&2
    echo "build-fwprep.sh: the $target build failed" >&2
    exit "$status"
  fi
}
if [ "${1:-android}" = android ]; then
  SDK="${ANDROID_HOME:-$HOME/dev/env/android-sdk}"
  NDK="${ANDROID_NDK:-$SDK/ndk/30.0.16248370}"
  CC="$NDK/toolchains/llvm/prebuilt/$(ls "$NDK/toolchains/llvm/prebuilt" | head -1)/bin/aarch64-linux-android29-clang"
  build android env CGO_ENABLED=1 GOOS=android GOARCH=arm64 CC="$CC" \
    ./with-apfs.sh build -trimpath -ldflags="-s -w"
fi
if [ "${1:-host}" = host ]; then
  build host env CGO_ENABLED=1 ./with-apfs.sh build -trimpath
fi
