#!/usr/bin/env python3
"""Live viewer for the camtest firmware.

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

MAGIC = b"CAMF"
HDR = struct.Struct("<4sIHHI")
ZOOM = 4
DEFAULT_WEB_PORT = 8080


def recv_exact(sock, n):
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise ConnectionError("board closed the connection")
        buf.extend(chunk)
    return bytes(buf)


def read_frame(sock):
    """Pull one frame; returns (width, height, rgb565_bytes)."""
    magic, length, width, height, _fourcc = HDR.unpack(recv_exact(sock, HDR.size))
    if magic != MAGIC:
        raise ConnectionError("lost frame sync")
    return width, height, recv_exact(sock, length)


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


def run_tk(host, sock, swap):
    import tkinter as tk

    root = tk.Tk()
    root.title(f"Cane-panion camera ({host})")
    label = tk.Label(root)
    label.pack()
    frames = [0]

    def poll():
        try:
            width, height, pixels = read_frame(sock)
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
// The board pushes ~1.3 fps, so poll a little faster than that and let the
// cache-buster force a real fetch each time. Chaining the next request in
// onload (rather than setInterval) keeps us from queueing up if it stalls.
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


def run_web(host, sock, swap, port):
    import http.server
    import webbrowser

    state = {"png": None, "count": 0, "error": None}
    lock = threading.Lock()

    def reader():
        try:
            while True:
                width, height, pixels = read_frame(sock)
                png = encode_png(width, height, rgb565_to_rgb(pixels, swap))
                with lock:
                    state["png"] = png
                    state["count"] += 1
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

    print(f"Connecting to {host}:5000 ...")
    sock = socket.create_connection((host, 5000), timeout=10)
    sock.settimeout(30)
    print("Connected, waiting for frames")

    if use_tk:
        run_tk(host, sock, swap)
    else:
        run_web(host, sock, swap, port)


if __name__ == "__main__":
    main()
