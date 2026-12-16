"""The RS485 bus on a serial port (events/rs485.c, rsbus.c) for scripts/test-rs485-netns.sh.

The serial port is a pty: the test holds the master and plays the bus on it (the wallpad's polls, the devices' replies,
a free moment after a scan), lancap-events opens the slave through the link RSBUS_DEV names. Checked: the status line
(down / quiet / up), packet pairs to a subscribed pad only, no repeats inside RSBUS_REFRESH but a change at once, the
clock push and intercom events, bytes that fit no packet, a command sent in the free moment and confirmed, its pair to
the other subscribed pad, a module that echoes, commands that are not on the list, five tries without a reply, the
same thing asked twice, RSBUS_TX=0, RSBUS=0, the port going away and coming back, lancap-ctl status.

  py rs485_check.py DIR        (namespace with lancap-events' ports; starts lancap-events (EVENTS_CMD) itself)

Test values only (made-up temperatures, the test PANEL_KEY)."""
import os, re, select, shlex, signal, subprocess, sys, threading, time, tty

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from padx_check import TPad   # noqa: E402

FAILS = []


def ok(c, what):
    print(("PASS " if c else "FAIL ") + what, flush=True)
    if not c:
        FAILS.append(what)


def pkt(*b):
    x = 0
    for v in b:
        x ^= v
    return bytes(b) + bytes([x & 0x7f])


class Bus:
    """the wallpad and its devices on the pty's master side"""

    def __init__(self, link):
        self.link = link
        self.m = self.s = None
        self.stop = False
        self.heat = {1: [1, 24, 22], 2: [0, 20, 21], 3: [1, 23, 23], 4: [1, 27, 25]}   # on, set, current
        self.reply = True      # devices confirm commands
        self.echo = False      # the module gives our own bytes back
        self.extra = []        # packets to put on the bus once (events)
        self.raw = []          # raw bytes to put on the bus once
        self.cmds = []         # (time, bytes, slot open, seconds since the last byte of the bus)
        self.slot = False
        self.last_w = 0.0
        self.lock = threading.Lock()
        self.th = None
        self.wallpad = True    # False: the wallpad is off, only the devices answer (stand-in)

    def open(self):
        self.m, self.s = os.openpty()
        tty.setraw(self.s)
        try:
            os.unlink(self.link)
        except OSError:
            pass
        os.symlink(os.ttyname(self.s), self.link)
        self.stop = False
        self.th = threading.Thread(target=self.run, daemon=True)
        self.th.start()

    def close(self):
        self.stop = True
        if self.th:
            self.th.join(3)
        for f in (self.m, self.s):
            try:
                os.close(f)
            except OSError:
                pass
        try:
            os.unlink(self.link)
        except OSError:
            pass

    def w(self, b, slot=False):
        os.write(self.m, b)
        self.last_w = time.monotonic()
        self.slot = slot

    def listen(self, t):
        end = time.monotonic() + t
        while time.monotonic() < end and not self.stop:
            r, _, _ = select.select([self.m], [], [], max(0.0, min(0.01, end - time.monotonic())))
            if not r:
                continue
            try:
                d = os.read(self.m, 64)
            except OSError:
                return
            now = time.monotonic()
            time.sleep(0.012)   # the rest of the packet (it is written in one piece)
            while select.select([self.m], [], [], 0)[0]:
                d += os.read(self.m, 64)
            with self.lock:
                self.cmds.append((now, d, self.slot, now - self.last_w))
            self.slot = False
            if self.echo:
                self.w(d)
            if self.reply:
                time.sleep(0.01)
                self.answer(d)

    def answer(self, d):
        if len(d) == 8 and d[0] == 0xae and d[1] in (0x7d, 0x7f) and d[2] in self.heat:
            h = self.heat[d[2]]
            if d[1] == 0x7d:
                h[0] = d[3]
            else:
                h[1] = d[3]
            self.w(pkt(0xb0, d[1], d[2], h[0], h[1], h[2], 0xff))
        elif d[:3] == bytes([0xab, 0x78, 0x00]):
            self.w(pkt(0xb0, 0x78, 0x01))
        elif len(d) == 6 and d[0] == 0xc2 and d[1] == 0x4f:
            self.w(pkt(0xb0, 0x4f, d[2], 0x00, 0x00))
        elif len(d) == 8 and d[0] == 0xae and d[1] == 0x7c and d[2] in self.heat:   # the stand-in's poll
            h = self.heat[d[2]]
            self.w(pkt(0xb0, 0x7c, d[2], h[0], h[1], h[2], 0xff))
        elif d == pkt(0xab, 0x41, 0x00):
            self.w(pkt(0xb0, 0x41, 0x01))

    def run(self):
        while not self.stop:
            if not self.wallpad:
                with self.lock:
                    extra, self.extra = self.extra, []
                for e in extra:
                    self.w(e)
                self.listen(0.05)
                continue
            for g in (1, 2, 3, 4):
                h = self.heat[g]
                self.w(pkt(0xae, 0x7c, g, 0, 0, 0, 0))
                time.sleep(0.01)
                self.w(pkt(0xb0, 0x7c, g, h[0], h[1], h[2], 0xff))
                self.listen(0.02)
            self.w(pkt(0xab, 0x41, 0x00))
            time.sleep(0.01)
            self.w(pkt(0xb0, 0x41, 0x01))
            self.listen(0.02)
            with self.lock:
                extra, self.extra = self.extra, []
                raw, self.raw = self.raw, []
            for e in extra:
                self.w(e)
                self.listen(0.1)   # the line is quiet after it: the packet ends there
            for e in raw:
                self.w(e)
                self.listen(0.05)
            self.w(pkt(0xa3, 0x5a, 0x00))   # scans for intercoms that are not there (a real bus has them 30-40 ms apart)
            self.listen(0.04)
            self.w(pkt(0xae, 0x5a, 0x00))   # a heating scan: not a free moment
            self.listen(0.06)
            self.w(pkt(0xac, 0x5a, 0x00), slot=True)   # the light controller does not answer: the bus is free
            self.listen(0.3)   # the pause between two rounds: the only quiet of 100 ms

    def taken(self):
        with self.lock:
            return list(self.cmds)


def check(d):
    cmd = shlex.split(os.environ["EVENTS_CMD"])
    ev = {"p": None}
    link = d + "/rs485"

    def evlog():
        try:
            return open(d + "/ev.log", errors="replace").read()
        except OSError:
            return ""

    def start(conf):
        env = dict(os.environ, LANCAP_CONF=d + "/" + conf, LANCAP_TEST_SYNCED="1")
        f = open(d + "/ev.log", "a")
        f.write("==== start %s\n" % conf)
        f.flush()
        n0 = evlog().count("ports: apartment")
        ev["p"] = subprocess.Popen(cmd, stdout=f, stderr=subprocess.STDOUT, env=env)
        end = time.monotonic() + 5
        while time.monotonic() < end and evlog().count("ports: apartment") <= n0:
            time.sleep(0.05)
        time.sleep(1.0)

    def stop():
        if ev["p"]:
            ev["p"].send_signal(signal.SIGTERM)
            try:
                ev["p"].wait(5)
            except subprocess.TimeoutExpired:
                ev["p"].kill()
                ev["p"].wait()
        time.sleep(0.3)

    def ctl_status():
        r = subprocess.run(os.environ.get("CTL_CMD", "lancap-ctl").split() + ["status"], capture_output=True, text=True, timeout=5)
        return r.stdout

    def rs(p, since=0.0):
        return [l for l in p.lines(since) if l.startswith("RS|")]

    bus = Bus(link)

    print("== 1. no port yet: down; then the port appears", flush=True)
    start("lancap.conf")
    a, b, c = TPad("127.0.0.2"), TPad("127.0.0.3"), TPad("127.0.0.4")
    time.sleep(0.5)
    ok(not rs(a) and not rs(b), "nothing about the bus to a pad that did not ask")
    caps = a.wait(r"^CAPS\|", 0, 3) or ""
    ok(caps.startswith("CAPS|1|") and "rs" in caps[7:].split(",") and len(caps) <= 63, "no port yet: CAPS names rs all the same (%s)" % caps)
    a.send("RS|SUB|1")
    ok(a.wait(r"^RS\|S\|down\|0\|0\|1$", 0, 3) is not None, "RS|S|down|0|0|1 (%s)" % rs(a))
    t0 = time.monotonic()
    a.send("RS|C|1|ab7800")
    ok(a.wait(r"^RS\|R\|1\|fail\|down$", t0, 3) is not None, "a command without a port: fail|down (%s)" % rs(a, t0))
    bus.open()
    t0 = time.monotonic()
    ok(a.wait(r"^RS\|S\|up\|", t0, 9) is not None, "the port is opened within 5 s and the bus is up (%s)" % rs(a, t0)[:3])
    ok("rs485: " + link + " open, 9600 baud 8E1, commands are sent" in evlog(), "the log names the port and its settings")

    print("== 2. packet pairs", flush=True)
    time.sleep(2.5)
    P = [l for l in rs(a, t0) if l.startswith("RS|P|")]
    want1 = "RS|P|%s|%s" % (pkt(0xae, 0x7c, 1, 0, 0, 0, 0).hex(), pkt(0xb0, 0x7c, 1, 1, 24, 22, 0xff).hex())
    ok(want1 in P, "the heating pair of group 1, both packets whole (%s)" % want1)
    ok(all(len(l) <= 63 for l in rs(a)), "every line 63 bytes at most")
    gas = "RS|P|%s|%s" % (pkt(0xab, 0x41, 0).hex(), pkt(0xb0, 0x41, 1).hex())
    ok(gas in P, "the gas pair")
    ok(not any("5a00" in l for l in P), "a scan nobody answers is not sent")
    ok(not [l for l in rs(b)] and not [l for l in rs(c)], "the other pads still get nothing")
    n1 = P.count(want1)
    ok(1 <= n1 <= 2, "the same pair again only after RSBUS_REFRESH (2 s): %d in 2.5 s of about 8 polls" % n1)
    t1 = time.monotonic()
    bus.heat[1][2] = 23   # the room got warmer
    new1 = "RS|P|%s|%s" % (pkt(0xae, 0x7c, 1, 0, 0, 0, 0).hex(), pkt(0xb0, 0x7c, 1, 1, 24, 23, 0xff).hex())
    l = a.wait("^" + re.escape(new1) + "$", t1, 2)
    ok(l is not None, "a changed reply goes out at once")
    d2 = TPad("127.0.0.5")
    caps = d2.wait(r"^CAPS[|]", 0, 3) or ""
    ok("rs" in caps[7:].split(",") and len(caps) <= 63, "a pad that connects while the port is open: CAPS names rs (%s)" % caps)
    d2.close()
    b.send("RS|SUB|1")
    t2 = time.monotonic()
    time.sleep(0.4)
    got = rs(b, t2)
    ok(got[:1] and got[0].startswith("RS|S|up|") and new1 in got and gas in got, "a new subscriber gets the status and every pair known (%d lines)" % len(got))

    print("== 3. events, the clock, bytes that fit nothing", flush=True)
    t3 = time.monotonic()
    bell = pkt(0xa1, 0x32, 0x00)
    clock = bytes([0xcc, 0x01, 0x16, 26, 12, 10, 14, 5, 9, 1] + [0] * 12)
    clock = clock + bytes([__import__("functools").reduce(lambda x, y: x ^ y, clock) & 0x7f])
    with bus.lock:
        bus.extra += [bell, clock, pkt(0xa2, 0x3e, 0x00)]
        bus.raw += [bytes([0x11, 0x22, 0x33]), bytes([0xae, 0x7c, 0x01, 0x00, 0x00, 0x00, 0x00, 0x55])]   # low bytes; a wrong checksum
    ok(a.wait("^RS\\|P\\|%s\\|-$" % bell.hex(), t3, 3) is not None, "an intercom bell: the packet with '-' for no reply")
    ok(a.wait("^RS\\|P\\|%s\\|-$" % clock.hex(), t3, 3) is not None and len("RS|P|%s|-" % clock.hex()) <= 63, "the 23-byte clock push fits a line")
    ok(a.wait("^RS\\|P\\|%s\\|-$" % pkt(0xa2, 0x3e, 0x00).hex(), t3, 3) is not None, "bell off")
    t3b = time.monotonic()
    with bus.lock:
        bus.extra += [bell, bell]
    time.sleep(2.5)
    nb = rs(a, t3b).count("RS|P|%s|-" % bell.hex())
    ok(nb == 2, "the same event twice on the bus: twice to the pad, and not again by the refresh (%d)" % nb)
    a.send("RS|SUB|1")
    t4 = time.monotonic()
    s = a.wait(r"^RS\|S\|up\|\d+\|\d+\|1$", t4, 2) or ""
    bad = int(s.split("|")[4]) if s else -1
    ok(bad >= 3, "bytes that fit no packet are counted (%s)" % s)
    time.sleep(0.3)
    ok(not [l for l in rs(a, t4) if l.endswith("|-")], "the answer to RS|SUB holds no events")
    ok(want1.split("|")[2] + "|" + pkt(0xb0, 0x7c, 1, 1, 24, 23, 0xff).hex() in "".join(rs(a, t4)), "and the bus is read on after them")

    print("== 4. a command", flush=True)
    n0 = len(bus.taken())
    t5 = time.monotonic()
    a.send("RS|C|7|ae7f041a000000")   # room 4: 26 degrees
    r = a.wait(r"^RS\|R\|7\|", t5, 5) or ""
    wantr = pkt(0xb0, 0x7f, 4, 1, 26, 25, 0xff).hex()
    ok(r == "RS|R|7|ok|" + wantr, "RS|R|7|ok|<the device's reply> (%s)" % r)
    T = bus.taken()[n0:]
    ok(len(T) == 1 and T[0][1] == pkt(0xae, 0x7f, 4, 26, 0, 0, 0), "on the bus once, with its checksum (%s)" % [x[1].hex() for x in T])
    ok(bool(T) and T[0][2] and T[0][3] >= 0.100, "sent in the pause between two rounds, %.0f ms after the bus went quiet" % (T[0][3] * 1000 if T else -1))
    pair = "RS|P|%s|%s" % (pkt(0xae, 0x7f, 4, 26, 0, 0, 0).hex(), wantr)
    ok(b.wait("^" + re.escape(pair) + "$", t5, 2) is not None, "the other subscribed pad sees the command and its reply")
    ok(not rs(c), "a pad that did not subscribe: nothing")
    newp = "RS|P|%s|%s" % (pkt(0xae, 0x7c, 4, 0, 0, 0, 0).hex(), pkt(0xb0, 0x7c, 4, 1, 26, 25, 0xff).hex())
    ok(b.wait("^" + re.escape(newp) + "$", t5, 3) is not None, "and the next poll shows the new set temperature")

    print("== 5. a module that echoes; commands not on the list", flush=True)
    bus.echo = True
    n0 = len(bus.taken())
    t6 = time.monotonic()
    a.send("RS|C|8|ae7d0200000000")   # room 2 off
    r = a.wait(r"^RS\|R\|8\|", t6, 5) or ""
    ok(r == "RS|R|8|ok|" + pkt(0xb0, 0x7d, 2, 0, 20, 21, 0xff).hex(), "confirmed although our own bytes came back first (%s)" % r)
    ok(len(bus.taken()[n0:]) == 1, "and sent once (%s)" % [(x[1].hex(), x[2], "%.3f" % x[3]) for x in bus.taken()[n0:]])
    bus.echo = False
    n0 = len(bus.taken())
    bad_cmds = {"ad2f00": "an entrance switch packet", "ae7f041f000000": "31 degrees", "ae7f091a000000": "room 9", "ab7801": "gas with another byte",
                "ac7a0001": "all lights on", "a13b00": "an intercom door", "ae7f041a00000049": "with a checksum byte", "zz": "no hex", "ab78": "too short",
                "c24f070000": "fan code 7"}
    t7 = time.monotonic()
    for i, h in enumerate(bad_cmds):
        a.send("RS|C|%d|%s" % (20 + i, h))
    time.sleep(1.0)
    R = [l for l in rs(a, t7) if l.startswith("RS|R|")]
    ok(sorted(R) == sorted("RS|R|%d|fail|form" % (20 + i) for i in range(len(bad_cmds))), "refused as fail|form: %s (%s)" % (", ".join(bad_cmds.values()), R))
    ok(len(bus.taken()[n0:]) == 0, "and nothing of them on the bus")
    t7 = time.monotonic()
    for l in ("RS|C|x|ab7800", "RS|C|123456789|ab7800", "RS|SUB|2", "RS|X", "RS|C|5"):
        a.send(l)
    time.sleep(0.6)
    ok(not [l for l in rs(a, t7) if l.startswith("RS|R|")] and not a.closed, "lines of no form: no answer, the link stays")

    print("== 6. no confirmation; the same thing twice", flush=True)
    bus.reply = False
    n0 = len(bus.taken())
    t8 = time.monotonic()
    a.send("RS|C|30|ab7800")
    r = a.wait(r"^RS\|R\|30\|", t8, 14) or ""
    ok(r == "RS|R|30|fail|noreply", "no reply: fail|noreply (%s) after %.1f s" % (r, time.monotonic() - t8))
    T = bus.taken()[n0:]
    ok(len(T) == 5 and all(x[1] == pkt(0xab, 0x78, 0) for x in T) and all(x[2] for x in T), "sent 5 times, each in the pause between two rounds (%d)" % len(T))
    gaps = [T[i + 1][0] - T[i][0] for i in range(len(T) - 1)]
    ok(all(g >= 1.45 for g in gaps), "1.5 s between the tries (%s)" % ["%.2f" % g for g in gaps])
    bus.reply = True
    n0 = len(bus.taken())
    t9 = time.monotonic()
    a.send("RS|C|40|c24f050000")       # fan on: goes out
    a.send("RS|C|41|ae7f0314000000")   # room 3 to 20: waits
    a.send("RS|C|42|ae7f0315000000")   # room 3 to 21: replaces 41
    b.send("RS|C|43|ae7f0316000000")   # another pad, room 3 to 22: its own
    ok(a.wait(r"^RS\|R\|41\|fail\|replaced$", t9, 2) is not None, "a newer command for the same thing replaces the waiting one")
    ok(a.wait(r"^RS\|R\|40\|ok\|", t9, 4) is not None and a.wait(r"^RS\|R\|42\|ok\|", t9, 8) is not None and b.wait(r"^RS\|R\|43\|ok\|", t9, 8) is not None,
       "the others are sent one after the other and confirmed")
    T = bus.taken()[n0:]
    ok([x[1][:4].hex() for x in T] == ["c24f0500", "ae7f0315", "ae7f0316"], "in order, one at a time (%s)" % [x[1].hex() for x in T])
    ok(len(T) == 3 and T[2][0] - T[1][0] >= 1.0, "the same room at most once a second (%.2f s apart)" % (T[2][0] - T[1][0] if len(T) == 3 else -1))
    # a confirmed command's pair went out once and is not part of what a later RS|SUB gets
    time.sleep(0.3)
    tz = time.monotonic()
    c.send("RS|SUB|1")
    time.sleep(1.0)
    ok(not [l for l in rs(c, tz) if l.startswith("RS|P|ae7f") or l.startswith("RS|P|c24f")], "RS|SUB does not replay a command's answer (%s)" % [l for l in rs(c, tz) if l[5:9] in ("ae7f", "c24f")])
    c.send("RS|SUB|0")
    # a pad that goes away with a command still waiting: that command is not sent any more
    g = TPad("127.0.0.6")
    g.wait(r"^CAPS[|]", 0, 3)
    time.sleep(1.2)
    n0 = len(bus.taken())
    a.send("RS|C|50|ae7f0417000000")   # room 4 to 23: goes out
    time.sleep(0.05)
    g.send("RS|C|51|ae7f0418000000")   # room 4 to 24 from the other pad: waits its second
    time.sleep(0.2)
    g.close()
    time.sleep(2.5)
    T = bus.taken()[n0:]
    ok([x[1][:4].hex() for x in T] == ["ae7f0417"], "a waiting command of a pad that left is not sent (%s)" % [x[1].hex() for x in T])
    ok("dropped unsent" in evlog(), "and the log says so")
    st = ctl_status()
    m = re.search(r"^rs485: (.*)$", st, re.M)
    ok(m is not None and "up on " in m.group(1) and "commands on:" in m.group(1) and "confirmed" in m.group(1), "lancap-ctl status: %s" % (m.group(1) if m else st[-200:]))

    print("== 7. the port goes away and comes back", flush=True)
    t10 = time.monotonic()
    bus.close()
    ok(a.wait(r"^RS\|S\|down\|", t10, 5) is not None, "RS|S|down when the port is gone (%s)" % [l for l in rs(a, t10) if "|S|" in l])
    bus = Bus(link)
    bus.open()
    t11 = time.monotonic()
    ok(a.wait(r"^RS\|S\|up\|", t11, 9) is not None, "and up again once it is back")
    t12 = time.monotonic()
    a.send("RS|C|50|ae7d0201000000")
    ok(a.wait(r"^RS\|R\|50\|ok\|", t12, 6) is not None, "a command works again")
    for p in (a, b, c):
        p.close()
    stop()

    print("== 8. RSBUS_TX=0: read only", flush=True)
    start("lancap-ro.conf")
    a = TPad("127.0.0.2")
    a.send("RS|SUB|1")
    t13 = time.monotonic()
    ok(a.wait(r"^RS\|S\|(up|quiet)\|\d+\|\d+\|0$", 0, 4) is not None, "the status says tx 0 (%s)" % [l for l in rs(a) if "|S|" in l][:2])
    ok(a.wait(r"^RS\|P\|ae7c01", t13, 4) is not None, "the bus is still read")
    n0 = len(bus.taken())
    a.send("RS|C|60|ab7800")
    ok(a.wait(r"^RS\|R\|60\|fail\|tx$", t13, 3) is not None, "a command: fail|tx")
    time.sleep(1.0)
    ok(len(bus.taken()[n0:]) == 0, "and nothing is written to the port")
    a.close()
    stop()

    print("== 9. RSBUS=0", flush=True)
    start("lancap-off.conf")
    a = TPad("127.0.0.2")
    n0 = len(bus.taken())
    caps = a.wait(r"^CAPS\|", 0, 3) or ""
    ok(caps.startswith("CAPS|1|") and "rs" not in caps[7:].split(","), "CAPS without rs (%s)" % caps)
    a.send("RS|SUB|1")
    a.send("RS|C|70|ab7800")
    ok(a.wait(r"^RS\|S\|off\|0\|0\|0$", 0, 3) is not None and a.wait(r"^RS\|R\|70\|fail\|off$", 0, 3) is not None, "RS|S|off and fail|off (%s)" % rs(a))
    time.sleep(1.2)
    ok(not [l for l in rs(a) if l.startswith("RS|P|")] and len(bus.taken()[n0:]) == 0, "no packets, nothing written")
    ok("rs485:" not in ctl_status(), "no rs485 line in lancap-ctl status")
    a.close()
    stop()
    bus.close()

    print("== 10. stand-in: the wallpad is off, LANcap polls in its place (user 2026-12-17)", flush=True)
    rf = d + "/round.conf"
    heat = " ".join(pkt(0xae, 0x7c, g, 0, 0, 0, 0).hex() for g in (1, 2, 3, 4))
    open(rf, "w").write("%s\n%s\n%s\n%s\n" % (pkt(0xa3, 0x5a, 0x00).hex(), pkt(0xab, 0x41, 0x00).hex(), heat, pkt(0xac, 0x5a, 0x00).hex())
                        + "%s %s\n" % (pkt(0xae, 0x7f, 4, 26, 0, 0, 0).hex(), pkt(0xad, 0x2f, 0x00).hex()))   # a command, an entrance switch packet
    bus = Bus(link)
    bus.wallpad = False
    bus.open()
    start("lancap-si.conf")
    t20 = time.monotonic()
    ok("left out" in evlog() and "the wallpad's round loaded (4 slots, 7 packets)" in evlog(), "the round file: 4 slots, 7 packets; a command and an entrance switch packet left out")
    a = TPad("127.0.0.2")
    a.send("RS|SUB|1")
    time.sleep(2.5)
    ok(not bus.taken(), "nothing sent while the quiet is shorter than RSBUS_STANDIN_QUIET (5 s)")
    ok(a.wait(r"^RS\|P\|ae7c01", t20, 6) is not None, "then the heating pair of group 1 reaches the pad")
    time.sleep(2.5)
    T = bus.taken()
    seq = [x[1] for x in T]
    ok("polls the bus in its place" in evlog(), "the log says LANcap polls in the wallpad's place")
    okb = all(x in (pkt(0xa3, 0x5a, 0x00), pkt(0xab, 0x41, 0x00), pkt(0xac, 0x5a, 0x00)) or (x[:2] == bytes([0xae, 0x7c]) and len(x) == 8) for x in seq)
    ok(len(seq) >= 8 and okb, "only the round's packets, whole, each on its own (%d: %s)" % (len(seq), [x.hex() for x in seq[:6]]))
    hs = [x[2] for x in seq if x[:2] == bytes([0xae, 0x7c])]
    ok(len(hs) >= 2 and all(hs[i + 1] == hs[i] % 4 + 1 for i in range(len(hs) - 1)), "the heating groups take turns, one a round (%s)" % hs)
    rounds = [x[0] for x in T if x[1] == pkt(0xa3, 0x5a, 0x00)]
    gaps = [rounds[i + 1] - rounds[i] for i in range(len(rounds) - 1)]
    ok(gaps and all(0.55 <= g <= 0.8 for g in gaps), "a round every RSBUS_ROUND_MS (600 ms: %s)" % ["%.2f" % g for g in gaps])
    ok(a.wait("^RS\\|P\\|%s\\|%s$" % (pkt(0xab, 0x41, 0).hex(), pkt(0xb0, 0x41, 1).hex()), t20, 1) is not None, "the gas pair too")
    st = ctl_status()
    ok("stand-in POLLING" in st, "lancap-ctl status: %s" % (re.search(r"stand-in[^\n]*", st).group(0) if "stand-in" in st else st[-160:]))
    n0 = len(bus.taken())
    t21 = time.monotonic()
    a.send("RS|C|90|ae7f0219000000")   # room 2 to 25 while LANcap polls
    r = a.wait(r"^RS\|R\|90\|", t21, 5) or ""
    ok(r == "RS|R|90|ok|" + pkt(0xb0, 0x7f, 2, 0, 25, 21, 0xff).hex(), "a command while LANcap polls: confirmed (%s)" % r)
    C = [x for x in bus.taken()[n0:] if x[1][:2] == bytes([0xae, 0x7f])]
    ok(len(C) == 1 and C[0][3] >= 0.09, "sent once, in the pause of our round (%.0f ms quiet)" % (C[0][3] * 1000 if C else -1))
    print("-- the wallpad comes back", flush=True)
    with bus.lock:
        bus.extra.append(pkt(0xa1, 0x5a, 0x00))
    time.sleep(0.3)
    n0 = len(bus.taken())
    time.sleep(3.0)
    ok(len(bus.taken()[n0:]) == 0 and "stand-in ends (the wallpad speaks again)" in evlog(), "the wallpad's first packet ends it: nothing sent for 3 s (%d)" % len(bus.taken()[n0:]))
    time.sleep(3.5)
    ok(len(bus.taken()[n0:]) > 0 and evlog().count("polls the bus in its place") == 2, "after 5 s of quiet again it polls again")
    print("-- bytes that fit no packet (a wallpad starting up runs into our round)", flush=True)
    with bus.lock:
        bus.extra.append(bytes([0xa1, 0x5a, 0x13, 0x77]))   # a garbled packet
    time.sleep(0.4)
    n0 = len(bus.taken())
    time.sleep(3.0)
    ok("stand-in ends (bytes that fit no packet" in evlog() and len(bus.taken()[n0:]) == 0, "stops, and does not start again before the whole quiet (%d sent in 3 s)" % len(bus.taken()[n0:]))
    time.sleep(3.0)
    ok(len(bus.taken()[n0:]) > 0, "then polls again")
    print("-- the wallpad on, its round learned", flush=True)
    bus.wallpad = True
    os.unlink(rf)
    a.close()
    stop()
    start("lancap-si.conf")
    t23 = time.monotonic()
    ok("not learned yet" in evlog(), "no round file: not learned yet")
    time.sleep(14)
    got = open(rf).read() if os.path.exists(rf) else ""
    lines = [l for l in got.split("\n") if l]
    ok("the wallpad's round learned" in evlog() and len(lines) >= 4, "learned after RSBUS_LEARN_S (8 s) of the wallpad's polling (%s)" % " / ".join(lines))
    ok(bool(lines) and sorted(lines[0].split()) == sorted(pkt(0xae, 0x7c, g, 0, 0, 0, 0).hex() for g in (1, 2, 3, 4)),
       "the heating groups in one slot (%s)" % (lines[0] if lines else ""))
    ok(not [l for l in lines if l[:4] in ("a132", "cc01", "ae7f", "a23e")], "no event, clock or command in it")
    ok(not [x for x in bus.taken() if x[0] > t23], "nothing sent while the wallpad polls")
    stop()
    bus.close()
    log = evlog()
    ok("line too long" not in log, "no line was too long")
    ok(not re.search(r"ERROR: AddressSanitizer|runtime error|LeakSanitizer", log), "no sanitizer report")
    print("%d failed" % len(FAILS), flush=True)
    return 1 if FAILS else 0


def perf(d, secs=20):
    """CPU time and memory of lancap-events with a busy bus and one subscribed pad (not a pass/fail test)"""
    cmd = shlex.split(os.environ["EVENTS_CMD"])
    f = open(d + "/ev.log", "a")
    bus = Bus(d + "/rs485")
    bus.open()
    p = subprocess.Popen(cmd, stdout=f, stderr=subprocess.STDOUT, env=dict(os.environ, LANCAP_TEST_SYNCED="1"))
    time.sleep(2.5)
    a = TPad("127.0.0.2")
    a.send("RS|SUB|1")
    time.sleep(1.0)

    def cpu():
        v = open("/proc/%d/stat" % p.pid).read().rsplit(")", 1)[1].split()
        return (int(v[11]) + int(v[12])) / os.sysconf("SC_CLK_TCK")

    def ctx():
        t = open("/proc/%d/status" % p.pid).read()
        return sum(int(x) for x in re.findall(r"ctxt_switches:\s+(\d+)", t)), int(re.search(r"VmRSS:\s+(\d+)", t).group(1))

    c0, (w0, _), n0, t0 = cpu(), ctx(), len(a.lines()), time.monotonic()
    time.sleep(secs)
    c1, (w1, rss), n1, dt = cpu(), ctx(), len(a.lines()), time.monotonic() - t0
    print("PERF %.1f s: cpu %.2f ms/s, %.0f wake-ups/s, %.1f lines/s to the pad, RSS %d kB" % (dt, (c1 - c0) * 1000 / dt, (w1 - w0) / dt, (n1 - n0) / dt, rss), flush=True)
    a.close()
    p.send_signal(signal.SIGTERM)
    p.wait(5)
    bus.close()
    return 0


if __name__ == "__main__":
    sys.exit(perf(sys.argv[1]) if len(sys.argv) > 2 and sys.argv[2] == "perf" else check(sys.argv[1]))
