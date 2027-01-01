# CarPlay display encoder

The arm64e plugin reuses the camera encoder's H.264 framing
and ordered VideoToolbox replies for the `ftvc` codec requested on iOS 24B156
by the CarPlay virtual display, and by `airplayd` when it mirrors the screen to
an AirPlay receiver in H.264. The camera build continues to
register only the `avc1` encoder.

## Wireless setup

This experimental path is on by default. It needs Android 16 or later and
a regular iPhone14,7 guest on 24B156. The receiver must already be
paired with Android and support Wireless iAP and an IPv4 CarPlay session:
either a direct `0x4301` session on a WPA2 access point, or a credential-only
`0x5701`/`0x5703` handoff (WPA2 or WPA3) with DHCP/gateway peer discovery.
Authentication remains between the guest and
the receiver. No accessory credentials are provided by this project.

1. For an APK of your own, build the VideoToolbox encoder plug-in
   (`scripts/build-airplay.sh`) before packing it. Safe mode, custom
   programs, iPad and Mac boots do not start a display. For Bluetooth
   alone add a line containing `--carplay-bluetooth` to the phone's
   `files/ikernel.args`, preserving other options, and restart the guest.
2. Enable Bluetooth and Wi-Fi on Android. Allow Nearby devices and
   precise location while using the app, and turn on location services
   so Android can provide the network identity to the guest. A VPN can
   prevent the local network request. Enable Siri in the guest if iOS
   asks for it.
3. Open **Settings → Bluetooth** in the guest and start the connection
   on the receiver. Keep the app in front and tap the receiver's row
   after it is reported. Confirm any pairing and CarPlay prompts.
4. The selected accessory supplies the network details. If Android asks
   to connect to a temporary Wi-Fi network, check the receiver and
   approve that network. There is no need to enter its password in
   Android settings. The Bluetooth channel may close after Wi-Fi takes
   over. Check for the first rendered frame on the receiver.

To reconnect, reopen the guest Bluetooth page and start a fresh request
on the receiver. To leave the local network, turn off Wi-Fi in the guest
or shut down the guest. To disable the experiment, add a line containing
`--no-carplay` to `files/ikernel.args` and restart the guest. An unavailable encoder disables the display for
that boot and produces a warning in the app log.

For troubleshooting, check for `Requested head unit Wi-Fi` and
`Head unit network ready` under the Android log tag `iDroidCarPlay`.
The first records a request. The second requires a usable local IPv4
address on the receiver's subnet. Connecting the network alone does
not verify the video stream. Avoid sharing raw traces or network names.

Android's prompt can take ten seconds or more to list the receiver's
network, longer than some receivers wait. If the receiver names its
channel, Android scans that one first. If the prompt stays empty, close
it and start a fresh request on the receiver.

### Receivers tried

| Receiver | Phone | What worked |
| --- | --- | --- |
| Factory head unit of a 2020 BMW X3 | Samsung Galaxy S25+, Android 16 | Credential-only Wi-Fi handoff, picture, wireless audio streaming, touch screen, rotary controller, steering-wheel buttons and navigation, with a drive of 196 seconds without an encoder error |
| DiPlay 0.2.23 | Pixel 6, Android 17 | Reverse RFCOMM role, Android's Wi-Fi prompt, picture, touch and audio, only while DiPlay offers IPv4 |
| Xiaomi TV | Samsung Galaxy S25+, Android 16 | Guest-initiated channel and display |

The runs in the car used builds of the separate changes. The version with
all of them has not been run in a car again. No other factory receiver
has been tried, and phone calls and Siri through a receiver have not been
verified.

## Build and plug-in loading

The CarPlay `ftvc` encoder is built into `build/guest-airplay/H264H7.videoencoder`
by `scripts/build-airplay.sh` alongside the AirPlay HEVC mirroring encoder.
Set `IPHONEOS_SDK` to an installed SDK directory to select it explicitly.

The app installs `H264H7.videoencoder` at
`/System/Library/VideoEncoders/H264H7.videoencoder`, which VideoToolbox
loads natively when `airplayd` looks up `ftvc` (no `DYLD_INSERT_LIBRARIES`
injection is needed). `H264H7EncoderRegister()` checks both the process
name (`airplayd`) and `access("/dev/idroid-carplay-encoder", R_OK | W_OK)`.
The kernel exposes and opens `/dev/idroid-carplay-encoder` only on an
iPhone or iPad guest and only to `/usr/libexec/airplayd`, also with
`--no-carplay`: screen mirroring needs `ftvc` too. CarPlay itself stays the
iPhone's. Opening an encoder session selects mode 11 on the same-UID
`camera.sock` before returning the stream. All camera capture devices remain
exclusive to `cameracaptured`.

The wire format follows [camera mode 8](../camera/README.md#hardware-avc-recording).
Android receives the width and height, then sends SPS and PPS lengths
and payloads. Each frame carries a keyframe request byte and packed
NV12 data. The signed length of each Annex B reply indicates a keyframe
when positive and a dependent frame when negative. Integers are 32-bit
big-endian. A failed transfer ends the session.

The encoder converts full-range `420f` to video levels and retains
video-range `420v`. The source PTS and duration, including unknown
duration, remain intact. For supported progressive AVC configurations
with VUI but no clock, the SPS gets a nominal variable-rate clock.
An existing clock wins. The Android mode 11 encoder runs at a nominal
30 fps. Display hints such as an expected rate of 60 fps do not
reconfigure the codec. The plugin also honors per-frame sync requests.

## Verification

Run `scripts/test-ftvc.sh` on macOS with Command Line Tools. The C test
covers clock insertion, escaping, alignment, truncation and bounds.
Both Objective-C test builds use local sockets, real Core Video buffers
and Core Media samples with stand-ins for private registration and
object allocation. The plug-in test exercises `H264H7EncoderRegister()`
process selection, `/dev/idroid-carplay-encoder` access gating, and
session open flags alongside frame timing, keyframes, dependent frames
and session teardown. These tests do not require or exercise an Android
device or head unit.
