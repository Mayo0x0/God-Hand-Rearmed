"""Scenario helpers over ghrctl.py, for two instances started with `ghrctl.py pair` (ports 7801 host, 7802 join) or one
with `ghrctl.py solo` (add --solo).

  python scen.py ready                 waits until the control ports answer
  python scen.py togame                title -> NEW GAME -> NORMAL -> the intro skipped -> in play (no cutscene, no menu)
  python scen.py status                both instances' status lines
  python scen.py side <name>           both screens side by side in <name>.png (Pillow)
  python scen.py fight <seconds> <n>   random play on both pads, both status lines every n seconds
  python scen.py soak <minutes>        random play, cutscenes skipped from the host, every 30 s both status lines
                                       with each instance's game frames per second

Pictures go to build/port/bin/logs/ghrctl (KAMITE_GHRCTL_OUT to change).
"""
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ghrctl  # noqa: E402

OUT = os.environ.get("KAMITE_GHRCTL_OUT") or os.path.join(ghrctl.BIN, "logs", "ghrctl")
os.makedirs(OUT, exist_ok=True)
H, J = 7801, 7802


def ask(port, line):
    return ghrctl.ask(port, line, timeout=180)


def status(port):
    r = ask(port, "status")
    d = {}
    for item in r.split()[1:]:
        k, _, v = item.partition("=")
        d[k] = v
    return d


def press(port, buttons, frames=3, wait=40, pad=1):
    ask(port, "pad %d %s frames=%d" % (pad, buttons, frames))
    ask(port, "wait %d" % wait)


def wait_ready(ports, seconds=120):
    end = time.time() + seconds
    while time.time() < end:
        try:
            if all(ask(p, "status").startswith("ok") for p in ports):
                return True
        except OSError:
            pass
        time.sleep(2)
    return False


def in_play(port):
    s = status(port)
    return s.get("room") not in (None, "0020") and s.get("controls") == "1" and s.get("screen") == "-1"


def to_game(port, ports):
    """Title -> NEW GAME -> NORMAL -> skip the intro (Start only while the controls are off) -> in play."""
    while int(status(port).get("frames", 0)) < 500:
        time.sleep(1)
    press(port, "cross", wait=90)
    press(port, "cross", wait=150)
    calm = 0
    for _ in range(200):
        if in_play(port):
            calm += 1
            if calm >= 3:  # the controls stay on for 3 s: in play, not a gap between two cutscenes
                break
            ask(port, "wait 60")
            continue
        calm = 0
        s = status(port)
        if s.get("screen") not in ("-1", None):
            press(port, "start", wait=60)  # a menu: Start closes the pause menu
        elif s.get("controls") == "0":
            press(port, "start", wait=60)  # a cutscene: Start skips it
        else:
            ask(port, "wait 30")
    return [status(p) for p in ports]


def side(name, ports):
    from PIL import Image
    imgs = []
    for p in ports:
        f = os.path.join(OUT, "%s_%d.png" % (name, p))
        r = ghrctl.shot(p, f)
        if not r.startswith("ok"):
            print("shot", p, r)
            return
        imgs.append(Image.open(f))
    for i in imgs:
        i.thumbnail((400, 400))
    im = Image.new("RGB", (sum(i.width for i in imgs) + 4 * (len(imgs) - 1), max(i.height for i in imgs)))
    x = 0
    for i in imgs:
        im.paste(i, (x, 0))
        x += i.width + 4
    path = os.path.join(OUT, name + ".png")
    im.save(path)
    print("image", path)


def fight(seconds, every):
    """Random play (no Start: a pause menu and a Cross could quit the game) on every port."""
    import random
    import threading
    ports = [H, J] if "--solo" not in sys.argv else [H]
    stop = [False]

    def play(port):
        r = random.Random(port)
        while not stop[0]:
            try:
                b = r.choice(["square", "triangle", "square", "cross", "none", "circle", "r1", "l1"])
                ask(port, "pad 1 %s lx=%d ly=%d frames=8" % (b, r.choice([-1, 0, 0, 1]), r.choice([-1, 0, 1, 0])))
                ask(port, "wait 10")
            except OSError:
                time.sleep(1)

    threads = [threading.Thread(target=play, args=(p,)) for p in ports]
    for t in threads:
        t.start()
    end = time.time() + seconds
    while time.time() < end:
        time.sleep(every)
        for p in ports:
            try:
                print(p, ask(p, "status"), flush=True)
            except OSError as e:
                print(p, e, flush=True)
    stop[0] = True
    for t in threads:
        t.join()


def soak(minutes):
    """Random play for a long run; the host skips cutscenes (Start only while the controls are off)."""
    import random
    import threading
    ports = [H, J] if "--solo" not in sys.argv else [H]
    stop = [False]

    def play(port):
        r = random.Random(port)
        while not stop[0]:
            try:
                if port == H:
                    s = status(H)
                    if s.get("screen") == "3":  # the stage map: CONTINUE (below SAVE after a stage, on top after a load)
                        press(H, "cross", wait=120)
                        if status(H).get("screen") == "12":  # that was SAVE: back out (Circle, Yes), then the next row
                            press(H, "circle", wait=40)
                            press(H, "left", wait=20)
                            press(H, "cross", wait=120)
                            press(H, "down", wait=20)
                            press(H, "cross", wait=120)
                        continue
                    if s.get("screen") not in ("-1", "3", None):  # another screen (save, shop...): back out
                        press(H, "circle", wait=40)
                        continue
                    if s.get("controls") == "0":  # a cutscene
                        press(H, "start", wait=30)
                        continue
                b = r.choice(["square", "triangle", "square", "cross", "none", "circle", "r1", "l1"])
                ask(port, "pad 1 %s lx=%d ly=%d frames=8" % (b, r.choice([-1, 0, 0, 1]), r.choice([-1, 0, 1, 0])))
                ask(port, "wait 10")
            except OSError:
                time.sleep(1)

    threads = [threading.Thread(target=play, args=(p,)) for p in ports]
    for t in threads:
        t.start()
    last = {}
    end = time.time() + minutes * 60
    while time.time() < end:
        time.sleep(30)
        now = time.time()
        for p in ports:
            try:
                s = status(p)
            except OSError as e:
                print(p, e, flush=True)
                continue
            frames = int(s.get("frames", 0))
            fps = ""
            if p in last:
                fps = "%.1f" % ((frames - last[p][1]) / (now - last[p][0]))
            last[p] = (now, frames)
            print(time.strftime("%H:%M:%S"), p, "fps=" + fps, " ".join("%s=%s" % kv for kv in s.items()), flush=True)
    stop[0] = True
    for t in threads:
        t.join()


if __name__ == "__main__":
    step = sys.argv[1]
    ports = [H, J] if "--solo" not in sys.argv else [H]
    if step == "ready":
        print(wait_ready(ports, int(sys.argv[2]) if len(sys.argv) > 2 and sys.argv[2].isdigit() else 120))
    elif step == "togame":
        for s in to_game(H, ports):
            print(s)
    elif step == "status":
        for p in ports:
            print(p, ask(p, "status"))
    elif step == "side":
        side(sys.argv[2], ports)
    elif step == "soak":
        soak(float(sys.argv[2]))
    elif step == "fight":
        fight(int(sys.argv[2]), int(sys.argv[3]))
