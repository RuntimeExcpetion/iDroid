#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds the Android app (app/) into build/apk/idroid.apk. The app's own code and resources are
# Gradle's (app/build.gradle.kts); this first prepares what the package carries beside them, in
# build/apk/lib and build/apk/assets: ikernel (build/android/ikernel, scripts/build.sh) and the
# other programs as native libraries, the one place in a package an app may execute a file
# from, and iOS's files as assets. Debuggable, so that run-as can put the firmware into its
# data directory.
set -e
cd "$(dirname "$0")/.."
SDK="${ANDROID_HOME:-$HOME/dev/env/android-sdk}"
O=build/apk
# The version, from git: the name is the last tag's ("v0.3" makes 0.3), with what came after
# it as git describe says it ("0.3-2-gabc1234", "-dirty" with uncommitted changes); the code
# is the number of commits, which only grows. Without git (a source archive) VERSION_NAME and
# VERSION_CODE give them.
if [ -z "$VERSION_NAME" ]; then
  VERSION_NAME="$(git describe --tags --match 'v[0-9]*' --dirty 2>/dev/null | sed 's/^v//')"
  [ -n "$VERSION_NAME" ] || { VERSION_NAME=0.0-unknown; echo "build-apk.sh: no git tag: version $VERSION_NAME"; }
fi
if [ -z "$VERSION_CODE" ]; then
  VERSION_CODE="$(git rev-list --count HEAD 2>/dev/null)" || VERSION_CODE=
  [ -n "$VERSION_CODE" ] || { VERSION_CODE=1; echo "build-apk.sh: no git history: version code 1"; }
fi
rm -rf "$O" && mkdir -p "$O/assets"
printf 'name=%s\ncode=%s\n' "$VERSION_NAME" "$VERSION_CODE" > "$O/version.properties"
mkdir -p "$O/lib/arm64-v8a"
NDK="${ANDROID_NDK:-$SDK/ndk/30.0.16248370}"
CC="$NDK/toolchains/llvm/prebuilt/$(ls "$NDK/toolchains/llvm/prebuilt" | head -1)/bin/aarch64-linux-android29-clang"
STRIP="$(dirname "$CC")/llvm-strip"
# ikernel without its debug information, most of its size. Its symbols stay: they name the
# functions of the host frames it logs (kernel/signals.cpp); build/android/ikernel has the lines.
"$STRIP" --strip-debug -o "$O/lib/arm64-v8a/libikernel.so" build/android/ikernel
# The display link's two native pieces: the app's library and the relay a host of another user
# runs as the app's (tools/display-relay.c), a program named as a library so that it is unpacked.
"$CC" -O2 -Wall -Wextra -shared -fPIC -o "$O/lib/arm64-v8a/libidroidpanel.so" app/jni/display.c app/jni/video.c \
  -landroid -lnativewindow -llog -ldl
"$CC" -O2 -Wall -Wextra -fPIE -pie -o "$O/lib/arm64-v8a/libidroidrelay.so" tools/display-relay.c
# The keyboard's taker (app/jni/keygrab.c), run as the shell user or root (KeyboardCapture.java).
"$CC" -O2 -Wall -Wextra -fPIE -pie -o "$O/lib/arm64-v8a/libidroidkeygrab.so" app/jni/keygrab.c
# Hardware rendering, where it is built (scripts/build-gpu.sh; gpu/README.md): the GPU's
# host, its library and the library's compile helper, programs named as libraries like
# ikernel, without their debug information; and iOS's side, the Metal bundle, as assets
# the app puts into the root (app/src/.../Gpu.java).
if [ -f build/gpu/host/bin/gpu-host ] && { [ -d build/gpu/bundle/reims-graphics.bundle ] || [ -d build/gpu/bundle-mac/reims-graphics.bundle ]; }; then
  "$STRIP" -o "$O/lib/arm64-v8a/libgpuhost.so" build/gpu/host/bin/gpu-host
  "$STRIP" -o "$O/lib/arm64-v8a/libreims_vgpu.so" build/gpu/host/lib/libreims_vgpu.so
  "$STRIP" -o "$O/lib/arm64-v8a/libreims_vgpu_compile.so" build/gpu/host/bin/reims-vgpu-compile
  if [ -d build/gpu/bundle/reims-graphics.bundle ]; then
    mkdir -p "$O/assets/gpu"
    cp -R build/gpu/bundle/reims-graphics.bundle "$O/assets/gpu/"
    # Only the visionOS copy of the Metal client loads this extension.
    MACHO_BIN="$(dirname "$CC")"
    mkdir -p "$O/assets/gpu-vision"
    "$MACHO_BIN/clang" -target arm64e-apple-xros2.0 -ffreestanding -fvisibility=hidden -Os -Wall -Wextra -Werror \
        -c gpu/bundle/compat/vision-tiles.c -o "$O/vision-tiles.o"
    "$MACHO_BIN/ld64.lld" -arch arm64e -platform_version xros 2.0 2.0 -dylib -no_fixup_chains -adhoc_codesign \
        -undefined dynamic_lookup -install_name @loader_path/vision/tiles.dylib \
        "$O/vision-tiles.o" -o "$O/assets/gpu-vision/tiles.dylib"
  fi
  # The watch's (build-gpu.sh bundle), where it is built.
  if [ -d build/gpu/bundle-watch/reims-graphics.bundle ]; then
    mkdir -p "$O/assets/gpu-watch"
    cp -R build/gpu/bundle-watch/reims-graphics.bundle "$O/assets/gpu-watch/"
  fi
  # macOS Metal bundle (Contents/MacOS layout), where it is built.
  if [ -d build/gpu/bundle-mac/reims-graphics.bundle ]; then
    mkdir -p "$O/assets/gpu-mac"
    cp -R build/gpu/bundle-mac/reims-graphics.bundle "$O/assets/gpu-mac/"
  fi
  # The Vulkan adapter works with the system driver even in builds without Mesa.
  if [ -f build/gpu/driver/libidroid_vulkan.so ]; then
    cp build/gpu/driver/*.so "$O/lib/arm64-v8a/"
  else
    echo "build-apk.sh: no build/gpu/driver: no Vulkan adapter or bundled Mesa driver"
  fi
else
  echo "build-apk.sh: no build/gpu: the app will draw on the CPU, where that is chosen"
fi
# The firmware's preparation on the device (tools/fwprep, Go with cgo for LZFSE): what the
# app's first-run guide runs after the download (app/src/.../FirmwareInstall.java).
if command -v go >/dev/null; then
  scripts/build-fwprep.sh android
  cp build/android/fwprep "$O/lib/arm64-v8a/libfwprep.so"
  # The licenses of what it links, Go's and the modules' (the module cache writes a capital
  # as "!" and the small letter), for the settings' license page (AboutPage.kt).
  MODS="$(go env GOMODCACHE)"
  mkdir -p "$O/assets"
  {
    echo "== Go $(go env GOVERSION)"
    go_lic=""
    for cand in "$(go env GOROOT)/LICENSE" /usr/share/licenses/golang/LICENSE /usr/share/doc/golang/copyright; do
      if [ -f "$cand" ]; then go_lic="$cand"; break; fi
    done
    if [ -n "$go_lic" ]; then cat "$go_lic"; else echo "(Go BSD-3-Clause license: https://go.dev/LICENSE)"; fi
    echo
    go version -m build/android/fwprep | awk '$1 == "dep" { print $2, $3 }' | while read -r mod ver; do
      dir="$MODS/$(echo "$mod" | sed 's/[A-Z]/!&/g' | tr 'A-Z' 'a-z')@$ver"
      lic="$(ls "$dir"/LICENSE* "$dir"/LICENCE* "$dir"/COPYING* "$dir"/UNLICENSE* 2>/dev/null | head -1)"
      echo "== $mod $ver"
      if [ -n "$lic" ]; then cat "$lic"; else echo "(no license file: https://pkg.go.dev/$mod@$ver)"; fi
      echo
    done
  } > "$O/assets/NOTICES.txt"
else
  echo "build-apk.sh: no Go: the app cannot prepare a downloaded firmware"
fi
# The GPU host library statically links third-party components (jemalloc).
if [ -f "$O/lib/arm64-v8a/libreims_vgpu.so" ]; then
  if [ ! -s build/gpu/host/LICENSES.txt ]; then
    echo "build-apk.sh: missing build/gpu/host/LICENSES.txt (rebuild with scripts/build-gpu.sh lib host)" >&2
    exit 1
  fi
  mkdir -p "$O/assets"
  cat build/gpu/host/LICENSES.txt >> "$O/assets/NOTICES.txt"
fi
# Both the standalone shim and a full driver build carry license notices.
if [ -f "$O/lib/arm64-v8a/libidroid_vulkan.so" ]; then
  mkdir -p "$O/assets"
  cat build/gpu/driver/LICENSES.txt >> "$O/assets/NOTICES.txt"
fi
if [ -f app/libs/LICENSES.txt ]; then
  mkdir -p "$O/assets"
  cat app/libs/LICENSES.txt >> "$O/assets/NOTICES.txt"
fi
# The Unicode data in ikernel (kernel/gen/unicode_names.inc).
mkdir -p "$O/assets"
{ echo "== Unicode Character Database"; cat kernel/gen/UNICODE-LICENSE.txt; echo; } >> "$O/assets/NOTICES.txt"
(cd "$O" && zip -q base.apk assets/NOTICES.txt)
if [ -f build/camera/ISP.mediacapture ]; then
  mkdir -p "$O/assets/camera"
  cp build/camera/ISP.mediacapture "$O/assets/camera/"
else
  echo "build-apk.sh: no build/camera/ISP.mediacapture: guest camera unavailable"
fi
# The screen mirroring encoder (scripts/build-airplay.sh), put into the root at every boot as well.
if [ -f build/guest-airplay/H264H7.videoencoder ]; then
  mkdir -p "$O/assets/airplay"
  cp build/guest-airplay/H264H7.videoencoder "$O/assets/airplay/"
else
  echo "build-apk.sh: no build/guest-airplay: iOS cannot mirror its screen to an AirPlay receiver"
fi
# The speaker's driver (scripts/build-audio.sh), which the app puts into the root at every boot
# (app/src/.../GuestFiles.java).
if [ -f build/guest-audio/iDroidAudio.driver/iDroidAudio ]; then
  mkdir -p "$O/assets/audio"
  cp -R build/guest-audio/iDroidAudio.driver "$O/assets/audio/"
else
  echo "build-apk.sh: no build/guest-audio: iOS will have no sound device"
fi
if [ -f build/guest-gamepad/GamepadOutput.plugin/GamepadOutput ] &&
   [ -f build/guest-gamepad/GamepadOutput.plugin/Info.plist ]; then
  mkdir -p "$O/assets/gamepad"
  cp -R build/guest-gamepad/GamepadOutput.plugin "$O/assets/gamepad/"

else
  # The release workflow treats this prefix as an error; local partial builds may continue.
  echo "build-apk.sh: no complete gamepad plug-in; run scripts/build-gamepad.sh for controller feedback"
fi
if [ -f build/guest-audio-mac/iDroidAudio.driver/Contents/MacOS/iDroidAudio ]; then
  mkdir -p "$O/assets/audio-mac"
  cp -R build/guest-audio-mac/iDroidAudio.driver "$O/assets/audio-mac/"
else
  echo "build-apk.sh: no build/guest-audio-mac: macOS will have no sound device"
fi
# GuestFiles installs the unified daemon, helper dylibs in /usr/libexec, and hooks in /usr/lib.
mkdir -p "$O/assets/daemons"
for daemon in build/guest-daemon/idroid-daemon \
              build/camera/idroid-camera-zoom.dylib \
              build/guest-installer/idroid-map-snapshot.dylib build/guest-installer/idroid-sensors.dylib \
              build/guest-installer/idroid-airdrop.dylib \
              build/guest-installer/idroid-status-bar.dylib; do
  if [ -f "$daemon" ]; then
    cp "$daemon" "$O/assets/daemons/"
  else
    echo "build-apk.sh: no $daemon"
  fi
done
if [ -f build/guest-daemon/idroid-daemon-tvos ]; then
  mkdir -p "$O/assets/daemons-tv"
  cp build/guest-daemon/idroid-daemon-tvos "$O/assets/daemons-tv/idroid-daemon"
else
  echo "build-apk.sh: no build/guest-daemon/idroid-daemon-tvos"
fi
for platform in ios tvos; do
  if [ -f "build/guest-hooks/$platform/launchdhook-idroid.dylib" ] &&
     [ -f "build/guest-hooks/$platform/SystemHook-idroid.dylib" ]; then
    mkdir -p "$O/assets/hooks-$platform"
    cp "build/guest-hooks/$platform/launchdhook-idroid.dylib" \
       "build/guest-hooks/$platform/SystemHook-idroid.dylib" "$O/assets/hooks-$platform/"
  else
    echo "build-apk.sh: no build/guest-hooks/$platform"
  fi
done
clock=build/guest-stopwatch
if [ -s "$clock/native-clock-phone/idroid-stopwatch.dylib" ] &&
   [ -s "$clock/native-clock-watch/idroid-stopwatch.dylib" ]; then
  for side in phone watch; do
    mkdir -p "$O/assets/native-clock-$side"
    cp "$clock/native-clock-$side/idroid-stopwatch.dylib" "$O/assets/native-clock-$side/"
  done
else
  echo "build-apk.sh: no complete stopwatch pair; run scripts/build-installer.sh for companion sync"
fi
mkdir -p "$O/assets/daemons-mac"
if [ -f build/guest-dns/idroid-dns-mac ]; then
  cp build/guest-dns/idroid-dns-mac "$O/assets/daemons-mac/idroid-dns"
else
  echo "build-apk.sh: no build/guest-dns/idroid-dns-mac"
fi
if [ -f build/guest-installer/idroid-mac-input ]; then
  cp build/guest-installer/idroid-mac-input "$O/assets/daemons-mac/"
else
  echo "build-apk.sh: no build/guest-installer/idroid-mac-input"
fi
if [ -f build/guest-location/idroid-location-mac ]; then
  cp build/guest-location/idroid-location-mac "$O/assets/daemons-mac/idroid-location"
else
  echo "build-apk.sh: no build/guest-location/idroid-location-mac"
fi
if [ -d build/guest-installer/share ]; then
  mkdir -p "$O/assets/share"
  cp -R build/guest-installer/share/Payload "$O/assets/share/"
fi
# The app's own license, for the settings' license page.
mkdir -p "$O/assets" && cp LICENSE "$O/assets/LICENSE"
# Tag names and overridden version names can hide the packaging revision.
# Exclude all tags so even an exact tag gives the full object ID. An unpacked
# archive inside another checkout must not pick up its parent's revision.
if [ -e .git ] && revision=$(git describe --always --exclude='*' --abbrev=64 --dirty 2>/dev/null); then
  printf '%s\n' "$revision" > "$O/assets/revision.txt"
fi
# One signing key for every build, so a new build installs over the last one.
KS=build/debug.keystore
[ -f "$KS" ] || keytool -genkeypair -keystore "$KS" -storepass android -keypass android -alias debug -keyalg RSA \
  -keysize 2048 -validity 10000 -dname "CN=iDroid debug" >/dev/null 2>&1
# Both names of the SDK's path: Gradle refuses two that differ.
ANDROID_HOME="$SDK" ANDROID_SDK_ROOT="$SDK" ./gradlew :app:assembleRelease :app:hostClasses
APK=build/gradle/app/outputs/apk/release/app-release.apk
# Gradle leaves out assets by their names (ignoreAssetsPattern in app/build.gradle.kts), without
# a word: all that was prepared is in the package.
unzip -Z1 "$APK" > "$O/packed.txt"
MISSING="$(cd "$O" && find lib assets -type f ! -name .DS_Store | grep -vxF -f packed.txt || true)"
[ -z "$MISSING" ] || { echo "build-apk.sh: missing from the package:" $MISSING >&2; exit 1; }
# Play Protect refuses, in some countries and with no way past it, a downloaded APK that declares
# one of these, used or not (v0.15.0's accessibility service):
# https://developers.google.com/android/play-protect/warning-dev-guidance
# The package's own manifest is read, which has what the libraries declare too.
AAPT2=
for cand in "$SDK"/build-tools/*/aapt2 "$SDK"/build-tools/*/aapt2.exe; do
  if [ -f "$cand" ]; then AAPT2="$cand"; fi
done
[ -n "$AAPT2" ] || { echo "build-apk.sh: no aapt2 in $SDK/build-tools" >&2; exit 1; }
"$AAPT2" dump xmltree --file AndroidManifest.xml "$APK" > "$O/manifest.txt"
if grep -E 'permission\.(BIND_ACCESSIBILITY_SERVICE|BIND_NOTIFICATION_LISTENER_SERVICE|READ_SMS|RECEIVE_SMS)"' "$O/manifest.txt" >&2; then
  echo "build-apk.sh: Play Protect blocks an APK that declares this" >&2
  exit 1
fi
# The SDK's dexdump reads the dex back; Windows ships it as dexdump.exe, which `-x` does not
# accept, so the leak check below would silently not run there.
DEXDUMP=
for cand in "$SDK"/build-tools/*/dexdump "$SDK"/build-tools/*/dexdump.exe; do
  if [ -f "$cand" ]; then DEXDUMP="$cand"; fi
done
# D8 can split a large app across classes.dex, classes2.dex, ... (native since API 21).
unzip -q "$APK" 'classes*.dex' -d "$O/dex"
for dex in "$O"/dex/classes*.dex; do
  if [ -n "$DEXDUMP" ] && "$DEXDUMP" "$dex" | grep -qE "Class descriptor.*Landroid/(net/wifi/IWifiManager|bluetooth/IBluetoothManager|app/IActivityManager)"; then
    echo "build-apk.sh: compile-only hidden-api stub leaked into ${dex##*/}" >&2
    exit 1
  fi
done
cp "$APK" "$O/idroid.apk"
ls -l "$O/idroid.apk"
echo "build-apk.sh: version $VERSION_NAME ($VERSION_CODE)"
