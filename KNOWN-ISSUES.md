# Known issues

Read this before reporting. Please don't open a new issue for what is listed here; if you have
something new about one, add it with your logs to the issue named.

## Wine shared page on macOS

Wine needs a fixed mapping at `0x7ffe0000` for its shared user data
([#5390](https://github.com/tiann/iDroid/issues/5390)). An ordinary arm64
executable reserves the first 4 GiB with `__PAGEZERO`, which covers that address.
The [mapping test](tests/abi/vmfixed.c) gets `KERN_INVALID_ADDRESS` with this
layout on native Apple silicon macOS too.

iDroid supports fixed mappings in the gap left by a macOS executable with
an explicit smaller `__PAGEZERO` and `__TEXT` at or above 4 GiB. This requires
the host range from 1 GiB to 4 GiB to be free at startup. If it is occupied,
iDroid keeps the 4 GiB minimum. Check `TASK_VM_INFO.min_address` in the
loader process. A successful mapping at another address cannot satisfy Wine.

## Bluetooth stays off in macOS

iDroid does not start its Bluetooth bridge for macOS. Granting Nearby devices access on
Android won't turn on Bluetooth in macOS ([#1453](https://github.com/tiann/iDroid/issues/1453#issuecomment-7873171247)).

The Bluetooth bridge is available to iPhone guests outside Safe Mode on Android 12
or later with Bluetooth LE. To pair headphones, put them in pairing mode. In iOS,
open **Settings → Bluetooth** and turn Bluetooth on. Allow Nearby devices access
when Android asks.

## Wi-Fi shows “Android Wi-Fi” or nearby networks are missing

iDroid shares Android's Wi-Fi state with iOS ([#235](https://github.com/tiann/iDroid/pull/235)).
If you see “Android Wi-Fi” instead of the network name, check that iDroid has precise
location access in Android Settings. With only approximate location access, Android
can hide the network name and scan results.
If macOS shows only the connected network even with permission granted, see
[#3806](https://github.com/tiann/iDroid/issues/3806).

## Glass and blur surfaces on v0.14.0

On v0.14.0 some glass and blur surfaces draw wrong, and a macOS guest can fall to a few frames
a second while they are on screen. v0.13.0 drew them correctly on the same devices. Reported on
Mali-G925 with a macOS guest ([#5818](https://github.com/tiann/iDroid/issues/5818)), which
reproduces with both the system driver and PanVK, and on Mali-G925 and Mali-G615 with iPhone
guests ([#5817](https://github.com/tiann/iDroid/issues/5817),
[#5808](https://github.com/tiann/iDroid/issues/5808)). On the macOS guest, turning Reduce
Transparency off makes it worse. It is being looked into in #5818.

## Camera closes on v0.10

If `ikernel.previous.log` shows `cameracaptured` stopping on
`-[RgfxRenderCommandEncoder setAlphaTestReferenceValue:]: unrecognized selector`
([#3579](https://github.com/tiann/iDroid/issues/3579)), update to
[v0.11.0](https://github.com/tiann/iDroid/releases/tag/v0.11.0) or later.
The Metal driver now handles that call ([#2962](https://github.com/tiann/iDroid/pull/2962)).
If the whole screen freezes, share logs before restarting iDroid and say whether it
happened when opening Camera, switching lenses or changing modes.

## Apple Account sign-in fails

Signing in to an Apple Account can stop with a "Verification Failed" alert, before the password is
entered or after it. It is reported on several phones and has no fix yet:
[#2377](https://github.com/tiann/iDroid/issues/2377) holds what has been traced so far, and #4849
and #4851 report the same alert. `akd`, the daemon behind it, writes its reason to
iOS's unified log, which the shared logs do not carry; to capture that log, see
[Capturing a system daemon's unified log](docs/development.md#capturing-a-system-daemons-unified-log-akd-authkit).
Add findings to #2377 rather than opening a new issue, and remove your Apple Account's email,
tokens and serials from anything you post.

## Remote notifications from other apps do not arrive

iOS's own notifications work: a timer, an alarm or a reminder shows its alert, and stays in
Notification Center. A notification another app's server sends does not arrive while the app is
in the background. Those are delivered through Apple's push service, which asks a device for a
certificate only Apple issues, to a device it has activated; this one has no such identity to
present, so `apsd` has nothing to register with. An app's own banner while it is open in front
is all that arrives, and it is not kept. A notification an app schedules on the device itself
needs no push service; this is about the ones a server sends. Android's notifications are
unaffected: they show in Android's own shade, over iOS as anywhere else. Carrying them into iOS
is an idea, not a feature, and it is discussed in
[#3826](https://github.com/tiann/iDroid/issues/3826).

## First boot stuck (v0.1)

On v0.1, a boot that stays on the Apple logo or "Starting iOS for the first time" has three known
causes, all fixed in [v0.2](https://github.com/tiann/iDroid/releases/tag/v0.2):

- on Adreno GPUs, backboardd aborted with `Metal failed to build render pipeline` (`luma_boost_lph`,
  which needs `VK_EXT_attachment_feedback_loop_layout`): #2;
- the first boot of a new system waited for a daemon v0.1 had removed: #43;
- iconservicesagent crashed, so the Home Screen had no icons: #6.

**Uninstall v0.1 first**, then install the latest release and let it download and prepare the
firmware again: a system v0.1 prepared does not get the fixes.

## Fixed in v0.5

Seen on v0.4 and fixed in [v0.5](https://github.com/tiann/iDroid/releases/tag/v0.5), which installs
over it and keeps the iOS system; these need no new issue:

- **Safari's page stays black or white, or freezes after its first frame**, while Safari's own bar
  still answers: `com.apple.WebKit.GPU` aborted on a `TwoPlaneBlend` pipeline the GPU host refused
  (#113, #294). #152 draws those blends in the shader.
- **The boot stays on the Apple logo**, every Control widget trapping: #342, fixed by #356.
- **The screen freezes a second after the Home Screen shows** on the Adreno 740, with the phone
  getting hot: #367, fixed by #396.
- **No sound from music, videos or ringtones**: #491.
- **An IPA whose `Info.plist` is an XML property list is refused** as having no bundle identifier:
  #208, fixed by #336.
- **Flutter apps open to a black screen**: #341.

The rest of what v0.5 fixed and brought (haptics, the motion sensors, Home from Android's Back) is
in [its notes](https://github.com/tiann/iDroid/releases/tag/v0.5).

Still open in v0.5 and on `main`:

- **No cellular service.** iOS has no cellular modem. It can still use Android's
  Internet connection (#96). Try loading a page in Safari. **Mobile signal** in the app's
  Settings → Hardware and permissions (off at first) shows the phone's own signal in iOS's
  status bar, for display only.
- **No network in some apps, or in all of iOS**: #210.
- **Photos draws a photo black at full size** (its thumbnail draws): #193.
- **A large Unity game (星布谷地, `PetitPlanet`) opens, shows its notice and logs in, then cannot
  download its data.** Its download is libcurl's `getaddrinfo()`, which #210 breaks; the game's own
  `Player.log` says `error=No Internet Connection` for its first API call, and the JIGUANG SDK it
  ships repeats `DNS request failed`. Login itself works because it goes through Network.framework.
  While the game is up its UI runs at about 10 fps (the completion wait, #671), and `audiomxd`
  asserts `waveform is not loaded` when the game asks for its audio.
- **Android's navigation gestures get in the way of iOS's** swipe up from the bottom and its
  swipes down from the top: #87. For the Home Screen, v0.5 takes a Back gesture from the right
  edge of the screen, or the Back button. A swipe an iOS app takes from the right edge itself
  (Safari's forward) does not reach it for that; since v0.12, turning off **Settings → Navigation
  and input → Right-edge back gesture goes Home** gives those swipes to the iPhone.

## How long it takes

On the test phone (Adreno 840), preparing the firmware takes about two minutes after the download,
and the first boot reaches the Home Screen in about 40 seconds; later boots take under a minute. A
first boot still short of the Home Screen after several minutes is stuck, not loading: report it
with the logs.

## What a device needs

The first-run guide checks these. A red item showing that a device lacks a documented requirement
needs no issue. If a check itself fails unexpectedly on supported hardware, report that failure
with its logs.

| Requirement | Notes |
| --- | --- |
| LSE atomics | Older cores such as Cortex-A73/A53 (the Snapdragon 685's) lack them and **will not be supported**: iOS has about a million of these instructions, and doing them in software would make it too slow (#17). |
| Linux 5.13 or later, or a 5.10 kernel with the PAC key-control prctl backported (e.g. Android 5.10 GKI). Linux 4.19+ where the processor has no PAuth | Only a system update from the maker can bring a newer kernel; an app cannot (#33). |
| 6 GB of memory (8 GB recommended) | Devices with 4 GB or less are not supported: iOS runs ~100 processes whose unswappable kernel page tables, DMA-BUFs and GPU memory trigger Android's low-memory killer on 4 GB devices even with swap or memory expansion enabled. On 6 GB devices, turning on memory expansion if available can still help. |
| 50 GB of free storage | |

Processors without `paca`/`pacg` (such as the Dimensity 9500): #68 removed that requirement in
[v0.3](https://github.com/tiann/iDroid/releases/tag/v0.3) (#20).

## GPU

A device whose GPU cannot draw for iOS is not supported: the setup guide goes no further than
its check of the device. CPU rendering can be chosen there. It is slow: animations and scrolling stutter, and
some screens and apps do not draw correctly. That is expected, and reports of it are not
looked into. Earlier versions drew on the CPU there without asking.

Android 10 is among those devices: the GPU host and its Vulkan library need Android 11 or
later, independent of the Linux kernel version.

| GPU | State |
| --- | --- |
| Adreno | Mostly supported: the test phone has an Adreno 840, and the first-boot problem on the 750, 825, 829 and 830 is fixed in v0.2. The Adreno 740 (Snapdragon 8 Gen 2), whose Qualcomm driver is below the floor, draws through Mesa's Turnip, which the package carries ([docs/gpu/adreno-740-turnip.md](docs/gpu/adreno-740-turnip.md)). Some models fail the GPU check (the Snapdragon 7 Gen 4's, #61). |
| Mali | GPU rendering has been tested on Mali-G715 (Pixel 9a and Pixel 9 Pro XL), Mali-G2 Ultra NX (Dimensity 9600 Pro), Mali-G925-Immortalis (Xiaomi 15S Pro), and Mali-G615 MC6 (motorola edge 60 pro, driver r44p1; with the main-branch floor and camera patches the GPU draws and runs without `ERROR_DEVICE_LOST`, #28). Drivers without `VK_EXT_robustness2::nullDescriptor` use guarded texture accesses (#103, #541). `logicOp` and `dualSrcBlend` are optional too: a driver without them is above the floor where it meets the rest of it, and only a pipeline that asks for another logic operation, or whose fragment function declares a second colour output (`[[color(0), index(1)]]`), whether or not a blend reads it, is refused (#28). On Mali-G615 the missing `dualSrcBlend` refuses backboardd's `fixed_frag_lph_cph` pipeline, which restarts iOS when an app is killed from the guest's multitasking view (#472). Mali GPUs whose vendor driver is below the floor can use Mesa's PanVK, which the package carries (`JimVulkan/mali-panvk` r11, [docs/gpu/mali-panvk.md](docs/gpu/mali-panvk.md)): choose PanVK in Settings → Display and graphics → GPU Driver, or let Auto fall back to it on Mali's kbase. Users report that Mali-G720 MC8 on MT6899 (POCO X8 Pro, Dimensity 8500 Ultra) draws on the GPU, with open reports of lag and low frame rates (#1479, #2451, #3672). |
| PowerVR | Supported on the C-Series (driver 26.1, tested on the Pixel 11 Pro XL) and the D-Series (DXT-48-1536 MC1, driver 26.1, tested on the Pixel 10 Pro, [docs/gpu/powervr.md](docs/gpu/powervr.md)): `shaderOutputViewportIndex` is optional (#21) and `BGRA8Unorm` storage goes through an RGBA8 view (#121). A screen opened for the first time can still stall while the driver compiles its pipelines; the pipeline cache (#22) spares the next time. Tracked in #16. |

One PowerVR D-Series limitation is known and accepted (#663): a shader that takes a derivative
(or an implicit texture LOD) of a color it fetched from the framebuffer can draw a wrong pixel
along a triangle's edge. Such a device reports `shaderTileImageReadFromHelperInvocation` false,
so the on-chip tile read (`VK_EXT_shader_tile_image`) returns Vulkan's *poison* in an edge's
helper lane, where the slower sampled path would read the correct texel. A plain
`[[color(n)]]` fetch that does not feed a derivative is unaffected; the fault needs that
narrow shader shape and a triangle edge in the same pixel.

That is the case when the guide's "Graphics" item says the GPU cannot draw for iOS. To ask for a
GPU, give its tracking issue a 👍 or write in
[Discussions](https://github.com/tiann/iDroid/discussions/categories/ideas), rather than opening
an issue.

## The signing key

The project's signing key stays private: any APK signed with it installs as an update over the
official app. Sign your own builds with your own key and package name
([TRADEMARKS.md](TRADEMARKS.md)); the official app's logs need no rebuild (#57).

## How to report

Right after the problem, before reopening the app (each boot overwrites the log), long-press
iDroid's icon → **Settings** → **Feedback and diagnostics** → **Share logs**. Attach the ZIP to a
[bug report](https://github.com/tiann/iDroid/issues/new/choose). A report without logs is closed
at once; reply to it with them and it is reopened.
