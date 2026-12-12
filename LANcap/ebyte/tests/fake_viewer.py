"""Reference viewer for the lancap-events video link (protocol: "Video" in the header of
rootfs/overlay/usr/local/sbin/lancap-events). Connects, authenticates, decrypts the records and prints them; with --out
it writes the H.263 pictures one after another to a file (play it with: ffplay -f h263 FILE).
Usage: fake_viewer.py --connect HOST [--port 8893] [--keyfile local.env] [--out FILE] [--hashes] [--seconds N] [--bind ADDR] [--talk N]
--hashes prints the SHA-256 of every picture (the netns test compares them with what the fake caller sent).
--talk N: after the first caller voice record (A) arrives, send N voice records (A + one 24-byte G.723.1 frame whose
bytes 1..5 are "UPnnn", nnn = 0, 1, 2 ..) 30 ms apart (stage 2, "Intercom relay" in the header).
--send "T[:REC]..": records sent up after the link is there, each T seconds after the one before (recordings: "0.5:P1765400000|0",
"1:T1765400000", "3:X"; CCTV: "0.5:C2", "5:C0"). J records (CCTV pictures) print one line each; --jpg FILE keeps the newest one. B records (the home's voice of a recording) are counted like A.
Test key by default (never the real PANEL_KEY); --keyfile reads PANEL_KEY=... from a private file and never prints it."""
import hashlib, hmac, os, socket, struct, sys, threading, time

KEY = bytes.fromhex("00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff")
arg = lambda n, d=None: sys.argv[sys.argv.index(n) + 1] if n in sys.argv else d
if arg("--keyfile"):
    for l in open(arg("--keyfile")):
        if l.strip().startswith("PANEL_KEY="): KEY = bytes.fromhex(l.split("=", 1)[1].strip().strip('"'))
H = lambda k, d: hmac.new(k, d, hashlib.sha256).digest()
ts = lambda: time.strftime("%H:%M:%S")
host, port = arg("--connect", "127.0.0.1"), int(arg("--port", "8893"))
out = open(arg("--out"), "ab") if arg("--out") else None
until = time.time() + float(arg("--seconds", "1e9"))

if arg("--rcvbuf"):   # --rcvbuf N: a small receive window, like a microcontroller's TCP stack
    c = socket.socket(); c.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, int(arg("--rcvbuf"))); c.settimeout(30)
    if arg("--bind"): c.bind((arg("--bind"), 0))
    c.connect((host, port))
elif arg("--stall"):   # --stall T:SEC: a slow pad, small receive buffer, stops reading SEC seconds at T s
    c = socket.socket(); c.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 8192); c.settimeout(10)
    if arg("--bind"): c.bind((arg("--bind"), 0))
    c.connect((host, port))
else:
    c = socket.create_connection((host, port), timeout=10, source_address=(arg("--bind"), 0) if arg("--bind") else None)
f = c.makefile("rb")
hello = f.readline().decode().strip()
assert hello.startswith("HELLO|LANcap|"), hello
nl = bytes.fromhex(hello.split("|")[2]); npd = os.urandom(8)
c.sendall(f"AUTH|{npd.hex()}|{H(KEY, b'VP|' + nl + npd)[:16].hex()}\n".encode())
ok = f.readline().decode().strip()
if not ok:
    print(f"{ts()} refused", flush=True); sys.exit(1)
assert ok.split("|")[1] == H(KEY, b"VL|" + npd + nl)[:16].hex(), "LANcap MAC wrong"
print(f"{ts()} video link authenticated", flush=True)
kenc, kmac = H(KEY, b"venc|" + nl + npd), H(KEY, b"vmac|" + nl + npd)
c.settimeout(30)

def read_n(n):
    b = f.read(n)
    if len(b) < n: raise EOFError
    return b

last, pics, audio = 0, 0, 0
up = [0]
def send_up(pt):   # panel -> LANcap record: length seq ciphertext tag ("U" keystream, "VUP|" tag)
    up[0] += 1; s = up[0]
    ct = b"".join(bytes(x ^ y for x, y in zip(pt[b * 32:(b + 1) * 32], H(kenc, b"U" + struct.pack(">II", s, b))))
                  for b in range((len(pt) + 31) // 32))
    c.sendall(struct.pack(">II", 4 + len(ct) + 16, s) + ct + H(kmac, b"VUP|" + struct.pack(">I", s) + ct)[:16])
def talk(n):
    for i in range(n):
        send_up(b"A" + (b"\x00UP%03d" % i).ljust(24, b"\x00"))
        time.sleep(0.03)
    print(f"{ts()} sent {n} voice records", flush=True)
def sender(spec):
    for item in spec.split(","):
        t, rec = item.split(":", 1)
        time.sleep(float(t)); send_up(rec.encode())
        print(f"{ts()} sent {rec}", flush=True)
if arg("--send"): threading.Thread(target=sender, args=(arg("--send"),), daemon=True).start()
# --ota TARGET:BUILD:SIZE:OUT  fetch a pad update with O requests (2 in flight), write it to OUT, print its SHA-256
OTA = None
if arg("--ota"):
    _t, _b, _n, _o = arg("--ota").split(":", 3)
    OTA = {"t": _t, "b": _b, "size": int(_n), "out": open(_o, "wb"), "next": 0, "got": 0, "busy": 0}
    def ota_ask():
        if OTA["next"] < OTA["size"]:
            ln = min(32768, OTA["size"] - OTA["next"])
            send_up(f"O{OTA['t']}|{OTA['b']}|{OTA['next']}|{ln}".encode()); OTA["next"] += ln
    time.sleep(0.3); ota_ask(); ota_ask()
talking = False; home = 0
ARR = open(arg("--arrivals"), "w", buffering=1) if arg("--arrivals") else None
try:
    stall_at = time.time() + float(arg("--stall").split(":")[0]) if arg("--stall") else 1e18
    while time.time() < until:
        if time.time() >= stall_at:
            stall_at = 1e18; time.sleep(float(arg("--stall").split(":")[1])); print(f"{ts()} resumed", flush=True)
        ln, s = struct.unpack(">II", read_n(8))
        assert 20 <= ln <= 70000, f"bad length {ln}"
        body = read_n(ln - 4)
        ct, tag = body[:-16], body[-16:]
        t_rx = time.monotonic()
        assert hmac.compare_digest(H(kmac, b"VID|" + struct.pack(">I", s) + ct)[:16], tag), "BAD TAG"
        assert s == last + 1, f"seq gap {last}->{s}"; last = s
        pt = b"".join(bytes(x ^ y for x, y in zip(ct[b * 32:(b + 1) * 32], H(kenc, b"V" + struct.pack(">II", s, b))))
                      for b in range((len(ct) + 31) // 32))
        k = pt[:1]
        if arg("--arrivals") and k in (b"A", b"B", b"F"):   # --arrivals FILE: arrival time, kind, length (playback pacing)
            ARR.write(f"{t_rx:.4f} {k.decode()} {len(pt) - 1}\n")
        if k == b"F":
            flags, rts = pt[1], struct.unpack(">I", pt[2:6])[0]; pic = pt[6:]
            pics += 1
            if out: out.write(pic); out.flush()
            if "--hashes" in sys.argv: print(f"{ts()} picture {'I' if flags & 1 else 'P'} ts {rts} {len(pic)} B {hashlib.sha256(pic).hexdigest()[:16]}", flush=True)
            elif pics in (1, 10) or pics % 100 == 0: print(f"{ts()} {pics} pictures", flush=True)
        elif k == b"K" and len(pt) == 1: pass   # keepalive (K<build>|.. is a pad update piece)
        elif k == b"J":   # a CCTV picture: J<ch>|<JPEG>
            i = pt.index(b"|"); jpg = pt[i + 1:]
            ok_ = jpg[:2] == b"\xff\xd8" and jpg[-2:] == b"\xff\xd9"
            print(f"{ts()} cctv {pt[1:i].decode()} {len(jpg)} B {'jpeg' if ok_ else 'NOT-JPEG'} {hashlib.sha256(jpg).hexdigest()[:12]}", flush=True)
            if arg("--jpg"): open(arg("--jpg"), "wb").write(jpg)   # the newest picture (CCTV), overwritten each time
        elif k == b"K" and OTA:   # a piece of a pad update: K<build>|<offset>|<bytes>
            i = pt.index(b"|"); j = pt.index(b"|", i + 1); off = int(pt[i + 1:j]); d = pt[j + 1:]
            OTA["out"].seek(off); OTA["out"].write(d); OTA["got"] += len(d)
            if OTA["got"] >= OTA["size"]:
                OTA["out"].close(); print(f"{ts()} ota done {OTA['got']} B in {pt[1:i].decode()}", flush=True)
            else: ota_ask()
        elif k == b"Y":
            print(f"{ts()} Y {pt[1:].decode(errors='replace')}", flush=True)
            if OTA and pt.endswith(b"|busy"): OTA["next"] -= 0; time.sleep(0.2)
        elif k == b"A":
            audio += 1
            if audio <= 3 or audio % 20 == 0: print(f"{ts()} voice {audio}: {len(pt) - 1} B {pt[1:9].hex()}", flush=True)
            if "--talk" in sys.argv and not talking:
                talking = True
                threading.Thread(target=talk, args=(int(arg("--talk")),), daemon=True).start()
        elif k == b"B":
            home += 1
            if home <= 3 or home % 20 == 0: print(f"{ts()} home voice {home}: {len(pt) - 1} B {pt[1:9].hex()}", flush=True)
        else:
            if k in (b"Z", b"E"): print(f"{ts()} so far {pics} pictures, {audio} voice, {home} home voice", flush=True)
            print(f"{ts()} {k.decode()} {pt[1:].decode(errors='replace')}", flush=True)
except (EOFError, socket.timeout, ConnectionError) as e:
    print(f"{ts()} link ended ({type(e).__name__}), {pics} pictures, {audio} voice records", flush=True)
