#!/usr/bin/env python3
"""Live viewer for the camtest firmware.

Connects to the board's TCP frame server (port 5000) and shows the video
in a window. Pure stdlib (tkinter), no pip installs needed.

Usage:
    python3 tools/cam_view.py <board-ip> [--swap]

--swap flips the RGB565 byte order if the colors look wrong
(blue/orange skin, green sky, etc).
"""

import socket
import struct
import sys
import tkinter as tk

MAGIC = b"CAMF"
HDR = struct.Struct("<4sIHHI")
ZOOM = 4


def recv_exact(sock, n):
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise ConnectionError("board closed the connection")
        buf.extend(chunk)
    return bytes(buf)


def rgb565_to_ppm(data, width, height, swap):
    """RGB565 -> binary PPM (P6), which tkinter PhotoImage reads natively."""
    out = bytearray(b"P6\n%d %d\n255\n" % (width, height))
    step_hi, step_lo = (0, 1) if swap else (1, 0)
    for i in range(0, len(data), 2):
        v = (data[i + step_hi] << 8) | data[i + step_lo]
        out.append((v >> 8) & 0xF8)          # R
        out.append((v >> 3) & 0xFC)          # G
        out.append((v << 3) & 0xF8)          # B
    return bytes(out)


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        sys.exit(1)
    host = sys.argv[1]
    swap = "--swap" in sys.argv

    print(f"Connecting to {host}:5000 ...")
    sock = socket.create_connection((host, 5000), timeout=10)
    sock.settimeout(30)
    print("Connected, waiting for frames")

    root = tk.Tk()
    root.title(f"Cane-panion camera ({host})")
    label = tk.Label(root)
    label.pack()
    frames = [0]

    def poll():
        try:
            magic, length, width, height, _fourcc = HDR.unpack(
                recv_exact(sock, HDR.size))
            if magic != MAGIC:
                raise ConnectionError("lost frame sync")
            pixels = recv_exact(sock, length)
        except (ConnectionError, socket.timeout) as e:
            print(f"stream ended: {e}")
            root.destroy()
            return

        ppm = rgb565_to_ppm(pixels, width, height, swap)
        img = tk.PhotoImage(data=ppm).zoom(ZOOM)
        label.configure(image=img)
        label.image = img  # keep a reference or tk garbage-collects it
        frames[0] += 1
        root.title(f"Cane-panion camera ({host}) - frame {frames[0]}")
        root.after(1, poll)

    root.after(1, poll)
    root.mainloop()


if __name__ == "__main__":
    main()
