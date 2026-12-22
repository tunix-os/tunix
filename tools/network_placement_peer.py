#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Serve fixed RAM-backed HTTP responses to one Tunix peer on a test LAN."""
import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

CHUNK = bytes(256 * 1024)
SIZES = {"/bulk": 128 * 1024**2, "/probe": 64}


class Handler(BaseHTTPRequestHandler):
    def do_GET(self):
        size = SIZES.get(self.path)
        if self.client_address[0] != self.server.peer or size is None:
            self.send_error(404)
            return
        self.send_response(200)
        self.send_header("Content-Length", str(size))
        self.end_headers()
        while size:
            chunk = min(size, len(CHUNK))
            self.wfile.write(memoryview(CHUNK)[:chunk])
            size -= chunk

    def log_message(self, *args):
        pass


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bind", help="local wired IPv4 address")
    parser.add_argument("peer", help="allowed Tunix IPv4 address")
    parser.add_argument("--port", type=int, default=8778)
    args = parser.parse_args()
    with ThreadingHTTPServer((args.bind, args.port), Handler) as server:
        server.peer = args.peer
        server.serve_forever()
