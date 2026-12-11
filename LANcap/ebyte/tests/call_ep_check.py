"""lancap-relay as the lobby call's endpoint (INTERCOM_RELAY.md §12): made-up call scripts and calls from four stations.

Run by scripts/test-call-ep-netns.sh (network namespaces: le_srv = station + gatekeeper 10.99.0.1, le_wp = wallpad
10.99.0.2, le_box = the relay). Roles run in their namespace and talk to the checker over stdin/stdout lines:

  py call_ep_check.py script SRV_MAC WP_MAC OUT [IP NUMBER]   write a made-up script (same structure as a real one)
  py call_ep_check.py gk | station | wallpad | ctl CTL_PATH
  py call_ep_check.py check DIR                     the checker (starts the roles itself)
  py call_ep_check.py events DIR                    the same with lancap-events and a pad (DIR/pad.txt, DIR/cmd)

The made-up messages have the real calls' layout (Q.931 with a 2-byte call reference, the identifiers inside the
user-user element, tunnelled H.245 at the end, RAS frames with the request number at bytes 2-3 or 1-2) but none of a
real call's bytes (no addresses, numbers or aliases of the building)."""
import os, queue, random, re, select, socket, struct, subprocess, sys, threading, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from call_script import fill  # the relay's substitution, in Python

SRV, WP = "10.99.0.1", "10.99.0.2"
REF_CONF, REF_CALL, REF_CREF, REF_PORT = bytes(range(0x10, 0x20)), bytes(range(0x30, 0x40)), 0x0101, 0x1234

def q931(flag, typ, body): return bytes([8, 2, (REF_CREF >> 8) | flag, REF_CREF & 255, typ]) + body
def uu(*parts):
    b = b"".join(parts)
    return b"\x7e" + len(b).to_bytes(2, "big") + b
def fac(flag, pdu): return q931(flag, 0x62, uu(b"\x05\x25\x80\x06\x00\x08\x91\x4a\x00\x03", REF_CALL, b"\x01\x00", bytes([1, len(pdu)]), pdu))
HDR = b"\x06\x00\x08\x91\x4a\x00\x03"

# lobby stations: address, number. ST1 has the script call.conf, B2 the script call-b2.conf (the template: CALL_TEMPLATE);
# ST3 has none (answered through the template); ST4 is "another device type" (its SETUP is one byte longer)
ST1, B2, ST3, ST4 = ("10.99.0.1", b"9*12#"), ("10.99.0.9", b"9*19#"), ("10.99.0.3", b"9*13#"), ("10.99.0.4", b"9*14#")
DIG = b"#*,0123456789"   # H.225 dialedDigits: 4 bits per character, its index here
def bmp(num): return b"".join(b"\x00" + bytes([c]) for c in num)
def nibbles(num, lead=None):   # 4-bit digits; lead: one nibble before them (the number then starts at a half byte)
    v = ([lead] if lead is not None else []) + [DIG.index(c) for c in num]
    if len(v) % 2: v.append(15)
    return bytes(v[i] << 4 | v[i + 1] for i in range(0, len(v), 2))

def messages(sta=ST1, extra=b""):
    """one station's messages: its address and number are in the SETUP (calling party number in ASCII, the address
    with its port, the number in 2 bytes per character and in 4-bit digits at a half byte, the address again), its
    number in the ARQ (2 bytes per character, 4-bit digits) and its address with the port in the DRQ; the rest is the
    same for every station (as the two real scripts). extra: more user-user bytes (another device type)"""
    W, S = 0x80, 0
    ip = socket.inet_aton(sta[0]); num = sta[1]
    m = {
        "SETUP": q931(S, 5, b"\x04\x03\x80\x90\xa5\x6c" + bytes([1 + len(num)]) + b"\x81" + num +
                 uu(b"\x05\x20\xb8" + HDR, b"\x00" + ip, REF_PORT.to_bytes(2, "big"), b"\x00\x28", REF_CONF, b"\x11\x00",
                    REF_CALL, b"\x00\x01\x00", bmp(num), b"\x02", nibbles(num, lead=0xa), b"\x09\x00", ip, extra)),
        "W.ALERT": q931(W, 1, uu(b"\x05\x23\x80" + HDR + b"\x02\x02\x61\x80\x11\x00", REF_CALL, b"\x01\x00")),
        "W.CONNECT": q931(W, 7, uu(b"\x05\x22\x80" + HDR + b"\x22\xc0", REF_CONF, b"\x11\x00", REF_CALL, b"\x80\x8b" + bytes(range(40)))),
        "W.TCS": fac(W, bytes.fromhex("0270010600088175000d8000") + bytes(range(64, 120))),
        "W.MSD": fac(W, bytes.fromhex("010032401a18")),
        "W.FC": fac(W, bytes.fromhex("48000004200c80")),
        "W.MISC": fac(W, bytes.fromhex("4c000428")),
        "W.TCSACK": fac(W, bytes.fromhex("218001")),
        "W.MSDACK": fac(W, bytes.fromhex("20a0")),
        "W.END": fac(W, bytes.fromhex("4a40")),
        "W.INFOC": q931(W, 0x7b, uu(b"\x05\x34\x80" + HDR + b"\x07\x00\x11\x00", REF_CALL, b"\x40\x61\x28\x17\x10\x07CONNECT")),
        "W.INFOO": q931(W, 0x7b, uu(b"\x05\x34\x80" + HDR + b"\x07\x00\x11\x00", REF_CALL, b"\x40\x61\x28\x17\x10\x04OPEN")),
        "W.REL": q931(W, 0x5a, b"\x08\x02\x80\x90" + uu(b"\x05\x35\xc0" + HDR + b"\x58\x58\x00\x11\x00", REF_CALL, b"[test]")),
        "S.TCS": fac(S, bytes.fromhex("02700106000881750008") + bytes(range(130, 170))),
        "S.MSD": fac(S, bytes.fromhex("0100324073a5")),
        "S.FC": fac(S, bytes.fromhex("480000012011f8")),
        "S.MISC": fac(S, bytes.fromhex("4c000128")),
        "S.TCSACK": fac(S, bytes.fromhex("218001")),
        "S.MSDACK": fac(S, bytes.fromhex("2080")),
        "S.END": fac(S, bytes.fromhex("4a40")),
    }
    return m

def csum(b):
    if len(b) % 2: b += b"\0"
    s = sum(struct.unpack(">%dH" % (len(b) // 2), b))
    while s >> 16: s = (s & 0xffff) + (s >> 16)
    return ~s & 0xffff

def frame(dmac, smac, sip, dip, payload):
    sip, dip = socket.inet_aton(sip), socket.inet_aton(dip)
    udp = struct.pack(">HHHH", 1719, 1719, 8 + len(payload), 0) + payload
    c = csum(sip + dip + struct.pack(">BBH", 0, 17, len(udp)) + udp) or 0xffff
    udp = udp[:6] + struct.pack(">H", c) + udp[8:]
    ip = struct.pack(">BBHHHBBH4s4s", 0x45, 0, 20 + len(udp), 0x1234, 0, 64, 17, 0, sip, dip)
    ip = ip[:10] + struct.pack(">H", csum(ip)) + ip[12:]
    return dmac + smac + b"\x08\x00" + ip + udp

def ras_payloads(sta=ST1, port=REF_PORT):
    """port: the station's port after its address in the DRQ (a script has the one of its call; the relay answering
    through the template puts this call's there, from its SETUP)"""
    wc = bytes([(REF_CREF >> 8) | 0x80, REF_CREF & 255])
    ip = socket.inet_aton(sta[0])
    return {"ARQ": b"\x27\x80\x00\x00" + b"\x08test-alias" + wc + REF_CONF + b"\x44\xe4\x20\x01\x00\x11\x00" + REF_CALL + b"\x0b\x08"
                   + b"\x0a" + bmp(sta[1]) + b"\x03" + nibbles(sta[1]),
            "ACF": b"\x28\x00\x00\x00" + b"\x00\x0a\x63\x00\x01\x06\xb8\x00\x01",
            "DRQ": b"\x3e\x00\x00" + b"\x16test-alias" + REF_CONF + wc + b"\x21\x61\x11\x00" + REF_CALL + b"\x01\x80"
                   + b"\x00" + ip + port.to_bytes(2, "big"),
            "DCF": b"\x40\x00\x00"}

def write_script(srv_mac, wp_mac, out, sta=ST1):
    m = messages(sta)
    sm, wm = bytes.fromhex(srv_mac.replace(":", "")), bytes.fromhex(wp_mac.replace(":", ""))
    r = ras_payloads(sta)
    m["ARQ"] = frame(sm, wm, WP, SRV, r["ARQ"]); m["DRQ"] = frame(sm, wm, WP, SRV, r["DRQ"])
    m["ACF"] = frame(wm, sm, SRV, WP, r["ACF"]); m["DCF"] = frame(wm, sm, SRV, WP, r["DCF"])
    ids = [m["SETUP"].find(REF_CONF), m["SETUP"].find(REF_CALL)]
    with open(out, "w") as f:
        f.write("# made-up lobby call script (tests/call_ep_check.py)\nCONF=2\nCALLER=%s\nIDS=%d,%d\n" % (sta[0], ids[0], ids[1]))
        for k in sorted(m): f.write("%s=%s\n" % (k, m[k].hex()))

# ---------------------------------------------------------------- roles (one per namespace)
def out(*a):
    print(*a, flush=True)

class Lines:   # stdin lines without Python's buffering (select sees every line)
    def __init__(self): self.b = b""
    def read(self):
        d = os.read(0, 65536)
        if not d: return None
        self.b += d
        *ls, self.b = self.b.split(b"\n")
        return [l.decode() for l in ls if l.strip()]

def tpkt_msgs(buf):
    msgs = []
    while len(buf) >= 4 and buf[0] == 3 and len(buf) >= (buf[2] << 8 | buf[3]):
        n = buf[2] << 8 | buf[3]
        msgs.append(buf[4:n]); buf = buf[n:]
    return msgs, buf

def tcp_role(kind):
    """station: connects; wallpad: listens. Commands: connect | listen | refuse | send HEX | close | udp HEX"""
    conn, lst, buf = None, None, b""
    u, inp, media = None, Lines(), None
    if kind == "wallpad":
        u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); u.bind((WP, 1719))
    # sound: the wallpad sends from 40000 ("rtp TAG"), the station writes what reaches its 40000 to $EP_RTP_LOG
    media = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); media.bind((WP if kind == "wallpad" else SRV, 40000))
    while True:
        rs = [sys.stdin] + [s for s in (conn, lst, u, media) if s]
        r, _, _ = select.select(rs, [], [], 1)
        ls = inp.read() if sys.stdin in r else []
        if ls is None: return
        for line in ls:
            c = line.split()
            if c[0] == "connect":   # connect [FROM_IP]: another station (a second address on the station's side)
                conn = socket.create_connection((WP, 1720), timeout=5, source_address=(c[1], 0) if len(c) > 1 else None)
                conn.settimeout(None)
                out("PORT", conn.getsockname()[1])
            elif c[0] == "listen":
                if lst: lst.close()
                lst = socket.socket(); lst.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); lst.bind((WP, 1720)); lst.listen(4)
                out("LISTENING")
            elif c[0] == "refuse":
                if lst: lst.close(); lst = None
                out("REFUSING")
            elif c[0] == "send" and not conn:
                out("NOCONN")
            elif c[0] == "send":
                m = bytes.fromhex(c[1]); conn.sendall(b"\x03\x00" + (len(m) + 4).to_bytes(2, "big") + m)
            elif c[0] == "close":
                if conn: conn.close(); conn = None
                buf = b""
                out("CLOSED")
            elif c[0] == "udp":
                u.sendto(bytes.fromhex(c[1]), (SRV, 1719))
            elif c[0] == "rtp":
                media.sendto(bytes([0x80, 4]) + bytes(10) + c[1].encode(), (SRV, 40000))
            elif c[0] == "elev":   # one elevator status request, as the wallpad sends it
                try:
                    e = socket.create_connection((SRV, 7020), timeout=3)
                    e.sendall(bytes.fromhex("2f01e005120a120101000000ff")); e.recv(64); e.close(); out("ELEV ok")
                except OSError as x: out("ELEV", x)
        if lst and lst in r:
            conn, _ = lst.accept(); buf = b""; out("ACCEPT")
        if u and u in r:
            p, a = u.recvfrom(4096); out("UDP", p.hex())
        if media in r:
            p, a = media.recvfrom(4096)
            if kind == "station" and os.environ.get("EP_RTP_LOG"):
                ring = len(p) == 36 and p[1] & 0x7f == 4 and p[8:10] == bytes([0x27, 0x0f])   # the broker's ring sound
                with open(os.environ["EP_RTP_LOG"], "a") as f:
                    f.write("%.3f %s %d %d\n" % (time.monotonic(), "RING" if ring else p[12:].decode(errors="replace"),
                                                  int.from_bytes(p[2:4], "big"), a[1]))
        if conn and conn in r:
            try:
                d = conn.recv(65536)
            except ConnectionResetError:
                out("RST"); conn.close(); conn = None; continue
            if not d:
                out("FIN"); conn.close(); conn = None; continue
            msgs, buf = tpkt_msgs(buf + d)
            for m in msgs: out("RX", m.hex())

def elev_server():   # the elevator status service (7020): the wallpad's request proves its address to lancap-events
    ls = socket.socket(); ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); ls.bind((SRV, 7020)); ls.listen(4)
    while True:
        c, _ = ls.accept()
        try:
            c.settimeout(2); c.recv(64); c.sendall(bytes.fromhex("2f01e00512030a120101000003ff00"))
        except OSError: pass
        c.close()

def gk_role():
    threading.Thread(target=elev_server, daemon=True).start()
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.bind((SRV, 1719))
    while True:
        p, a = s.recvfrom(4096)
        out("GK", p.hex())
        c = p[0] >> 2
        if p[0] == 0x0e: s.sendto(bytes([0x12, 0xc0]) + p[2:4] + b"RCF-body", a)
        elif c == 9: s.sendto(b"\x28\x00" + p[2:4] + b"GK-ACF", a)
        elif c == 15: s.sendto(b"\x40" + p[1:3], a)

def ctl_role(path):
    """lancap-events' socket: commands to the relay, its events back. "query": STATUS from another socket (its reply
    lines come back as "Q ..."; the events must stay with this one)"""
    s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM); s.bind("\0lancap-events-relay")
    inp = Lines()
    while True:
        r, _, _ = select.select([sys.stdin, s], [], [], 1)
        if sys.stdin in r:
            ls = inp.read()
            if ls is None: return
            for line in ls:
                if line.strip() == "query":
                    q = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM); q.bind("\0lancap-test-query"); q.settimeout(2)
                    q.sendto(b"STATUS", path)
                    try:
                        while True:
                            l = q.recv(1024).decode(); out("Q", l)
                            if l == "STATUS end": break
                    except socket.timeout: out("Q timeout")
                    q.close()
                else: s.sendto(line.strip().encode(), path)
        if s in r:
            out(s.recv(1024).decode())

# ---------------------------------------------------------------- the checker
class Role:
    def __init__(self, ns, *args):
        self.p = subprocess.Popen(["ip", "netns", "exec", ns, sys.executable, "-u", os.path.abspath(__file__)] + list(args),
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        self.q = queue.Queue()
        threading.Thread(target=self._rd, daemon=True).start()
    def _rd(self):
        for l in self.p.stdout: self.q.put(l.strip())
    def cmd(self, *a): self.p.stdin.write(" ".join(map(str, a)) + "\n"); self.p.stdin.flush()
    def get(self, t=3.0):
        try: return self.q.get(timeout=t)
        except queue.Empty: return None
    def drain(self, t=0.3):
        r = []
        while (l := self.get(t)) is not None: r.append(l)
        return r

FAILS = []
def ok(c, what):
    print(("PASS " if c else "FAIL ") + what, flush=True)
    if not c: FAILS.append(what)

def rtp_log(d):
    try: return [l.split() for l in open(d + "/rtp.txt")]
    except OSError: return []
def heard(d, tag):   # did the wallpad's sound packet TAG reach the station
    time.sleep(0.4)
    return any(l[1] == tag for l in rtp_log(d))
def rings(d, since):   # the ring sound packets the station got since then: [(time, seq, from port)]
    return [(float(l[0]), int(l[2]), int(l[3])) for l in rtp_log(d) if l[1] == "RING" and float(l[0]) >= since]

def check(d, events=False):
    os.environ["EP_RTP_LOG"] = d + "/rtp.txt"
    m = messages()
    r = ras_payloads()
    ids = [m["SETUP"].find(REF_CONF), m["SETUP"].find(REF_CALL)]
    gk, st = Role("le_srv", "gk"), Role("le_srv", "station")
    wp = Role("le_wp", "wallpad")
    ctl = Role("le_box", "ctl", d + "/relay.ctl") if not events else None   # lancap-events has that socket then
    time.sleep(0.5)
    # the wallpad registers (the broker is the endpoint only with a confirmed registration)
    wp.cmd("udp", (b"\x0e\x80\x01\x00" + b"RRQ-body-test" * 3).hex())
    l = wp.get(); ok(l and l.startswith("UDP 12c00100"), "registration confirmed (RRQ/RCF through the relay)")
    gk.drain(0.5)

    def new_call(port, cref, mm=m):
        conf, call = os.urandom(16), os.urandom(16)
        s = bytearray(mm["SETUP"]); s[2:4] = cref.to_bytes(2, "big")
        s[ids[0]:ids[0] + 16] = conf; s[ids[1]:ids[1] + 16] = call
        i = s.find(REF_PORT.to_bytes(2, "big")); s[i:i + 2] = port.to_bytes(2, "big")
        return bytes(s)
    # mm: a station's messages as its own script would have them (a station answered through the template must get
    # exactly these)
    F = lambda k, new, mm=m: fill(mm[k], mm["SETUP"], new, ids)
    def ras_exp(k, new, seq, mm=m, rr=r):   # this call's RAS payload, as tests/call_script.py predicts it
        o = 1 if k in ("DRQ", "DCF") else 2
        wo, wn = bytes([mm["SETUP"][2] | 0x80, mm["SETUP"][3]]), bytes([new[2] | 0x80, new[3]])
        p = fill(frame(b"\0" * 6, b"\0" * 6, WP, SRV, rr[k]), mm["SETUP"], new, ids, ras_seq=seq, ras_off=o,
                 wcref_old=wo if k in ("ARQ", "DRQ") else None, wcref_new=wn)
        return p[14 + 20 + 8:]
    def rx(role, t=2.0):
        while True:
            l = role.get(t)
            if l is None or l.startswith(("RX ", "FIN", "RST")): return l
    def rx_kind(role, new, t=2.0, mm=m):
        l = rx(role, t)
        if l is None or not l.startswith("RX "): return l, None
        b = bytes.fromhex(l[3:])
        for k in mm:
            if k == "SETUP": continue
            e = F(k, new, mm)
            tail = 2 if k.endswith(".MSD") else 1 if k.endswith(".MSDACK") else 0
            if len(e) == len(b) and e[:len(e) - tail] == b[:len(b) - tail]: return k, b
        return "?", b
    def gk_next(t=2.0):
        l = gk.get(t)
        return bytes.fromhex(l[3:]) if l else None
    def ring(cref, wallpad=True, sta=ST1, mm=m):
        for x in (st, wp, gk, ctl):
            if x: x.drain(0.2)
        if wallpad: wp.cmd("listen"); wp.get()
        st.cmd("connect", *([sta[0]] if sta != ST1 else [])); l = st.get(); port = int(l.split()[1])
        new = new_call(port, cref, mm)
        st.cmd("send", new.hex())
        return port, new

    if events:
        return check_events(d, m, ids, gk, st, wp, ring, rx, rx_kind, gk_next, F)
    # ---------------------------------------------------------------- A: a panel answers
    print("== A: a panel answers, opens the door, hangs up", flush=True)
    port, new = ring(0x0202)
    key = "%s:%d" % (SRV, port)
    ok(wp.get() == "ACCEPT", "the wallpad is called (by the broker, as the station)")
    l = rx(wp); ok(l == "RX " + new.hex(), "the wallpad gets the station's SETUP as it came")
    a = gk_next(); seq = a[2] << 8 | a[3] if a else -1
    ok(a is not None and a == ras_exp("ARQ", new, seq), "ARQ to the gatekeeper with this call's identifiers and call reference")
    l = ctl.get(); ok(l == "EP %s 9*12# %s own" % (key, SRV), "lancap-events is told: EP with the caller's number and address (%s)" % l)
    k, b = rx_kind(st, new, 1.0); ok(k == "W.ALERT", "the station gets ALERTING at once (%s)" % k)
    t0 = time.monotonic()
    got = [rx_kind(st, new, 2.0)[0] for _ in range(6)]
    ok(got == ["W.CONNECT", "W.TCS", "W.MSD", "W.FC", "W.FC", "W.MISC"] and 0.8 < time.monotonic() - t0 < 1.6,
       "then CONNECT and the wallpad's H.245 after about 1 s: %s" % got)
    # the wallpad's ARQ is the broker's to answer
    wp.cmd("udp", ras_exp("ARQ", new, 0x0500).hex())
    l = wp.get(); ok(l == "UDP " + ras_exp("ACF", new, 0x0500).hex(), "the wallpad's ARQ is answered by the broker (ACF, its number)")
    ok(gk.get(0.5) is None, "the gatekeeper does not see the wallpad's ARQ")
    # the wallpad's side: the broker is the station
    wp.cmd("send", F("W.ALERT", new).hex()); wp.cmd("send", F("W.CONNECT", new).hex())
    ok(rx_kind(wp, new)[0] == "S.TCS", "after the wallpad's CONNECT: the station's TCS")
    wp.cmd("send", F("W.TCS", new).hex())
    ok(rx_kind(wp, new)[0] == "S.TCSACK", "the wallpad's TCS acknowledged")
    wp.cmd("send", F("W.MSD", new).hex())
    k, b = rx_kind(wp, new); n = b[-2] << 8 | b[-1] if b else 0
    ok(k == "S.MSD" and 0x1a18 < n <= 0xffff, "the station's MSD number above the wallpad's (%s %#x)" % (k, n))
    k, b = rx_kind(wp, new); ok(k == "S.MSDACK" and b[-1] == 0x80, "MSDAck: the wallpad is master")
    ok([rx_kind(wp, new)[0] for _ in range(2)] == ["S.FC", "S.MISC"], "then flow control and the video update")
    # the station's side: the broker is the wallpad
    st.cmd("send", F("S.TCS", new).hex())
    st.cmd("send", fill(m["S.MSD"], m["SETUP"], new, ids)[:-2].hex() + "5000")
    st.cmd("send", F("S.FC", new).hex())
    got = [rx_kind(st, new) for _ in range(5)]
    kinds = [g[0] for g in got]
    ok(kinds == ["W.TCSACK", "W.MISC", "W.MSDACK", "W.MISC", "W.MISC"], "answers to the station's TCS, MSD, flow control: %s" % kinds)
    ok(got[2][1] is not None and got[2][1][-1] == 0xa0, "MSDAck: the station is slave (the broker master, as the wallpad)")
    k, _ = rx_kind(st, new, 3.0); ok(k == "W.MISC", "the second video update about 2.6 s after CONNECT")
    # the panel answers
    wp.cmd("rtp", "a-before")
    ok(not heard(d, "a-before") and rings(d, t0), "ringing: the station gets the ring sound, not the wallpad's sound")
    ctl.cmd("ANSWER %s %d 7" % (SRV, port))
    ev = [ctl.get(), ctl.get()]
    ok(ev == ["TAKEN " + key, "ACK %s 7" % key], "ANSWER: TAKEN, then ACK when the station has it (%s)" % ev)
    ok(rx_kind(st, new)[0] == "W.INFOC", "the station gets the \"CONNECT\" INFORMATION")
    ok(rx_kind(wp, new)[0] == "S.END", "the wallpad is released: endSession")
    rel = bytes([8, 2, new[2] & 0x7f, new[3], 0x5a, 8, 2, 0x80, 0x90])
    t2 = time.monotonic(); l = rx(wp); dt = time.monotonic() - t2
    ok(l == "RX " + rel.hex() and 0.7 < dt < 1.5, "no endSession from it: RELEASE COMPLETE (normal clearing) after 1 s (%.2f s)" % dt)
    time.sleep(0.2); t1 = time.monotonic(); time.sleep(0.4)
    ok(not rings(d, t1), "a panel answered: no more ring sound (its voice comes from lancap-events)")
    ok(rx(wp) == "FIN", "and FIN")
    wp.cmd("close"); wp.get()
    wp.cmd("udp", ras_exp("DRQ", new, 0x0501).hex())
    l = wp.get(); ok(l == "UDP " + ras_exp("DCF", new, 0x0501).hex(), "the wallpad's DRQ is answered by the broker (DCF)")
    ctl.cmd("OPEN %s %d 8" % (SRV, port))
    ok(rx_kind(st, new)[0] == "W.INFOO", "OPEN: the station gets the \"OPEN\" INFORMATION")
    ok(ctl.get() == "ACK %s 8" % key, "ACK for OPEN")
    ctl.cmd("BYE %s %d" % (SRV, port))
    ok(rx_kind(st, new)[0] == "W.END", "BYE: endSession to the station")
    st.cmd("send", F("S.END", new).hex())
    ok(rx_kind(st, new)[0] == "W.REL", "after the station's endSession: RELEASE COMPLETE")
    ok(rx(st) == "FIN", "and FIN")
    st.cmd("close"); st.get()
    a = gk_next(); s2 = a[1] << 8 | a[2] if a else -1
    ok(a is not None and a == ras_exp("DRQ", new, s2) and s2 == (seq + 1) & 0xffff, "DRQ to the gatekeeper (number %d after %d)" % (s2, seq))
    ok(ctl.get() == "END %s closed" % key, "END to lancap-events")
    gk.drain(0.3); ctl.drain(0.3)

    # ---------------------------------------------------------------- B: answered on the wallpad
    print("== B: answered on the wallpad, which also hangs up", flush=True)
    port, new = ring(0x0203)
    key = "%s:%d" % (SRV, port)
    wp.get(); rx(wp); gk_next(); ctl.get()
    rx_kind(st, new, 1.0)
    wp.cmd("send", F("W.CONNECT", new).hex()); rx_kind(wp, new)
    for _ in range(6): rx_kind(st, new, 2.0)
    # the second video update about 2.6 s after CONNECT (as in A): read here, or on a slow run (ASan) it came in front of
    # the wallpad's OPEN below and every later check was one message behind (seen 2026-12-11)
    k2, _ = rx_kind(st, new, 3.0)
    ok(k2 == "W.MISC", "the second video update about 2.6 s after CONNECT (got %s)" % k2)
    t0 = time.monotonic(); time.sleep(1.0)
    rg = rings(d, t0)
    ok(25 <= len(rg) <= 40 and all(p == 40000 for _, _, p in rg) and
       all((b - a) & 0xffff == 1 for (_, a, _), (_, b, _) in zip(rg, rg[1:])),
       "before an answer the station gets the ring sound: %d packets in 1 s, from 40000, in sequence" % len(rg))
    wp.cmd("rtp", "b-before")
    ok(not heard(d, "b-before"), "the wallpad's sound before it answers does not reach the station (live microphone)")
    wp.cmd("send", F("W.INFOC", new).hex())
    ok(rx_kind(st, new)[0] == "W.INFOC", "the wallpad's answer goes to the station")
    time.sleep(0.2); t1 = time.monotonic(); time.sleep(0.5)
    ok(not rings(d, t1), "after it answered: no more ring sound")
    wp.cmd("rtp", "b-after")
    ok(heard(d, "b-after"), "after it answered its sound does")
    ctl.cmd("ANSWER %s %d 9" % (SRV, port))
    ok(ctl.get() == "TAKEFAIL %s wallpad" % key, "a panel's ANSWER after that: TAKEFAIL wallpad")
    wp.cmd("send", F("W.INFOO", new).hex())
    g = rx_kind(st, new)
    ok(g[0] == "W.INFOO", "the wallpad's OPEN goes to the station (got %s %s)" % (g[0], g[1].hex()[:80] if g[1] else ""))
    wp.cmd("send", F("W.END", new).hex())
    ok(rx_kind(wp, new)[0] == "S.END", "the wallpad's endSession is answered")
    g = rx_kind(st, new)
    ok(g[0] == "W.END", "and the station gets endSession (got %s)" % g[0])
    st.cmd("send", F("S.END", new).hex())
    ok(rx_kind(st, new)[0] == "W.REL" and rx(st) == "FIN", "then RELEASE COMPLETE and FIN to the station")
    ok(rx(wp, 0.5) is None, "the wallpad's side stays open for its RELEASE COMPLETE")
    wp.cmd("send", F("W.REL", new).hex())
    ok(rx(wp) == "FIN", "the wallpad's RELEASE COMPLETE: FIN")
    wp.cmd("close"); wp.get(); st.cmd("close"); st.get()
    a = gk_next(); ok(a is not None and a[0] == 0x3e, "DRQ to the gatekeeper")
    ok(ctl.get() == "END %s closed" % key, "END to lancap-events")
    gk.drain(0.3); ctl.drain(0.3); st.drain(0.3); wp.drain(0.3)

    # ---------------------------------------------------------------- B2: the station hangs up while it rings
    print("== B2: the station hangs up while it rings (as the B2 door did, 2026-12-09)", flush=True)
    port, new = ring(0x0209)
    key = "%s:%d" % (SRV, port)
    wp.get(); rx(wp); gk_next(); ctl.get()
    rx_kind(st, new, 1.0)
    wp.cmd("send", F("W.CONNECT", new).hex()); rx_kind(wp, new)
    for _ in range(6): rx_kind(st, new, 2.0)
    # the station waits 0.29 s for its RELEASE COMPLETE, the broker 1 s: the steps below stay well inside that
    st.cmd("send", F("S.END", new).hex()); t_end = time.monotonic()
    ok(rx_kind(st, new)[0] == "W.END", "the station's endSession is answered with endSession")
    ok(rx_kind(wp, new)[0] == "S.END", "the wallpad gets endSession")
    ok(rx(wp, 0.15) is None, "and no RELEASE COMPLETE before its own endSession")
    wp.cmd("send", F("W.END", new).hex()); t2 = time.monotonic()
    l = rx(wp); dt = time.monotonic() - t2
    rel = bytes([8, 2, new[2] & 0x7f, new[3], 0x5a, 8, 2, 0x80, 0x90])
    ok(l == "RX " + rel.hex() and 0.2 < dt < 0.7, "its endSession: RELEASE COMPLETE about 0.3 s later (%.2f s)" % dt)
    ok(rx(wp) == "FIN", "and FIN to the wallpad")
    ok(rx(st, 0.05) is None, "no RELEASE COMPLETE from the broker: the station that ended releases")
    ok(not rings(d, t_end + 0.1), "the call is ending: no more ring sound")
    st_rel = q931(0, 0x5a, b"\x08\x02\x80\x90" + uu(b"\x05\x35\xc0" + HDR + b"\x58\x58\x00\x11\x00", REF_CALL, b"[st]"))
    st.cmd("send", bytes([8, 2, new[2] & 0x7f, new[3]]).hex() + st_rel[4:].hex())
    ok(rx(st) == "FIN", "the station's RELEASE COMPLETE: FIN")
    a = gk_next(); ok(a is not None and a[0] == 0x3e, "DRQ to the gatekeeper")
    st.cmd("close"); st.get(); wp.cmd("close"); wp.get()
    ok(ctl.get() == "END %s closed" % key, "END to lancap-events")
    gk.drain(0.3); ctl.drain(0.3); st.drain(0.3); wp.drain(0.3)

    # ---------------------------------------------------------------- C: a SETUP the script does not know
    print("== C: another SETUP: passed to the wallpad as before", flush=True)
    wp.cmd("listen"); wp.get()
    st.cmd("connect"); port = int(st.get().split()[1])
    odd = new_call(port, 0x0204) + b"\x00"
    st.cmd("send", odd.hex())
    ok(wp.get() == "ACCEPT" and rx(wp) == "RX " + odd.hex(), "the wallpad gets it")
    wp.cmd("send", "0802820401")
    ok(rx(st) == "RX 0802820401", "and the station the wallpad's answer, as it came")
    ok(gk.get(0.5) is None and ctl.get(0.3) is None, "no ARQ from the broker, no EP")
    st.cmd("close"); st.get()
    ok(rx(wp) == "FIN", "the station's close reaches the wallpad")
    wp.cmd("close"); wp.get()
    st.drain(0.3); wp.drain(0.3)

    # ---------------------------------------------------------------- G: a station without a script of its own
    print("== G: a station without a script (%s, %s): answered through the template call-b2.conf" % (ST3[0], ST3[1].decode()), flush=True)
    m3 = messages(ST3)
    port, new = ring(0x0210, sta=ST3, mm=m3)
    key = "%s:%d" % (ST3[0], port)
    r3 = ras_payloads(ST3, port=port)   # the DRQ: the template's port after the address is this call's (from the SETUP)
    ok(wp.get() == "ACCEPT" and rx(wp) == "RX " + new.hex(), "the wallpad rings (the station's SETUP as it came)")
    a = gk_next(); seq = a[2] << 8 | a[3] if a else -1
    ok(a is not None and a == ras_exp("ARQ", new, seq, m3, r3),
       "ARQ: byte for byte what station 3's own script would send (its number in 2 bytes per character and 4-bit digits)")
    l = ctl.get(); ok(l == "EP %s %s %s template" % (key, ST3[1].decode(), ST3[0]), "EP: its number, address, template (%s)" % l)
    k, _ = rx_kind(st, new, 1.0, m3); ok(k == "W.ALERT", "ALERTING (%s)" % k)
    got = [rx_kind(st, new, 2.0, m3)[0] for _ in range(6)]
    ok(got == ["W.CONNECT", "W.TCS", "W.MSD", "W.FC", "W.FC", "W.MISC"], "CONNECT and H.245, as its own script's: %s" % got)
    ctl.cmd("ANSWER %s %d 11" % (ST3[0], port))
    ev = [ctl.get(), ctl.get()]
    ok(ev == ["TAKEN " + key, "ACK %s 11" % key], "ANSWER: TAKEN, ACK (%s)" % ev)
    ok(rx_kind(st, new, 2.0, m3)[0] == "W.INFOC", "the station gets \"CONNECT\"")
    rel = bytes([8, 2, new[2] & 0x7f, new[3], 0x5a, 8, 2, 0x80, 0x90])
    ok(rx(wp) == "RX " + rel.hex() and rx(wp) == "FIN", "the wallpad is released (RELEASE COMPLETE, FIN)")
    wp.cmd("close"); wp.get()
    ctl.cmd("OPEN %s %d 12" % (ST3[0], port))
    ok(rx_kind(st, new, 2.0, m3)[0] == "W.INFOO" and ctl.get() == "ACK %s 12" % key, "OPEN: \"OPEN\" to the station, ACK")
    ctl.cmd("BYE %s %d" % (ST3[0], port))
    ok(rx_kind(st, new, 2.0, m3)[0] == "W.END", "BYE: endSession")
    st.cmd("send", F("S.END", new, m3).hex())
    ok(rx_kind(st, new, 2.0, m3)[0] == "W.REL" and rx(st) == "FIN", "RELEASE COMPLETE, FIN")
    st.cmd("close"); st.get()
    a = gk_next(); s2 = a[1] << 8 | a[2] if a else -1
    ok(a is not None and a == ras_exp("DRQ", new, s2, m3, r3), "DRQ: station 3's address and this call's port")
    ok(ctl.get() == "END %s closed" % key, "END to lancap-events")
    port3 = port
    gk.drain(0.3); ctl.drain(0.3); st.drain(0.3); wp.drain(0.3)

    # ---------------------------------------------------------------- H: another device type
    print("== H: a station of another device type (%s, its SETUP 1 byte longer): refused, to the wallpad" % ST4[0], flush=True)
    m4 = messages(ST4, extra=b"\x01")
    port, new = ring(0x0211, sta=ST4, mm=m4)
    ok(wp.get() == "ACCEPT" and rx(wp) == "RX " + new.hex(), "the wallpad gets its SETUP as it came")
    wp.cmd("send", "0802821101")
    ok(rx(st) == "RX 0802821101", "and the station the wallpad's answer")
    ok(gk.get(0.5) is None and ctl.get(0.3) is None, "no ARQ from the broker, no EP")
    st.cmd("close"); st.get()
    ok(rx(wp) == "FIN", "the station's close reaches the wallpad")
    wp.cmd("close"); wp.get()
    port4 = port
    st.drain(0.3); wp.drain(0.3); ctl.drain(0.3)

    # ---------------------------------------------------------------- STATUS
    print("== STATUS (from another socket than lancap-events')", flush=True)
    ctl.cmd("query")
    q = []
    while (l := ctl.get(3)) is not None:
        q.append(l[2:]) if l.startswith("Q ") else None
        if l in ("Q STATUS end", "Q timeout"): break
    print("  " + "\n  ".join(q), flush=True)
    ok(any(re.fullmatch(r"STATUS script \S+/call-b2\.conf caller=10\.99\.0\.9 conf=2 ok=1 template", l) for l in q) and
       any(re.fullmatch(r"STATUS script \S+/call\.conf caller=10\.99\.0\.1 conf=2 ok=1", l) for l in q), "the scripts, the template marked")
    ok(any(re.fullmatch(r"STATUS template \S+/call-b2\.conf", l) for l in q), "the template")
    ok(any(re.fullmatch(r"STATUS call \d+ 10\.99\.0\.3:%d 9\*13# template \S+/call-b2\.conf" % port3, l) for l in q),
       "station 3's call: through the template")
    ok(any(re.fullmatch(r"STATUS call \d+ 10\.99\.0\.4:%d 9\*14# wallpad setup differs from the template \(its length\)" % port4, l)
           for l in q), "station 4's call: to the wallpad, why")
    ok(any(re.fullmatch(r"STATUS call \d+ 10\.99\.0\.1:\d+ 9\*12# own", l) for l in q), "station 1's calls: its own script")
    ok(q and q[-1] == "STATUS end", "STATUS end")

    # ---------------------------------------------------------------- D: no wallpad, the station gives up
    print("== D: the wallpad refuses; the station closes while it rings", flush=True)
    wp.cmd("refuse"); wp.get()
    port, new = ring(0x0205, wallpad=False)
    key = "%s:%d" % (SRV, port)
    gk_next(); l = ctl.get()
    ok(l == "EP %s 9*12# %s own" % (key, SRV), "EP without the wallpad, to lancap-events still (a STATUS query does not take the events: %s)" % l)
    got = [rx_kind(st, new, 2.0)[0] for _ in range(7)]
    ok(got[:2] == ["W.ALERT", "W.CONNECT"], "the station is answered without the wallpad: %s" % got[:3])
    st.cmd("close"); st.get()
    a = gk_next(); ok(a is not None and a[0] == 0x3e, "the station's close: DRQ")
    ok(ctl.get() == "END %s closed" % key, "END to lancap-events")
    for x in (gk, st, wp, ctl): x.p.kill()
    print("ALL PASS" if not FAILS else "FAILED: %d" % len(FAILS), flush=True)
    return 1 if FAILS else 0

def check_events(d, m, ids, gk, st, wp, ring, rx, rx_kind, gk_next, F):
    def pad_n(pat):
        try: return sum(1 for l in open(d + "/pad.txt", errors="replace") if re.search(r"seq \d+: " + pat + r"(\|\d+)?$", l.strip()))
        except OSError: return 0
    def until(f, t=5.0):
        end = time.monotonic() + t
        while time.monotonic() < end:
            if f(): return True
            time.sleep(0.1)
        return False
    def pad_cmd(c):
        with open(d + "/cmd", "a") as f: f.write(c + "\n")
    print("== E: lancap-events and a pad: ANSWER, OPEN, HANGUP", flush=True)
    wp.cmd("elev"); ok(wp.get(5) == "ELEV ok", "the wallpad's elevator request (proves its address to lancap-events)")
    time.sleep(1)
    n_ring = pad_n(r"DOOR\|ring\|12")
    port, new = ring(0x0206)
    ok(wp.get() == "ACCEPT" and rx(wp) == "RX " + new.hex(), "the wallpad rings")
    gk_next()
    ok(until(lambda: pad_n(r"DOOR\|ring\|12") > n_ring), "the pad rings (DOOR|ring|12)")
    got = [rx_kind(st, new, 2.0)[0] for _ in range(7)]
    ok(got[:2] == ["W.ALERT", "W.CONNECT"], "the station is answered by the broker: %s" % got[:2])
    time.sleep(0.5)
    pad_cmd("ANSWER|12")
    ok(rx_kind(st, new, 4)[0] == "W.INFOC", "the pad's ANSWER: the station gets \"CONNECT\"")
    ok(until(lambda: pad_n(r"RES\|ANSWER\|OK") > 0), "the pad: RES|ANSWER|OK")
    rel = bytes([8, 2, new[2] & 0x7f, new[3], 0x5a, 8, 2, 0x80, 0x90])
    ok(rx(wp) == "RX " + rel.hex() and rx(wp) == "FIN", "the wallpad is released (it had not connected: RELEASE COMPLETE, FIN)")
    wp.cmd("close"); wp.get()
    pad_cmd("OPEN")
    ok(rx_kind(st, new, 4)[0] == "W.INFOO", "the pad's OPEN: the station gets \"OPEN\"")
    ok(until(lambda: pad_n(r"RES\|OPEN\|SENT") > 0), "the pad: RES|OPEN|SENT")
    n_end = pad_n(r"DOOR\|end\|12")
    pad_cmd("HANGUP")
    ok(rx_kind(st, new, 4)[0] == "W.END", "the pad's HANGUP: endSession to the station")
    st.cmd("send", F("S.END", new).hex())
    ok(rx_kind(st, new)[0] == "W.REL" and rx(st) == "FIN", "then RELEASE COMPLETE and FIN")
    st.cmd("close"); st.get()
    a = gk_next(); ok(a is not None and a[0] == 0x3e, "DRQ to the gatekeeper")
    ok(until(lambda: pad_n(r"DOOR\|end\|12") > n_end), "the pad: DOOR|end|12")

    print("== F: answered on the wallpad; the wallpad's own release is not the call's end, the broker's END is", flush=True)
    time.sleep(1)
    n_end = pad_n(r"DOOR\|end\|12")
    port, new = ring(0x0207)
    wp.get(); rx(wp); gk_next()
    for _ in range(7): rx_kind(st, new, 2.0)
    wp.cmd("send", F("W.CONNECT", new).hex()); rx_kind(wp, new)
    wp.cmd("send", F("W.INFOC", new).hex())
    ok(rx_kind(st, new)[0] == "W.INFOC", "the wallpad's answer goes to the station")
    ok(until(lambda: pad_n(r"DOOR\|talk\|12\|wallpad") > 0), "the pad: DOOR|talk|12|wallpad")
    pad_cmd("ANSWER|12")
    ok(until(lambda: pad_n(r"RES\|ANSWER\|LOST\|wallpad") > 0), "the pad's ANSWER then: LOST|wallpad")
    wp.cmd("send", F("W.END", new).hex()); rx_kind(wp, new)
    ok(rx_kind(st, new)[0] == "W.END", "the wallpad hangs up: endSession to the station")
    wp.cmd("send", F("W.REL", new).hex())
    ok(rx(wp) == "FIN", "its RELEASE COMPLETE: FIN")
    wp.cmd("close"); wp.get()
    time.sleep(0.5)
    ok(pad_n(r"DOOR\|end\|12") == n_end, "the wallpad's own release does not end the call for the pads yet")
    st.cmd("send", F("S.END", new).hex())
    ok(rx_kind(st, new)[0] == "W.REL" and rx(st) == "FIN", "the station's endSession: RELEASE COMPLETE, FIN")
    st.cmd("close"); st.get()
    ok(until(lambda: pad_n(r"DOOR\|end\|12") > n_end), "then the pads get DOOR|end|12")
    for x in (gk, st, wp): x.p.kill()
    print("ALL PASS" if not FAILS else "FAILED: %d" % len(FAILS), flush=True)
    return 1 if FAILS else 0

if __name__ == "__main__":
    a = sys.argv[1:]
    if a[0] == "script": write_script(a[1], a[2], a[3], (a[4], a[5].encode()) if len(a) > 5 else ST1)
    elif a[0] == "gk": gk_role()
    elif a[0] in ("station", "wallpad"): tcp_role(a[0])
    elif a[0] == "ctl": ctl_role(a[1])
    elif a[0] == "check": sys.exit(check(a[1]))
    elif a[0] == "events": sys.exit(check(a[1], events=True))
