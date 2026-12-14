#!/usr/bin/env python3
"""Drives acuens-synth-studio on Linux through a fake X11 server on a local Unix socket. Standard
library only. The server is the one of Acuens UI's own X11 test: it checks the connection's
MIT-MAGIC-COOKIE-1, answers InternAtom, GetKeyboardMapping, GetProperty and RENDER, keeps the
window's properties and composes every PutImage into a frame buffer of its own, with a small
maximum request length (16 KiB) so that a frame only arrives in slices.

    x11_mock_test.py build/acuens-synth-studio

Scenario (no sound device: ACUENS_SYNTH_NO_AUDIO=1, the transport runs on the clock): abstract
socket ":N" with the right cookie; the window's name and _MOTIF_WM_HINTS (no system frame); the
first frame in the ink-black theme with the UI's 1-pixel border; the nine tracks rendered in the
background until the window goes quiet; Space plays (frames keep coming at 60 fps while the
playhead moves), Space again pauses, then not one request while nothing changes; S switches the
UI cues; a right click opens the UI's own context menu and Escape closes it; the theme button
(warm paper); the next-track button; WM_DELETE_WINDOW and a clean exit. Then a wrong cookie
(refused, non-zero exit), and DISPLAY as a socket path closed by the UI's own close button.
"""
import argparse
import os
import random
import select
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import zlib

checks = 0
MAX_REQ = 4096           # 4-byte units: 16 KiB requests
ROOT, CMAP, VISUAL = 0x2B, 0x20, 0x21
WIN_X, WIN_Y = 150, 90   # where the window is on the root: events carry both positions
DARK_PAGE = bytes([0x0E, 0x0D, 0x0B])   # #0b0d0e as B, G, R
LIGHT_PAGE = bytes([0xE5, 0xED, 0xF1])  # #f1ede5
DARK_CANVAS = bytes([0x15, 0x13, 0x11])  # #111315
DARK_BORDER = bytes([73, 71, 69])       # the UI's window border, focused, ink black
# the studio at 100 %: a 52-unit title bar, the window controls (three 42-unit buttons), a
# 9-unit gap, then (8 units in) the theme button
TITLE_Y = 26
THEME_DX, CLOSE_DX = 159, 21


class Fail(Exception):
    pass


def check(cond, msg):
    global checks
    checks += 1
    if not cond:
        raise Fail(msg)


def pad4(n):
    return (n + 3) & ~3


def xauth_entry(family, addr, number, cookie):
    out = struct.pack(">H", family)
    for s in (addr, number, b"MIT-MAGIC-COOKIE-1", cookie):
        out += struct.pack(">H", len(s)) + s
    return out


# keycode -> (keysym, shifted keysym): letters on 10..35, a few named keys
KEYMAP = {kc: (0x61 + kc - 10, 0x41 + kc - 10) for kc in range(10, 36)}
KEYMAP.update({9: (0xFF1B, 0xFF1B), 22: (0xFF08, 0xFF08), 23: (0xFF09, 0xFE20), 36: (0xFF0D, 0xFF0D),
               65: (0x20, 0x20), 111: (0xFF52, 0xFF52), 113: (0xFF51, 0xFF51), 114: (0xFF53, 0xFF53),
               116: (0xFF54, 0xFF54)})


RENDER_OP, ARGB32, RGB24 = 139, 0x40, 0x41  # the RENDER extension's major opcode, two picture formats


class FakeX:
    def __init__(self, conn, cookie, render=True):
        self.c = conn
        self.cookie = cookie
        self.render = render      # offer RENDER, or the client must fall back to the cursor font
        self.render_requests = 0
        self.gcs = {}             # GC -> its drawable
        self.pixmaps = {}         # pixmap -> [depth, w, h, pixels]
        self.pictures = {}        # picture -> (pixmap, format)
        self.argb = []            # ARGB cursors in the order made: (id, size, hotspot x, y)
        self.freed = set()        # cursors freed
        self.win_cursor = 0       # the window's cursor
        self.cursor_log = []      # (time, cursor) for every ChangeWindowAttributes with CWCursor
        self.buf = b""
        self.seq = 0
        self.atoms = {"PRIMARY": 1, "ATOM": 4, "STRING": 31, "WM_NAME": 39}
        self.next_atom = 200
        self.win = None
        self.gc = None
        self.size = (0, 0)
        self.fb = bytearray()
        self.props = {}
        self.mapped = False
        self.put_images = 0
        self.put_bytes = 0
        self.max_put = 0
        self.painted = 0          # pixels written since the last mark
        self.unknown = set()
        self.requests = 0
        self.sent = []            # SendEvent: (destination, event mask, the 32-byte event)
        self.ungrabs = 0
        self.glyph_cursors = set()

    # ---- transport
    def recv(self, timeout):
        r, _, _ = select.select([self.c], [], [], timeout)
        if not r:
            return False
        d = self.c.recv(1 << 20)
        if not d:
            raise EOFError
        self.buf += d
        return True

    def need(self, n, timeout=20):
        end = time.time() + timeout
        while len(self.buf) < n:
            if time.time() > end:
                raise Fail("timeout waiting for the client")
            self.recv(0.2)
        d, self.buf = self.buf[:n], self.buf[n:]
        return d

    def send(self, data):
        self.c.sendall(data)

    # ---- connection setup
    def handshake(self):
        h = self.need(12)
        order, major, minor, nlen, dlen = h[0:1], *struct.unpack("<HHHH", h[2:10])
        name = self.need(pad4(nlen))[:nlen]
        data = self.need(pad4(dlen))[:dlen]
        check(order == b"l", f"byte order {order}")
        check(major == 11 and minor == 0, f"protocol {major}.{minor}")
        if name != b"MIT-MAGIC-COOKIE-1" or data != self.cookie:
            reason = b"Authorization required, but no authorization protocol specified"
            self.send(struct.pack("<BBHHH", 0, len(reason), 11, 0, pad4(len(reason)) // 4) +
                      reason + b"\0" * (pad4(len(reason)) - len(reason)))
            return False
        vendor = b"Acuens mock X server"
        body = struct.pack("<IIIIHHBBBBBBBB4x", 12345, 0x00400000, 0x001FFFFF, 256, len(vendor), MAX_REQ, 1, 3,
                           0, 0, 32, 32, 8, 255)
        body += vendor + b"\0" * (pad4(len(vendor)) - len(vendor))
        for depth, bpp in ((1, 1), (24, 32), (32, 32)):
            body += struct.pack("<BBB5x", depth, bpp, 32)
        body += struct.pack("<IIIIIHHHHHHIBBBB", ROOT, CMAP, 0xFFFFFF, 0, 0, 1920, 1080, 508, 286, 1, 1, VISUAL, 0, 0, 24, 1)
        body += struct.pack("<BxH4x", 24, 1)
        body += struct.pack("<IBBHIII4x", VISUAL, 4, 8, 256, 0xFF0000, 0xFF00, 0xFF)
        self.send(struct.pack("<BxHHH", 1, 11, 0, len(body) // 4) + body)
        return True

    # ---- events
    def ev_input(self, kind, detail, x, y, state=0):
        self.send(struct.pack("<BBHIIIIhhhhHBx", kind, detail, self.seq & 0xFFFF, int(time.time() * 1000) & 0xFFFFFFFF,
                              ROOT, self.win, 0, x + WIN_X, y + WIN_Y, x, y, state, 1))

    def motion(self, x, y):
        self.ev_input(6, 0, x, y)

    def click(self, x, y, button=1):
        self.motion(x, y)
        self.ev_input(4, button, x, y)
        self.ev_input(5, button, x, y, 0x100 << (button - 1))

    def press(self, x, y, button=1):
        self.motion(x, y)
        self.ev_input(4, button, x, y)

    def release(self, x, y, button=1):
        self.ev_input(5, button, x, y, 0x100 << (button - 1))

    def key(self, keycode, state=0):
        self.ev_input(2, keycode, 0, 0, state)
        self.ev_input(3, keycode, 0, 0, state)

    def wm_messages(self, type_name, since=0):
        """the 32-bit ClientMessages sent to the root, for the window manager, of a type"""
        out = []
        for dest, mask, ev in self.sent[since:]:
            if ev[0] & 0x7F == 33 and dest == ROOT:
                win, typ = struct.unpack("<II", ev[4:12])
                if typ == self.atom(type_name):
                    check(mask == 0x180000 and ev[1] == 32 and win == self.win,
                          f"{type_name} to the root with SubstructureRedirect | SubstructureNotify, about our window")
                    out.append(struct.unpack("<5I", ev[12:32]))
        return out

    def expose(self):
        w, h = self.size
        self.send(struct.pack("<BxHIHHHHH14x", 12, self.seq & 0xFFFF, self.win, 0, 0, w, h, 0))

    def configure(self, w, h):
        self.size = (w, h)
        self.fb = bytearray(w * h * 4)
        self.send(struct.pack("<BxHIIIhhHHHB5x", 22, self.seq & 0xFFFF, self.win, self.win, 0, 0, 0, w, h, 0, 0))

    def client_message(self, type_atom, *data):
        d = list(data) + [0] * (5 - len(data))
        self.send(struct.pack("<BBHII5I", 33, 32, self.seq & 0xFFFF, self.win, type_atom, *d))

    # ---- requests
    def atom(self, name):
        if name not in self.atoms:
            self.atoms[name] = self.next_atom
            self.next_atom += 1
        return self.atoms[name]

    def pump(self, timeout=0.05):
        """handles every complete request; returns when none is pending after timeout"""
        try:
            self.recv(timeout)
        except EOFError:
            raise
        while len(self.buf) >= 4:
            length = struct.unpack("<H", self.buf[2:4])[0] * 4
            check(length != 0, "BIG-REQUESTS were not offered")
            if len(self.buf) < length:
                self.recv(0.5)
                if len(self.buf) < length:
                    return
                continue
            req, self.buf = self.buf[:length], self.buf[length:]
            self.seq += 1
            self.requests += 1
            self.handle(req)

    def handle(self, r):
        op = r[0]
        seq = self.seq & 0xFFFF
        if op == 16:  # InternAtom
            n = struct.unpack("<H", r[4:6])[0]
            self.send(struct.pack("<BxHII20x", 1, seq, 0, self.atom(r[8:8 + n].decode())))
        elif op == 101:  # GetKeyboardMapping
            first, count = r[4], r[5]
            data = b"".join(struct.pack("<II", *KEYMAP.get(kc, (0, 0))) for kc in range(first, first + count))
            self.send(struct.pack("<BBHI24x", 1, 2, seq, count * 2) + data)
        elif op == 20:  # GetProperty: nothing set (no Xft.dpi)
            self.send(struct.pack("<BBHIIII12x", 1, 0, seq, 0, 0, 0, 0))
        elif op == 43:  # GetInputFocus
            self.send(struct.pack("<BBHII20x", 1, 0, seq, 0, self.win or ROOT))
        elif op == 1:  # CreateWindow
            depth = r[1]
            wid, parent = struct.unpack("<II", r[4:12])
            w, h = struct.unpack("<HH", r[16:20])
            cls, visual = struct.unpack("<HI", r[22:28])
            check(parent == ROOT and depth == 24 and visual == VISUAL and cls == 1, "CreateWindow on the root, 24-bit TrueColor")
            self.win = wid
            self.size = (w, h)
            self.fb = bytearray(w * h * 4)
        elif op == 18:  # ChangeProperty
            win, prop, typ = struct.unpack("<III", r[4:16])
            fmt, n = r[16], struct.unpack("<I", r[20:24])[0]
            self.props[prop] = (typ, fmt, r[24:24 + n * fmt // 8])
        elif op == 8:  # MapWindow: MapNotify, ConfigureNotify, Expose
            self.mapped = True
            self.send(struct.pack("<BxHIIB19x", 19, seq, self.win, self.win, 0))
            w, h = self.size
            self.send(struct.pack("<BxHIIIhhHHHB5x", 22, seq, self.win, self.win, 0, 0, 0, w, h, 0, 0))
            self.expose()
        elif op == 55:  # CreateGC
            gc, drawable = struct.unpack("<II", r[4:12])
            self.gcs[gc] = drawable
            if drawable == self.win and self.gc is None:
                self.gc = gc
        elif op == 53:  # CreatePixmap
            pid, drawable, w, h = struct.unpack("<IIHH", r[4:16])
            check(drawable == ROOT and r[1] in (1, 24, 32), f"CreatePixmap on the root, depth {r[1]}")
            self.pixmaps[pid] = [r[1], w, h, bytearray(w * h * 4)]
        elif op == 54:  # FreePixmap
            self.pixmaps.pop(struct.unpack("<I", r[4:8])[0], None)
        elif op == 98:  # QueryExtension
            n = struct.unpack("<H", r[4:6])[0]
            ok = self.render and r[8:8 + n] == b"RENDER"
            self.send(struct.pack("<BxHIBBBB20x", 1, seq, 0, 1 if ok else 0, RENDER_OP if ok else 0, 0, 0))
        elif op == RENDER_OP and self.render:
            self.render_request(r, seq)
        elif op == 2:  # ChangeWindowAttributes
            win, mask = struct.unpack("<II", r[4:12])
            if win == self.win and mask == 0x4000:
                self.win_cursor = struct.unpack("<I", r[12:16])[0]
                self.cursor_log.append((time.time(), self.win_cursor))
        elif op == 95:  # FreeCursor
            self.freed.add(struct.unpack("<I", r[4:8])[0])
        elif op == 72:  # PutImage
            fmt, depth = r[1], r[21]
            drawable, gc = struct.unpack("<II", r[4:12])
            w, h, x, y = struct.unpack("<HHhh", r[12:20])
            data = r[24:]
            check(len(r) <= MAX_REQ * 4, f"PutImage of {len(r)} bytes exceeds the maximum request length")
            check(len(data) == w * h * 4, f"PutImage data {len(data)} for {w}x{h}")
            if drawable in self.pixmaps:  # a cursor image: depth 32, into its pixmap
                pm = self.pixmaps[drawable]
                check(fmt == 2 and depth == 32 and pm[0] == 32 and gc in self.gcs and gc != self.gc,
                      "PutImage ZPixmap depth 32 on a depth-32 pixmap, with a GC of its own")
                for row in range(h):
                    if 0 <= y + row < pm[2] and x >= 0 and x + w <= pm[1]:
                        o = ((y + row) * pm[1] + x) * 4
                        pm[3][o:o + w * 4] = data[row * w * 4:(row + 1) * w * 4]
                return
            check(fmt == 2 and depth == 24 and r[20] == 0, "PutImage ZPixmap depth 24")
            check(drawable == self.win and gc == self.gc, "PutImage on our window with our GC")
            self.put_images += 1
            self.put_bytes += len(data)
            self.max_put = max(self.max_put, len(r))
            W, H = self.size
            for row in range(h):
                yy = y + row
                if 0 <= yy < H and x >= 0 and x + w <= W:
                    o = (yy * W + x) * 4
                    self.fb[o:o + w * 4] = data[row * w * 4:(row + 1) * w * 4]
            self.painted += w * h
        elif op == 25:  # SendEvent
            dest, mask = struct.unpack("<II", r[4:12])
            self.sent.append((dest, mask, bytes(r[12:44])))
        elif op == 27:  # UngrabPointer
            self.ungrabs += 1
        elif op == 94:  # CreateGlyphCursor: the source glyph
            self.glyph_cursors.add(struct.unpack("<H", r[16:18])[0])
        elif op in (22, 24, 45, 12, 60):
            pass  # selections, fonts, free GC: nothing to answer
        else:
            self.unknown.add(op)

    def render_request(self, r, seq):
        self.render_requests += 1
        minor = r[1]
        if minor == 0:  # QueryVersion: 0.11
            self.send(struct.pack("<BxHIII16x", 1, seq, 0, 0, 11))
        elif minor == 1:  # QueryPictFormats: ARGB32 and RGB24, no screens
            fmts = struct.pack("<IBBxxHHHHHHHHI", ARGB32, 1, 32, 16, 0xFF, 8, 0xFF, 0, 0xFF, 24, 0xFF, 0)
            fmts += struct.pack("<IBBxxHHHHHHHHI", RGB24, 1, 24, 16, 0xFF, 8, 0xFF, 0, 0xFF, 0, 0, 0)
            self.send(struct.pack("<BxHIIIIII4x", 1, seq, len(fmts) // 4, 2, 0, 0, 0, 0) + fmts)
        elif minor == 4:  # CreatePicture
            pid, drawable, fmt = struct.unpack("<III", r[4:16])
            check(drawable in self.pixmaps and fmt == ARGB32, "RenderCreatePicture of a pixmap in ARGB32")
            self.pictures[pid] = (drawable, fmt)
        elif minor == 27:  # CreateCursor: the picture's pixels, checked
            cid, pic, hx, hy = struct.unpack("<IIHH", r[4:16])
            check(pic in self.pictures, "RenderCreateCursor of a picture")
            depth, w, h, px = self.pixmaps[self.pictures[pic][0]]
            check(depth == 32 and w == h and 0 <= hx < w and 0 <= hy < h, f"ARGB cursor {w}x{h}, hotspot ({hx}, {hy}) inside")
            alpha = px[3::4]
            check(max(alpha) == 255 and min(alpha) == 0, "an ARGB cursor: opaque pixels and clear ones")
            check(all(px[i] <= px[i | 3] for i in range(0, len(px)) if i & 3 != 3), "ARGB cursor pixels premultiplied")
            self.argb.append((cid, w, hx, hy))
        elif minor == 7:  # FreePicture
            self.pictures.pop(struct.unpack("<I", r[4:8])[0], None)
        else:
            self.unknown.add((RENDER_OP, minor))

    def dump(self, path):
        """the composed frame as a PNG (AUI_MOCK_DUMP=path, for debugging)"""
        W, H = self.size
        raw = b"".join(b"\0" + bytes(self.fb[(y * W + x) * 4 + c] for x in range(W) for c in (2, 1, 0)) for y in range(H))
        def chunk(k, d):
            return struct.pack(">I", len(d)) + k + d + struct.pack(">I", zlib.crc32(k + d) & 0xFFFFFFFF)
        with open(path, "wb") as f:
            f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", W, H, 8, 2, 0, 0, 0)) +
                    chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b""))

    def pixel(self, x, y):
        W, _ = self.size
        o = (y * W + x) * 4
        return bytes(self.fb[o:o + 3])

    def run_until(self, cond, timeout, what):
        end = time.time() + timeout
        while not cond():
            if time.time() > end:
                raise Fail(f"timeout: {what} ({self.requests} requests, {self.put_images} PutImage, "
                           f"{self.painted} pixels painted since the last mark)")
            self.pump(0.05)

    def settle(self, what, quiet=0.6, timeout=20):
        """waits until the client has sent nothing for `quiet` seconds"""
        end = time.time() + timeout
        last = (self.requests, len(self.buf))
        t = time.time()
        while time.time() < end:
            self.pump(0.05)
            cur = (self.requests, len(self.buf))
            if cur != last:
                last, t = cur, time.time()
            elif time.time() - t >= quiet:
                return
        raise Fail(f"the client never went quiet ({what}: {self.requests} requests, {self.put_images} PutImage)")



def cpu_seconds(pid):
    """user + system CPU time of a process, all its threads, from /proc"""
    with open(f"/proc/{pid}/stat") as f:
        fields = f.read().rsplit(")", 1)[1].split()
    return (int(fields[11]) + int(fields[12])) / os.sysconf("SC_CLK_TCK")


def start(demo, display, xauth, extra=(), debug=False):
    env = dict(os.environ, DISPLAY=display, XAUTHORITY=xauth, ACUENS_SYNTH_NO_AUDIO="1")
    if debug:
        env["AUI_X11_DEBUG"] = "1"  # X11 errors reported on stderr
        env["AUI_CURSOR_DEBUG"] = "1"  # and the cursors made
    env.pop("AUI_SCALE", None)
    return subprocess.Popen([demo] + list(extra), env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)


def accept(listener, proc, timeout=20):
    listener.settimeout(0.2)
    end = time.time() + timeout
    while time.time() < end:
        try:
            conn, _ = listener.accept()
            conn.setblocking(True)
            return conn
        except socket.timeout:
            if proc.poll() is not None:
                raise Fail(f"the demo exited before connecting: {proc.returncode} {proc.stderr.read().decode(errors='replace')}")
    raise Fail("the demo did not connect")


def finish(proc, timeout=15):
    try:
        out, err = proc.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        proc.kill()
        out, err = proc.communicate()
        raise Fail("the demo did not exit")
    return proc.returncode, err.decode(errors="replace")


def studio_session(studio, listener, display, xauth, cookie, close_button=False):
    proc = start(studio, display, xauth)
    conn = accept(listener, proc)
    x = FakeX(conn, cookie, True)
    report = {}
    try:
        check(x.handshake(), "handshake with the right cookie")
        x.run_until(lambda: x.mapped and x.win, 20, "window mapped")
        W, H = x.size
        check((W, H) == (1280, 800), f"the window's logical size at 100 %: {W} x {H}")
        x.run_until(lambda: x.painted >= W * H, 30, "first full frame")
        check(x.put_images > 1 and x.max_put <= MAX_REQ * 4, "the frame arrived in slices within the request limit")
        title = x.props.get(x.atom("_NET_WM_NAME"))
        check(title and title[2].decode() == "Acuens / synth — 调音台", f"_NET_WM_NAME {title}")
        motif = x.props.get(x.atom("_MOTIF_WM_HINTS"))
        check(motif and struct.unpack("<5I", motif[2]) == (2, 0, 0, 0, 0), f"_MOTIF_WM_HINTS: no decorations ({motif})")
        check(x.props.get(x.atom("XdndAware")) is not None, "XdndAware: .asynth files can be dropped")
        if close_button:
            x.settle("before the close button", quiet=1.0, timeout=240)
            x.click(W - CLOSE_DX, TITLE_Y)
        else:
            check(x.pixel(6, 60) == DARK_PAGE, f"ink-black page at (6, 60): {x.pixel(6, 60).hex()}")
            check(x.pixel(0, 60) == DARK_BORDER and x.pixel(1, 60) == DARK_PAGE, f"the UI's 1-pixel border: {x.pixel(0, 60).hex()}")
            # the nine tracks render in the background: the progress strip under the title bar
            # moves every frame until they are done, then the desk goes quiet
            check(x.pixel(W // 2, 50) != DARK_CANVAS, f"the progress strip while the tracks render: {x.pixel(W // 2, 50).hex()}")
            t0 = time.time()
            x.settle("the nine tracks rendered", quiet=1.5, timeout=300)
            report["render"] = time.time() - t0
            check(x.pixel(W // 2, 50) == DARK_CANVAS, f"the progress strip gone once all are ready: {x.pixel(W // 2, 50).hex()}")
            # Space: play (the playhead moves: frames keep coming), Space: pause
            before = x.requests
            x.key(65)
            t0 = time.time()
            while time.time() - t0 < 1.0:
                x.pump(0.02)
            moving = x.requests - before
            check(moving > 30, f"playing: the desk redraws continuously ({moving} requests in 1 s)")
            x.key(65)
            x.settle("paused")
            before = x.requests
            cpu0 = cpu_seconds(proc.pid)
            t0 = time.time()
            while time.time() - t0 < 1.5:
                x.pump(0.1)
            idle_cpu = cpu_seconds(proc.pid) - cpu0
            check(x.requests == before, f"paused and nothing changing: no request at all ({x.requests - before} in 1.5 s)")
            # no frames drawn either: a desk that redraws without showing it would still burn a core
            check(idle_cpu < 0.15, f"paused and idle: {idle_cpu:.2f} s of CPU in 1.5 s")
            report["playing"] = moving
            report["idle_cpu"] = idle_cpu
            # S: the UI cues off and on again, each a repaint
            for _ in range(2):
                x.painted = 0
                x.key(28)  # 's'
                x.run_until(lambda: x.painted > 0, 10, "a repaint after S")
                x.settle("after S")
            # the UI's own context menu over the waveform, closed by Escape
            mx, my = 800, 560
            x.painted = 0
            x.click(mx, my, 3)
            x.run_until(lambda: x.pixel(mx + 12, my + 2) == DARK_CANVAS, 10, "the context menu drawn by the UI")
            x.settle("the context menu")
            x.key(9)  # Escape
            x.settle("after Escape")
            # the next track
            x.painted = 0
            x.key(114)  # Right
            x.run_until(lambda: x.painted > 0, 10, "a repaint after the next track")
            x.settle("the next track")
            # the theme button: warm paper
            x.painted = 0
            x.click(W - THEME_DX, TITLE_Y)
            x.run_until(lambda: x.pixel(6, 60) == LIGHT_PAGE, 20, "the warm paper page after the theme button")
            x.settle("the light theme")
            report.update(requests=x.requests, put_images=x.put_images, unknown=sorted(x.unknown))
            x.client_message(x.atom("WM_PROTOCOLS"), x.atom("WM_DELETE_WINDOW"), 0)
        end = time.time() + 30
        while proc.poll() is None and time.time() < end:
            try:
                x.pump(0.05)
            except EOFError:
                break
        rc, err = finish(proc, 30)
        check(rc == 0, f"clean exit ({'the close button' if close_button else 'WM_DELETE_WINDOW'}, exit {rc}): {err}")
        return report
    except Fail as e:
        if proc.poll() is None:
            proc.kill()
        raise Fail(f"{e}; the studio said: {proc.stderr.read().decode(errors='replace').strip()[-600:]}")
    finally:
        conn.close()
        if proc.poll() is None:
            proc.kill()


def main():
    if not sys.platform.startswith("linux"):
        print("x11_mock_test: Linux only, skipped")
        return
    studio = os.path.abspath(sys.argv[1])
    host = socket.gethostname().encode()
    cookie = bytes(random.getrandbits(8) for _ in range(16))
    disp = random.randint(4000, 4999)
    tmp = tempfile.mkdtemp(prefix="as-x11-")
    try:
        xauth = os.path.join(tmp, "Xauthority")
        with open(xauth, "wb") as f:
            f.write(xauth_entry(256, host, str(disp + 1).encode(), bytes(16)))
            f.write(xauth_entry(256, host, str(disp).encode(), cookie))
        lst = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        lst.bind("\0/tmp/.X11-unix/X%d" % disp)
        lst.listen(4)
        rep = studio_session(studio, lst, ":%d" % disp, xauth, cookie)
        print(f"x11 mock: abstract socket :{disp}, cookie accepted, no system frame, the nine tracks rendered in "
              f"{rep['render']:.1f} s, playing redraws ({rep['playing']} requests in 1 s), paused and idle: 0 requests and "
              f"{rep['idle_cpu']:.2f} s of CPU in 1.5 s, S, the UI's "
              f"context menu, next track, theme button, WM_DELETE_WINDOW: clean exit; {rep['requests']} requests, "
              f"{rep['put_images']} PutImage; ignored opcodes {rep['unknown']}")
        bad = os.path.join(tmp, "Xauthority.bad")
        with open(bad, "wb") as f:
            f.write(xauth_entry(256, host, str(disp).encode(), bytes(16)))
        proc = start(studio, ":%d" % disp, bad)
        conn = accept(lst, proc)
        x = FakeX(conn, cookie)
        check(not x.handshake(), "a wrong cookie is refused")
        rc, err = finish(proc)
        conn.close()
        check(rc != 0 and "refused" in err, f"refused connection reported (exit {rc}): {err.strip()}")
        print(f"x11 mock: wrong cookie refused, exit {rc}")
        lst.close()
        path = os.path.join(tmp, "x11.sock")
        lst = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        lst.bind(path)
        lst.listen(4)
        studio_session(studio, lst, "%s:%d" % (path, disp), xauth, cookie, close_button=True)
        lst.close()
        print("x11 mock: DISPLAY as a socket path, the UI's close button: clean exit")
        print(f"x11_mock_test: {checks} checks PASS")
    except Fail as e:
        print(f"x11_mock_test: FAIL: {e}", file=sys.stderr)
        sys.exit(1)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    main()
