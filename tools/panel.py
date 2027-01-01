#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later

"""Talks to ikernel's panel link (kernel/hostlink.h) from the development machine.

  adb forward tcp:27042 tcp:27042
  tools/panel.py shot out.png              # the current frame
  tools/panel.py tap 0.5 0.5               # coordinates are 0..1 across the panel
  tools/panel.py hold 0.5 0.5 [seconds]    # press and hold (default 0.6 s)
  tools/panel.py swipe 0.5 0.98 0.5 0.4 [seconds]
  tools/panel.py key power|volup|voldown|home   # press and release a button (home: a watch's crown)
  tools/panel.py crown 200                 # turn a watch's Digital Crown (negative: the other way)
  tools/panel.py wake                      # press the side button if the panel is off
  tools/panel.py watch DIR [seconds]       # saves every frame received meanwhile
  tools/panel.py rec swipe ... save DIR 5  # every 5th frame presented during the actions
  tools/panel.py listen out.wav [seconds]  # the speaker (the audio link, port 27043), for 5 s

IDROID_PANEL_PORT sets the panel port (default 27042). The audio link uses the next port.
A system scripts/boot.sh started serves the link on TCP. The app's serves it on a private
socket only, and on TCP too with `--panel-port 27042` in its files/ikernel.args.

Several commands can follow each other: `swipe ... shot after.png` (a shot after an
action waits a moment for the screen to settle). `listen` stands alone: the speaker has
its own socket (`adb forward tcp:27043 tcp:27043`), served once the audio server is up.
"""
import math
import os
import socket
import struct
import sys
import threading
import time
import zlib

FRAME, POWER, TOUCH, KEY = 0x42464449, 0x57504449, 0x43544449, 0x594B4449
WHEEL = 0x52434449
SENSOR_RATE = 0x52534449
KEYBOARD_LEDS, GAMEPAD_LIGHTS, GAMEPAD_MOTOR = 0x4C4B4449, 0x4C474449, 0x56474449
GAMEPAD_COLOR, GAMEPAD_ENABLE = 0x43474449, 0x45474449
AUDIO = 0x55414449


def recv_exact(s, n):
    buf = bytearray()
    while len(buf) < n:
        chunk = s.recv(min(1 << 20, n - len(buf)))
        if not chunk:
            raise EOFError("panel link closed")
        buf += chunk
    return bytes(buf)


MAX_FRAME_BYTES = 64 << 20


def link_magic(magic):
    """True for a magic as the links' records have them: 'I', then three of A-Z and 0-9."""
    tag = struct.pack("<I", magic)
    return tag[:1] == b"I" and all(65 <= c <= 90 or 48 <= c <= 57 for c in tag[1:])


def read_message(s):
    """Read frames and power, skipping what this viewer does not serve or does not know.

    A record of a newer ikernel's is 16 bytes to pass over: one with bytes after them is sent
    only to a client that asked for it.
    """
    magic, a, b, c = struct.unpack("<4I", recv_exact(s, 16))
    while magic not in (POWER, FRAME) and link_magic(magic):
        magic, a, b, c = struct.unpack("<4I", recv_exact(s, 16))
    if magic == POWER:
        return "power", bool(a)
    if magic != FRAME:
        raise ValueError(f"unexpected panel message magic: {magic:#x}")
    size = a * b * 4
    if a == 0 or b == 0 or size > MAX_FRAME_BYTES:
        raise ValueError(f"invalid panel frame dimensions: {a}x{b}")
    return "frame", (a, b, c, recv_exact(s, size))


class Frames(threading.Thread):
    """Reads every frame the link sends; keeps the newest."""

    def __init__(self, sock):
        super().__init__(daemon=True)
        self.sock, self.cond = sock, threading.Condition()
        self.last, self.count, self.at, self.keep, self.on = None, 0, 0.0, None, None
        self.closed = False
        self.close_reason = None

    def run(self):
        try:
            while True:
                kind, f = read_message(self.sock)
                with self.cond:
                    if kind == "power":
                        self.on = f
                    else:
                        self.last, self.count, self.at = f, self.count + 1, time.monotonic()
                        if self.keep is not None:
                            self.keep.append(f)
                    self.cond.notify_all()
        except EOFError:
            self.close_reason = "panel link closed"
        except (OSError, ValueError) as exc:
            self.close_reason = f"{type(exc).__name__}: {exc}"
        finally:
            with self.cond:
                self.closed = True
                self.cond.notify_all()

    def settled(self, quiet, after=None):
        """Wait for `quiet` seconds since the last input or frame, whichever came later.
        Stop after twice that if the screen keeps animating."""
        with self.cond:
            while self.last is None and not self.closed:
                self.cond.wait()
            if self.last is None:
                raise EOFError(self.close_reason or "panel link closed")
            end = time.monotonic() + 2 * quiet
            while not self.closed:
                latest = self.at if after is None else max(self.at, after)
                remaining = min(latest + quiet, end) - time.monotonic()
                if remaining <= 0:
                    break
                self.cond.wait(remaining)
            return self.last


def write_png(path, w, h, rgba):
    def chunk(tag, data):
        f.write(struct.pack(">I4s", len(data), tag))
        f.write(data)
        f.write(struct.pack(">I", zlib.crc32(data, zlib.crc32(tag))))

    stride = w * 4
    row_size = stride + 1
    # Keep only a small group of filter-0 rows, with the leading bytes left zero.
    block_rows = max(1, min(h, (64 << 10) // row_size))
    block = memoryview(bytearray(block_rows * row_size))
    rgba = memoryview(rgba)
    encoder = zlib.compressobj(level=3)
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n")
        chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0))
        # Contiguous IDAT chunks carry one zlib stream, not one stream per block.
        for y in range(0, h, block_rows):
            count = min(block_rows, h - y)
            for row in range(count):
                start = (y + row) * stride
                end = (row + 1) * row_size
                block[end - stride:end] = rgba[start:start + stride]
            data = encoder.compress(block[:count * row_size])
            if data:
                chunk(b"IDAT", data)
        chunk(b"IDAT", encoder.flush())
        chunk(b"IEND", b"")


def touch(s, phase, x, y, finger=0):
    s.sendall(struct.pack("<3I2f", TOUCH, finger, phase, x, y))


def panel_port():
    """The panel port, or a message saying which setting cannot be one."""
    value = os.environ.get("IDROID_PANEL_PORT", "27042")
    try:
        port = int(value)
    except ValueError:
        sys.exit(f"IDROID_PANEL_PORT={value!r}: not a port number")
    if not 1 <= port <= 65535:
        sys.exit(f"IDROID_PANEL_PORT={value}: not a port number")
    return port


def argument(argv, i):
    """The argument the command at `i` needs, or the usage text."""
    if i + 1 >= len(argv):
        sys.exit(__doc__)
    return argv[i + 1]


def directory(path):
    """The directory the command writes into, or a message saying it is not one."""
    if not os.path.isdir(path):
        sys.exit(f"{path}: not a directory")
    return path


def numbers(argv, i, count):
    """The `count` numbers the command at `i` needs, or the usage text."""
    if i + count >= len(argv):
        sys.exit(__doc__)
    try:
        return [float(v) for v in argv[i + 1:i + 1 + count]]
    except ValueError:
        sys.exit(__doc__)


def positions(argv, i, count):
    """The `count` positions across the panel the command at `i` needs, or the usage text."""
    values = numbers(argv, i, count)
    if not all(math.isfinite(v) and 0 <= v <= 1 for v in values):
        sys.exit(__doc__)
    return values


def _optional_duration(argv, i, default):
    """A positive duration at `i` if that token looks like a number, else `default`."""
    # A duration if this looks like a number, so a bad one is refused before the
    # gesture is sent; otherwise it is the next command.
    if i < len(argv) and argv[i] and all(c in "+-0123456789." for c in argv[i]):
        dur = numbers(argv, i - 1, 1)[0]
        if not math.isfinite(dur) or dur <= 0:
            sys.exit(__doc__)
        return dur, i + 1
    return default, i


def listen(path, seconds):
    """Writes what the speaker plays in the next `seconds` to a WAV file (silence where
    nothing plays, as the link sends samples only while there is sound)."""
    s = socket.create_connection(("127.0.0.1", panel_port() + 1))
    try:
        _listen(s, path, seconds)
    finally:
        _close_socket(s)


def _listen(s, path, seconds):
    import wave

    magic, rate, channels, bits = struct.unpack("<4I", recv_exact(s, 16))
    if magic != AUDIO or bits not in (16, 32) or rate == 0 or channels == 0:
        sys.exit("not the audio link")
    frame = channels * bits // 8
    total = int(seconds * rate) * frame
    start = time.monotonic()
    deadline = start + seconds
    out = bytearray()
    pending = b""
    heard = 0
    last = None  # when samples last arrived
    while len(out) < total:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            break
        s.settimeout(remaining)
        try:
            chunk = s.recv(1 << 16)
        except socket.timeout:
            break
        now = time.monotonic()
        if not chunk or now >= deadline:
            break
        elapsed = now - start
        # Sound after a pause starts where the clock says; sound that goes on follows
        # what came before it, however unevenly it arrives.
        if last is None or elapsed - last > 0.3:
            gap = min(total, int(elapsed * rate) * frame) - len(out)
            if gap > 0:
                out += bytes(gap)
        last = elapsed
        pending += chunk
        whole = min(len(pending) - len(pending) % frame, total - len(out))
        out += pending[:whole]
        heard += whole
        pending = pending[whole:]
    out += bytes(max(0, total - len(out)))
    if bits == 32:
        # IDAU32 is IEEE float. Keep listen's WAV output signed PCM16 for test-audio.sh.
        # A non-finite sample (NaN, infinity) is written as silence.
        import array
        pcm = array.array("h", (min(32767, max(-32768, round(x * 32768))) if math.isfinite(x) else 0
                                for x, in struct.iter_unpack("<f", out)))
        if sys.byteorder != "little":
            pcm.byteswap()
        out = pcm.tobytes()
    with wave.open(path, "wb") as w:
        w.setnchannels(channels)
        w.setsampwidth(2)
        w.setframerate(rate)
        w.writeframes(bytes(out))
    heard_as = "Float32 input, PCM16 WAV" if bits == 32 else "PCM16"
    print(f"{path}: {rate} Hz, {channels} channels, {heard_as}; {heard // frame / rate:.2f} s of sound in {seconds:g} s")


def parse(argv):
    """The actions the command line asks for, or the usage text.

    Everything that can be wrong with the arguments is found here, before the panel link is
    opened, so a bad command line says what is wrong instead of failing to connect.
    """
    actions = []
    i = 0
    while i < len(argv):
        cmd = argv[i]
        if cmd == "shot":
            actions.append(("shot", argument(argv, i)))
            i += 2
        elif cmd == "tap":
            x, y = positions(argv, i, 2)
            actions.append(("tap", x, y))
            i += 3
        elif cmd == "hold":
            x, y = positions(argv, i, 2)
            dur, i = _optional_duration(argv, i + 3, 0.6)
            actions.append(("hold", x, y, dur))
        elif cmd == "swipe":
            x1, y1, x2, y2 = positions(argv, i, 4)
            dur, i = _optional_duration(argv, i + 5, 0.3)
            actions.append(("swipe", x1, y1, x2, y2, dur))
        elif cmd == "wake":
            actions.append(("wake",))
            i += 1
        elif cmd == "key":
            name = argument(argv, i)
            if name not in ("power", "volup", "voldown", "home"):
                sys.exit(__doc__)
            actions.append(("key", name))
            i += 2
        elif cmd == "crown":
            total, = numbers(argv, i, 1)
            actions.append(("crown", total))
            i += 2
        elif cmd == "watch":
            out = argument(argv, i)
            i += 2
            dur = 10.0
            if i < len(argv) and argv[i].replace(".", "").isdigit():
                try:
                    dur = float(argv[i])
                except ValueError:
                    sys.exit(__doc__)
                i += 1
            actions.append(("watch", directory(out), dur))
        elif cmd == "rec":
            actions.append(("rec",))
            i += 1
        elif cmd == "save":
            out = argument(argv, i)
            i += 2
            every = 1
            if i < len(argv) and argv[i].isdigit():
                every = int(argv[i])
                if every == 0:
                    sys.exit(__doc__)
                i += 1
            actions.append(("save", directory(out), every))
        elif cmd == "sleep":
            seconds = numbers(argv, i, 1)[0]
            if not math.isfinite(seconds) or seconds < 0:
                sys.exit(__doc__)
            actions.append(("sleep", seconds))
            i += 2
        else:
            sys.exit(__doc__)
    return actions


def main(argv):
    if argv[:1] == ["listen"]:
        if len(argv) not in (2, 3):
            sys.exit(__doc__)
        seconds = numbers(argv, 1, 1)[0] if len(argv) == 3 else 5
        if not math.isfinite(seconds) or seconds <= 0:
            sys.exit(__doc__)
        listen(argv[1], seconds)
        return
    actions = parse(argv)
    s = socket.create_connection(("127.0.0.1", panel_port()))
    try:
        _run_panel(s, actions)
    finally:
        _close_socket(s)


def _close_socket(s):
    try:
        s.shutdown(socket.SHUT_RDWR)
    except OSError:
        pass
    s.close()


def _run_panel(s, actions):
    s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    frames = Frames(s)
    frames.start()
    last_input = None
    for action in actions:
        cmd = action[0]
        if cmd == "shot":
            path = action[1]
            try:
                w, h, seq, px = frames.settled(1.5 if last_input is not None else 0.3, after=last_input)
            except EOFError as e:
                sys.exit(e)
            write_png(path, w, h, px)
            print(f"{path}: frame {seq}, {w}x{h} ({frames.count} received), panel {'on' if frames.on else 'off'}")
        elif cmd == "tap":
            _, x, y = action
            touch(s, 0, x, y)
            time.sleep(0.08)
            touch(s, 2, x, y)
            last_input = time.monotonic()
        elif cmd == "hold":
            _, x, y, seconds = action
            touch(s, 0, x, y)
            time.sleep(seconds)
            touch(s, 2, x, y)
            last_input = time.monotonic()
        elif cmd == "swipe":
            _, x1, y1, x2, y2, seconds = action
            steps = max(2, int(seconds / 0.016))
            touch(s, 0, x1, y1)
            for k in range(1, steps + 1):
                time.sleep(seconds / steps)
                touch(s, 1, x1 + (x2 - x1) * k / steps, y1 + (y2 - y1) * k / steps)
            touch(s, 2, x2, y2)
            last_input = time.monotonic()
        elif cmd == "wake":  # the side button, if the panel is off
            with frames.cond:
                while frames.on is None and not frames.closed:
                    frames.cond.wait()
                on = frames.on
            if on is None:
                sys.exit("panel link closed")
            if not on:
                for down in (1, 0):
                    s.sendall(struct.pack("<5I", KEY, 0x0C, 0x30, down, 0))
                    time.sleep(0.08)
                last_input = time.monotonic()
                with frames.cond:
                    frames.cond.wait_for(lambda: frames.on, 5)
                    on = frames.on
                if not on:
                    sys.exit("the panel is still off: the side button did not wake it")
        elif cmd == "key":
            name = action[1]
            usage = {"power": 0x30, "volup": 0xE9, "voldown": 0xEA, "home": 0x40}[name]
            s.sendall(struct.pack("<5I", KEY, 0x0C, usage, 1, 0))
            time.sleep(0.08)
            s.sendall(struct.pack("<5I", KEY, 0x0C, usage, 0, 0))
            last_input = time.monotonic()
        elif cmd == "crown":  # a watch's Digital Crown, turned: so far in all, in small steps
            total = action[1]
            steps = 20
            for _ in range(steps):
                s.sendall(struct.pack("<If3I", WHEEL, total / steps, 0, 0, 0))
                time.sleep(0.02)
            last_input = time.monotonic()
        elif cmd == "watch":
            out, seconds = action[1], action[2]
            with frames.cond:
                frames.keep = []
            time.sleep(seconds)
            with frames.cond:
                kept, frames.keep = frames.keep, None
            for w, h, seq, px in kept:
                write_png(f"{out}/frame-{seq:05d}.png", w, h, px)
            print(f"{out}: {len(kept)} frames")
        elif cmd == "rec":  # keep the frames from here on, for `save`
            with frames.cond:
                frames.keep = []
        elif cmd == "save":  # save DIR [every]: every Nth frame kept since `rec`
            out, every = action[1], action[2]
            with frames.cond:
                kept, frames.keep = frames.keep or [], None
            for w, h, seq, px in kept[::every]:
                write_png(f"{out}/frame-{seq:05d}.png", w, h, px)
            print(f"{out}: {len(kept)} frames, {len(kept[::every])} saved")
        elif cmd == "sleep":
            seconds = action[1]
            time.sleep(seconds)
        else:
            sys.exit(__doc__)
    time.sleep(0.05)


if __name__ == "__main__":
    main(sys.argv[1:])
