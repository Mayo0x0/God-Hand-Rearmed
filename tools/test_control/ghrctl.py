#!/usr/bin/env python3
"""Drive GHR instances through their test control port (src/kamite/test_control.h), e.g. two netplay instances on one PC.

  python ghrctl.py pair [--seconds 1800] [--window] [--relay host:port --room N] [--logs DIR]
                        [--env K=V] [--host-env K=V] [--join-env K=V] [--card Mcd001.ps2]
      starts a host (port 7801) and a joining player 2 (port 7802) from build/port/bin and waits until both end;
      the memory card and coop_p2.dat the two share are put back afterwards (--card: that card for the run).
      Run it in the background.
  python ghrctl.py solo [the same options]
      one instance with local co-op (KAMITE_COOP=1) on port 7801: pad 2 is controller 2.
  python ghrctl.py <port> <command ...>
      one command, prints the answer: pad 1 cross frames=4 | release | wait 60 | status | peek 7474a0 16
  python ghrctl.py <port> shot <file.png>
      the GS image (BMP from the game), saved as a PNG 640 wide when Pillow is there

Python 3.8+, standard library (Pillow only for PNGs).
"""
import os
import shutil
import socket
import subprocess
import sys
import time

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
BIN = os.path.join(REPO, "build", "port", "bin")
PORTS = (7801, 7802)


def ask(port, line, timeout=120.0):
    with socket.create_connection(("127.0.0.1", port), timeout=timeout) as s:
        s.sendall((line + "\n").encode())
        data = b""
        while not data.endswith(b"\n"):
            chunk = s.recv(65536)
            if not chunk:
                break
            data += chunk
    return data.decode(errors="replace").strip()


def shot(port, png):
    png = os.path.abspath(png)
    bmp = os.path.splitext(png)[0] + ".bmp"
    if os.path.exists(bmp):
        os.remove(bmp)
    reply = ask(port, "shot " + bmp)
    if not reply.startswith("ok"):
        return reply
    size, deadline = -1, time.time() + 10
    while time.time() < deadline:  # the GS writes the file after the present that took the request
        now = os.path.getsize(bmp) if os.path.exists(bmp) else -1
        if now > 0 and now == size:
            break
        size = now
        time.sleep(0.2)
    else:
        return "error: no " + bmp
    try:
        from PIL import Image
    except ImportError:
        return "ok " + bmp
    with Image.open(bmp) as image:
        image.thumbnail((640, 640))
        image.save(png)
    os.remove(bmp)
    return "ok " + png


def pair(args, solo=False):
    seconds, window, relay, room, logs = 1800, False, "", "", os.path.join(BIN, "logs")
    extra = {"both": {}, "host": {}, "join": {}}
    card = ""
    i = 0
    while i < len(args):
        a = args[i]
        if a == "--seconds":
            seconds, i = int(args[i + 1]), i + 1
        elif a == "--window":
            window = True
        elif a == "--relay":
            relay, i = args[i + 1], i + 1
        elif a == "--room":
            room, i = args[i + 1], i + 1
        elif a == "--logs":
            logs, i = args[i + 1], i + 1
        elif a == "--card":
            card, i = args[i + 1], i + 1
        elif a in ("--env", "--host-env", "--join-env"):
            key, _, value = args[i + 1].partition("=")
            extra[{"--env": "both", "--host-env": "host", "--join-env": "join"}[a]][key] = value
            i += 1
        else:
            sys.exit("unknown option " + a)
        i += 1
    iso = os.path.join(REPO, "game", "godhand.iso")
    os.makedirs(logs, exist_ok=True)
    # The two instances share this folder: keep what they could write and put it back at the end.
    keep = [os.path.join(BIN, "coop_p2.dat"), os.path.join(BIN, "memcards", "Mcd001.ps2")]
    saved = {p: p + ".ghrctl-backup" for p in keep if os.path.exists(p)}
    for p, b in saved.items():
        shutil.copy2(p, b)
    if card:
        shutil.copy2(card, keep[1])
    base = ["GHR.exe", "--iso", iso, "--time-limit", str(seconds)] + ([] if window else ["--headless"])
    roles = [("host", "host", PORTS[0]), ("join", "join" if relay else "join:127.0.0.1", PORTS[1])]
    if solo:
        roles = [("solo", "", PORTS[0])]
    procs = []
    try:
        for name, net, port in roles:
            env = dict(os.environ, KAMITE_TEST_PORT=str(port), KAMITE_SKIP_INTRO="1")
            if net:
                env["KAMITE_NET"] = net
            else:
                env["KAMITE_COOP"] = "1"
            env.update(extra["both"])
            env.update(extra[name] if name in extra else {})
            if relay:
                env.update(KAMITE_NET_RELAY=relay, KAMITE_NET_ROOM=room or "4711")
            out = open(os.path.join(logs, "ghrctl_%s.log" % name), "w")
            procs.append(subprocess.Popen([os.path.join(BIN, "GHR.exe")] + base[1:], cwd=BIN, env=env, stdout=out,
                                          stderr=subprocess.STDOUT))
            print("%s: pid %d, control port %d, log %s" % (name, procs[-1].pid, port, out.name), flush=True)
            time.sleep(3)  # the host's port first
        for p in procs:
            p.wait()
        print("exit codes: " + " ".join(str(p.returncode) for p in procs), flush=True)
    finally:
        for p in procs:
            if p.poll() is None:
                p.kill()
        for p, b in saved.items():
            shutil.copy2(b, p)
            os.remove(b)


def main():
    if len(sys.argv) >= 2 and sys.argv[1] in ("pair", "solo"):
        return pair(sys.argv[2:], solo=sys.argv[1] == "solo")
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    port = int(sys.argv[1])
    if sys.argv[2] == "shot":
        print(shot(port, sys.argv[3]))
    else:
        print(ask(port, " ".join(sys.argv[2:])))


if __name__ == "__main__":
    main()
