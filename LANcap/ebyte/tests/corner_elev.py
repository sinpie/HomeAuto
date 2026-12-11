"""Elevator poll and call corner cases for scripts/test-corner-elev-netns.sh: a fake elevator server whose behaviour the
checker switches per case, and the checker (starts lancap-events itself for each case, pads from tests/corner_pad.py).

  py corner_elev.py server LOG MODEFILE      in the server namespace (10.99.0.1:7020); MODEFILE holds the behaviour:
        normal   one segment, then close            fin      reply and FIN at once (shutdown right after)
        split    reply in two segments 1 ms apart   hold     read the request, never answer
        rst      read the request, then reset       late     answer after 7 s (after any poll timeout)
  py corner_elev.py check DIR                in the box namespace; DIR has lancap.conf, server.log, mode, ev-*.log
LOG lines: "<time> <peer port> <request hex> <mode> <outcome>"."""
import os, re, shlex, socket, struct, subprocess, sys, threading, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from corner_pad import Pad, ok, FAILS

STATUS = bytes.fromhex("000000000a1212020003000001")
CALLOK = bytes.fromhex("000000000a1212020001000001")


def server(log, modefile):
    s = socket.socket()
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(("10.99.0.1", 7020))
    s.listen(16)
    lk = threading.Lock()

    def note(*a):
        with lk, open(log, "a") as f:
            f.write("%.3f %s\n" % (time.monotonic(), " ".join(map(str, a))))

    def one(c, a):
        mode = open(modefile).read().strip() or "normal"
        c.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        c.settimeout(10)
        try:
            d = c.recv(64)
            kind = d[12] if len(d) == 13 else -1
            rep = bytes(STATUS) + bytes([7, 2] if mode == "move" else [12, 0]) if kind == 0xff else CALLOK if kind in (1, 2) else b""
            if mode == "split" and rep:
                c.sendall(rep[:9]); time.sleep(0.001); c.sendall(rep[9:]); c.close(); out = "split"
            elif mode == "fin":
                c.sendall(rep); c.shutdown(socket.SHUT_WR); out = "fin"
                try:
                    c.recv(64)
                except OSError:
                    pass
                c.close()
            elif mode == "hold":
                try:
                    x = c.recv(64); out = "peer-closed" if x == b"" else "data"
                except ConnectionResetError:
                    out = "reset"
                except socket.timeout:
                    out = "held"
                c.close()
            elif mode == "rst":
                c.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0)); c.close(); out = "rst"
            elif mode == "late":
                time.sleep(7)
                try:
                    c.sendall(rep); out = "late-sent"
                except OSError as e:
                    out = "late-" + type(e).__name__
                c.close()
            else:
                c.sendall(rep); c.close(); out = "normal"
            note(a[1], d.hex(), mode, out)
        except OSError as e:
            note(a[1], "-", mode, type(e).__name__)

    while True:
        c, a = s.accept()
        threading.Thread(target=one, args=(c, a), daemon=True).start()


def check(d):
    cmd = shlex.split(os.environ.get("EVENTS_CMD") or "perl " + os.environ["SBIN"] + "/lancap-events")
    ev = {"p": None, "log": None}

    def start(name, mode):
        open(d + "/mode", "w").write(mode + "\n")
        ev["log"] = d + "/ev-%s.log" % name
        ev["p"] = subprocess.Popen(cmd, stdout=open(ev["log"], "w"), stderr=subprocess.STDOUT)
        t = time.monotonic()
        while time.monotonic() - t < 5 and "ports" not in evtext():
            time.sleep(0.05)
        time.sleep(1.0)

    def stop():
        if ev["p"]:
            ev["p"].terminate()
            try:
                ev["p"].wait(5)
            except subprocess.TimeoutExpired:
                ev["p"].kill()
        time.sleep(0.5)

    def evtext():
        try:
            return open(ev["log"], errors="replace").read()
        except OSError:
            return ""

    def srv_lines(since):
        try:
            ls = [l.split() for l in open(d + "/server.log")]
        except OSError:
            return []
        return [l for l in ls if float(l[0]) >= since]

    def until(f, t):
        end = time.monotonic() + t
        while time.monotonic() < end:
            if f():
                return True
            time.sleep(0.05)
        return False

    # ---------------------------------------------------------------- replies
    for name, mode, want in [("normal", "normal", "ok"), ("fin", "fin", "ok"), ("split", "split", "ok")]:
        print("== server: %s" % {"normal": "reply in one segment, then FIN",
                                  "fin": "reply and FIN at once (back to back)",
                                  "split": "reply in two segments 1 ms apart"}[name], flush=True)
        start(name, mode)
        t0 = time.monotonic()
        p = Pad(bind="127.0.0.2")
        l, t1 = p.wait(r"^ELEV\|12\|0\|0$", 4)
        ok(l is not None, "%s: the pad gets ELEV|12|0|0 (%s after connecting)" % (name, "%.2f s" % (t1 - t0) if t1 else "nothing"))
        until(lambda: srv_lines(t0), 3)   # the server notes a connection when it is over (fin: when the box closes)
        sl = srv_lines(t0)
        ok(len(sl) >= 1 and sl[0][4] == mode, "%s: the server answered as asked (%s)" % (name, sl[0][4] if sl else "-"))
        ok("poll failed" not in evtext(), "%s: no poll failure logged" % name)
        p.close()
        stop()

    # ---------------------------------------------------------------- no reply, reset, late reply
    print("== server: reads the request and never answers", flush=True)
    start("hold", "hold")
    t0 = time.monotonic()
    p = Pad(bind="127.0.0.2")
    ok(until(lambda: "poll failed: timeout" in evtext(), 7), "the poll gives up: 'poll failed: timeout' (%.1f s after the pad connected)" % (time.monotonic() - t0))
    tf = time.monotonic()
    ok(until(lambda: any(l[4] == "reset" for l in srv_lines(t0)), 2), "the server's connection is reset by the box")
    ok("next try in 10s" in evtext(), "backs off: next try in 10 s")
    n = len(srv_lines(t0))
    open(d + "/mode", "w").write("normal\n")
    ok(until(lambda: len(srv_lines(t0)) > n, 13) and time.monotonic() - tf > 8, "the next poll comes after the back-off (%.1f s)" % (time.monotonic() - tf))
    l, _ = p.wait(r"^ELEV\|12\|", 3)
    ok(l is not None, "and its answer reaches the pad")
    p.close()
    stop()

    print("== the elevator's last move (ELEVLAST on connect)", flush=True)
    def seen(p, acc, pre):
        acc += p.lines(0.05)
        return any(l.startswith(pre) for l in acc)
    start("still", "normal")
    p, pa = Pad(bind="127.0.0.2"), []
    ok(until(lambda: seen(p, pa, "ELEV|12"), 6), "a car standing at 12")
    q = Pad(bind="127.0.0.3")
    ql = q.lines(1.0)
    el = [l for l in ql if l.startswith("ELEVLAST|")]
    ok(el == ["ELEVLAST|0|0|0"], "it never moved since the start: ELEVLAST|0|0|0 (%s)" % el)
    p.close(); q.close()
    stop()
    start("move", "move")
    p, pa = Pad(bind="127.0.0.2"), []
    ok(until(lambda: seen(p, pa, "ELEV|7|1"), 6), "a car going up at 7")
    time.sleep(4)   # more polls may come; the same floor and direction tell nothing new
    pa += p.lines(0.3)
    lp = [l for l in pa if l.startswith("ELEVLAST|")]
    ok(len(lp) == 2 and lp[0] == "ELEVLAST|0|0|0" and re.match(r"^ELEVLAST\|\d{10}\|7\|1$", lp[1]) is not None,
       "a pad that is there: told once when the car started moving, not at every reply (%s)" % lp)
    q = Pad(bind="127.0.0.3")
    el = [l for l in q.lines(1.0) if l.startswith("ELEVLAST|")]
    ok(len(el) == 1 and re.match(r"^ELEVLAST\|\d{10}\|7\|1$", el[0]) is not None and abs(int(el[0].split("|")[1]) - time.time()) < 15,
       "a pad that connects later: when it last moved and where (%s)" % el)
    p.close(); q.close()
    stop()

    print("== server: reads the request, then resets", flush=True)
    start("rst", "rst")
    t0 = time.monotonic()
    p = Pad(bind="127.0.0.2")
    r = until(lambda: "poll failed: RST from the server" in evtext(), 4)
    ok(r, "'poll failed: RST from the server' (%.1f s after the pad connected)" % (time.monotonic() - t0))
    time.sleep(1.5)
    ok("timeout" not in evtext(), "no timeout logged after the reset (the poll ended at the RST)")
    p.close()
    stop()

    print("== server: answers after 7 s (after the poll gave up)", flush=True)
    start("late", "late")
    t0 = time.monotonic()
    p = Pad(bind="127.0.0.2")
    ok(until(lambda: "poll failed: timeout" in evtext(), 7), "timeout before the late answer")
    ok(until(lambda: any(l[4].startswith("late") for l in srv_lines(t0)), 5), "the late answer was sent or refused (%s)"
       % [l[4] for l in srv_lines(t0)])
    time.sleep(0.5)
    got = [l for l in p.lines(0.3) if l.startswith("ELEV|12")]
    ok(not got, "the late answer is not taken as a reply (%s)" % got)
    ok(ev["p"].poll() is None, "lancap-events still running")
    p.close()
    stop()

    # ---------------------------------------------------------------- call bursts
    print("== call burst: three pads (two v1, one v2) call in the same millisecond, one pad sends 10 CALLs at once", flush=True)
    start("calls", "normal")
    a, b, c = Pad(bind="127.0.0.2"), Pad(bind="127.0.0.3"), Pad(bind="127.0.0.4")
    c.send("SUB")
    for p in (a, b, c):
        p.wait(r"^ELEV\|12|^ST\|elev\|12", 8)   # the first poll answered: the box is ready
    time.sleep(0.5)
    t0 = time.monotonic()
    fr = [(a, a.frame("CALL|D")), (b, b.frame("CALL|D")), (c, c.frame("CALL|D"))]
    burst = b"".join(a.frame("CALL|D") for _ in range(10))
    gate = threading.Barrier(3)

    def go(p, f):
        gate.wait()
        p.s.sendall(f)

    ths = [threading.Thread(target=go, args=x) for x in fr]
    for t in ths:
        t.start()
    for t in ths:
        t.join()
    a.s.sendall(burst)
    ra, _ = a.wait(r"^ELEV\|0\|-1\|1$", 6)
    rb, _ = b.wait(r"^ELEV\|0\|-1\|1$", 6)
    rc, _ = c.wait(r"^RES\|CALL\|(OK|JOIN)\|D$", 6)
    time.sleep(2.5)
    calls = [l for l in srv_lines(t0) if l[2].endswith("01")]
    ok(len(calls) == 1, "exactly one call reached the server (%d)" % len(calls))
    ok(ra and rb, "the v1 pads got ELEV|0|-1|1 (%s, %s)" % (ra, rb))
    ok(rc is not None, "the v2 pad got %s" % rc)
    errs = [l for p in (a, b, c) for l in p.lines(0.3) if l in ("ELEVERR",) or l.startswith("RES|CALL|DENY")]
    ok(not errs, "nobody was refused (%s)" % errs)
    for p in (a, b, c):
        p.close()
    stop()
    print("ALL PASS" if not FAILS else "FAILED: %d" % len(FAILS), flush=True)
    return 1 if FAILS else 0


if __name__ == "__main__":
    if sys.argv[1] == "server":
        server(sys.argv[2], sys.argv[3])
    elif sys.argv[1] == "check":
        sys.exit(check(sys.argv[2]))
