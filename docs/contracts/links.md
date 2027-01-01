# Contract: host links (L3)

How the guest's device reaches the host: the screen, sound, input, sensors, battery,
radios. A host backend (L4) is any program that speaks these links. Overview:
[../layers.md](../layers.md).

`ikernel` describes hardware to iOS and ends each device at a socket. What is behind the
socket is the host's business: an Android service, a window on a desktop, a browser page,
or nothing.

## Today

### The links

The byte layout of every record is specified in the header named in the last column. Those
headers are the normative text; this table is the index. All integers are little-endian.

| Link | `ikernel` argument | Listens | Carries | Specified in |
| --- | --- | --- | --- | --- |
| Panel | `--panel-socket PATH`, `--panel-port N` | `ikernel` (usually the framebuffer owner, on visionOS the input service `backboardd`) | out: frames, panel power and refresh rate, sensor rates, cursor, colour matrix, keyboard and controller feedback. in: touch, buttons, keyboard, mouse, stylus, controllers, sensor samples | `kernel/hostlink.h` |
| Audio | `--audio-socket PATH`, or the TCP port after the panel's | `ikernel` (the process that opens `/dev/idroid-audio`, `audiomxd`) | out: a 16-byte format record, then PCM while there is sound | `kernel/hostlink.h` |
| Volume | a socket beside the root | `ikernel` | out: 8-byte volume records | `kernel/hostlink.h` |
| Battery | `--battery-socket PATH` | `ikernel` (the first process) | in: battery readings (`IDBT`), location fixes (`IDLC`), SIM state (`IDCL`) | `kernel/hostlink.h`, `battery.h`, `sensors.h`, `cellular.h` |
| Torch | `--torch-socket PATH` | `ikernel` (the first process) | in: status. out: requests | `kernel/hostlink.h`, `torch.h` |
| Wi-Fi | `--wifi-socket PATH` | `ikernel` (the first process) | in: state and scan tables. out: scan requests and other commands | `kernel/wifi.h` |
| Bluetooth | `--bluetooth-socket PATH` | see [architecture.md](../architecture.md#bluetooth-discovery-pairing-and-gatt) | discovery, pairing, GATT, audio | `kernel/bluetooth.h`, `bluetooth_audio.h` |
| GPU | `--gpu SOCKET` | the GPU host | the Metal driver's calls, memory grants, swaps | `kernel/gpu_link.h`, [gpu.md](gpu.md) |
| Display | none (abstract socket `idroid-display-<uid>`) | the host backend | GPU frames as buffer handles, with fences and timing | `kernel/display_link.h`, [gpu.md](gpu.md) |

### What holds for every link

- **L1. A link is optional.** `ikernel` boots with none. A link that is not given means the
  device behind it is absent or idle: no battery link, no battery readings; no GPU link, the
  CPU renderer and the panel link's copied frames.
- **L2. `ikernel` does not know which host it has.** No record names Android. Where a field
  is defined by an Android API today (the battery record's `BatteryManager` status, a fix's
  `CLOCK_BOOTTIME` time), that definition is the field's meaning for every host, and a
  host on another system translates to it.
- **L3. Records begin with a four-character magic** (`'IDxx'`, a little-endian `u32`).
  Framing is by fixed record size per magic, or one record a packet on `SOCK_SEQPACKET`.
- **L4. Units are the guest's.** Coordinates are 0..1 across the panel with the origin top
  left; sensor axes and units are iOS's (`kernel/hostlink.h`, `IDSN`). The host converts.
- **L5. Time is `CLOCK_MONOTONIC` nanoseconds of the substrate.** A host on another clock
  asks for a clock sample (`IDTS` on the panel link) and converts. This matters across a
  virtual machine boundary, where the host's clock is not the substrate's.
- **L6. Access.** A Unix socket link accepts only clients of `ikernel`'s own user
  (`SO_PEERCRED`). TCP on loopback is for development only: any program on the machine can
  read the screen and touch it. A product backend passes `--panel-port 0`.
- **L7. Reconnection.** A client may disconnect and connect again at any time. The server
  resends current state on connect (the rates of the sensors that are on, the latest colour
  matrix to a client that opted in).
  A client that falls behind loses whole frames or whole audio cycles, never part of one.
- **L8. Several clients** may hold the panel link at once. A touch belongs to the
  connection that began it until the finger lifts or the connection ends.
  The 20-byte `IDTC` record uses phases 0–3 for down, move, up and cancel.
  A visionOS digitizer also accepts phase 4 for in-range hover. This positions
  the simulated gaze without taking contact ownership. Hover is ignored during
  contact and on other systems. The coordinates and packet size stay the same.

### What differs between links today

These are facts about the present, and the reason for the planned work below.

- **Versioning is per link and by different means.** The display link has a version word
  (`IDSH`). The GPU link tells an older host by the error it answers and asks again in the
  older form (`ask_swap`, `read_shown`). The panel link uses opt-in records (`IDCU`,
  `IDCO`, `IDNP`). The battery link has none.
- **An unknown record is handled differently.** On the panel link both ends pass over it
  (L10). On the battery link `ikernel` ends the connection; on the display link an older
  host ignores the packet.
- **Magics are unique per link, not across links.** `IDTS` is a clock sample on the panel
  link and a status record on the torch link; `IDPT` is a pointer event on the panel link
  and an on-glass time on the display link.
- **Numbers have already diverged between `main` and a fork.** Since
  [carryseed](https://github.com/everettjf/carryseed) branched, both sides added to the same
  number spaces. GPU link operations 15, 16 and 17 are `kSwap`, `kShown` and `kFrameThread`
  on `main` and the VideoToolbox messages there. Panel sensors 6, 7 and 8 are ambient light,
  compass motion and location on `main`, and heading, north-referenced motion and a hinge
  angle there. A host of one cannot be used with an `ikernel` of the other.
- **One argument per link**, each with its own name.
- **Some links pass file descriptors** (`SCM_RIGHTS`): the GPU link's memory region and
  surface RAM, the display link's buffer handles and fences. These cannot cross a virtual
  machine or a browser boundary as they are.
- **The battery link carries three unrelated things** (battery, location, cellular).

### Camera stream zoom

The first byte on `camera.sock` selects a mode. Capture modes 5, 6 and 7
open the back, ultra-wide and front streams. The host sends four little-endian
32-bit dimensions once, width and height for preview then still. Switching
lenses preserves these dimensions and the connection.

On rear streams `fwprep` copies the inventory field `opticalZoomMax` (1 through
128) into the profile as `iDroidOpticalZoomMax`. Older profiles omit it and
send no new commands.

* Guest command 7 followed by a little-endian float32 requests an optical
  factor relative to the original lens, capped at `opticalZoomMax`. The first
  request opts in to frame tag 3 and disables the legacy mode 10 zoom socket
  for this stream.
* Host tag 3 followed by a little-endian float32 precedes the first frame
  at a new factor, including the initial value. It reports the native
  field-of-view ratio of the selected output until the next tag 3. It
  has no timestamp or pixel payload. Tags 0, 1 and 2 retain their layout.
* The host selects the longest usable lens at or below the request, with
  a small dead band when zooming out. Unavailable lenses and close focus
  can keep the original source active. The provider crops each frame by
  the calibrated capture factor divided by its reported optical factor,
  with a minimum of 1. The main rear stream [maps the guest's 3× mark
  to a native 3.2× stop](../../guest/camera/README.md#capture-stream-zoom)
  before sending command 7. Both directions use physical factors on the
  wire. Front streams crop locally without command 7 or tag 3.

### Torch controller ownership

The host torch link keeps its 12-byte `IDTR` requests and 16-byte `IDTS`
status records (`kernel/torch.h`). Host status flags occupy bits 0 through 4:
available, on, has flash, capability known and bridge enabled. `ikernel`
rejects other bits from the host. A read-only `/dev/idroid-torch` observer
receives this shared hardware status.

On an `O_RDWR` guest controller, `ikernel` adds two descriptor-specific
status flags: bit 5 (`OWNERSHIP_KNOWN`) and bit 6 (`REQUEST_OWNED`). The latter
means that this descriptor still owns the latest guest ON request, regardless
of whether hardware has lit yet. An explicit OFF from any controller, a new
ON from another descriptor, owner close or owner process exit revokes it.
Ownership changes wake status readers even if hardware status is unchanged.
The flags and hardware fields are sampled together under the shared torch lock.
These two bits are added only at the guest device boundary; the host link and
read-only observers retain their existing flags and record sizes.

The camera provider uses the ownership acknowledgement to retain an uncancelled
torch level while a lens handoff is pending. Its optimistic level readback still
expires after 500 ms; a later hardware ON can restore the requested level only
while that controller retains ownership. Once acknowledged ownership is lost,
another controller's ON cannot restore the earlier request, and restarting the
camera stream consumes pending status before resending its own request. An
unowned status already queued when ON was sent does not revoke the new request
before acknowledgement; without acknowledgement the normal 500 ms expiry
discards it. On an older kernel without `OWNERSHIP_KNOWN`, the provider keeps
the original 500 ms behavior and does not retain expired intent. Earlier camera
providers ignore the new flags.

### Unknown records

- **L10. On the panel link, a record a peer does not know is passed over** and the
  connection stays: 20 bytes from a client, a 16-byte header from `ikernel`
  (`link_magic` in `kernel/panel_reader.h`, `PanelLink.java`, `CompanionRemote.java`,
  `tools/panel.py`). It is
  taken for a record where its magic is a link's: `I`, then three of `A`-`Z` and `0`-`9`.
  Bytes that are no record end the connection, and so does a known record that is
  malformed (a frame of a size that is none), since its payload may follow. Two rules follow for new records: one from
  a client is 20 bytes, and one from `ikernel` with a payload after its header is sent only
  to a client that asked for it.
- **A peer from before this ends the connection on an unknown record**, in both
  directions. A record that such a peer must not see is therefore sent only once the peer
  has shown it is newer. This is what a hello (L9) has to work around.

### The registry of numbers

- **L11. Numbers are allocated in [numbers.toml](numbers.toml)** before a source file uses
  them: record magics, GPU link operations (`kernel/gpu_link.h`, `enum Op`) and panel sensor
  numbers (`kernel/hostlink.h`, `enum Sensor`). `tests/host/test_link_numbers.py` checks the
  sources against it in CI: a number the registry lacks, a number given twice, or a magic
  whose value is not its four characters fails.
- **A new magic is unique across all links.** The three that are shared today (`IDTS`,
  `IDPT`, `IDTM`) are listed as legacy and no more are added.
- **Each space has a private range** for forks and experiments, which the registry never
  allocates from: magics that begin with `IX` (shared ones begin with `ID`), GPU link
  operations `0x1000` to `0x1fff`, sensor numbers 128 to 255. A private number moves into
  the shared range when its record is accepted here.

### Checks that exist

`tests/host`: `test_panel_*.py`, `panelreadtest.cpp`, `audiolinktest.cpp`,
`batterytest.cpp`, `test_location_link.py`, `test_wifi_link.py`, `wifitest.cpp`,
`torchtest.cpp`, `TorchLinkTest.java`, `PanelOutputTest.java`, `PanelOutboxTest.java`.
`tools/panel.py` is a complete client of the panel and audio links and serves as the
reference host for them.

## Planned

Compatibility rule for all of it: a host or an `ikernel` that predates a change keeps
working with one that has it. New behaviour is negotiated, never assumed.

- **L9. Hello.** A record from the client, first on the connection: a protocol version
  and a word of capability bits. `ikernel` answers with its own, and only to a client that
  sent one, so a client that sends none sees today's behaviour. A server from before L10
  ends the connection on the hello; the client then connects again without it and treats
  the server as version 0, as the GPU link asks an older host again in the older form. A
  server with L10 but no hello passes over it and says nothing, so a client does not wait
  for the answer: the server is version 0 until its hello arrives.
  Capabilities replace the opt-in records and the ask-again probes over time.
- **L10 on the other links.** The battery, torch and Wi-Fi links skip unknown records as
  the panel link does. New records carry their length, so that one with a payload can be
  passed over too.
- **Generated constants.** The C++, Java, JavaScript and Python constants are generated
  from the registry (L11), in place of being written by hand and checked against it. The
  registry also takes capability bits (L9) and record lengths (L10) as those arrive.
- **L12. One argument.** `--link NAME=TRANSPORT:ADDRESS`, for example
  `--link panel=unix:/path/panel.sock` or `--link battery=tcp:127.0.0.1:27050`. The
  existing arguments stay as aliases. The address forms follow the ones carryseed already
  uses for its GPU link: `tcp:HOST:PORT` and `vsock:CID:PORT`.
- **L13. Transport independence.** A link is defined over an ordered, reliable byte
  stream or packet sequence. Transports: Unix socket, TCP, vsock (for a microVM), and
  whatever a WebAssembly substrate offers as a socket. Nothing in a record depends on the
  transport.
- **L14. File descriptor passing is a capability.** Where the transport cannot pass
  descriptors, the peers fall back to a form that needs none: copied frames on the panel
  link in place of buffer handles on the display link. Zero-copy across a boundary is the
  GPU pipeline's question ([gpu.md](gpu.md)).
- **L15. Location and cellular get links of their own**, leaving the battery link to the
  battery. The old combined form stays accepted.
- **L16. A reference host and a conformance suite.** A headless program that serves or
  connects every link and checks a peer against this contract, clause by clause. A new
  backend is ready for review when it passes.

## Writing a new host backend

The least a backend must do to show iOS and take touches:

1. Start `ikernel` with a panel link, by socket or TCP.
2. Connect, read `IDFB` frames and `IDPW` power records, and draw them.
3. Send `IDTC` touches and `IDKY` buttons, with `IDTM` times if input arrives in batches.

Everything else is optional and additive: audio, sensors as `IDSR` asks for them, battery,
controllers, hardware rendering. `tools/panel.py` does the first three steps in a few
hundred lines and is the place to start reading.
