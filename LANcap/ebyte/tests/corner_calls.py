"""Lobby call races for scripts/test-corner-calls-netns.sh: lancap-relay as the call's endpoint (INTERCOM_RELAY.md §12)
with lancap-events, pads and viewers (tests/corner_pad.py), the made-up call script of tests/call_ep_check.py.

  py corner_calls.py station | wallpad      roles in their namespaces (stdin commands, stdout lines; several
                                            connections at once, named by a number)
  py corner_calls.py check DIR              the checker (root namespace: starts the roles, pads and viewers itself)

Roles: commands "connect ID" (station) | "listen" (wallpad) | "send ID HEX" | "at T send ID HEX" (at monotonic time T) |
"close ID" | "udp HEX" (wallpad, to the gatekeeper port) | "elev" (wallpad: one elevator request) |
"pics N" (station: N H.263 pictures, 40 ms apart, every 5th intra, logged to $PICS_LOG). Lines out: "PORT ID n",
"ACCEPT ID", "RX ID hex", "FIN ID", "RST ID", "UDP hex", "ELEV ok"."""
import hashlib, os, queue, random, re, select, socket, struct, subprocess, sys, threading, time

def nodoorid(l):   # the call's id at the end of DOOR lines (C lancap-events, WALLPAD_PROXY.md 7.5): checked in test-rec-netns.sh
    f = l.split("|")
    if f[0] == "DOOR" and len(f) > 1 and len(f) >= {"ring": 4, "end": 4, "talk": 5, "open": 5}.get(f[1], 99) and f[-1].isdigit():
        return "|".join(f[:-1])
    return l


sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from call_ep_check import messages, ras_payloads, REF_CONF, REF_CALL, REF_PORT, Lines, tpkt_msgs, SRV, WP
from call_script import fill

HERE = os.path.dirname(os.path.abspath(__file__))


def out(*a):
    print(*a, flush=True)


# ---------------------------------------------------------------- roles
def picture(n, intra):   # PSC, TR, PTYPE (QCIF, intra/inter), then random bits; a whole number of bytes
    bits = "0000000000000000100000" + format(n & 255, "08b") + "10" + "000" + "010" + ("0" if intra else "1")
    bits += "".join(random.choice("01") for _ in range(8 * random.randint(200, 900) - len(bits) % 8))
    return int(bits, 2).to_bytes(len(bits) // 8, "big")


def role(kind):
    conns, bufs, nxt = {}, {}, [0]
    lst = None
    inp = Lines()
    u = media = None
    if kind == "wallpad":
        u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); u.bind((WP, 1719))
        media = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); media.bind((WP, 40002))   # the station's pictures end here
    else:
        media = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); media.bind((SRV, 40002))
    timers = []   # (time, line)
    vseq = [1000, 90000]

    def pics(n):
        for i in range(n):
            p = picture(i, i % 5 == 0)
            pkt = struct.pack(">BBHII", 0x80, 0x80 | 34, vseq[0] & 0xffff, vseq[1], 0x5150) + b"\x00\x40\x00\x00" + p
            vseq[0] += 1; vseq[1] += 3003
            media.sendto(pkt, (WP, 40002))
            if os.environ.get("PICS_LOG"):
                with open(os.environ["PICS_LOG"], "a") as f:
                    f.write("%.3f %d %s %s\n" % (time.monotonic(), i, "I" if i % 5 == 0 else "P", hashlib.sha256(p).hexdigest()[:16]))
            time.sleep(0.04)

    def do(line):
        c = line.split()
        if c[0] == "at":
            timers.append((float(c[1]), " ".join(c[2:]))); timers.sort(); return
        if c[0] == "connect":
            s = socket.create_connection((WP, 1720), timeout=5); s.settimeout(None)
            s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            conns[c[1]] = s; bufs[c[1]] = b""; out("PORT", c[1], s.getsockname()[1])
        elif c[0] == "listen":
            nonlocal lst
            lst = socket.socket(); lst.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); lst.bind((WP, 1720)); lst.listen(8)
            out("LISTENING")
        elif c[0] == "send":
            s = conns.get(c[1])
            if not s: return out("NOCONN", c[1])
            m = bytes.fromhex(c[2])
            try: s.sendall(b"\x03\x00" + (len(m) + 4).to_bytes(2, "big") + m)
            except OSError as e: out("SENDFAIL", c[1], type(e).__name__)
        elif c[0] == "close":
            s = conns.pop(c[1], None)
            if s: s.close()
            out("CLOSED", c[1])
        elif c[0] == "udp":
            u.sendto(bytes.fromhex(c[1]), (SRV, 1719))
        elif c[0] == "elev":
            try:
                e = socket.create_connection((SRV, 7020), timeout=3)
                e.sendall(bytes.fromhex("2f01e005120a120101000000ff")); e.recv(64); e.close(); out("ELEV ok")
            except OSError as x: out("ELEV", x)
        elif c[0] == "pics":
            threading.Thread(target=pics, args=(int(c[1]),), daemon=True).start()

    while True:
        rs = [sys.stdin] + list(conns.values()) + [x for x in (lst, u, media) if x]
        wait = max(0, timers[0][0] - time.monotonic()) if timers else 0.5
        r, _, _ = select.select(rs, [], [], min(wait, 0.5))
        while timers and timers[0][0] <= time.monotonic():
            do(timers.pop(0)[1])
        if sys.stdin in r:
            ls = inp.read()
            if ls is None: return
            for l in ls: do(l)
        if lst and lst in r:
            s, _ = lst.accept(); nxt[0] += 1; k = "w%d" % nxt[0]
            conns[k] = s; bufs[k] = b""; out("ACCEPT", k)
        if u and u in r:
            p, _ = u.recvfrom(4096); out("UDP", p.hex())
        if media in r:
            media.recvfrom(65536)
        for k, s in list(conns.items()):
            if s not in r: continue
            try: d = s.recv(65536)
            except ConnectionResetError:
                out("RST", k); s.close(); del conns[k]; continue
            if not d:
                out("FIN", k); s.close(); del conns[k]; continue
            msgs, bufs[k] = tpkt_msgs(bufs[k] + d)
            for m in msgs: out("RX", k, m.hex())


class Role:
    def __init__(self, ns, *args, env=None):
        self.p = subprocess.Popen(["ip", "netns", "exec", ns, sys.executable, "-u"] + list(args), stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, text=True, env=dict(os.environ, **(env or {})))
        self.q = queue.Queue()
        self.seen = []
        threading.Thread(target=self._rd, daemon=True).start()

    def _rd(self):
        for l in self.p.stdout:
            l = l.strip(); self.seen.append((time.monotonic(), l)); self.q.put(l)

    def cmd(self, *a):
        self.p.stdin.write(" ".join(map(str, a)) + "\n"); self.p.stdin.flush()

    def get(self, t=3.0, pat=None):
        end = time.monotonic() + t
        while True:
            try: l = self.q.get(timeout=max(0.01, end - time.monotonic()))
            except queue.Empty: return None
            if pat is None or re.search(pat, l): return l
            if time.monotonic() > end: return None

    def drain(self, t=0.2):
        while self.get(t) is not None: pass


# ---------------------------------------------------------------- checker
FAILS = []


def ok(c, what):
    print(("PASS " if c else "FAIL ") + what, flush=True)
    if not c: FAILS.append(what)


def check(d):
    m = messages()
    ids = [m["SETUP"].find(REF_CONF), m["SETUP"].find(REF_CALL)]
    F = lambda k, new: fill(m[k], m["SETUP"], new, ids)
    me = os.path.abspath(__file__)
    pic_log = d + "/pics.txt"
    gk = Role("cl_srv", os.path.join(HERE, "call_ep_check.py"), "gk")
    st = Role("cl_srv", me, "station", env={"PICS_LOG": pic_log})
    wp = Role("cl_wp", me, "wallpad")
    pads = {}

    def pad(name, addr, viewer=True, vargs=()):
        open(d + "/cmd-" + name, "w").close()
        pp = subprocess.Popen(["ip", "netns", "exec", "cl_box", sys.executable, "-u", os.path.join(HERE, "corner_pad.py"), "pad",
                               "--bind", addr, "--cmdfile", d + "/cmd-" + name], stdout=open(d + "/pad-" + name + ".log", "w"),
                              stderr=subprocess.STDOUT)
        vv = None
        if viewer:
            vv = subprocess.Popen(["ip", "netns", "exec", "cl_box", sys.executable, "-u", os.path.join(HERE, "corner_pad.py"), "viewer",
                                   "--bind", addr] + list(vargs), stdout=open(d + "/view-" + name + ".log", "w"), stderr=subprocess.STDOUT)
        pads[name] = (pp, vv)

    def pcmd(name, text):
        with open(d + "/cmd-" + name, "a") as f: f.write(text + "\n")

    def plines(name, since=0.0, kind="pad"):
        r = []
        try:
            for l in open(d + "/%s-%s.log" % (kind, name), errors="replace"):
                w = l.rstrip("\n").split(" ", 2)
                if len(w) == 3 and re.match(r"^\d+\.\d+$", w[0]) and float(w[0]) >= since: r.append((float(w[0]), w[1], w[2]))
                elif len(w) == 2 and re.match(r"^\d+\.\d+$", w[0]) and float(w[0]) >= since: r.append((float(w[0]), w[1], ""))
        except OSError: pass
        return r

    def prx(name, since):
        return [nodoorid(x[2]) for x in plines(name, since) if x[1] == "RX"]

    def pwait(name, since, pat, t=3.0):
        end = time.monotonic() + t
        while time.monotonic() < end:
            for tt, k, l in plines(name, since):
                if k == "RX" and re.search(pat, nodoorid(l)): return nodoorid(l), tt
            time.sleep(0.01)
        return None, None

    def kind_of(hexs, new):
        b = bytes.fromhex(hexs)
        for k in m:
            if k == "SETUP": continue
            e = F(k, new)
            tail = 2 if k.endswith(".MSD") else 1 if k.endswith(".MSDACK") else 0
            if len(e) == len(b) and e[:len(e) - tail] == b[:len(b) - tail]: return k
        return "?"

    def seen(role, since, pat):
        return [(t, l) for t, l in role.seen if t >= since and re.search(pat, l)]

    def rx_kinds(role, conn, new, since):
        return [kind_of(l.split()[2], new) for t, l in role.seen if t >= since and l.startswith("RX %s " % conn)]

    def new_call(port, cref):
        conf, call = os.urandom(16), os.urandom(16)
        s = bytearray(m["SETUP"]); s[2:4] = cref.to_bytes(2, "big")
        s[ids[0]:ids[0] + 16] = conf; s[ids[1]:ids[1] + 16] = call
        i = s.find(REF_PORT.to_bytes(2, "big")); s[i:i + 2] = port.to_bytes(2, "big")
        return bytes(s)

    nconn = [0]

    def ring(cref, at=None):
        """the station calls; returns (conn id, SETUP, time sent)"""
        nconn[0] += 1; cid = str(nconn[0])
        st.cmd("connect", cid)
        l = st.get(3, r"^PORT %s " % cid); port = int(l.split()[2])
        new = new_call(port, cref)
        if at:
            st.cmd("at", at, "send", cid, new.hex()); time.sleep(max(0, at - time.monotonic()))
        else:
            st.cmd("send", cid, new.hex())
        return cid, new, time.monotonic()

    def end_call(cid, name="A", since=0.0):
        """the station hangs up by closing; the pads see the end"""
        st.cmd("close", cid)
        pwait(name, since, r"^DOOR\|end\|12$", 4)
        time.sleep(1.2)

    def until(f, t):
        end = time.monotonic() + t
        while time.monotonic() < end:
            if f(): return True
            time.sleep(0.01)
        return False

    def evtext():
        try: return open(d + "/ev.log", errors="replace").read()
        except OSError: return ""

    # ---------------------------------------------------------------- set up
    time.sleep(0.5)
    wp.cmd("listen"); wp.get(3, "LISTENING")
    wp.cmd("udp", (b"\x0e\x80\x01\x00" + b"RRQ-body-test" * 3).hex())
    ok(wp.get(3, r"^UDP ") is not None and True, "registration confirmed (RRQ/RCF through the relay)")
    wp.cmd("elev"); ok(wp.get(5, r"^ELEV") == "ELEV ok", "the wallpad's elevator request (proves its address to lancap-events)")
    pad("A", "127.0.0.2")
    pad("B", "127.0.0.3")
    time.sleep(2.5)
    ok(any(k == "AUTH" for _, k, _ in plines("A")) and any(k == "AUTH" for _, k, _ in plines("A", kind="view")), "pad A and its viewer are up")

    # ---------------------------------------------------------------- 1: ANSWER the moment it rings
    print("== 1: pad A answers the moment DOOR|ring arrives", flush=True)
    t0 = time.monotonic()
    pcmd("A", r"ON ^DOOR\|ring\|12(\|\d+)?$ ANSWER|12")
    time.sleep(0.05)
    cid, new, ts = ring(0x0301)
    l, tr = pwait("A", t0, r"^DOOR\|ring\|12$", 3)
    ok(l is not None, "the pad rings (%.2f s after the SETUP)" % ((tr or 0) - ts))
    r, _ = pwait("A", t0, r"^RES\|ANSWER\|", 4)
    ok(r == "RES|ANSWER|OK", "ANSWER sent at the ring: %s" % r)
    ok(until(lambda: "W.INFOC" in rx_kinds(st, cid, new, ts), 3), "the station gets the \"CONNECT\" INFORMATION")
    ok(pwait("B", t0, r"^DOOR\|talk\|12\|panel$", 3)[0] is not None, "pad B: DOOR|talk|12|panel")
    pcmd("A", "HANGUP")
    ok(until(lambda: "W.END" in rx_kinds(st, cid, new, ts), 3), "HANGUP: endSession to the station")
    st.cmd("send", cid, F("S.END", new).hex())
    ok(until(lambda: seen(st, ts, r"^FIN %s$" % cid), 3), "the station's leg ends (RELEASE COMPLETE, FIN)")
    st.cmd("close", cid)
    ok(pwait("A", t0, r"^DOOR\|end\|12$", 3)[0] is not None, "DOOR|end")
    time.sleep(1.5)

    # ---------------------------------------------------------------- 2: pad and wallpad answer at the same time
    for n, off in enumerate((-0.004, 0.0, 0.004)):
        print("== 2.%d: pad A answers %+.0f ms from the wallpad's own answer" % (n + 1, off * 1000), flush=True)
        wp.drain(0.05)
        t0 = time.monotonic()
        cid, new, ts = ring(0x0310 + n)
        acc = wp.get(3, r"^ACCEPT ")
        wk = acc.split()[1] if acc else "?"
        ok(pwait("A", t0, r"^DOOR\|ring\|12$", 3)[0] is not None, "rings")
        time.sleep(1.3)   # the broker's CONNECT is out; the wallpad connected its leg
        wp.cmd("send", wk, F("W.CONNECT", new).hex())
        time.sleep(0.4)
        at = time.monotonic() + 0.3
        pcmd("A", "AT %.4f ANSWER|12" % (at + off))
        wp.cmd("at", "%.4f" % at, "send", wk, F("W.INFOC", new).hex())
        r, _ = pwait("A", t0, r"^RES\|ANSWER\|", 4)
        time.sleep(1.0)
        infoc = rx_kinds(st, cid, new, ts).count("W.INFOC")
        talk = [x for x in prx("B", t0) if x.startswith("DOOR|talk|12|")]
        wk_rx = rx_kinds(wp, wk, new, ts)
        ok(infoc == 1, "the station got exactly one \"CONNECT\" INFORMATION (%d)" % infoc)
        if r == "RES|ANSWER|OK":
            ok(talk == ["DOOR|talk|12|panel"], "pad won: pad B sees talk by the panel only (%s)" % talk)
            ok("S.END" in wk_rx or seen(wp, ts, r"^FIN %s$" % wk), "pad won: the wallpad is released (%s)" % wk_rx[-3:])
        else:
            ok(r == "RES|ANSWER|LOST|wallpad", "wallpad won: the pad is told LOST|wallpad (%s)" % r)
            ok(talk == ["DOOR|talk|12|wallpad"], "wallpad won: pad B sees talk by the wallpad only (%s)" % talk)
        print("   (winner: %s)" % ("pad" if r == "RES|ANSWER|OK" else "wallpad"), flush=True)
        if r == "RES|ANSWER|OK": pcmd("A", "HANGUP")
        else: wp.cmd("send", wk, F("W.END", new).hex())
        time.sleep(0.3)
        st.cmd("send", cid, F("S.END", new).hex())
        time.sleep(0.3)
        end_call(cid, "A", t0)
        wp.cmd("close", wk)

    # ---------------------------------------------------------------- 3: the station hangs up while the pad answers
    print("== 3: the station hangs up in the same instant the pad answers", flush=True)
    t0 = time.monotonic()
    ev0 = len(evtext())
    cid, new, ts = ring(0x0320)
    ok(pwait("A", t0, r"^DOOR\|ring\|12$", 3)[0] is not None, "rings")
    time.sleep(1.5)
    at = time.monotonic() + 0.3
    pcmd("A", "AT %.4f ANSWER|12" % at)
    st.cmd("at", "%.4f" % at, "send", cid, F("S.END", new).hex())
    st.cmd("at", "%.4f" % (at + 0.002), "close", cid)
    r, tr = pwait("A", t0, r"^RES\|ANSWER\|", 4)
    ok(r is not None, "the pad gets an answer to ANSWER (%s)" % r)
    e, te = pwait("A", t0, r"^DOOR\|end\|12$", 4)
    ok(e is not None and te - at < 3, "DOOR|end within 3 s (%.2f s)" % ((te or 0) - at))
    ok(until(lambda: re.search(r"door: call from station 12 over", evtext()[ev0:]) is not None, 2), "lancap-events finished the call")
    time.sleep(1.5)
    st.drain(0.1)
    # nothing more for this call afterwards
    # an ANSWER read after the end may be refused (RES|ANSWER|FAIL|nocall), never taken
    # by order, not time: lines read in one go share a timestamp, so an OK sent before DOOR|end looked "after" it
    rx = prx("A", t0)
    after = rx[rx.index("DOOR|end|12") + 1:] if "DOOR|end|12" in rx else []
    r2 = [x for x in after if x.startswith(("RES|ANSWER|OK", "DOOR|talk", "DOOR|ring"))]
    ok(not r2, "no talk or OK for that call after DOOR|end (%s)" % r2)

    # ---------------------------------------------------------------- 4: HANGUP races the station's RELEASE COMPLETE
    print("== 4: pad A hangs up in the same instant the station ends and releases", flush=True)
    t0 = time.monotonic()
    cid, new, ts = ring(0x0330)
    pwait("A", t0, r"^DOOR\|ring\|12$", 3)
    time.sleep(1.3)
    pcmd("A", "ANSWER|12")
    ok(pwait("A", t0, r"^RES\|ANSWER\|OK$", 4)[0] is not None, "answered")
    time.sleep(0.5)
    n_drq0 = len(seen(gk, ts, r"^GK 3e"))
    at = time.monotonic() + 0.3
    rel = bytes([8, 2, new[2] & 0x7f, new[3], 0x5a, 8, 2, 0x80, 0x90])
    pcmd("A", "AT %.4f HANGUP" % at)
    st.cmd("at", "%.4f" % at, "send", cid, F("S.END", new).hex())
    st.cmd("at", "%.4f" % (at + 0.001), "send", cid, rel.hex())
    st.cmd("at", "%.4f" % (at + 0.002), "close", cid)
    e, te = pwait("A", t0, r"^DOOR\|end\|12$", 4)
    ok(e is not None, "DOOR|end (%.2f s)" % ((te or 0) - at))
    time.sleep(2.0)
    ends = [x for x in prx("A", t0) if x == "DOOR|end|12"]
    ok(len(ends) == 1, "DOOR|end once (%d)" % len(ends))
    drq = len(seen(gk, ts, r"^GK 3e")) - n_drq0
    ok(drq == 1, "one DRQ to the gatekeeper (%d)" % drq)
    time.sleep(1.0)

    # ---------------------------------------------------------------- 5: a second call while one rings
    print("== 5: a second call comes in while the first one rings", flush=True)
    t0 = time.monotonic()
    c1, n1, ts1 = ring(0x0340)
    pwait("A", t0, r"^DOOR\|ring\|12$", 3)
    time.sleep(0.5)
    t1 = time.monotonic()
    c2, n2, ts2 = ring(0x0341)
    l, _ = pwait("A", t1, r"^DOOR\|ring\|12$", 3)
    ok(l is not None, "the pads ring for the second call")
    time.sleep(1.3)
    pcmd("A", "ANSWER|12")
    r, _ = pwait("A", t1, r"^RES\|ANSWER\|", 4)
    ok(r == "RES|ANSWER|OK", "ANSWER: %s" % r)
    ok(until(lambda: "W.INFOC" in rx_kinds(st, c2, n2, ts2), 3), "the second station connection gets \"CONNECT\"")
    ok("W.INFOC" not in rx_kinds(st, c1, n1, ts1), "the first does not")
    pcmd("A", "HANGUP")
    time.sleep(0.5)
    st.cmd("send", c2, F("S.END", n2).hex())
    time.sleep(0.3)
    st.cmd("close", c2)
    pwait("A", t1 + 0.1, r"^DOOR\|end\|12$", 4)
    n_end = len([x for x in prx("A", t1) if x == "DOOR|end|12"])
    st.cmd("close", c1)   # the first station gives up: that is not the end of anything the pads follow now
    time.sleep(1.5)
    ok(len([x for x in prx("A", t1) if x == "DOOR|end|12"]) == n_end, "the first call's end later is not a new DOOR|end")
    time.sleep(1.0)

    # ---------------------------------------------------------------- 6: ring, end, ring within 100 ms (+ video)
    print("== 6: ring -> end -> ring within 100 ms; pictures in both calls; two viewers cut mid-record", flush=True)
    pad("C", "127.0.0.4", viewer=True, vargs=("--cut-after-pics", "3"))
    pad("D", "127.0.0.5", viewer=True, vargs=("--half-up",))
    time.sleep(2.0)
    t0 = time.monotonic()
    def npics():
        try: return len(open(pic_log).read().splitlines())
        except OSError: return 0
    n_pics0 = npics()
    c1, n1, ts1 = ring(0x0350)
    l, tr1 = pwait("A", t0, r"^DOOR\|ring\|12$", 3)
    ok(l is not None, "the first call rings (%.2f s)" % ((tr1 or 0) - ts1))
    time.sleep(0.3)
    st.cmd("pics", 15)
    until(lambda: npics() >= n_pics0 + 15, 4)   # all sent (under load the station may be slower than 40 ms a picture)
    time.sleep(0.3)
    tq = time.monotonic()
    st.cmd("close", c1)
    time.sleep(0.05)
    c2, n2, ts2 = ring(0x0351)
    time.sleep(0.4)
    tp2 = time.monotonic()
    st.cmd("pics", 20)
    l, tr2 = pwait("A", tq, r"^DOOR\|ring\|12$", 3)
    seq = [x for x in prx("A", (tr1 or t0) + 0.0001) if x.startswith("DOOR|")]
    ok(seq[:2] == ["DOOR|end|12", "DOOR|ring|12"], "the end of the first call, then the second rings (%s)" % seq[:3])
    until(lambda: npics() >= n_pics0 + 35, 4)
    time.sleep(1.0)
    vl = plines("A", t0, kind="view")
    s_recs = [(t, x) for t, k, x in vl if k == "TXT" and x.startswith("S")]
    e_recs = [(t, x) for t, k, x in vl if k == "TXT" and x.startswith("E")]
    ok(len(s_recs) >= 2, "viewer A: a call record (S) for each call (%d)" % len(s_recs))
    ok(e_recs and s_recs and e_recs[0][0] <= s_recs[-1][0], "viewer A: the first call's end (E) before the second call's S")
    t_s2 = s_recs[-1][0] if s_recs else tp2
    pics2 = [(t, x) for t, k, x in vl if k == "PIC" and t >= t_s2]
    try:
        sent2 = [l.split() for l in open(pic_log).read().splitlines()[n_pics0 + 15:]]
    except OSError:
        sent2 = []
    want = [h for _, _, kd, h in sent2]
    got = [x.split()[3] for _, x in pics2]
    first = got[0] if got else None
    i0 = want.index(first) if first in want else -1
    ok(pics2 and pics2[0][1].split()[0] == "I", "viewer A: the second call's pictures start with an intra picture (%s)" % (pics2[0][1] if pics2 else "none"))
    ok(i0 >= 0 and i0 <= 5 and got == want[i0:i0 + len(got)] and len(got) >= len(want) - i0 - 1,
       "viewer A: the second call's pictures arrive in order from the first intra one (%d of %d, starting at #%d)" % (len(got), len(want), i0))
    cutc = plines("C", t0, kind="view")
    ok(any(k == "CUT" for _, k, _ in cutc), "viewer C cut its link mid-record")
    ok(any(k == "HALFUP" for _, k, _ in plines("D", t0, kind="view")), "viewer D sent half a record and reset")
    ok(until(lambda: evtext().count("video 127.0.0.4 dropped") >= 1 and evtext().count("video 127.0.0.5 dropped") >= 1, 2),
       "both broken viewer links dropped by lancap-events")
    pcmd("A", "ANSWER|12")
    ok(pwait("A", tp2, r"^RES\|ANSWER\|OK$", 4)[0] is not None, "the second call can be answered")
    ok(until(lambda: "W.INFOC" in rx_kinds(st, c2, n2, ts2), 3), "its station gets \"CONNECT\"")
    pcmd("A", "HANGUP")
    time.sleep(0.4)
    st.cmd("send", c2, F("S.END", n2).hex())
    time.sleep(0.3)
    end_call(c2, "A", tp2)

    for pp, vv in pads.values():
        for x in (pp, vv):
            if x: x.kill()
    for x in (gk, st, wp): x.p.kill()
    print("ALL PASS" if not FAILS else "FAILED: %d" % len(FAILS), flush=True)
    return 1 if FAILS else 0


if __name__ == "__main__":
    if sys.argv[1] in ("station", "wallpad"):
        role(sys.argv[1])
    elif sys.argv[1] == "check":
        sys.exit(check(sys.argv[2]))
