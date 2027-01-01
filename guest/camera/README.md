# Camera2 capture on the D27 guest

Build the arm64e guest provider with `scripts/build-camera.sh` before
`scripts/build-apk.sh`. The APK carries the provider. Before booting a new or
existing firmware root, the app enumerates front and rear Camera2 YUV outputs.
fwprep configures the D27 capture profile from that root, installs the provider
and publishes its IOKit services. The app keeps the profile found on first setup alongside the
configured file so later upgrades can regenerate either lens. It selects JPEG
when the guest user has not previously chosen an encoding. A first camera request prompts for
Android camera access.

The bridge sends NV12 preview and still buffers over a local socket. If Camera2
rejects the paired streams, it uses preview frames for still capture. During a
socket write, the bridge keeps just the most recent waiting preview. Still
images are delivered in order. Frame-rate updates cross the stream control socket
as `[6, minFps, maxFps]` so video capture can switch Camera2's
`CONTROL_AE_TARGET_FPS_RANGE` up to 60 fps on capable devices while keeping
default 30 fps behavior for photo and 30 fps video modes.

The guest viewfinder skips closely spaced late frames at the preview sink,
downstream of the recording branch. It converts NV12 to BGRA with vImage for
BT.601 and BT.709 and falls back to VideoToolbox for other matrices or if
conversion fails. Check preview latency during and after recording, then
inspect the saved frame timestamps separately.

On a foreground device, close the guest Camera and run
`python3 spikes/camera/test-stream.py --package dev.idroid.panel` to exercise
the two Android streams and reopen the first available lens.

## Hardware AVC recording

For H.264 camera recordings the ISP registers a local VideoToolbox encoder (`encoder.m`, which
[screen mirroring](../airplay/README.md) uses as well, for HEVC).
It opens camera socket mode 8 through `/dev/idroid-camera-encoder`. Android
selects a hardware AVC encoder on API 29 or later by its advertised format,
dimensions and NV12 support. A black test frame must produce output without
lookahead. Its SPS and PPS configure the guest format, and the first real
frame requests a new keyframe. If setup fails, VideoToolbox can select the
original software encoder. An error after recording starts is reported to
the session so the movie does not mix two encoders' parameter sets.

The encoder accepts up to six outstanding frames so the first replies can
arrive while the capture graph drains. During hardware setup and the next
three continuous frames, the capture pool can grow from six to eighteen
buffers on demand at 30 fps (or thirty-two buffers at 60 fps). This gives the
synchronous codec probe ~400–500 ms headroom before the provider starts dropping
input. The guest supplies the
sample timestamps and drains the queue before completing the recording.
The bridge pairs replies with frames in submission order. A failed transfer
or invalid reply ends the session and reports the error for the remaining
frames and the final drain. Pausing the activity keeps the session open.
Closing the camera link disconnects all encoder sessions.

Run `python3 spikes/camera/test-encoder.py --package dev.idroid.panel` with
the app in front to test two hardware sessions of each codec, keyframes and chroma order
without opening either lens, and the bit rate of the HEVC one. The first session pauses for longer than the
socket handshake timeout before sending the final frame.

## Capture stream zoom

The ISP in cameracaptured applies device zoom for all AVFoundation clients.
Apps that enlarge their view after receiving frames send no device zoom
request, so that operation cannot select a different physical lens.

On D27 (24B156), Magnifier sends a 1×–16× `CMIOVideoZoomFactor` even
when there is only one camera. CameraUI also uses `ZoomFactor` for ramps.
The provider handles both in cameracaptured. A graph configuration write
of `ZoomFactor = 1` leaves Magnifier's restored slider position intact.

On rear streams with `iDroidOpticalZoomMax`, the host selects a lens over
the [capture stream](../../docs/contracts/links.md#camera-stream-zoom).
The provider uses the lens reported for each frame to crop only the
remaining amount. A request for 6.4× uses a 2× crop on a 3.2× lens, or
a 6.4× crop if close focus keeps the 1× lens active. The front stream
uses digital zoom alone. Preview, video data and stills use the same
centred crop, and metering follows the visible region.

Each still uses the zoom at shutter time, even if the slider moves before
the JPEG arrives. A shutter after a zoom-out waits for a camera wide enough
to cover that field of view. If Android interrupts capture but the stream
stays open, unacquired stills are retried in order ahead of newer shutters.
An image already acquired by the reader completes delivery once.
Separate still outputs wait for acquisition before submitting the next photo.
A lost Camera2 buffer or rejected submission retries the same shutter once on
a fresh session. A second failure closes the stream to discard unmatched guest
reservations rather than apply their zoom to later photos.

A forced flash can temporarily return capture to the original flash-capable
camera. Automatic flash also returns to an auto-flash-capable original camera
when a flashless lens reports a dark or unsettled scene; confirmed bright
scenes keep that lens. While the torch is on, only flash-capable lenses are eligible. At
60 fps, selection checks the preview and paired still sizes. A camera encoder
opening during a switch from a slower lens can use the original session's
validated 60 fps capability.

When the main rear stream's longest native stop rounds to 3.2×, the
existing 3× position selects that measured stop. The capture scale is
linear between 2×, the measured stop at 3×, and 4×. Values outside
that interval, the ultra-wide stream and the front stream are unchanged.
Direct requests and ramps share the mapping. AVFoundation reads back
the original scale, including when close focus requires a wider lens.

To check on a phone, open Magnifier over a page of text. Drag from
minimum to maximum and back, then stop between lens changes and freeze
the image. Check that the live and frozen views agree. Repeat at a
distance where the telephoto lens can focus.

On D27, CameraUI assumes a combined rear camera and reapplies a 2×
conversion when rebuilding the capture graph. CameraZoom.m uses a 1×
conversion for the separate wide stream in Camera. In Magnifier it limits
the size of live video data buffers to 1920 × 1440 while preserving their
aspect and orientation. Other apps need no injected library.

For older profiles without stream zoom, CameraZoom.m also forwards rear
`AVCaptureFigVideoDevice` zoom changes over
`/dev/idroid-camera-zoom` (`camera.sock` mode 10) to Android Camera2's
`CONTROL_ZOOM_RATIO` (scaled relative to the active lens baseline, such as 0.6× for
ultra-wide). Mode 10 opens with a 4-byte max-zoom handshake so unsupported devices keep
iOS digital zoom and requests above the host limit retain only the residual digital crop.
Timed ramps step exponentially on a dedicated background queue and honor cancellation.
Camera asks for a short ramp on every move of the zoom dial, as for a tap on a zoom button:
those that follow each other within 100 ms are applied at once, so the zoom keeps up with the finger.

With the phone stationary, switch Video from 720p to 4K and back at
30 fps. Check both the framing and the zoom label at 1×, then repeat
at a manually selected zoom. Changing frame rate should also preserve zoom.
