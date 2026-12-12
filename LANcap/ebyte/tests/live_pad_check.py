"""Live pad-link check against the real LANcap board over Wi-Fi: discovery, authentication with the real key (read from
local.env, never printed), first state lines, GET/SUB, harmless commands, refusals, a stalled pad, real pads unaffected.
Nothing is sent on the wired side (OPEN without a call is refused by LANcap itself; no CALL/ANSWER/SET).
Usage: py -3 tests/live_pad_check.py HOST tests/fake_pad.py local.env   (prints received lines: may show private values)"""
import re, socket, subprocess, sys, threading, time

HOST, FP, ENV = sys.argv[1:4]
R = {"pass": 0, "fail": 0}
def ok(cond, what, extra=""):
    R["pass" if cond else "fail"] += 1
    print(("PASS " if cond else "FAIL ") + what + (f"  [{extra}]" if extra and not cond else ""), flush=True)

def pad(args, secs):
    time.sleep(3)   # LANcap accepts the next try from one address 2 s after a refusal (brute-force limit)
    p = subprocess.Popen([sys.executable, FP] + args[:2] + ["--keyfile", ENV] + args[2:] if args[:1] == ["--bad"] else [sys.executable, FP, "--keyfile", ENV] + args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    try: out, _ = p.communicate(timeout=secs)
    except subprocess.TimeoutExpired:
        p.kill(); out, _ = p.communicate()
    return out

def ctl(cmd):
    return subprocess.run([r"C:\Windows\System32\OpenSSH\ssh.exe", "-o", "BatchMode=yes", "-i",
                           __import__("os").path.expanduser(r"~\.ssh\lancap_root"), f"root@{HOST}", cmd],
                          capture_output=True, text=True, timeout=60).stdout

def links():
    m = re.search(r"links: (\d+) authenticated, (\d+) refused, (\d+) dropped, (\d+) replaced", ctl("/usr/local/sbin/lancap-ctl status"))
    return tuple(int(x) for x in m.groups()) if m else None

st0 = ctl("/usr/local/sbin/lancap-ctl status")
real = len(re.findall(r"^panel ", st0, re.M))
L0 = links()
print(f"real pads connected before: {real}; links {L0}", flush=True)

print("== 1. discovery: the beacon reaches the PC over Wi-Fi")
u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); u.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
u.bind(("0.0.0.0", 8892)); u.settimeout(12)
try:
    d, a = u.recvfrom(256); ok(d.startswith(b"LANCAP|1|") and a[0] == HOST, "beacon LANCAP|1|<port> from the board")
except socket.timeout:
    ok(False, "beacon (none in 12 s: Windows firewall may block inbound UDP 8892)")
u.close()

print("== 2. a good pad: authentication, first state lines, GET/SUB, harmless commands")
out = pad(["--connect", HOST,
           "--send", "GET|elev@2", "--send", "GET|wifi@2.5", "--send", "SUB|elev,link@3",
           "--send", "OPEN@4", "--send", "HANGUP@5",
           "--send", "WIFI|PSK|3132@6", "--send", "WIFI|APPLY|0|0@6.5", "--send", "WIFI|NONSENSE@7",
           "--send", "NOSUCHCMD@7.5"], 14)
ok("LANcap authenticated itself" in out, "mutual authentication with the real key", out[-400:])
# no ELEV| here: a v1 line comes with the next elevator poll (every 30 s), and this pad is v2 (SUB) after 3 s
for t in ("WALLPAD|", "WIFI|MODE|sta|", "ST|elev|", "ST|wifi|"):
    ok(re.search(r"seq \d+: " + re.escape(t), out) is not None, f"first lines include {t}")
ok("RES|OPEN|DENY|nocall" in out, "OPEN without a call -> RES|OPEN|DENY|nocall (nothing sent on the wire)")
ok("WIFI|ERR|nobegin" in out, "WIFI|APPLY without BEGIN -> WIFI|ERR|nobegin (no profile applied)")
ok("BAD TAG" not in out and "seq gap" not in out and "Traceback" not in out, "every frame: right tag, no sequence gap, no long line", out[-400:])
seqs = re.findall(r"seq (\d+): (\S+)", out)
print("   lines:", ", ".join(sorted({re.sub(r'\|.*', '', p) for _, p in seqs})))

print("== 3. bad pads are refused")
for m in ("wrongkey",):   # a replayed pad frame = the badseq case below
    o = pad(["--bad", m, "--connect", HOST], 12)
    ok("refused" in o or "closed" in o or "Error" in o or "BAD" in o or "ConnectionResetError" in o or o.strip().endswith("ended"), f"--bad {m} refused/dropped", o[-200:])
o = pad(["--bad", "noauth", "--connect", HOST], 12)
ok("closed=True" in o, "no AUTH within the time limit -> LANcap closes", o[-200:])
o = pad(["--connect", HOST, "--send", "GET|elev@1@badtag"], 6)
o2 = pad(["--connect", HOST, "--send", "GET|elev@1@badseq"], 6)
st = ctl("journalctl -u lancap-events --since -40s -o cat --no-pager")
ok(st.count("drop") + st.count("bad") >= 2 or "tag" in st, "bad tag / sequence gap from a pad drops that link", st[-300:])

print("== 4. a stalled pad does not hold up others; real pads stay connected")
stall = subprocess.Popen([sys.executable, FP, "--keyfile", ENV, "--connect", HOST, "--stall"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
time.sleep(2)
def sent():
    return [int(x) for x in re.findall(r"^panel \S+\s+v1, connected \d+ s, (\d+) lines sent", ctl("/usr/local/sbin/lancap-ctl status"), re.M)]
a = sent(); time.sleep(12); b = sent()
print(f"   lines sent per pad: {a} -> {b}", flush=True)
ok(len(b) >= 3 and sum(b) > sum(a), "pads keep getting lines (PING/events) while one pad stalls", f"{a} {b}")
stall.kill()
time.sleep(3)
st1 = ctl("/usr/local/sbin/lancap-ctl status")
ok(len(re.findall(r"^panel ", st1, re.M)) == real, f"the {real} real pads are still connected", st1[:300])
L1 = links()
print(f"links before {L0}, after {L1}", flush=True)
ok(L1 and L0 and L1[3] - L0[3] <= 1, "replacements only among the test pads (same PC address)")
j = ctl("journalctl -u lancap-events --since -3min -o cat --no-pager | grep -ciE 'error|died|uninitialized|line [0-9]+\\.$'")
ok(j.strip() == "0", "no Perl errors or warnings in lancap-events", j)
print(f"\n{R['pass']} passed, {R['fail']} failed", flush=True)
