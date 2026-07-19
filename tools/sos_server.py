#!/usr/bin/env python3
"""Dev stand-in for the future SOS web server.

Listens on 0.0.0.0:8080 and logs every POST it receives.
Run:  python3 tools/sos_server.py [port]
"""

import functools
import json
import sys
from datetime import datetime
from http.server import BaseHTTPRequestHandler, HTTPServer

# Log lines must appear immediately even when stdout is a file/pipe
print = functools.partial(print, flush=True)


class SosHandler(BaseHTTPRequestHandler):
    def do_POST(self):
        length = int(self.headers.get("Content-Length", 0))
        raw = self.rfile.read(length).decode(errors="replace")
        stamp = datetime.now().strftime("%H:%M:%S")

        print(f"\n=== SOS received {stamp} from {self.client_address[0]} ===")
        print(f"POST {self.path}")
        try:
            payload = json.loads(raw)
            for key, value in payload.items():
                print(f"  {key}: {value}")
            if "lat" in payload and "lon" in payload:
                print(f"  map: https://maps.google.com/?q={payload['lat']},{payload['lon']}")
        except json.JSONDecodeError:
            print(f"  (not JSON) {raw}")

        body = b'{"status":"ok"}'
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, fmt, *args):
        pass  # our own prints above are enough


def main():
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8080
    server = HTTPServer(("0.0.0.0", port), SosHandler)
    print(f"SOS dev server listening on 0.0.0.0:{port} (POST /sos)")
    server.serve_forever()


if __name__ == "__main__":
    main()
