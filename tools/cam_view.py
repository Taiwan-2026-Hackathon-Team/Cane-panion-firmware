#!/usr/bin/env python3
"""Live viewer for the cane-panion camera firmware.

Connects to the board's TCP frame server (port 5000) and shows the video.
Pure stdlib either way -- no pip installs needed.

Usage:
    python3 tools/cam_view.py <board-ip> [--swap] [--web] [--port N]

Two display backends:

  tkinter   a native window. Used when tkinter is importable.
  web       a local page at http://127.0.0.1:8080 that the browser renders.
            Used automatically when tkinter is missing, or forced with --web.

Homebrew's python3 is built without _tkinter, so on this machine the web
backend is the one that runs. `brew install python-tk@3.12` would enable
the native window, but there is no need -- both show the same stream.

--swap flips the RGB565 byte order if the colors look wrong (blue/orange
skin, green sky, etc). The board's current firmware needs no swap.
"""

import socket
import struct
import sys
import threading
import time

MAGIC = b"CAMU"
# "CAMU" | frame | width | height | fourcc | offset | total | len
HDR = struct.Struct("<4sIHHIIIH")
# What we report back once a second: "CAMR" | slices received | frames completed
REPORT = struct.Struct("<4sII")
ZOOM = 4
DEFAULT_WEB_PORT = 8080


class Reassembler:
    """Rebuilds frames from UDP slices.

    The board streams each frame as ~28 datagrams and never retransmits, so
    the job here is to collect slices by frame number and hand over only the
    ones that arrive whole. A frame with a hole in it is dropped rather than
    shown half-torn; at 40-odd frames a second the next one is milliseconds
    away. Partial frames are also evicted once newer ones show up, so a lost
    slice cannot leave an entry sitting in the dict forever.
    """

    KEEP = 4  # frames newer than the newest incomplete one to hold on to

    def __init__(self):
        self.frames = {}
        self.newest = 0
        # Persistent picture, painted slice by slice as they land. The link
        # loses a large and very variable share of slices, so insisting on
        # whole frames leaves the viewer showing almost nothing; painting
        # into a canvas that keeps the last known pixels gives a live image
        # where a lost slice is a stale band rather than a missing frame.
        self.canvas = None
        self.wh = None
        self.slices = 0
        self.completed = 0
        self.painted = 0

    def feed(self, packet):
        """Absorb one datagram; returns (w, h, pixels) when a frame completes."""
        if len(packet) < HDR.size:
            return None
        magic, frame, width, height, _fourcc, offset, total, length = HDR.unpack(
            packet[:HDR.size])
        if magic != MAGIC or len(packet) < HDR.size + length:
            return None
        if total == 0 or offset + length > total:
            return None

        if self.canvas is None or len(self.canvas) != total:
            self.canvas = bytearray(total)
        self.canvas[offset:offset + length] = packet[HDR.size:HDR.size + length]
        self.wh = (width, height)
        self.slices += 1

        entry = self.frames.get(frame)
        if entry is None:
            entry = {"buf": bytearray(total), "got": 0, "wh": (width, height)}
            self.frames[frame] = entry
        entry["buf"][offset:offset + length] = packet[HDR.size:HDR.size + length]
        entry["got"] += length

        # The board's frame counter restarts at 1 on reboot. Without noticing
        # that, every new frame looks far older than self.newest and the
        # eviction below deletes it in the same call it was created -- so no
        # frame ever completes again and the board's rate controller, seeing
        # zero delivered, walks down to its minimum.
        if frame + self.KEEP < self.newest:
            self.frames = {frame: entry}
            self.newest = frame
        else:
            self.newest = max(self.newest, frame)
        for old in [f for f in self.frames if f < self.newest - self.KEEP]:
            del self.frames[old]

        if entry["got"] >= total:
            # pop, not del: reordering can leave this entry already evicted,
            # and the KeyError would kill the reader thread outright.
            self.frames.pop(frame, None)
            self.completed += 1
            w, h = entry["wh"]
            return w, h, bytes(entry["buf"])
        return None


def read_frame(sock, reasm=None):
    """Block until one whole frame arrives; returns (width, height, pixels)."""
    if reasm is None:
        reasm = read_frame.default
    while True:
        try:
            packet, _addr = sock.recvfrom(2048)
        except socket.timeout:
            continue
        done = reasm.feed(packet)
        if done is not None:
            return done


read_frame.default = Reassembler()


def keepalive(sock, addr, stop, reasm=None):
    """Tell the board we are still watching, and how well it is going.

    Two jobs in one packet. The board streams to whoever spoke last and gives
    up after 5 s of silence, so this starts and sustains the stream. It also
    carries what we received since the last report, which is the only way the
    board can know how much of what it sends actually arrives -- the socket
    accepts every slice regardless. The board uses it to tune its send rate.
    """
    last_slices = last_frames = 0
    while not stop.is_set():
        try:
            if reasm is None:
                sock.sendto(b"HELO", addr)
            else:
                slices, frames = reasm.slices, reasm.completed
                sock.sendto(REPORT.pack(b"CAMR", slices - last_slices,
                                        frames - last_frames), addr)
                last_slices, last_frames = slices, frames
        except OSError:
            return
        stop.wait(1.0)


def rgb565_to_rgb(data, swap):
    """RGB565 -> packed RGB888 triples."""
    out = bytearray()
    hi, lo = (0, 1) if swap else (1, 0)
    for i in range(0, len(data) - 1, 2):
        v = (data[i + hi] << 8) | data[i + lo]
        out.append((v >> 8) & 0xF8)   # R
        out.append((v >> 3) & 0xFC)   # G
        out.append((v << 3) & 0xF8)   # B
    return bytes(out)


# --------------------------------------------------------------- tkinter


def run_tk(host, sock, swap, reasm):
    import tkinter as tk

    root = tk.Tk()
    root.title(f"Cane-panion camera ({host})")
    label = tk.Label(root)
    label.pack()
    frames = [0]

    def poll():
        try:
            width, height, pixels = read_frame(sock, reasm)
        except (ConnectionError, OSError) as e:
            print(f"stream ended: {e}")
            root.destroy()
            return

        ppm = b"P6\n%d %d\n255\n" % (width, height) + rgb565_to_rgb(pixels, swap)
        img = tk.PhotoImage(data=ppm).zoom(ZOOM)
        label.configure(image=img)
        label.image = img  # keep a reference or tk garbage-collects it
        frames[0] += 1
        root.title(f"Cane-panion camera ({host}) - frame {frames[0]}")
        root.after(1, poll)

    root.after(1, poll)
    root.mainloop()


# ------------------------------------------------------------------- web


def encode_png(width, height, rgb):
    """Minimal PNG encoder (zlib is stdlib; PIL is not)."""
    import zlib

    raw = bytearray()
    stride = width * 3
    for y in range(height):
        raw.append(0)  # filter type 0 (None)
        raw += rgb[y * stride:(y + 1) * stride]

    def chunk(tag, data):
        return (struct.pack(">I", len(data)) + tag + data
                + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF))

    return (b"\x89PNG\r\n\x1a\n"
            + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(bytes(raw), 6))
            + chunk(b"IEND", b""))


PAGE = b"""<!doctype html>
<title>Cane-panion camera</title>
<style>
  body { background:#111; color:#ccc; font:14px system-ui; text-align:center;
         margin:0; padding:1.5rem; }
  img  { image-rendering:pixelated; width:min(90vw,640px);
         border:1px solid #333; background:#000; }
  #s   { margin-top:.75rem; font-variant-numeric:tabular-nums; }
</style>
<img id="v" alt="waiting for the first frame...">
<div id="s">connecting...</div>
<script>
// Poll faster than the board can push and let the cache-buster force a real
// fetch each time. Chaining the next request in onload (rather than
// setInterval) keeps us from queueing up if it stalls.
let n = 0, t0 = Date.now();
function next() {
  const img = new Image();
  img.onload = () => {
    document.getElementById('v').src = img.src;
    n++;
    document.getElementById('s').textContent =
      n + ' frames | ' + (n / ((Date.now() - t0) / 1000)).toFixed(2) + ' fps';
    setTimeout(next, 50);
  };
  img.onerror = () => {
    document.getElementById('s').textContent = 'stream ended - is the board still running?';
    setTimeout(next, 1000);
  };
  img.src = '/frame.png?' + Date.now();
}
next();
</script>
"""


def run_web(host, sock, swap, port, reasm):
    import http.server
    import webbrowser

    state = {"png": None, "count": 0, "error": None}
    lock = threading.Lock()

    def reader():
        last_encode = 0.0
        try:
            while True:
                try:
                    packet, _addr = sock.recvfrom(2048)
                except socket.timeout:
                    # A board reboot or a brief AP outage is a pause, not the
                    # end of the session: the keepalive thread keeps
                    # announcing, so the board resumes on its own. Treating
                    # the timeout as fatal froze the page on its last frame
                    # with no way back.
                    continue
                whole = reasm.feed(packet)
                if reasm.canvas is None:
                    continue
                # Re-encode on a timer rather than per packet: a frame is ~28
                # datagrams and encoding every one would spend all our time
                # in zlib instead of reading the socket, which itself causes
                # the drops we are trying to survive.
                now = time.time()
                if whole is None and now - last_encode < 1 / 15:
                    continue
                last_encode = now
                width, height = reasm.wh
                png = encode_png(width, height,
                                 rgb565_to_rgb(bytes(reasm.canvas), swap))
                with lock:
                    state["png"] = png
                    state["count"] += 1
                    state["whole"] = state.get("whole", 0) + (whole is not None)
        except (ConnectionError, OSError) as e:
            with lock:
                state["error"] = str(e)
            print(f"stream ended: {e}")

    threading.Thread(target=reader, daemon=True).start()

    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, *_args):
            pass  # one line per frame is noise

        def do_GET(self):
            if self.path.startswith("/frame.png"):
                with lock:
                    png, err = state["png"], state["error"]
                if png is None:
                    self.send_error(503, err or "no frame yet")
                    return
                self.send_response(200)
                self.send_header("Content-Type", "image/png")
                self.send_header("Content-Length", str(len(png)))
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                self.wfile.write(png)
            else:
                self.send_response(200)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.send_header("Content-Length", str(len(PAGE)))
                self.end_headers()
                self.wfile.write(PAGE)

    url = f"http://127.0.0.1:{port}/"
    server = http.server.ThreadingHTTPServer(("127.0.0.1", port), Handler)
    print(f"Viewing {host} at {url}  (ctrl-C to stop)")

    # Wait for the first frame so the browser does not open onto an error.
    for _ in range(100):
        with lock:
            if state["png"] or state["error"]:
                break
        time.sleep(0.1)

    webbrowser.open(url)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\nstopped")


def main():
    args = [a for a in sys.argv[1:]]
    if not args or args[0].startswith("-"):
        print(__doc__)
        sys.exit(1)

    host = args[0]
    swap = "--swap" in args
    force_web = "--web" in args
    port = DEFAULT_WEB_PORT
    if "--port" in args:
        port = int(args[args.index("--port") + 1])

    use_tk = False
    if not force_web:
        try:
            import tkinter  # noqa: F401
            use_tk = True
        except ImportError:
            print("tkinter unavailable, falling back to the browser viewer")

    print(f"Subscribing to {host}:5000 ...")
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.settimeout(30)
    # A frame is ~28 datagrams arriving back to back; the default receive
    # buffer is small enough to drop slices between our recvfrom calls, which
    # shows up as a stream where almost no frame ever completes.
    try:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 20)
    except OSError:
        pass
    reasm = Reassembler()
    stop = threading.Event()
    threading.Thread(target=keepalive, args=(sock, (host, 5000), stop, reasm),
                     daemon=True).start()
    print("Subscribed, waiting for frames")

    if use_tk:
        run_tk(host, sock, swap, reasm)
    else:
        run_web(host, sock, swap, port, reasm)


if __name__ == "__main__":
    main()
