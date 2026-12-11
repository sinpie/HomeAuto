"""Pad protocol additions (2026-12-10) for scripts/test-padx-netns.sh: CAPS, CALLER, the call on connect (DOOR|idle /
ring / talk), STAT, calls from any caller (ANSWER/HANGUP with the broker as the endpoint, OPEN only for doors), the
relay's EP line with number / caller / own|template, TAKEFAIL full, the relay's STATUS in lancap-ctl status, the call
history (HIST) and an answer that the call's end overtakes (B6: RES|ANSWER|FAIL|over once, never OK after DOOR|end).

lancap-relay is played here (a unix datagram socket at RELAY_CTL and the state file that names it), so every answer of
the broker is chosen by the test: TAKEFAIL full, TAKEN + ACK, TAKEN with the ACK held back until the call has ended.
The wired side is crafted frames (tests/corner_wire.py) from a second namespace.

  py padx_check.py wire                 the wired ports (namespace px_wire): commands on stdin, see wire()
  py padx_check.py check DIR            the checker (namespace px_box): starts lancap-events (EVENTS_CMD) itself

Test values only (stations 9003 / 8801, made-up plates, the test PANEL_KEY)."""
import os, re, shlex, signal, socket, subprocess, sys, threading, time

def nodoorid(l):   # the call's id at the end of DOOR lines (C lancap-events, WALLPAD_PROXY.md 7.5): checked in test-rec-netns.sh
    f = l.split("|")
    if f[0] == "DOOR" and len(f) > 1 and len(f) >= {"ring": 4, "end": 4, "talk": 5, "open": 5}.get(f[1], 99) and f[-1].isdigit():
        return "|".join(f[:-1])
    return l


HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from corner_pad import Pad   # noqa: E402

CALLER_IP, WP_IP = "10.99.0.163", "10.99.0.2"


# ---------------------------------------------------------------- the wired ports (px_wire)
def wire():
    from corner_wire import Port, Flow, setup_msg, wp_connect, wp_info, release, car_msg, arp_req, SRV_IP, FIN, ACK
    srv, wp = Port("srv0"), Port("wp0")
    hop = srv.mac
    calls = {}
    port = [21000]
    carp = [31000]
    for line in sys.stdin:
        c = line.split()
        if not c:
            continue
        if c[0] == "elev":   # the wallpad's elevator request, then the frames that tell the ports apart
            Flow(wp, hop, wp.mac, WP_IP, SRV_IP, 50222, 7020).send(bytes.fromhex("2f01e005120a120101000000ff"))
            time.sleep(0.3)
            wp.send(arp_req(wp.mac, WP_IP, SRV_IP))
            srv.send(arp_req(srv.mac, SRV_IP, WP_IP))
            time.sleep(0.6)   # the gateway MAC is known once the request's arrival is: then it arrives on wan0 again
            srv.send(arp_req(srv.mac, SRV_IP, WP_IP))
        elif c[0] == "ring":   # ring ID CREF STATION
            port[0] += 1
            cref = int(c[2], 16)
            f = Flow(srv, wp.mac, srv.mac, CALLER_IP, WP_IP, port[0], 1720, seq=100000 * (cref & 0xff) + 7)
            w = Flow(wp, srv.mac, wp.mac, WP_IP, CALLER_IP, 1720, port[0], seq=200000 * (cref & 0xff) + 7)
            calls[c[1]] = (f, w, cref)
            f.send(setup_msg(cref, c[3].encode()))
            print("PORT", c[1], port[0], flush=True)
        elif c[0] == "wanswer":   # the wallpad answers (CONNECT + "CONNECT" information)
            f, w, cref = calls[c[1]]
            w.send(wp_connect(cref))
            w.send(wp_info(cref, "CONNECT"))
        elif c[0] == "end":   # the station releases and both sides close
            f, w, cref = calls[c[1]]
            f.send(release(cref))
            f.send(flags=FIN | ACK)
            w.send(flags=FIN | ACK)
        elif c[0] == "cars":   # cars N FIRST: N arrivals on one connection, plates FIRST, FIRST+1, ...
            carp[0] += 1
            f = Flow(srv, wp.mac, srv.mac, SRV_IP, WP_IP, carp[0], 7001, seq=777000 + carp[0])
            n, first = int(c[1]), int(c[2])
            for i in range(n):
                k = first + i
                f.send(car_msg("%02d%02d" % (k // 60 % 24, k % 60), "%04d" % (k % 10000)))
                time.sleep(0.002)
            f.send(flags=FIN | ACK)
        print("DONE", c[0], flush=True)


# ---------------------------------------------------------------- checker (px_box)
FAILS = []


def ok(c, what):
    print(("PASS " if c else "FAIL ") + what, flush=True)
    if not c:
        FAILS.append(what)


class TPad:
    """a pad whose lines are read by a thread: [(monotonic time, line)]"""

    def __init__(self, bind, rcvbuf=None, read=True, pings=True):
        self.p = Pad(bind=bind, rcvbuf=rcvbuf)
        self.got = []
        self.lock = threading.Lock()
        self.closed = False
        self.pings = pings
        if read:
            threading.Thread(target=self._rd, daemon=True).start()

    def _rd(self):
        while not self.closed:
            try:
                l = self.p.recv(0.5, pings=self.pings)
            except (OSError, ValueError, AssertionError):
                break
            if l is None:
                if self.p.eof:
                    break
                continue
            with self.lock:
                self.got.append((time.monotonic(), nodoorid(l)))
        self.closed = True

    def lines(self, since=0.0):
        with self.lock:
            return [l for t, l in self.got if t >= since]

    def timed(self, since=0.0):
        with self.lock:
            return [(t, l) for t, l in self.got if t >= since]

    def wait(self, pat, since=0.0, t=3.0):
        end = time.monotonic() + t
        while time.monotonic() < end:
            for tt, l in self.timed(since):
                if re.search(pat, l):
                    return l
            time.sleep(0.01)
        return None

    def send(self, text):
        self.p.send(text)

    def close(self):
        self.closed = True
        try:
            self.p.close()
        except OSError:
            pass


class FakeRelay:
    """lancap-relay's control socket (RELAY_CTL): what lancap-events sends, and the answers the test chooses"""

    def __init__(self, d):
        self.path = d + "/relay.ctl"
        self.state = d + "/relay.state"
        try:
            os.unlink(self.path)
        except OSError:
            pass
        self.s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.s.bind(self.path)
        self.mode = "ok"   # ok: TAKEN + ACK | full: TAKEFAIL full | late: TAKEN, the ACK only on ack_now()
        self.rx = []
        self.held = None
        self.peer = b"\0lancap-events-relay"
        threading.Thread(target=self._rd, daemon=True).start()
        self.links(True)

    def links(self, on):
        if on:
            open(self.state, "w").write("CALL_PORT=1720\nCTL=%s\n" % self.path)
        else:
            try:
                os.unlink(self.state)
            except OSError:
                pass

    def ev(self, line):
        self.s.sendto(line.encode(), self.peer)

    def _rd(self):
        while True:
            b, a = self.s.recvfrom(4096)
            m = b.decode(errors="replace").strip()
            self.rx.append((time.monotonic(), m))
            w = m.split()
            if not w:
                continue
            to = a if a else self.peer
            if w[0] == "STATUS":
                for l in ("STATUS script /test/call.conf caller=%s conf=2 ok=1" % CALLER_IP, "STATUS template - none learned",
                          "STATUS call 3 %s:21001 9003 own" % CALLER_IP, "STATUS end"):
                    self.s.sendto(l.encode(), to)
            elif w[0] == "ANSWER" and len(w) == 4:
                k = "%s:%s" % (w[1], w[2])
                if self.mode == "full":
                    self.ev("TAKEFAIL %s full" % k)
                else:
                    self.ev("TAKEN %s" % k)
                    if self.mode == "late":
                        self.held = "ACK %s %s" % (k, w[3])
                    else:
                        self.ev("ACK %s %s" % (k, w[3]))
            elif w[0] == "OPEN" and len(w) == 4:
                self.ev("ACK %s:%s %s" % (w[1], w[2], w[3]))

    def ack_now(self):
        if self.held:
            self.ev(self.held)
            self.held = None

    def got(self, pat, since=0.0):
        return [m for t, m in self.rx if t >= since and re.search(pat, m)]


class Wire:
    def __init__(self):
        self.p = subprocess.Popen(["ip", "netns", "exec", "px_wire", sys.executable, "-u", os.path.abspath(__file__), "wire"],
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)

    def ring(self, cid, cref, station):
        l = self.cmd("ring", cid, cref, station)
        KEYS[cid] = "%s:%s" % (CALLER_IP, l.split()[2])

    def cmd(self, *a):
        self.p.stdin.write(" ".join(map(str, a)) + "\n")
        self.p.stdin.flush()
        out = None
        while True:
            l = self.p.stdout.readline().strip()
            if not l or l.startswith("DONE"):
                return out
            out = l


def check(d):
    cmd = shlex.split(os.environ.get("EVENTS_CMD") or "perl " + os.environ["SBIN"] + "/lancap-events")
    ev = {"p": None, "n": 0}
    clock = d + "/clock"
    open(clock, "w").write("1765000000\n")

    def evlog():
        try:
            return open(d + "/ev.log", errors="replace").read()
        except OSError:
            return ""

    def start(extra=None):
        env = dict(os.environ, LANCAP_TEST_SYNCED="1", LANCAP_TEST_CLOCK=clock)
        env.update(extra or {})
        ev["n"] += 1
        f = open(d + "/ev.log", "a")
        f.write("==== start %d\n" % ev["n"])
        f.flush()
        n0 = evlog().count("ports: apartment")
        ev["p"] = subprocess.Popen(cmd, stdout=f, stderr=subprocess.STDOUT, env=env)
        end = time.monotonic() + 5
        while time.monotonic() < end and evlog().count("ports: apartment") <= n0:
            time.sleep(0.05)
        time.sleep(1.2)

    def stop():
        if ev["p"]:
            ev["p"].send_signal(signal.SIGTERM)
            try:
                ev["p"].wait(5)
            except subprocess.TimeoutExpired:
                ev["p"].kill()
                ev["p"].wait()
        time.sleep(0.3)

    def viewer(addr):
        return subprocess.Popen([sys.executable, "-u", os.path.join(HERE, "corner_pad.py"), "viewer", "--bind", addr],
                                stdout=open(d + "/view-%s.log" % addr, "a"), stderr=subprocess.STDOUT)

    def ctl_status():
        r = subprocess.run(os.environ.get("CTL_CMD", "lancap-ctl").split() + ["status"], capture_output=True, text=True, timeout=5)
        return r.stdout

    def first_lines(p, t=2.0):
        time.sleep(t)
        return p.lines()

    def until(f, t):
        end = time.monotonic() + t
        while time.monotonic() < end:
            if f():
                return True
            time.sleep(0.02)
        return False

    relay = FakeRelay(d)
    w = Wire()
    start()

    # ---------------------------------------------------------------- connect: CAPS, DOOR|idle, STAT
    print("== connect: CAPS right after the first PING, DOOR|idle, STAT", flush=True)
    a = TPad("127.0.0.2")
    va = viewer("127.0.0.2")
    ls = first_lines(a, 1.0)
    ok(len(ls) >= 2 and ls[0] == "PING" and ls[1].startswith("CAPS|1|"), "CAPS right after the first PING (%s)" % ls[:3])
    caps = ls[1].split("|")[2].split(",") if len(ls) > 1 and ls[1].startswith("CAPS|1|") else []
    ok(caps == ["relay", "video", "hist", "stat", "anycall"], "CAPS tokens with the relay and video on (%s)" % caps)
    ok("DOOR|idle" in ls and ls.count("DOOR|idle") == 1, "DOOR|idle once when no call is on")
    st = [l for l in ls if l.startswith("STAT|")]
    ok(len(st) == 1 and re.match(r"^STAT\|\d+\|0\|1$", st[0]), "STAT on connect: wallpad unknown, broker links on (%s)" % st)
    ok(all(len(l.encode()) <= 63 for l in ls), "all lines at most 63 bytes")

    # ---------------------------------------------------------------- the wallpad: STAT follows it
    print("== the wallpad becomes known: STAT is sent again", flush=True)
    t0 = time.monotonic()
    w.cmd("elev")
    ok(a.wait(r"^WALLPAD\|" + re.escape(WP_IP) + "$", t0, 4) is not None, "WALLPAD|%s" % WP_IP)
    s = a.wait(r"^STAT\|\d+\|1\|1$", t0, 3)
    ok(s is not None, "STAT pushed when the wallpad field changed (%s)" % s)
    time.sleep(1.5)
    ok(len([l for l in a.lines(t0) if l.startswith("STAT|")]) == 1, "STAT not repeated while nothing changes (uptime alone)")
    until(lambda: "ports confirmed" in evlog(), 3)
    ok("ports confirmed" in evlog(), "port roles confirmed")

    # ---------------------------------------------------------------- a door call: CALLER, reconnects
    print("== a door call: CALLER after DOOR|ring; a pad that connects during ring and talk", flush=True)
    t0 = time.monotonic()
    w.ring("c1", "0401", "9003")
    ring = a.wait(r"^CALLER\|", t0, 3)
    dl = [l for l in a.lines(t0) if re.match(r"^(RING|DOOR|CALLER)\|", l)]
    ok(dl[:3] == ["RING|1", "DOOR|ring|9003", "CALLER|9003|" + CALLER_IP], "RING, DOOR|ring, CALLER in order (%s)" % dl[:4])
    b = TPad("127.0.0.3")
    ls = first_lines(b, 1.0)
    i = ls.index("DOOR|ring|9003") if "DOOR|ring|9003" in ls else -1
    ok(i > 1 and ls[i + 1:i + 2] == ["CALLER|9003|" + CALLER_IP] and "DOOR|idle" not in ls,
       "connect during ring: DOOR|ring + CALLER, no DOOR|idle (%s)" % ls)
    ok(ls[1].startswith("CAPS|1|") and ls.index("DOOR|ring|9003") > 1, "connect during ring: CAPS first, the call after it")
    b.close()

    # ---------------------------------------------------------------- A: EP line, TAKEFAIL full, answer, open, hang up
    print("== the relay's EP line (number, caller, own) and TAKEFAIL full", flush=True)
    kk = KEYS["c1"]
    t0 = time.monotonic()
    relay.ev("EP %s 9003 %s own" % (kk, CALLER_IP))
    ok(until(lambda: "the broker is the endpoint of the call from %s (number 9003, its own script)" % kk in evlog(), 2),
       "EP with number, caller and own|template logged")
    relay.mode = "full"
    a.send("ANSWER|9003")
    r = a.wait(r"^RES\|ANSWER\|", t0, 3)
    ok(r == "RES|ANSWER|FAIL|full", "TAKEFAIL full -> RES|ANSWER|FAIL|full (%s)" % r)
    ok(relay.got(r"^ANSWER %s \d+ \d+$" % re.escape(CALLER_IP), t0), "the relay got ANSWER <caller> <port> <id>")
    time.sleep(0.3)
    relay.mode = "ok"
    t0 = time.monotonic()
    a.send("ANSWER|9003")
    r = a.wait(r"^RES\|ANSWER\|", t0, 3)
    ok(r == "RES|ANSWER|OK", "answered after the full one (%s)" % r)
    c = TPad("127.0.0.4")
    ls = first_lines(c, 1.0)
    ok("DOOR|talk|9003|panel" in ls and "CALLER|9003|" + CALLER_IP in ls and "DOOR|idle" not in ls,
       "connect during talk: DOOR|talk|9003|panel + CALLER (%s)" % [l for l in ls if l.startswith(("DOOR", "CALLER"))])
    c.close()
    t0 = time.monotonic()
    a.send("OPEN")
    r = a.wait(r"^RES\|OPEN\|", t0, 3)
    ok(r == "RES|OPEN|SENT", "OPEN for a door station (index 1) goes to the broker (%s)" % r)

    print("== lancap-ctl status shows the relay's STATUS lines", flush=True)
    t0 = time.monotonic()
    out = ctl_status()
    ok(relay.got(r"^STATUS$", t0), "STATUS sent to the relay")
    rl = [l for l in out.splitlines() if l.startswith("relay status: ")]
    ok(rl == ["relay status: script /test/call.conf caller=%s conf=2 ok=1" % CALLER_IP, "relay status: template - none learned",
              "relay status: call 3 %s:21001 9003 own" % CALLER_IP], "relay status lines (%s)" % rl)
    ok("lancap-events up" in out, "the status itself is still there")

    t0 = time.monotonic()
    a.send("HANGUP")
    ok(until(lambda: relay.got(r"^BYE ", t0), 3), "HANGUP: BYE to the relay")
    relay.ev("END %s bye" % kk)
    w.cmd("end", "c1")
    ok(a.wait(r"^DOOR\|end\|9003$", t0, 4) is not None, "DOOR|end")
    time.sleep(1.2)

    # ---------------------------------------------------------------- any caller
    print("== a caller without a door entry (station 8801)", flush=True)
    t0 = time.monotonic()
    w.ring("c2", "0402", "8801")
    ok(a.wait(r"^CALLER\|8801\|" + re.escape(CALLER_IP) + "$", t0, 3) is not None, "DOOR|ring|8801 + CALLER")
    ok(not any(l.startswith("RING|") for l in a.lines(t0)), "no RING|n for it")
    a.send("ANSWER|8801")
    r = a.wait(r"^RES\|ANSWER\|", t0, 3)
    ok(r == "RES|ANSWER|FAIL|station", "without the broker as the endpoint: FAIL|station (%s)" % r)
    t1 = time.monotonic()
    a.send("ANSWER|?")
    r = a.wait(r"^RES\|ANSWER\|", t1, 3)
    ok(r == "RES|ANSWER|FAIL|nocall", "ANSWER|? refused (%s)" % r)
    relay.ev("EP %s - %s template" % (KEYS["c2"], CALLER_IP))
    ok(until(lambda: "(number -, through a template)" in evlog(), 2), "EP without a number, template")
    t1 = time.monotonic()
    a.send("ANSWER|8801")
    r = a.wait(r"^RES\|ANSWER\|", t1, 3)
    ok(r == "RES|ANSWER|OK", "with the broker as the endpoint: answered (%s)" % r)
    t1 = time.monotonic()
    a.send("OPEN")
    r = a.wait(r"^RES\|OPEN\|", t1, 3)
    ok(r == "RES|OPEN|DENY|station", "OPEN refused for a caller that is no door (%s)" % r)
    ok(not relay.got(r"^OPEN ", t1), "nothing sent to the relay for that OPEN")
    t1 = time.monotonic()
    a.send("HANGUP")
    ok(until(lambda: relay.got(r"^BYE ", t1), 3), "HANGUP of that call: BYE to the relay")
    relay.ev("END %s bye" % KEYS["c2"])
    w.cmd("end", "c2")
    ok(a.wait(r"^DOOR\|end\|8801$", t0, 4) is not None, "DOOR|end|8801")
    time.sleep(1.2)

    # ---------------------------------------------------------------- B6: the end overtakes the broker's ACK
    print("== B6: the station ends after TAKEN, before the broker's ACK", flush=True)
    t0 = time.monotonic()
    w.ring("c3", "0403", "9003")
    ok(a.wait(r"^DOOR\|ring\|9003$", t0, 3) is not None, "rings")
    relay.ev("EP %s 9003 %s own" % (KEYS["c3"], CALLER_IP))
    time.sleep(0.3)
    relay.mode = "late"
    a.send("ANSWER|9003")
    ok(until(lambda: evlog().count("door: talk by the panel (station 9003)") >= 2, 3), "TAKEN: talk by the panel (log)")
    ok(until(lambda: relay.held is not None, 3), "the broker answered, its ACK is held")
    w.cmd("end", "c3")
    ok(a.wait(r"^DOOR\|end\|9003$", t0, 4) is not None, "the station ended: DOOR|end")
    time.sleep(0.3)
    relay.ack_now()
    relay.ev("END %s fin" % KEYS["c3"])
    time.sleep(1.0)
    res = [l for l in a.lines(t0) if l.startswith("RES|ANSWER|")]
    ok(res == ["RES|ANSWER|FAIL|over"], "exactly one answer, FAIL|over (%s)" % res)
    ls = a.lines(t0)
    ok("RES|ANSWER|OK" not in ls, "never OK after DOOR|end")
    relay.mode = "ok"
    time.sleep(1.0)

    # ---------------------------------------------------------------- B6 the other way: the relay's END first
    print("== B6: the relay's END before its ACK (the capture has not seen the end yet)", flush=True)
    t0 = time.monotonic()
    w.ring("c4", "0404", "9003")
    ok(a.wait(r"^DOOR\|ring\|9003$", t0, 3) is not None, "rings")
    relay.ev("EP %s 9003 %s own" % (KEYS["c4"], CALLER_IP))
    time.sleep(0.3)
    relay.mode = "late"
    a.send("ANSWER|9003")
    ok(until(lambda: relay.held is not None, 3), "the broker answered, its ACK is held")
    time.sleep(0.2)
    relay.ev("END %s fin" % KEYS["c4"])
    ok(a.wait(r"^DOOR\|end\|9003$", t0, 3) is not None, "DOOR|end on the relay's END")
    relay.ack_now()
    w.cmd("end", "c4")
    time.sleep(1.0)
    res = [l for l in a.lines(t0) if l.startswith("RES|ANSWER|")]
    ok(res == ["RES|ANSWER|FAIL|over"], "exactly one answer, FAIL|over (%s)" % res)
    relay.mode = "ok"
    time.sleep(1.0)

    # ---------------------------------------------------------------- a missed call, cars
    print("== a missed call and car arrivals", flush=True)
    open(clock, "w").write("1765000500\n")
    t0 = time.monotonic()
    w.ring("c5", "0405", "9003")
    ok(a.wait(r"^DOOR\|ring\|9003$", t0, 3) is not None, "rings")
    time.sleep(0.3)
    w.cmd("end", "c5")
    ok(a.wait(r"^DOOR\|end\|9003$", t0, 3) is not None, "ends unanswered")
    w.cmd("cars", 2, 100)
    ok(until(lambda: len([l for l in a.lines(t0) if l.startswith("CAR|")]) >= 2, 3), "two car arrivals")

    # ---------------------------------------------------------------- HIST
    print("== HIST", flush=True)
    t0 = time.monotonic()
    a.send("HIST|0")
    ok(a.wait(r"^HIST\|END\|", t0, 3) is not None, "HIST|END")
    h = [l for l in a.lines(t0) if l.startswith("HIST|")]
    want = ["HIST|V|1765000000|9003|open|panel|%s|1f" % CALLER_IP, "HIST|V|1765000000|8801|talk|panel|%s|office" % CALLER_IP,
            "HIST|V|1765000000|9003|talk|panel|%s|1f" % CALLER_IP, "HIST|V|1765000000|9003|talk|panel|%s|1f" % CALLER_IP,
            "HIST|V|1765000500|9003|miss|-|%s|1f" % CALLER_IP, "HIST|C|1765000500|in|0100", "HIST|C|1765000500|in|0101",
            "HIST|END|7"]
    ok(h == want, "visits and cars, oldest first, 8 fields per visit (the kind last):\n      %s" % "\n      ".join(h))
    t0 = time.monotonic()
    a.send("HIST|1765000400")
    a.wait(r"^HIST\|END\|", t0, 3)
    h = [l for l in a.lines(t0) if l.startswith("HIST|")]
    ok(h == want[4:7] + ["HIST|END|3"], "HIST|<since>: only the newer ones (%s)" % h)
    t0 = time.monotonic()
    a.send("HIST|1999999999")
    a.wait(r"^HIST\|END\|", t0, 3)
    ok([l for l in a.lines(t0) if l.startswith("HIST|")] == ["HIST|END|0"], "HIST|<future>: HIST|END|0")
    t0 = time.monotonic()
    b = TPad("127.0.0.5")
    time.sleep(0.5)
    a.send("HIST|0")
    a.wait(r"^HIST\|END\|", t0, 3)
    time.sleep(0.3)
    ok(not any(l.startswith("HIST|") for l in b.lines(t0)), "the reply goes only to the pad that asked")
    b.close()

    # ---------------------------------------------------------------- broker links off: STAT
    print("== broker links off: STAT", flush=True)
    t0 = time.monotonic()
    relay.links(False)
    s = a.wait(r"^STAT\|\d+\|1\|0$", t0, 3)
    ok(s is not None, "STAT pushed when the broker field changed (%s)" % s)
    relay.links(True)
    ok(a.wait(r"^STAT\|\d+\|1\|1$", t0, 3) is not None, "and back")

    # ---------------------------------------------------------------- restart: the history stays; unsynced clock
    print("== restart: the history is kept; a call while the clock is not synchronised", flush=True)
    a.close()
    stop()
    ok(os.path.exists(d + "/history.conf"), "history file written at exit")
    start({"LANCAP_TEST_SYNCED": "0"})
    a = TPad("127.0.0.2")
    time.sleep(1.0)
    t0 = time.monotonic()
    w.cmd("elev")
    a.wait(r"^WALLPAD\|", t0, 4)
    until(lambda: evlog().count("ports confirmed") >= 2, 3)
    t0 = time.monotonic()
    w.ring("c6", "0406", "9003")
    ok(a.wait(r"^DOOR\|ring\|9003$", t0, 3) is not None, "rings")
    w.cmd("end", "c6")
    ok(a.wait(r"^DOOR\|end\|9003$", t0, 3) is not None, "ends")
    t0 = time.monotonic()
    a.send("HIST|0")
    a.wait(r"^HIST\|END\|", t0, 3)
    h = [l for l in a.lines(t0) if l.startswith("HIST|")]
    ok(h[:7] == want[:7] and h[7:] == ["HIST|V|0|9003|miss|-|%s|1f" % CALLER_IP, "HIST|END|8"],
       "after restart: the 7 kept + the new one with epoch 0 (%s)" % h[5:])
    t0 = time.monotonic()
    a.send("HIST|1")
    a.wait(r"^HIST\|END\|", t0, 3)
    h = [l for l in a.lines(t0) if l.startswith("HIST|")]
    ok(h == want[:7] + ["HIST|END|7"], "since > 0: no epoch-0 entries (%s)" % h[-2:])

    # ---------------------------------------------------------------- 200 entries, paced reply, another pad's ring
    print("== 200 entries: the oldest go; a slow pad gets all 201 lines while another pad's ring is not held up", flush=True)
    w.cmd("cars", 200, 1000)
    ok(until(lambda: len([l for l in a.lines(t0) if l.startswith("CAR|")]) >= 200, 10),
       "200 car arrivals (%d)" % len([l for l in a.lines(t0) if l.startswith("CAR|")]))
    a.close()
    slow = TPad("127.0.0.6", rcvbuf=2048, read=False)
    fast = TPad("127.0.0.7")
    time.sleep(1.0)
    t0 = time.monotonic()
    slow.send("HIST|0")
    time.sleep(0.3)
    w.ring("c7", "0407", "9003")
    tr = time.monotonic()
    got = fast.wait(r"^DOOR\|ring\|9003$", t0, 3)
    tt = [t for t, l in fast.timed(t0) if l == "DOOR|ring|9003"]
    ok(got is not None and tt and tt[0] - tr < 1.0, "the other pad rings within 1 s (%.2f s)" % ((tt[0] - tr) if tt else -1))
    # the slow pad reads now, a few lines at a time
    hl = []
    end = time.monotonic() + 30
    while time.monotonic() < end:
        l = slow.p.recv(2.0)
        if l is None:
            break
        if l.startswith("HIST|"):
            hl.append(l)
            if l.startswith("HIST|END|"):
                break
        time.sleep(0.005)
    ok(len(hl) == 201 and hl[-1] == "HIST|END|200", "slow pad: 200 entries + HIST|END|200 (%d, %s)" % (len(hl), hl[-1:]))
    ok(hl[:1] == ["HIST|C|0|in|1000"], "the 8 oldest went: it starts with the first of the 200 cars (%s)" % hl[:1])
    ok("not reading" not in evlog(), "the slow pad was not dropped for it")
    w.cmd("end", "c7")
    slow.close()
    fast.close()

    # ---------------------------------------------------------------- CAPS without relay and video; an old pad
    print("== CAPS with the relay and video off", flush=True)
    stop()
    relay.links(False)
    start({"LANCAP_CONF": d + "/lancap-min.conf"})
    p = TPad("127.0.0.2")
    ls = first_lines(p, 1.0)
    ok(len(ls) > 1 and ls[1] == "CAPS|1|hist,stat", "CAPS|1|hist,stat (%s)" % ls[1:2])
    st = [l for l in ls if l.startswith("STAT|")]
    ok(len(st) == 1 and st[0].endswith("|-"), "STAT broker '-' without broker links (%s)" % st)
    p.close()
    stop()
    va.kill()
    print("ALL PASSED" if not FAILS else "SOME FAILED: %d" % len(FAILS), flush=True)
    return 0 if not FAILS else 1


KEYS = {}

if __name__ == "__main__":
    if sys.argv[1] == "wire":
        wire()
    else:
        sys.exit(check(sys.argv[2]))
