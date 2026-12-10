"""Fuzz lancap-relay from one side of the test network (scripts/test-fuzz-netns.sh): malformed and random frames, and TCP
links to the broker's ports driven with random segments (good and bad sequence numbers, flags, data, TPKT pieces).
Usage: relay_fuzz.py DEV MY_MAC MY_IP PEER_MAC PEER_IP SECONDS SEED [links]
Sends only on DEV (a test veth); prints counts. Test network only."""
import os, random, socket, struct, sys, time

dev, mymac, myip, pmac, pip, secs, seed = sys.argv[1:8]
links = "links" in sys.argv[8:]
safe = "safe" in sys.argv[8:]   # never claim another address with our own MAC (the address guard would stop the broker)
mac = lambda m: bytes.fromhex(m.replace(":", ""))
MY, PM = mac(mymac), mac(pmac)
MYIP, PIP = socket.inet_aton(myip), socket.inet_aton(pip)
R = random.Random(int(seed))
s = socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.htons(3))
s.bind((dev, 0))
s.setblocking(False)
PORTS = [7001, 1720, 7020, 1719, 40000, 40001, 40063, 80, 1, 65535]


def csum(b):
    if len(b) % 2:
        b += b"\0"
    t = sum(struct.unpack("!%dH" % (len(b) // 2), b))
    while t >> 16:
        t = (t & 0xFFFF) + (t >> 16)
    return ~t & 0xFFFF


def ip4(proto, payload, src=MYIP, dst=PIP, ihl=5, tot=None, frag=0, opts=b""):
    h = struct.pack("!BBHHHBBH4s4s", 0x40 | ihl, 0, tot if tot is not None else 20 + len(opts) + len(payload),
                    R.randrange(65536), frag, 64, proto, 0, src, dst) + opts
    h = h[:10] + struct.pack("!H", csum(h)) + h[12:]
    return h + payload


def tcp(sp, dp, seq, ack, flags, data=b"", win=65535, doff=5, opts=b"", src=MYIP, dst=PIP):
    h = struct.pack("!HHIIBBHHH", sp, dp, seq & 0xFFFFFFFF, ack & 0xFFFFFFFF, doff << 4, flags, win, 0, 0) + opts
    ph = src + dst + struct.pack("!BBH", 0, 6, len(h) + len(data))
    c = csum(ph + h + data)
    return h[:16] + struct.pack("!H", c) + h[18:] + data


def udp(sp, dp, data):
    return struct.pack("!HHHH", sp, dp, 8 + len(data), 0) + data


def eth(t, p, dst=PM, src=MY):
    return dst + src + struct.pack("!H", t) + p


def tpkt():
    n = R.choice([0, 3, 4, 5, 7, 100, 1400, 65535, R.randrange(65536)])
    body = os.urandom(R.randrange(0, 300))
    if R.random() < 0.3:   # Q.931-ish: protocol discriminator 8, call reference, message type (0x7b INFORMATION)
        body = bytes([8, 2, R.randrange(256), R.randrange(256), R.choice([0x05, 0x07, 0x5a, 0x7b, 0x7d])]) + body
    return struct.pack("!BBH", 3, 0, n) + body


def send(f):
    try:
        s.send(f[:1514])
        return 1
    except OSError:
        return 0


def junk():
    k = R.randrange(14)
    if k == 0:   # truncated anything
        return os.urandom(R.randrange(0, 60))
    if k == 1:   # ARP with random op/addresses, sometimes short
        a = struct.pack("!HHBBH", 1, 0x0800, 6, 4, R.choice([1, 2, 3, 0, 65535])) + (MY if safe else R.choice([MY, os.urandom(6)])) + \
            (MYIP if safe else R.choice([MYIP, PIP, os.urandom(4)])) + os.urandom(6) + (PIP if safe else R.choice([PIP, MYIP, os.urandom(4)]))
        return eth(0x0806, a[:R.randrange(0, len(a) + 1)], dst=R.choice([PM, b"\xff" * 6]))
    if k == 2:   # IPv4 header nonsense: ihl, total length, fragments, protocol
        p = os.urandom(R.randrange(0, 80))
        return eth(0x0800, ip4(R.choice([6, 17, 1, 0, 255]), p, ihl=R.randrange(16), tot=R.randrange(65536),
                               frag=R.choice([0, 0x2000, 0x1FFF, 0x4000, R.randrange(65536)])))
    if k == 3:   # TCP with odd data offset / options / flags to the broker's ports
        d = os.urandom(R.randrange(0, 200))
        return eth(0x0800, ip4(6, tcp(R.choice(PORTS + [R.randrange(65536)]), R.choice(PORTS), R.randrange(2**32), R.randrange(2**32),
                                      R.randrange(256), d, R.randrange(65536), R.randrange(16), os.urandom(R.choice([0, 4, 12, 40])))))
    if k == 4:   # UDP 1719 (registration) with random bodies, both directions' ports
        sp, dp = R.choice([(1719, 1719), (R.randrange(65536), 1719), (1719, R.randrange(65536))])
        body = os.urandom(R.choice([0, 1, 2, 5, 10, 40, 100, 400, 1400]))
        if R.random() < 0.4 and body:
            body = bytes([R.choice([0x0e, 0x0f, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16])]) + body[1:]
        return eth(0x0800, ip4(17, udp(sp, dp, body)))
    if k == 5:   # UDP with lying length
        u = struct.pack("!HHHH", 1719, 1719, R.randrange(65536), 0) + os.urandom(R.randrange(0, 50))
        return eth(0x0800, ip4(17, u))
    if k == 6:   # VLAN, IPv6, random ethertype
        return eth(R.choice([0x8100, 0x86dd, 0x88cc, R.randrange(65536)]), os.urandom(R.randrange(0, 200)))
    if k == 7:   # IPv4 options + TCP to 1720 with TPKT pieces
        return eth(0x0800, ip4(6, tcp(R.randrange(1024, 65536), 1720, R.randrange(2**32), R.randrange(2**32), 0x18, tpkt()),
                               ihl=R.choice([5, 6, 15]), opts=bytes(4 * (R.choice([5, 6, 15]) - 5))))
    if k == 8:   # from other addresses (not the peer): must pass or be ignored
        return eth(0x0800, ip4(6, tcp(R.randrange(65536), R.choice(PORTS), 1, 0, 0x02), src=os.urandom(4), dst=os.urandom(4)),
                   dst=R.choice([PM, b"\xff" * 6, os.urandom(6)]), src=os.urandom(6))
    if k == 9:   # ICMP of all kinds
        return eth(0x0800, ip4(1, bytes([R.randrange(256), R.randrange(256), 0, 0]) + os.urandom(R.randrange(0, 100))))
    if k == 10:  # the elevator port with data
        return eth(0x0800, ip4(6, tcp(R.randrange(1024, 65536), 7020, R.randrange(2**32), R.randrange(2**32), R.choice([0x18, 0x10, 0x11, 0x04, 0x02]),
                                      os.urandom(R.randrange(0, 120)))))
    if k == 11:  # poll ports (lancap-events' source ports) from the other side
        return eth(0x0800, ip4(6, tcp(7020, R.randrange(40000, 40064), R.randrange(2**32), R.randrange(2**32), R.randrange(256), os.urandom(R.randrange(0, 80)))))
    if k == 12:  # oversize / jumbo claims
        return eth(0x0800, ip4(6, tcp(1720, 1720, 0, 0, 0x18, os.urandom(1400)), tot=R.choice([65535, 1500, 40, 41])))
    return eth(0x0800, os.urandom(R.randrange(0, 1500)))


class Link:   # one TCP link to a broker port, driven with partly sane, partly random segments
    def __init__(self):
        self.sp = R.randrange(20000, 60000)
        self.dp = R.choice([7001, 1720, 7020, 7001, 1720])
        self.iss = R.randrange(2**32)
        self.seq = self.iss + 1
        self.rseq = None   # the other side's next sequence number, from its SYN-ACK
        self.t0 = time.time()
        self.steps = R.randrange(1, 40)
        send(eth(0x0800, ip4(6, tcp(self.sp, self.dp, self.iss, 0, 0x02, b"", 65535, 6, b"\x02\x04\x05\xb4"))))

    def step(self):
        self.steps -= 1
        a = self.rseq if self.rseq is not None else R.randrange(2**32)
        k = R.randrange(10)
        if k < 4:     # data in order
            d = tpkt() if self.dp == 1720 and R.random() < 0.7 else os.urandom(R.randrange(1, 600))
            send(eth(0x0800, ip4(6, tcp(self.sp, self.dp, self.seq, a, 0x18, d, R.choice([0, 1, 100, 65535]))))); self.seq += len(d)
        elif k == 4:  # retransmission / overlap / gap
            d = os.urandom(R.randrange(1, 300))
            send(eth(0x0800, ip4(6, tcp(self.sp, self.dp, self.seq + R.randrange(-500, 500), a, 0x18, d))))
        elif k == 5:  # ack only, maybe a wrong one, window 0
            send(eth(0x0800, ip4(6, tcp(self.sp, self.dp, self.seq, a + R.choice([0, 1, -1, 100000, 2**31]), 0x10, b"", R.choice([0, 65535])))))
        elif k == 6:  # FIN
            send(eth(0x0800, ip4(6, tcp(self.sp, self.dp, self.seq, a, 0x11)))); self.seq += 1
        elif k == 7:  # RST (good or bad sequence)
            send(eth(0x0800, ip4(6, tcp(self.sp, self.dp, self.seq + R.choice([0, 1, 70000]), a, 0x04)))); self.steps = 0
        elif k == 8:  # SYN again in the middle
            send(eth(0x0800, ip4(6, tcp(self.sp, self.dp, self.iss + R.randrange(3), 0, 0x02))))
        else:         # random flags
            send(eth(0x0800, ip4(6, tcp(self.sp, self.dp, self.seq, a, R.randrange(256), os.urandom(R.randrange(0, 50))))))

    def seen(self, f):   # a segment from the broker to this link
        if len(f) < 54 or f[12:14] != b"\x08\x00" or f[23] != 6:
            return False
        ihl = (f[14] & 15) * 4
        t = f[14 + ihl:]
        if ihl < 20 or len(t) < 20:
            return False
        sp, dp, seq = struct.unpack("!HHI", t[:8])
        if sp != self.dp or dp != self.sp:
            return False
        if t[13] & 0x12 == 0x12:
            self.rseq = seq + 1
            send(eth(0x0800, ip4(6, tcp(self.sp, self.dp, self.seq, self.rseq, 0x10))))
        elif len(t) > (t[12] >> 4) * 4 and self.rseq is not None:
            self.rseq = seq + len(t) - (t[12] >> 4) * 4
        return True


sent, end, act = 0, time.time() + float(secs), []
while time.time() < end:
    for _ in range(50):
        sent += send(junk())
    if links:
        if len(act) < 40 and R.random() < 0.5:
            act.append(Link())
        for l in act:
            if R.random() < 0.6:
                l.step()
        act = [l for l in act if l.steps > 0 and time.time() - l.t0 < 8]
        while True:
            try:
                f = s.recv(2048)
            except BlockingIOError:
                break
            for l in act:
                if l.seen(f):
                    break
    time.sleep(0.002)
print(f"{dev}: {sent} frames sent")
