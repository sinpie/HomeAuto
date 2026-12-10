"""Reference pad-side implementation of the lancap-events link (protocol: header of rootfs/overlay/usr/local/sbin/lancap-events).
Fake HomePanel (client) for lancap-events: listens for the UDP beacon, connects, authenticates with a TEST key,
decrypts frames. Test key only (never the real PANEL_KEY). Also runs negative tests with --bad.
Usage: fakepad.py [--bad wrongkey|noauth|replay] [--connect HOST] [--bind ADDR] [--stall] [--send TEXT@SEC[@badtag|@badseq]]...
--bind: local source address (several fake panels on 127.0.0.x); --stall: stop reading after authentication.
--send: after authentication send the command TEXT (e.g. CALL|D) SEC seconds later (pad -> LANcap frame);
@badtag sends it with a wrong tag, @badseq with a sequence gap (LANcap must drop the link).
--cmdfile PATH: send every line appended to PATH as a command (e.g. ANSWER|9003, OPEN, HANGUP)."""
import hashlib, hmac, os, socket, struct, sys, threading, time

KEY = bytes.fromhex("00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff")
if "--keyfile" in sys.argv:   # PANEL_KEY=... from a private file (e.g. local.env) for a check against the real board; never printed
    for l in open(sys.argv[sys.argv.index("--keyfile") + 1]):
        if l.strip().startswith("PANEL_KEY="): KEY = bytes.fromhex(l.split("=", 1)[1].strip().strip('"'))
mode = sys.argv[2] if len(sys.argv) > 2 and sys.argv[1] == "--bad" else "good"
H = lambda k, d: hmac.new(k, d, hashlib.sha256).digest()
ts = lambda: time.strftime("%H:%M:%S")

if "--connect" in sys.argv:   # skip discovery (local test): --connect HOST
    a = (sys.argv[sys.argv.index("--connect") + 1], 0); port = 8891; d = b"(direct)"
else:
    u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); u.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    u.bind(("0.0.0.0", 8892)); print(f"{ts()} waiting for beacon on udp 8892 (mode {mode})", flush=True)
    while True:
        d, a = u.recvfrom(256)
        if d.startswith(b"LANCAP|1|"):
            port = int(d.split(b"|")[2]); break
print(f"{ts()} beacon from {a[0]}: {d!r}", flush=True)
src = (sys.argv[sys.argv.index("--bind") + 1], 0) if "--bind" in sys.argv else None
c = socket.create_connection((a[0], port), timeout=10, source_address=src)
f = c.makefile("rb")
hello = f.readline().decode().strip()
print(f"{ts()} {hello}", flush=True)
nl = bytes.fromhex(hello.split("|")[2]); npd = os.urandom(8)
if mode == "noauth":
    time.sleep(7); print(f"{ts()} noauth: waited 7 s, closed={c.recv(10) == b''}", flush=True); sys.exit()
key = KEY if mode != "wrongkey" else bytes(32)
c.sendall(f"AUTH|{npd.hex()}|{H(key, b'P|' + nl + npd)[:16].hex()}\n".encode())
ok = f.readline().decode().strip()
if not ok:
    print(f"{ts()} no reply: LANcap refused ({mode})", flush=True); sys.exit()
assert ok.split("|")[1] == H(KEY, b"L|" + npd + nl)[:16].hex(), "LANcap MAC wrong"
print(f"{ts()} LANcap authenticated itself", flush=True)
kenc = H(KEY, b"enc|" + nl + npd); kmac = H(KEY, b"mac|" + nl + npd)
txseq = 0
def send_cmd(text, bad=None):
    global txseq
    txseq += 1
    sq = txseq + (1 if bad == "badseq" else 0)
    pt = text.encode()
    ct = b"".join(bytes(x ^ y for x, y in zip(pt[b * 32:(b + 1) * 32], H(kenc, b"P" + struct.pack(">II", sq, b))))
                  for b in range((len(pt) + 31) // 32))
    tag = H(kmac, b"P2L|" + struct.pack(">I", sq) + ct)[:16]
    if bad == "badtag": tag = bytes(16)
    c.sendall(f"C|{sq}|{ct.hex()}|{tag.hex()}".encode() + b"\n")
    print(f"{ts()} sent command {text}{' (' + bad + ')' if bad else ''}", flush=True)
def sender(items):
    t0 = time.time()
    for delay, text, bad in items:
        time.sleep(max(0, delay - (time.time() - t0)))
        try: send_cmd(text, bad)
        except OSError: return
items = []
for i, a in enumerate(sys.argv):
    if a == "--send":
        parts = sys.argv[i + 1].split("@")
        items.append((float(parts[1]), parts[0], parts[2] if len(parts) > 2 else None))
if items: threading.Thread(target=sender, args=(sorted(items, key=lambda x: x[0]),), daemon=True).start()
def cmdfile(path):   # --cmdfile PATH: every line appended to PATH is sent as a command (a test script decides when)
    done = 0
    while True:
        try: lines = open(path).read().splitlines()
        except OSError: lines = []
        for l in lines[done:]:
            try: send_cmd(l.strip())
            except OSError: return
        done = len(lines)
        time.sleep(0.05)
if "--cmdfile" in sys.argv: threading.Thread(target=cmdfile, args=(sys.argv[sys.argv.index("--cmdfile") + 1],), daemon=True).start()
last, pings = 0, 0
if "--stall" in sys.argv:   # authenticated, then never read again (LANcap must not be held up by this panel)
    c.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
    print(f"{ts()} stalling (not reading)", flush=True)
    time.sleep(3600); sys.exit()
c.settimeout(40)
for raw in f:
    line = raw.decode().strip()
    t, s, cth, tag = line.split("|")
    s = int(s); ct = bytes.fromhex(cth)
    assert len(ct) <= 63, "line too long (plaintext over 63 bytes)"
    assert hmac.compare_digest(H(kmac, b"L2P|" + struct.pack(">I", s) + ct)[:16].hex(), tag), "BAD TAG"
    assert s == last + 1, f"seq gap {last}->{s}"; last = s
    pt = b"".join(bytes(x ^ y for x, y in zip(ct[b * 32:(b + 1) * 32], H(kenc, struct.pack(">II", s, b))))
                  for b in range((len(ct) + 31) // 32))
    if pt == b"PING":
        pings += 1
        if pings in (1, 3) or pings % 30 == 0: print(f"{ts()} PING x{pings} (seq {s})", flush=True)
    else:
        print(f"{ts()} seq {s}: {pt.decode()}", flush=True)
    if mode == "replay" and s == 2:
        print(f"{ts()} (replay test: nothing more to do)", flush=True)
