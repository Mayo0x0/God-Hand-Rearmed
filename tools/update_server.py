#!/usr/bin/env python3
"""A small HTTPS file server for test builds (tools/win/Pack-TestBuild.ps1, [Launcher] UpdateUrl).

Python 3.8+ standard library only, Windows or Linux. Serves one folder read-only (no directory listings) over
HTTPS on any port, with a certificate in PEM files, e.g. the server's own Let's Encrypt certificate. The files are
read again when they change (a renewal), so the server never needs a restart for that.

  python3 update_server.py --port 8443 --root ./ghr-builds \\
      --cert /etc/letsencrypt/live/<name>/fullchain.pem --key /etc/letsencrypt/live/<name>/privkey.pem

GHR's GHR.ini then says: UpdateUrl=https://<name>:8443/
Upload the zip first and latest.txt last (a PC never sees a latest.txt whose zip is not there yet).
"""
import argparse
import functools
import http.server
import os
import ssl
import sys
import threading
import time


class Handler(http.server.SimpleHTTPRequestHandler):
    def list_directory(self, path):  # no listings: only names one knows are served
        self.send_error(404)
        return None

    def end_headers(self):
        if self.path.endswith("latest.txt"):
            self.send_header("Cache-Control", "no-store")  # always the newest build's name
        super().end_headers()

    def log_message(self, fmt, *args):
        sys.stdout.write("%s %s %s\n" % (time.strftime("%Y-%m-%d %H:%M:%S"), self.address_string(), fmt % args))
        sys.stdout.flush()


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--port", type=int, default=8443)
    parser.add_argument("--bind", default="0.0.0.0")
    parser.add_argument("--root", required=True, help="the folder to serve")
    parser.add_argument("--cert", required=True, help="the certificate chain (PEM, e.g. fullchain.pem)")
    parser.add_argument("--key", required=True, help="its private key (PEM, e.g. privkey.pem)")
    args = parser.parse_args()

    root = os.path.abspath(args.root)
    if not os.path.isdir(root):
        sys.exit("no folder " + root)
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.minimum_version = ssl.TLSVersion.TLSv1_2
    context.load_cert_chain(args.cert, args.key)

    def stamp():
        return tuple(os.path.getmtime(p) for p in (args.cert, args.key))

    def reload_on_change():  # a renewed certificate: taken for every new connection from then on
        seen = stamp()
        while True:
            time.sleep(3600)
            try:
                now = stamp()
                if now != seen:
                    context.load_cert_chain(args.cert, args.key)
                    seen = now
                    print("certificate reloaded", flush=True)
            except (OSError, ssl.SSLError) as error:
                print("certificate reload failed: %s" % error, flush=True)

    threading.Thread(target=reload_on_change, daemon=True).start()

    server = http.server.ThreadingHTTPServer((args.bind, args.port), functools.partial(Handler, directory=root))
    server.socket = context.wrap_socket(server.socket, server_side=True, do_handshake_on_connect=False)  # in the handler thread
    print("serving %s on https://%s:%d/" % (root, args.bind, args.port), flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
