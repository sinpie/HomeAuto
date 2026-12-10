"""Crafted frames on the two wired ports for scripts/test-corner-capture-netns.sh: how the capture copes with the order,
splitting and timing of what it reads (car alerts on 7001, lobby call signalling on 1720, the wallpad's elevator request).

Runs as root in a network namespace that holds BOTH far ends of the box's ports (srv0 -> wan0, wp0 -> lan0) without
addresses: every frame is built here (Ethernet, IPv4, TCP with checksums) and sent on a packet socket, so segments can be
split, repeated, reordered or sent a few microseconds apart, which real TCP stacks do not do on request. Nothing answers.

  py corner_wire.py check DIR     DIR/pad.log: a v1 pad (tests/corner_pad.py pad), DIR/ev.log: lancap-events' log,
                                  DIR/learned.conf: its LEARN_FILE

Test values only (station "9003", building "101", plate "4684" ...): no real building, station or plate data."""
import os, re, socket, struct, sys, time

def nodoorid(l):   # the call's id at the end of DOOR lines (C lancap-events, WALLPAD_PROXY.md 7.5): checked in test-rec-netns.sh
    f = l.split("|")
    if f[0] == "DOOR" and len(f) > 1 and len(f) >= {"ring": 4, "end": 4, "talk": 5, "open": 5}.get(f[1], 99) and f[-1].isdigit():
        return "|".join(f[:-1])
    return l


SRV_IP, CALLER_IP, WP_IP, NB_IP = "10.99.0.1", "10.99.0.163", "10.99.0.2", "10.99.0.77"
PSH, ACK, FIN, RST, SYN = 0x08, 0x10, 0x01, 0x04, 0x02


def mac(s):
    return bytes.fromhex(s.replace(":", ""))


def csum(b):
    if len(b) % 2:
        b += b"\0"
    s = sum(struct.unpack(">%dH" % (len(b) // 2), b))
    while s >> 16:
        s = (s & 0xffff) + (s >> 16)
    return ~s & 0xffff


IPID = [0x100]


def tcp_frame(dmac, smac, sip, dip, sp, dp, seq, ack, flags, data=b""):
    si, di = socket.inet_aton(sip), socket.inet_aton(dip)
    tcp = struct.pack(">HHIIBBHHH", sp, dp, seq & 0xffffffff, ack & 0xffffffff, 5 << 4, flags, 4096, 0, 0) + data
    c = csum(si + di + struct.pack(">BBH", 0, 6, len(tcp)) + tcp)
    tcp = tcp[:16] + struct.pack(">H", c) + tcp[18:]
    IPID[0] += 1
    ip = struct.pack(">BBHHHBBH4s4s", 0x45, 0, 20 + len(tcp), IPID[0] & 0xffff, 0x4000, 64, 6, 0, si, di)
    ip = ip[:10] + struct.pack(">H", csum(ip)) + ip[12:]
    f = dmac + smac + b"\x08\x00" + ip + tcp
    return f + b"\0" * (60 - len(f)) if len(f) < 60 else f


def arp_req(smac, sip, tip):
    return (b"\xff" * 6 + smac + b"\x08\x06" + struct.pack(">HHBBH", 1, 0x0800, 6, 4, 1) + smac + socket.inet_aton(sip)
            + b"\0" * 6 + socket.inet_aton(tip)).ljust(60, b"\0")


class Port:
    def __init__(self, ifname):
        self.s = socket.socket(socket.AF_PACKET, socket.SOCK_RAW)
        self.s.bind((ifname, 0))
        self.mac = mac(open("/sys/class/net/%s/address" % ifname).read().strip())

    def send(self, f):
        self.s.send(f)


class Flow:
    """one direction of a TCP connection: next sequence number kept here"""

    def __init__(self, port, dmac, smac, sip, dip, sp, dp, seq=1000):
        self.port, self.dmac, self.smac, self.sip, self.dip, self.sp, self.dp = port, dmac, smac, sip, dip, sp, dp
        self.seq, self.ack = seq, 5000

    def frame(self, data=b"", flags=PSH | ACK, seq=None):
        f = tcp_frame(self.dmac, self.smac, self.sip, self.dip, self.sp, self.dp, self.seq if seq is None else seq,
                      self.ack, flags, data)
        if seq is None:
            self.seq += len(data) + (1 if flags & (FIN | SYN) else 0)
        return f

    def send(self, data=b"", flags=PSH | ACK, seq=None):
        self.port.send(self.frame(data, flags, seq))


tpkt = lambda m: bytes([3, 0]) + (len(m) + 4).to_bytes(2, "big") + m


def setup_msg(cref, station=b"9003"):
    cpn, called = b"101*" + station + b"#", b"101*0101#"
    return tpkt(bytes([8, 2, cref >> 8, cref & 255, 5]) + bytes.fromhex("0404038818886c") + bytes([len(cpn) + 1, 0x81]) + cpn
                + b"\x70" + bytes([len(called) + 1, 0x81]) + called + bytes.fromhex("7e0003052000"))


def wp_connect(cref):
    return tpkt(bytes([8, 2, (cref >> 8) | 0x80, cref & 255, 7]) + bytes.fromhex("7e0003052200"))


def wp_info(cref, text):
    uu = bytes.fromhex("05348006000891") + bytes([0x10, len(text)]) + text.encode() + bytes.fromhex("06800180")
    return tpkt(bytes([8, 2, (cref >> 8) | 0x80, cref & 255, 0x7b, 0x7e]) + len(uu).to_bytes(2, "big") + uu)


def release(cref, from_wp=False):
    return tpkt(bytes([8, 2, (cref >> 8) | (0x80 if from_wp else 0), cref & 255, 0x5a, 8, 2, 0x80, 0x90]))


def car_msg(hhmm, plate, day="20261207"):
    return bytes.fromhex("00000000021201010014000002000001") + (day + hhmm + plate).encode()


# ---------------------------------------------------------------- checker
FAILS = []


def ok(c, what):
    print(("PASS " if c else "FAIL ") + what, flush=True)
    if not c:
        FAILS.append(what)


class Log:
    def __init__(self, path):
        self.path = path

    def lines(self):
        try:
            return open(self.path, errors="replace").read().splitlines()
        except OSError:
            return []


def pad_rx(d, since=0.0):
    """[(time, line)] the pad received since a time"""
    out = []
    for l in Log(d + "/pad.log").lines():
        m = re.match(r"^(\d+\.\d+) RX (.*)$", l)
        if m and float(m.group(1)) >= since:
            out.append((float(m.group(1)), nodoorid(m.group(2))))
    return out


def wait_pad(d, since, pred, t=2.0):
    end = time.monotonic() + t
    while time.monotonic() < end:
        r = pad_rx(d, since)
        if pred([x[1] for x in r]):
            return r
        time.sleep(0.02)
    return pad_rx(d, since)


def ev_count(d, s):
    return sum(1 for l in Log(d + "/ev.log").lines() if s in l)


def check(d):
    srv, wp = Port("srv0"), Port("wp0")
    hop = srv.mac   # the apartment gateway / servers: srv0's MAC
    unknown = mac("02:00:00:00:00:99")   # nobody has it: the bridge floods it to both ports
    nb_mac = mac("02:00:00:00:00:77")    # a neighbour on the apartment side
    port = [20000]

    def call(cref):
        """a lobby call: caller -> wallpad and back, a new caller port each time"""
        port[0] += 1
        c = Flow(srv, wp.mac, srv.mac, CALLER_IP, WP_IP, port[0], 1720, seq=100000 * cref)
        w = Flow(wp, srv.mac, wp.mac, WP_IP, CALLER_IP, 1720, port[0], seq=200000 * cref)
        return c, w

    def door_lines(r):
        return [l for l in r if re.match(r"^(DOOR|RING)\|", l)]

    def ends(c, w):   # FINs both ways (the call is over already)
        c.send(flags=FIN | ACK); w.send(flags=FIN | ACK)

    # ---------------------------------------------------------------- the wallpad's request, its arrival read later
    print("== the wallpad's elevator request: its arrival on the wallpad port is known only 0.4 s after it", flush=True)
    t0 = time.monotonic()
    # a neighbour's request flooded from the apartment side (its MAC arrives on the apartment port, also only later)
    Flow(srv, unknown, nb_mac, NB_IP, SRV_IP, 50111, 7020).send(bytes.fromhex("2f01e005120a120101000000ff"))
    # the wallpad's own request: the first frame ever seen from its MAC, a data segment (the arrival capture skips those)
    Flow(wp, hop, wp.mac, WP_IP, SRV_IP, 50222, 7020).send(bytes.fromhex("2f01e005120a120101000000ff"))
    time.sleep(0.4)
    srv.send(arp_req(nb_mac, NB_IP, SRV_IP))
    wp.send(arp_req(wp.mac, WP_IP, SRV_IP))
    ta = time.monotonic()
    r = wait_pad(d, t0, lambda ls: any(l == "WALLPAD|" + WP_IP for l in ls), 3.0)
    got = [x for x in r if x[1] == "WALLPAD|" + WP_IP]
    ok(got and got[0][0] - ta < 1.5, "the wallpad's address is proven from it once its arrival is known (%.2f s after the ARP)"
       % (got[0][0] - ta if got else -1))
    ok(not any(l.startswith("WALLPAD|" + NB_IP) for _, l in r), "the neighbour's flooded request is not taken")
    ok(ev_count(d, "poll: learned values learned") == 1, "the request was learned once (log)")
    ok(ev_count(d, "request from " + nb_mac.hex(":") + " not taken") == 1, "the neighbour's request: logged as not taken")
    time.sleep(0.5)

    # ---------------------------------------------------------------- a whole call in about a millisecond, both ports
    print("== a whole call within about 1 ms, the two ports interleaved", flush=True)
    c, w = call(1)
    t0 = time.monotonic()
    seq = [(c, setup_msg(0x0101)), (w, wp_connect(0x0101)), (w, wp_info(0x0101, "CONNECT")), (w, wp_info(0x0101, "OPEN")),
           (c, release(0x0101))]
    fr = [(f.port, f.frame(m)) for f, m in seq]
    tb = time.monotonic()
    for p, f in fr:
        p.send(f)
    burst = time.monotonic() - tb
    ends(c, w)
    want = ["RING|1", "DOOR|ring|9003", "DOOR|talk|9003|wallpad", "DOOR|open|9003|wallpad", "DOOR|end|9003"]
    r = wait_pad(d, t0, lambda ls: "DOOR|end|9003" in ls, 3.0)
    dl = door_lines([x[1] for x in r])
    ok(dl == want, "pad lines in order, each once (5 frames in %.2f ms): %s" % (burst * 1000, dl))
    ok(r and r[-1][0] - tb < 1.5, "all within 1.5 s (%.2f s)" % (r[-1][0] - tb if r else -1))
    time.sleep(0.5)

    # ---------------------------------------------------------------- end and a new ring in the same millisecond
    print("== one call ends and the next rings less than 1 ms later", flush=True)
    c1, w1 = call(2)
    t0 = time.monotonic()
    c1.send(setup_msg(0x0102)); w1.send(wp_connect(0x0102))
    wait_pad(d, t0, lambda ls: "DOOR|ring|9003" in ls, 2.0)
    c2, w2 = call(3)
    t1 = time.monotonic()
    f1, f2 = c1.frame(release(0x0102)), c2.frame(setup_msg(0x0103, b"9004"))
    srv.send(f1); srv.send(f2)
    r = wait_pad(d, t1, lambda ls: "DOOR|ring|9004" in ls, 2.0)
    dl = door_lines([x[1] for x in r])
    ok(dl == ["DOOR|end|9003", "DOOR|ring|9004"], "the end of the first, then the second rings: %s" % dl)
    w2.send(wp_connect(0x0103)); w2.send(wp_info(0x0103, "CONNECT"))
    r = wait_pad(d, t1, lambda ls: "DOOR|talk|9004|wallpad" in ls, 2.0)
    ok("DOOR|talk|9004|wallpad" in [x[1] for x in r], "the second call goes on (answered on the wallpad)")
    c2.send(release(0x0103)); ends(c1, w1); ends(c2, w2)
    wait_pad(d, t1, lambda ls: "DOOR|end|9004" in ls, 2.0)
    time.sleep(0.5)

    # ---------------------------------------------------------------- SETUP split, repeated, reordered
    def ring_case(name, cref, send_setup, want_ring=True):
        c, w = call(cref)
        t0 = time.monotonic()
        send_setup(c, setup_msg(cref))
        r = wait_pad(d, t0, lambda ls: "DOOR|ring|9003" in ls, 2.0)
        time.sleep(0.3)
        n = sum(1 for _, l in pad_rx(d, t0) if l == "DOOR|ring|9003")
        ok(n == 1, "%s: rings once (%d)" % (name, n))
        w.send(wp_connect(cref)); c.send(release(cref)); ends(c, w)
        wait_pad(d, t0, lambda ls: "DOOR|end|9003" in ls, 2.0)
        time.sleep(0.3)

    print("== SETUP in three segments (PSH on each)", flush=True)
    def three(c, m):
        a, b = len(m) // 3, 2 * len(m) // 3
        c.send(m[:a]); c.send(m[a:b]); c.send(m[b:])
    ring_case("SETUP in three segments", 0x0110, three)

    print("== SETUP in three segments, PSH only on the last (as a sender may cut one message)", flush=True)
    def three_nopsh(c, m):
        a, b = len(m) // 3, 2 * len(m) // 3
        c.send(m[:a], ACK); c.send(m[a:b], ACK); c.send(m[b:])
    ring_case("SETUP in three segments, PSH only on the last", 0x0111, three_nopsh)

    print("== SETUP sent twice (a retransmission)", flush=True)
    def twice(c, m):
        s0 = c.seq
        c.send(m); c.send(m, seq=s0)
    ring_case("SETUP and its retransmission", 0x0112, twice)

    print("== SETUP: the first part, then a retransmission of the whole message (overlap)", flush=True)
    def overlap(c, m):
        s0 = c.seq
        c.send(m[:20]); c.send(m, seq=s0); c.seq = s0 + len(m)
    ring_case("first part then the whole message again", 0x0113, overlap)

    print("== SETUP in two segments, the second arrives first", flush=True)
    def reorder(c, m):
        s0 = c.seq
        f1 = c.frame(m[:20]); f2 = c.frame(m[20:])
        c.port.send(f2); time.sleep(0.002); c.port.send(f1)
    ring_case("SETUP segments out of order", 0x0114, reorder)

    print("== SETUP in two segments, the first lost and sent again with the second (as TCP retransmits)", flush=True)
    def lost_first(c, m):
        s0 = c.seq
        c.frame(m[:20]); f2 = c.frame(m[20:])
        c.port.send(f2); time.sleep(0.2); c.send(m, seq=s0)
    ring_case("first segment lost, then both again in one", 0x0115, lost_first)

    # ---------------------------------------------------------------- two messages in one segment, one over three
    print("== two messages in one segment (the wallpad's CONNECT and OPEN)", flush=True)
    c, w = call(0x20)
    t0 = time.monotonic()
    c.send(setup_msg(0x0120)); w.send(wp_connect(0x0120))
    wait_pad(d, t0, lambda ls: "DOOR|ring|9003" in ls, 2.0)
    w.send(wp_info(0x0120, "CONNECT") + wp_info(0x0120, "OPEN"))
    r = wait_pad(d, t0, lambda ls: "DOOR|open|9003|wallpad" in ls, 2.0)
    dl = door_lines([x[1] for x in r])
    ok(dl[-2:] == ["DOOR|talk|9003|wallpad", "DOOR|open|9003|wallpad"], "talk, then open: %s" % dl)
    print("== RELEASE COMPLETE over three segments, then repeated", flush=True)
    m = release(0x0120)
    s0 = c.seq
    c.send(m[:3]); c.send(m[3:7]); c.send(m[7:])
    c.send(m, seq=s0)
    r = wait_pad(d, t0, lambda ls: "DOOR|end|9003" in ls, 2.0)
    time.sleep(0.3)
    n = sum(1 for _, l in pad_rx(d, t0) if l == "DOOR|end|9003")
    ok(n == 1, "the call ends once (%d)" % n)
    ends(c, w)
    time.sleep(0.5)

    # ---------------------------------------------------------------- car alerts
    def car_case(name, send, want):
        t0 = time.monotonic()
        port[0] += 1
        f = Flow(srv, wp.mac, srv.mac, SRV_IP, WP_IP, port[0], 7001, seq=777000 + port[0])
        send(f)
        f.send(flags=FIN | ACK)
        r = wait_pad(d, t0, lambda ls: sum(l.startswith("CAR|") for l in ls) >= len(want), 2.0)
        time.sleep(0.4)
        got = [l for _, l in pad_rx(d, t0) if l.startswith("CAR|")]
        ok(got == want, "%s: %s" % (name, got))

    print("== car alerts", flush=True)
    car_case("one alert in one segment", lambda f: f.send(car_msg("1830", "1111")), ["CAR|in|18:30|1111"])
    car_case("the same alert repeated (retransmission)", lambda f: (f.send(car_msg("1831", "2222")), f.send(car_msg("1831", "2222"), seq=f.seq - 32)),
             ["CAR|in|18:31|2222"])
    car_case("one alert split over two segments", lambda f: (f.send(car_msg("1832", "3333")[:16]), f.send(car_msg("1832", "3333")[16:])),
             ["CAR|in|18:32|3333"])
    car_case("two alerts in one segment", lambda f: f.send(car_msg("1833", "4444") + car_msg("1834", "5555")),
             ["CAR|in|18:33|4444", "CAR|in|18:34|5555"])
    car_case("two alerts on one connection, 0.2 ms apart", lambda f: (f.send(car_msg("1835", "6666")), f.send(car_msg("1836", "7777"))),
             ["CAR|in|18:35|6666", "CAR|in|18:36|7777"])

    # ---------------------------------------------------------------- many frames, very short gaps, both ports
    print("== 400 frames on both ports with gaps under 1 ms (connection openings the arrival captures read), a call in the middle", flush=True)
    noise_c = Flow(srv, unknown, nb_mac, NB_IP, SRV_IP, 50333, 7200)
    noise_w = Flow(wp, hop, wp.mac, WP_IP, SRV_IP, 50444, 7200)
    c, w = call(0x30)
    t0 = time.monotonic()
    fr = []
    for i in range(200):
        noise_c.sp = noise_w.sp = 30000 + i
        fr.append((srv, noise_c.frame(flags=SYN)))
        fr.append((wp, noise_w.frame(flags=SYN)))
        if i == 50: fr.append((srv, c.frame(setup_msg(0x0130))))
        if i == 52: fr.append((wp, w.frame(wp_connect(0x0130))))
        if i == 120: fr.append((wp, w.frame(wp_info(0x0130, "CONNECT"))))
        if i == 180: fr.append((srv, c.frame(release(0x0130))))
    tb = time.monotonic()
    for p, f in fr:
        p.send(f)
    burst = time.monotonic() - tb
    ends(c, w)
    r = wait_pad(d, t0, lambda ls: "DOOR|end|9003" in ls, 3.0)
    dl = door_lines([x[1] for x in r])
    ok(dl == ["RING|1", "DOOR|ring|9003", "DOOR|talk|9003|wallpad", "DOOR|end|9003"],
       "the call inside %d frames (%.1f ms): %s" % (len(fr), burst * 1000, dl))
    ok(r and r[-1][0] - tb < 2.0, "read within 2 s (%.2f s)" % (r[-1][0] - tb if r else -1))

    print("ALL PASS" if not FAILS else "FAILED: %d" % len(FAILS), flush=True)
    return 1 if FAILS else 0


if __name__ == "__main__":
    if sys.argv[1] == "check":
        sys.exit(check(sys.argv[2]))
