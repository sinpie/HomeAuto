"""Pad and viewer clients for the corner-case suites (scripts/test-corner-*-netns.sh), with millisecond timestamps.

Same link protocol as tests/fake_pad.py and tests/fake_viewer.py (header of rootfs/overlay/usr/local/sbin/lancap-events),
written as a library so a checker can drive many links, react to a line at once, stall, or cut a link mid-record.
Test key only (never the real PANEL_KEY).

  py corner_pad.py pad --bind ADDR [--send TEXT@SEC].. [--on REGEX=TEXT].. [--cmdfile PATH] [--stall] [--for SEC]
        prints "<monotonic time> AUTH", "<t> RX <line>", "<t> SENT <line>", "<t> EOF <why>"; --on sends TEXT the moment a
        line matching REGEX arrives (once per rule); --cmdfile: every line appended to PATH (read every 2 ms):
        "TEXT" sends it now, "AT <monotonic time> TEXT" at that time, "ON <regex> TEXT" adds an --on rule
  py corner_pad.py viewer --bind ADDR [--for SEC] [--cut-after-pics N] [--half-up]
        prints "<t> AUTH", "<t> PIC I|P <ts> <len> <sha16>", "<t> TXT <text>" (S/E records), "<t> EOF <why>";
        --cut-after-pics N: after N pictures read only half of the next record header and reset the link (RST);
        --half-up: after the first picture send half of an upstream voice record, then reset the link
  py corner_pad.py check-pads                         the pad-link checker of scripts/test-corner-pads-netns.sh
"""
import hashlib, hmac, os, re, select, socket, struct, sys, threading, time

KEY = bytes.fromhex("00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff")
H = lambda k, d: hmac.new(k, d, hashlib.sha256).digest()


def ks(k, pre, n):
    return b"".join(H(k, pre + struct.pack(">I", b)) for b in range((n + 31) // 32))[:n]


def xor(a, b):
    return bytes(x ^ y for x, y in zip(a, b))


class Refused(Exception):
    pass


class Pad:
    """one authenticated pad link (port 8891)"""

    def __init__(self, bind=None, host="127.0.0.1", port=8891, key=KEY, timeout=5.0, rcvbuf=None):
        self.s = socket.socket()
        if rcvbuf:   # before connect: the window the pad offers stays small
            self.s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, rcvbuf)
        if bind:
            self.s.bind((bind, 0))
        self.s.settimeout(timeout)
        self.s.connect((host, port))
        self.s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.buf = b""
        hello = self._line(timeout)
        if not hello or not hello.startswith(b"HELLO|LANcap|"):
            raise Refused("no HELLO: %r" % hello)
        nl = bytes.fromhex(hello.split(b"|")[2].decode())
        npd = os.urandom(8)
        self.s.sendall(b"AUTH|%s|%s\n" % (npd.hex().encode(), H(key, b"P|" + nl + npd)[:16].hex().encode()))
        ok = self._line(timeout)
        if not ok:
            raise Refused("refused after AUTH")
        if ok.split(b"|")[1].decode() != H(KEY, b"L|" + npd + nl)[:16].hex():
            raise Refused("LANcap MAC wrong")
        self.t_auth = time.monotonic()
        self.kenc, self.kmac = H(key, b"enc|" + nl + npd), H(key, b"mac|" + nl + npd)
        self.tx, self.rx = 0, 0
        self.eof = None

    def _line(self, timeout):
        end = time.monotonic() + timeout
        while b"\n" not in self.buf:
            r, _, _ = select.select([self.s], [], [], max(0, end - time.monotonic()))
            if not r:
                return None
            try:
                d = self.s.recv(65536)
            except OSError as e:
                self.eof = "error %s" % type(e).__name__
                return None
            if not d:
                self.eof = "closed"
                return None
            self.buf += d
        l, self.buf = self.buf.split(b"\n", 1)
        return l

    def frame(self, text, seq=None):
        self.tx += 1
        sq = self.tx if seq is None else seq
        pt = text.encode()
        ct = xor(pt, b"".join(H(self.kenc, b"P" + struct.pack(">II", sq, b)) for b in range((len(pt) + 31) // 32)))
        tag = H(self.kmac, b"P2L|" + struct.pack(">I", sq) + ct)[:16]
        return b"C|%d|%s|%s\n" % (sq, ct.hex().encode(), tag.hex().encode())

    def send(self, text):
        self.s.sendall(self.frame(text))

    def recv(self, timeout=5.0, pings=False):
        """next line (str) or None (timeout / link closed: see .eof)"""
        end = time.monotonic() + timeout
        while True:
            l = self._line(max(0, end - time.monotonic()))
            if l is None:
                return None
            t, s, cth, tag = l.decode().split("|")
            s = int(s)
            ct = bytes.fromhex(cth)
            if not hmac.compare_digest(H(self.kmac, b"L2P|" + struct.pack(">I", s) + ct)[:16].hex(), tag):
                raise AssertionError("bad tag")
            if s != self.rx + 1:
                raise AssertionError("seq gap %d -> %d" % (self.rx, s))
            self.rx = s
            pt = xor(ct, b"".join(H(self.kenc, struct.pack(">II", s, b)) for b in range((len(ct) + 31) // 32))).decode()
            if pt == "PING" and not pings:
                continue
            return pt

    def wait(self, pattern, timeout=5.0):
        """read until a line matches; (line, time) or (None, None)"""
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            l = self.recv(end - time.monotonic())
            if l is None:
                return None, None
            if re.search(pattern, l):
                return l, time.monotonic()
        return None, None

    def lines(self, timeout=0.5):
        out = []
        while True:
            l = self.recv(timeout)
            if l is None:
                return out
            out.append(l)

    def close(self, rst=False):
        if rst:
            self.s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
        self.s.close()


class Viewer:
    """one authenticated video link (port 8893)"""

    def __init__(self, bind=None, host="127.0.0.1", port=8893, key=KEY, timeout=5.0):
        self.s = socket.create_connection((host, port), timeout=timeout, source_address=(bind, 0) if bind else None)
        f = self.s.makefile("rb")
        hello = f.readline().decode().strip()
        if not hello.startswith("HELLO|LANcap|"):
            raise Refused("no HELLO: %r" % hello)
        nl = bytes.fromhex(hello.split("|")[2])
        npd = os.urandom(8)
        self.s.sendall(("AUTH|%s|%s\n" % (npd.hex(), H(key, b"VP|" + nl + npd)[:16].hex())).encode())
        ok = f.readline().decode().strip()
        if not ok:
            raise Refused("refused")
        self.kenc, self.kmac = H(key, b"venc|" + nl + npd), H(key, b"vmac|" + nl + npd)
        self.f = f
        self.last, self.up = 0, 0

    def read_n(self, n):
        b = self.f.read(n)
        if len(b) < n:
            raise EOFError
        return b

    def record(self):
        """(kind, payload) of the next record"""
        ln, s = struct.unpack(">II", self.read_n(8))
        assert 20 <= ln <= 70000, "bad length %d" % ln
        body = self.read_n(ln - 4)
        ct, tag = body[:-16], body[-16:]
        assert hmac.compare_digest(H(self.kmac, b"VID|" + struct.pack(">I", s) + ct)[:16], tag), "BAD TAG"
        assert s == self.last + 1, "seq gap %d -> %d" % (self.last, s)
        self.last = s
        pt = xor(ct, b"".join(H(self.kenc, b"V" + struct.pack(">II", s, b)) for b in range((len(ct) + 31) // 32)))
        return pt[:1].decode(), pt[1:]

    def up_record(self, pt):
        self.up += 1
        s = self.up
        ct = xor(pt, b"".join(H(self.kenc, b"U" + struct.pack(">II", s, b)) for b in range((len(pt) + 31) // 32)))
        return struct.pack(">II", 4 + len(ct) + 16, s) + ct + H(self.kmac, b"VUP|" + struct.pack(">I", s) + ct)[:16]

    def reset(self):
        self.s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
        self.s.close()


OUT_LOCK = threading.Lock()


def out(*a):   # one whole line at a time: the reader, sender and command threads all write here
    with OUT_LOCK:
        print("%.3f" % time.monotonic(), *a, flush=True)


def arg(name, d=None):
    return sys.argv[sys.argv.index(name) + 1] if name in sys.argv else d


def args(name):
    return [sys.argv[i + 1] for i, a in enumerate(sys.argv) if a == name]


def run_pad():
    try:
        p = Pad(bind=arg("--bind"), host=arg("--connect", "127.0.0.1"))
    except (Refused, OSError) as e:
        out("REFUSED", e)
        return
    out("AUTH")
    lock = threading.Lock()

    def send(text):
        with lock:
            try:
                p.send(text)
                out("SENT", text)
            except OSError as e:
                out("SENDFAIL", e)

    items = sorted((float(x.rsplit("@", 1)[1]), x.rsplit("@", 1)[0]) for x in args("--send"))

    def sender():
        t0 = time.monotonic()
        for d, text in items:
            time.sleep(max(0, d - (time.monotonic() - t0)))
            send(text)

    if items:
        threading.Thread(target=sender, daemon=True).start()
    rules = [[re.compile(r.split("=", 1)[0]), r.split("=", 1)[1], False] for r in args("--on")]

    def cmdfile(path):
        done = 0
        while True:
            try:
                ls = open(path).read().split("\n")[:-1]
            except OSError:
                ls = []
            for l in ls[done:]:
                w = l.split(" ", 2)
                if w[0] == "AT" and len(w) == 3:
                    time.sleep(max(0, float(w[1]) - time.monotonic()))
                    send(w[2])
                elif w[0] == "ON" and len(w) == 3:
                    rules.append([re.compile(w[1]), w[2], False])
                elif l.strip():
                    send(l.strip())
            done = len(ls)
            time.sleep(0.002)

    if arg("--cmdfile"):
        threading.Thread(target=cmdfile, args=(arg("--cmdfile"),), daemon=True).start()
    end = time.monotonic() + float(arg("--for", "1e9"))
    if "--stall" in sys.argv:
        p.s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
        out("STALL")
        time.sleep(max(0, end - time.monotonic()))
        return
    while time.monotonic() < end:
        try:
            l = p.recv(min(1.0, max(0.01, end - time.monotonic())))
        except (AssertionError, ValueError) as e:
            out("BAD", e)
            return
        if l is None:
            if p.eof:
                out("EOF", p.eof)
                return
            continue
        out("RX", l)
        for r in rules:
            if not r[2] and r[0].search(l):
                r[2] = True
                send(r[1])


def run_viewer():
    try:
        v = Viewer(bind=arg("--bind"), host=arg("--connect", "127.0.0.1"))
    except (Refused, OSError) as e:
        out("REFUSED", e)
        return
    out("AUTH")
    end = time.monotonic() + float(arg("--for", "1e9"))
    cut = int(arg("--cut-after-pics", "-1"))
    pics = 0
    # no read timeout: a timeout inside the buffered reader would spoil it for good; --for: a timer closes the link
    v.s.settimeout(None)
    if arg("--for"):
        threading.Timer(float(arg("--for")), lambda: v.s.shutdown(socket.SHUT_RDWR)).start()
    while time.monotonic() < end:
        if pics == cut:   # in the middle of the next record: half of its header, then RST
            try:
                v.read_n(4)
            except (EOFError, OSError):
                pass
            out("CUT")
            v.reset()
            return
        try:
            k, p = v.record()
        except socket.timeout:
            continue
        except (EOFError, OSError) as e:
            out("EOF", type(e).__name__)
            return
        if k == "F":
            pics += 1
            ts = struct.unpack(">I", p[1:5])[0]
            out("PIC", "I" if p[0] & 1 else "P", ts, len(p) - 5, hashlib.sha256(p[5:]).hexdigest()[:16])
            if "--half-up" in sys.argv and pics == 1:
                r = v.up_record(b"A" + bytes(24))
                v.s.sendall(r[:len(r) // 2])
                time.sleep(0.05)
                out("HALFUP")
                v.reset()
                return
        elif k == "K":
            pass
        else:
            out("TXT", k + p.decode(errors="replace"))
    out("END", pics)


# ---------------------------------------------------------------- pad-link checker (test-corner-pads-netns.sh)
FAILS = []


def ok(c, what):
    print(("PASS " if c else "FAIL ") + what, flush=True)
    if not c:
        FAILS.append(what)


def evlog():
    try:
        return open(os.environ["EV_LOG"], errors="replace").read()
    except OSError:
        return ""


def until(f, t):
    end = time.monotonic() + t
    while time.monotonic() < end:
        if f():
            return True
        time.sleep(0.02)
    return False


def get_rtt(p, n=5):
    """GET|elev round trips of pad p (seconds): the loop's responsiveness"""
    r = []
    for _ in range(n):
        t = time.monotonic()
        p.send("GET|elev")
        l, t1 = p.wait(r"^ST\|elev\|", 3)
        r.append((t1 or 99) - t)
    return r


def check_pads():
    pmax = int(os.environ.get("PANEL_MAX", "4"))
    print("== baseline: one pad, GET round trips", flush=True)
    a = Pad(bind="127.0.0.2")
    ok(a.t_auth > 0, "pad A authenticated")
    rt = get_rtt(a)
    ok(max(rt) < 0.3, "GET answered within 0.3 s (%s)" % ", ".join("%.3f" % x for x in rt))

    print("== slow reader: a pad that never reads while it asks a lot is dropped, the others are not held up", flush=True)
    s = Pad(bind="127.0.0.3", rcvbuf=2048)
    stop = [False]
    sent = [0]

    def flood():
        try:
            while not stop[0] and sent[0] < 40000:
                s.s.sendall(b"".join(s.frame("GET|elev") for _ in range(50)))
                sent[0] += 50
        except OSError:
            pass

    th = threading.Thread(target=flood, daemon=True)
    t0 = time.monotonic()
    th.start()
    rts = []
    while time.monotonic() - t0 < 8 and "send queue full" not in evlog():
        rts += get_rtt(a, 1)
    dropped = until(lambda: "not reading (send queue full)" in evlog(), 5)
    stop[0] = True
    ok(dropped, "the slow reader was dropped: 'not reading (send queue full)' (%.1f s, %d GETs sent)" % (time.monotonic() - t0, sent[0]))
    ok(rts and max(rts) < 1.0, "pad A's GETs answered meanwhile: %d, slowest %.3f s" % (len(rts), max(rts) if rts else -1))
    rt = get_rtt(a)
    ok(max(rt) < 0.3, "after the drop GET is fast again (%s)" % ", ".join("%.3f" % x for x in rt))
    s.close()

    print("== reconnect storm: 30 new links from one address within about a second", flush=True)
    n0 = evlog().count("replaced by a new connection from the same address")
    links, refused = [], 0
    t0 = time.monotonic()
    for i in range(30):
        try:
            links.append(Pad(bind="127.0.0.4", timeout=3))
        except (Refused, OSError):
            refused += 1
    dt = time.monotonic() - t0
    last = links[-1] if links else None
    rep = evlog().count("replaced by a new connection from the same address") - n0
    ok(last is not None and refused == 0, "all 30 links authenticated in %.2f s (refused %d)" % (dt, refused))
    ok(until(lambda: evlog().count("replaced by a new connection from the same address") - n0 >= 29, 2),
       "29 older links replaced (%d)" % (evlog().count("replaced by a new connection from the same address") - n0))
    def eof(p):
        p.s.settimeout(2)
        try:
            while p.s.recv(65536):
                pass
            return True
        except socket.timeout:
            return False
        except OSError:
            return True
    closed = sum(eof(p) for p in links[:-1])
    ok(closed == len(links) - 1, "the replaced links were closed by LANcap (%d of %d)" % (closed, len(links) - 1))
    last.send("SUB|elev")
    l, _ = last.wait(r"^ST\|elev\|", 2)
    ok(l is not None, "the newest link works (SUB answered)")
    st = os.popen(os.environ.get("CTL", "false") + " status 2>/dev/null").read()
    m = re.search(r"panels (\d+)/(\d+) connected", st)
    ok(m and int(m.group(1)) == 2, "lancap-ctl: 2 panels connected after the storm (%s)" % (m.group(0) if m else st[:80]))
    for p in links:
        p.close()

    print("== more pads than PANEL_MAX=%d" % pmax, flush=True)
    time.sleep(0.5)
    extra = []
    for i in range(pmax - 1):
        extra.append(Pad(bind="127.0.0.%d" % (10 + i)))
    over = []
    for i in range(3):
        try:
            p = Pad(bind="127.0.0.%d" % (20 + i), timeout=2)
            l = p.recv(1.0)
            over.append(("open", l, p.eof))
        except (Refused, OSError) as e:
            over.append(("refused", str(e), None))
    ok(all(o[0] == "refused" or o[2] for o in over), "3 pads over the limit refused or closed at once: %s" % [o[0] for o in over])
    ok(evlog().count("panels connected (PANEL_MAX)") >= 3, "refusals logged (PANEL_MAX)")
    rt = get_rtt(a)
    ok(max(rt) < 0.3, "pad A unaffected (%s)" % ", ".join("%.3f" % x for x in rt))
    extra[0].close()
    time.sleep(0.3)
    try:
        p = Pad(bind="127.0.0.30", timeout=2)
        p.send("GET|elev")
        ok(p.wait(r"^ST\|elev\|", 2)[0] is not None, "after one pad left a new one gets in")
        p.close()
    except (Refused, OSError) as e:
        ok(False, "after one pad left a new one gets in (%s)" % e)
    for p in extra[1:]:
        p.close()

    print("== AUTH timeout: four silent connections, then a real pad", flush=True)
    time.sleep(0.5)
    silent = []
    t0 = time.monotonic()
    for i in range(4):
        c = socket.create_connection(("127.0.0.1", 8891), source_address=("127.0.0.%d" % (40 + i), 0))
        c.settimeout(8)
        silent.append(c)
    hellos = [c.recv(64).startswith(b"HELLO|") for c in silent]
    ok(all(hellos), "four connections got HELLO")
    t1 = time.monotonic()
    t_in = None
    while time.monotonic() - t1 < 9 and t_in is None:   # a real pad tries again (the four hold every pending slot)
        try:
            p = Pad(bind="127.0.0.50", timeout=2)
            t_in = time.monotonic() - t1
            p.close()
        except (Refused, OSError):
            time.sleep(0.25)
    ends = []
    for c in silent:
        try:
            d = c.recv(64)
            ends.append(time.monotonic() - t0 if d == b"" else -1)
        except socket.timeout:
            ends.append(99)
        except OSError:
            ends.append(time.monotonic() - t0)
    ok(all(4.5 <= e <= 7.5 for e in ends), "silent connections closed 5-7 s after connecting (Perl: deadline is whole seconds, checked with \"<\", loop wakes each 1 s) (%s)" % ", ".join("%.1f" % e for e in ends))
    ok(t_in is not None and t_in < 8.0, "a real pad trying again got in %.2f s after the four (slots free after 5-7 s)" % (t_in if t_in is not None else -1))
    ok(evlog().count("no AUTH within 5 s") >= 4, "logged: no AUTH within 5 s")
    for c in silent:
        c.close()

    print("== garbage input", flush=True)
    time.sleep(0.5)
    cases = [
        ("binary before AUTH", None, os.urandom(200) + b"\n"),
        ("AUTH line too long", None, b"AUTH|" + b"a" * 400),
        ("malformed line after AUTH", "auth", b"C|1|zz|00\n"),
        ("wrong tag after AUTH", "auth", None),
        ("line over 300 bytes without newline", "auth", b"C|1|" + b"ab" * 200),
        ("sequence gap", "auth", "gap"),
    ]
    for i, (name, when, data) in enumerate(cases):
        addr = "127.0.0.%d" % (60 + i)
        t = time.monotonic()
        try:
            if when == "auth":
                p = Pad(bind=addr)
                if data is None:
                    f = bytearray(p.frame("GET|elev"))
                    f[-3:-1] = b"00" if f[-3:-1] != b"00" else b"11"
                    p.s.sendall(bytes(f))
                elif data == "gap":
                    p.s.sendall(p.frame("GET|elev", seq=5))
                else:
                    p.s.sendall(data)
                s_ = p.s
            else:
                s_ = socket.create_connection(("127.0.0.1", 8891), source_address=(addr, 0))
                s_.recv(64)
                s_.sendall(data)
            s_.settimeout(3)
            got = b""
            while True:
                d = s_.recv(4096)
                if not d:
                    break
                got += d
            closed = time.monotonic() - t
        except socket.timeout:
            closed = None
        except (OSError, Refused):
            closed = time.monotonic() - t
        ok(closed is not None and closed < 2.0, "%s: link closed (%.2f s)" % (name, closed if closed is not None else -1))
    rt = get_rtt(a)
    ok(max(rt) < 0.3, "pad A unaffected by the garbage (%s)" % ", ".join("%.3f" % x for x in rt))
    a.close()
    print("ALL PASS" if not FAILS else "FAILED: %d" % len(FAILS), flush=True)
    return 1 if FAILS else 0


if __name__ == "__main__":
    if sys.argv[1] == "pad":
        run_pad()
    elif sys.argv[1] == "viewer":
        run_viewer()
    elif sys.argv[1] == "check-pads":
        sys.exit(check_pads())
