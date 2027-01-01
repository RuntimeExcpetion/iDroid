# Screen mirroring to an AirPlay receiver

iOS does the whole of it but the video encoder. Control Center's Screen Mirroring finds the
receiver (`mDNSResponder`), `airplayd` pairs with it and sets the session up, and
`avconferenced` captures the screen, encodes it as HEVC and sends it. On an iPhone or iPad the
encoder is Apple's hardware behind VideoToolbox, which has no counterpart under `ikernel`; here it
is the Android device's. An iPhone guest gets HEVC and H.264, an iPad guest H.264 alone.

- **The plug-in** (`plugin.m`, with the camera's `guest/camera/encoder.m` and CarPlay's
  `guest/carplay/display.m`) is installed as `/System/Library/VideoEncoders/H264H7.videoencoder`.
  That name is in VideoToolbox's own list of encoder plug-ins and the phone's and iPad's firmware
  have no file there. Every process that looks for encoders loads it; it registers HEVC in
  `avconferenced`, and `ftvc` (H.264) in `airplayd`.
- **The device** `/dev/idroid-screen-encoder` is the app's `camera.sock` in mode 9. `ikernel`
  opens it for an iPhone's `avconferenced` alone. The app (`VideoEncoderLink.java`) encodes with
  `MediaCodec`, in hardware or not at all: without a hardware HEVC encoder that takes NV12, or
  before Android 10 (API 29), the plug-in declines the session and mirroring does not start.
- **H.264.** With some receivers `airplayd` does not hand the screen to `avconferenced` and
  encodes it as H.264 itself, asking for `ftvc`. On an iPhone or iPad guest it gets
  `/dev/idroid-carplay-encoder`, the app's `camera.sock` in mode 11 (compatible with camera
  mode 8's wire format), also with `--no-carplay`
  ([CarPlay display encoder](../carplay/README.md)). This too is hardware only, on Android 10 or
  later.
- **The cache patch** (`codePatches` in `tools/fwprep/cache.go`, VideoProcessing) takes HEVC
  streams past a rate control that needs each frame's statistics from Apple's encoder. It is made
  in the iPhone's cache alone, so on an iPad the plug-in declines an HEVC session.
- **Finding the receiver** takes the app's local network access (Settings → Hardware and
  permissions → Local network, Android's `ACCESS_LOCAL_NETWORK`). Without it Android refuses
  `mDNSResponder`'s multicast queries (`EPERM`), and Screen Mirroring keeps loading its list.

## Protocol

This is HEVC, mode 9; H.264's mode 11 (compatible with camera mode 8's wire format) is in the CarPlay document. Integers are 32 bits,
big-endian. The guest opens the device, and the app answers 1 if it has an encoder or hangs up.
With the first frame the guest sends

    width  height  frames a second  bits a second

and gets the sizes of the VPS, SPS and PPS and then their bytes. Each frame is

    sync (1 byte)  new bit rate, or 0  NV12, video range, rows packed

and its reply a size, negative for a frame that depends on others, and an Annex B access unit.
Replies come in the order of the frames. There are no key frames but the first and those asked
for: `avconferenced` asks when the receiver reports a loss.

## What the receiver expects

- `avconferenced` sends nothing before a sample whose `DependsOnOthers` attachment is false.
- A receiver that lost part of a frame asks for a refresh, about four times a second until it
  has one. `avconferenced` hands each request to the encoder with the next frame, as the frame
  option `EncoderFirstMbInRecvSlices` (the first macroblock of each slice the receiver did get),
  and the plug-in answers it with a key frame. Unanswered, the receiver kept the broken picture
  for 15 seconds, then asked for a key frame itself.
- If the two ends negotiated features (the session's `NegotiationDetails`), the receiver takes
  the last byte of each frame's last slice for flags that say which optional fields stand
  before it, and removes them. The plug-in adds a zero byte: no fields. Without it the receiver
  cuts the slice itself short and shows black.

All three were found by trying, with a Mac as the receiver.

## Testing

With the app in front, `python3 spikes/camera/test-encoder.py --package dev.idroid.panel` runs
the app's side by itself: key frames, colors and bit rates. `tests/abi/necpclaim.c` and
`tests/abi/sendcontrol.c` and `tests/abi/sockopt.c` (its low-water marks) hold what the
stream's socket needs of the kernel.
