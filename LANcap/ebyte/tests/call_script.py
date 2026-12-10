"""Lobby call script for lancap-relay's call endpoint (INTERCOM_RELAY.md §12) from captured calls.

  py -3 tests/call_script.py build CALLS.pcap OUT.conf   the first complete call becomes the script; every later call in
                                                          the file is predicted from it (all messages, byte for byte, with
                                                          that call's values filled in); CONF = calls predicted exactly
  py -3 tests/call_script.py show CALLS.pcap              the calls' messages with their H.245 kinds

The script holds the wallpad's and the lobby station's messages of one real call (private: addresses, building number;
never committed). Pure Python, no dependencies. The relay fills in per call: the Q.931 call reference, the conference
and call identifiers (16 bytes each, as in the station's SETUP), the RAS request number and the H.245 master/slave
number (see the relay)."""
import struct, sys

RAS = "GRQ GCF GRJ RRQ RCF RRJ URQ UCF URJ ARQ ACF ARJ BRQ BCF BRJ DRQ DCF DRJ LRQ LCF LRJ IRQ IRR".split()

def frames(path):
    d = open(path, "rb").read()
    e = "<" if d[:4] == b"\xd4\xc3\xb2\xa1" else ">"
    off = 24
    while off + 16 <= len(d):
        ts, us, cl, _ = struct.unpack(e + "IIII", d[off:off + 16]); off += 16
        yield ts + us / 1e6, d[off:off + cl]; off += cl

def h245_of(q):
    """tunnelled H.245 messages at the end of a FACILITY: <count> {<len> <bytes>}* reaching the message end"""
    for start in range(len(q) - 3, 8, -1):
        n = q[start]
        if not 1 <= n <= 4: continue
        p, out = start + 1, []
        for _ in range(n):
            if p >= len(q): break
            l = q[p]; p += 1
            if not l or p + l > len(q): break
            out.append(q[p:p + l]); p += l
        if p == len(q) and len(out) == n: return out
    return []

def h245_kind(h):
    """top-level kind of an H.245 PDU (aligned PER): REQ.n / RES.n / CMD.n / IND.n with the choice index"""
    b = int.from_bytes(h[:2], "big")
    top = (b >> 13) & 3
    if top == 0: return {1: "MSD", 2: "TCS"}.get((b >> 8) & 15, f"REQ{(b >> 8) & 15}")
    if top == 1: return {1: "MSDACK", 3: "TCSACK"}.get((b >> 7) & 31, f"RES{(b >> 7) & 31}")
    if top == 2: return {5: "END", 6: "MISC", 4: "FC"}.get((b >> 9) & 7, f"CMD{(b >> 9) & 7}")
    return f"IND{(b >> 8) & 15}"

def msg_kind(m):
    crl = m[1] & 15; t = m[2 + crl]
    if t == 0x62:
        hs = h245_of(m)
        return "H245:" + "+".join(h245_kind(h) for h in hs) if hs else "FACILITY"
    if t == 0x7b:
        return "INFOC" if b"\x07CONNECT" in m else "INFOO" if b"\x04OPEN" in m else "INFO?"
    return {5: "SETUP", 1: "ALERT", 7: "CONNECT", 0x5a: "REL", 0x62: "FACILITY"}.get(t, f"Q{t:02x}")

def calls_in(path):
    """-> list of calls; each: {"msgs": [(t, side 'S'|'W', kind, q931)], "ras": [(t, side 'W'|'G', name, frame)]}"""
    bufs, seen, ev = {}, set(), []
    for t, f in frames(path):
        if len(f) < 42 or f[12:14] != b"\x08\x00": continue
        ihl = (f[14] & 15) * 4; tot = struct.unpack(">H", f[16:18])[0]; l4 = f[14 + ihl:14 + tot]; p = f[23]
        if p == 6:
            sp, dp, seq = struct.unpack(">HHI", l4[:8]); pay = l4[(l4[12] >> 4) * 4:]
            if 1720 not in (sp, dp) or not pay: continue
            key = (f[26:34], sp, dp, seq)
            if key in seen: continue
            seen.add(key)
            fk = (f[26:34], sp, dp)
            b = bufs.get(fk, b"") + pay
            while len(b) >= 4 and b[0] == 3 and len(b) >= struct.unpack(">H", b[2:4])[0]:
                n = struct.unpack(">H", b[2:4])[0]
                ev.append((t, "W" if sp == 1720 else "S", b[4:n], None if sp == 1720 else (sp, f[26:30]))); b = b[n:]
            bufs[fk] = b
        elif p == 17:
            sp, dp = struct.unpack(">HH", l4[:4]); pay = l4[8:]
            if 1719 in (sp, dp) and pay:
                name = RAS[(pay[0] >> 2) & 31] if ((pay[0] >> 2) & 31) < len(RAS) else "?"
                if name in ("ARQ", "ACF", "ARJ", "DRQ", "DCF", "DRJ"):
                    ev.append((t, "W" if dp == 1719 else "G", f, name))
    calls = []
    for t, side, m, ras in ev:
        tcp = ras is None or isinstance(ras, tuple)
        if tcp and side == "S" and msg_kind(m) == "SETUP":
            calls.append({"msgs": [], "ras": [], "t0": t, "port": ras[0], "ip": ras[1]})   # the caller's TCP port, address
        if not calls: continue
        if tcp: calls[-1]["msgs"].append((t, side, msg_kind(m), m))
        else: calls[-1]["ras"].append((t, side, ras, m))
    return calls

def udp_payload(f):
    ihl = (f[14] & 15) * 4
    return f[14 + ihl + 8:]

def find_ids(setup, others):
    """offsets of the conference and call identifiers in the SETUP: the runs of 16 bytes or more of the SETUP that every
    one of the other messages repeats (the wallpad's ARQ, CONNECT, DRQ; the aliases are in the SETUP and the ARQ only);
    an identifier is the LAST 16 bytes of such a run (the bytes before it can be the same encoding in every message)"""
    offs, i = [], 0
    while i + 16 <= len(setup):
        if all(setup[i:i + 16] in o for o in others):
            j = i + 16
            while j < len(setup) and all(setup[i:j + 1] in o for o in others):
                j += 1
            offs.append(j - 16); i = j
        else:
            i += 1
    return offs

def script_of(call):
    msgs, ras = call["msgs"], call["ras"]
    setup = msgs[0][3]
    arq = next(f for _, s, n, f in ras if n == "ARQ" and s == "W")
    drq = next(f for _, s, n, f in ras if n == "DRQ" and s == "W")
    conn = next(m for _, s, k, m in msgs if s == "W" and k == "CONNECT")
    ids = find_ids(setup, [udp_payload(arq), udp_payload(drq), conn])
    if len(ids) != 2: raise SystemExit(f"expected 2 identifiers in the SETUP, found {len(ids)}")
    sc = {"SETUP": setup, "IDS": ids}
    want = {"W": ["ALERT", "CONNECT", "H245:TCS", "H245:MSD", "H245:FC", "H245:MISC", "H245:TCSACK", "H245:MSDACK",
                  "H245:END", "INFOC", "INFOO", "REL"],
            "S": ["H245:TCS", "H245:MSD", "H245:FC", "H245:MISC", "H245:TCSACK", "H245:MSDACK", "H245:END"]}
    for t, side, kind, m in msgs:
        k = f"{side}.{kind.replace('H245:', '')}"
        if kind in want.get(side, []) and k not in sc: sc[k] = m
    for t, side, n, f in ras:
        if n not in sc: sc[n] = f
    missing = [f"{s}.{k.replace('H245:', '')}" for s in want for k in want[s] if f"{s}.{k.replace('H245:', '')}" not in sc]
    missing += [n for n in ("ARQ", "ACF", "DRQ", "DCF") if n not in sc]
    if missing: raise ValueError("the call lacks: " + ", ".join(missing))
    return sc

def fill(tpl, ref_setup, new_setup, ids, crl_flip=False, ras_seq=None, ras_off=None, wcref_old=None, wcref_new=None):
    """the relay's substitution (must stay the same as ep_fill/ep_ras in relay/ep_msg.c; a station without a script of
    its own also gets the template substitution of relay/tpl.c, see tests/call_ep_check.py case G)"""
    out = bytearray(tpl)
    for o in ids:
        old, new = ref_setup[o:o + 16], new_setup[o:o + 16]
        i = out.find(old)
        while i >= 0:
            out[i:i + 16] = new; i = out.find(old, i + 16)
    if ras_off is None:   # Q.931: the call reference (2 bytes), the flag bit as in the template
        crl = tpl[1] & 15
        if crl == 2:
            out[2] = (tpl[2] & 0x80) | (new_setup[2] & 0x7f); out[3] = new_setup[3]
    else:
        ihl = (out[14] & 15) * 4; pl = 14 + ihl + 8
        out[pl + ras_off] = ras_seq >> 8; out[pl + ras_off + 1] = ras_seq & 0xff
        if wcref_old is not None:   # ARQ, DRQ: the call reference value, next to the conference identifier
            c = ids[0]
            nc = new_setup[c:c + 16]
            i = out.find(nc, pl)
            if i >= 0:
                for j in (i - 2, i + 16):
                    if out[j:j + 2] == wcref_old: out[j:j + 2] = wcref_new
    return bytes(out)

def ras_off(name): return 1 if name in ("DRQ", "DCF") else 2

def predict(sc, call):
    """compare every message of a later call with the script's prediction; -> (exact, differences)"""
    ref, new = sc["SETUP"], call["msgs"][0][3]
    ids, bad, n = sc["IDS"], [], 0
    if len(ref) != len(new): return 0, ["SETUP length differs"]
    # the SETUP also names the caller's own TCP port (its call signalling address): the 2 bytes there are this call's
    pt = bytes([call["port"] >> 8, call["port"] & 0xff])
    portat = [i for i in range(len(new) - 1) if new[i:i + 2] == pt and ref[i:i + 2] != pt]
    outside = [i for i in range(len(ref)) if ref[i] != new[i] and not (2 <= i < 4) and not any(o <= i < o + 16 for o in ids)
               and not any(o <= i < o + 2 for o in portat)]
    if outside: bad.append(f"SETUP differs outside the call reference and identifiers at {outside[:8]}")
    for t, side, kind, m in call["msgs"][1:]:
        k = f"{side}.{kind.replace('H245:', '')}"
        if k == "S.REL": continue   # the station's RELEASE COMPLETE: the relay takes any (by its message type)
        if k not in sc: bad.append(f"{k}: not in the script"); continue
        p = fill(sc[k], ref, new, ids)
        if kind == "H245:MSD": p, m = p[:-2], m[:-2]   # the master/slave number is the relay's own
        n += 1
        if p != m: bad.append(f"{k}: predicted {p.hex()} got {m.hex()}")
    for t, side, name, f in call["ras"]:
        if name not in sc: bad.append(f"{name}: not in the script"); continue
        pl = udp_payload(f); o = ras_off(name)
        seq = pl[o] << 8 | pl[o + 1]
        wold = bytes([ref[2] | 0x80, ref[3]]); wnew = bytes([new[2] | 0x80, new[3]])
        p = fill(sc[name], ref, new, ids, ras_seq=seq, ras_off=o, wcref_old=wold if name in ("ARQ", "DRQ") else None, wcref_new=wnew)
        # IP identification and checksums are made by the relay: compare the UDP payload only
        n += 1
        if udp_payload(p) != pl: bad.append(f"{name}: predicted {udp_payload(p).hex()} got {pl.hex()}")
    return n, bad

def main():
    if len(sys.argv) >= 3 and sys.argv[1] == "show":
        for i, c in enumerate(calls_in(sys.argv[2]), 1):
            print(f"== call {i}")
            ev = sorted([(t, s, k, len(m)) for t, s, k, m in c["msgs"]] + [(t, s, n, len(f)) for t, s, n, f in c["ras"]])
            for t, s, k, l in ev: print(f"{t - c['t0']:8.3f} {s} {k:14} {l}")
        return
    if len(sys.argv) != 4 or sys.argv[1] != "build": raise SystemExit(__doc__)
    # the script: the first call that has every message (answered, door opened, released); the others are predicted
    calls = [c for c in calls_in(sys.argv[2]) if any(k == "REL" for _, _, k, _ in c["msgs"])]
    if not calls: raise SystemExit("no complete call in the capture")
    sc = None
    for j, c in enumerate(calls):
        try:
            sc = script_of(c); break
        except ValueError as e:
            print(f"call {j + 1}: not a script ({e})")
    if sc is None: raise SystemExit("no call has every message (answer, open, release on the wallpad)")
    calls = [calls[j]] + calls[:j] + calls[j + 1:]
    conf = 0
    for i, c in enumerate(calls[1:], 2):
        n, bad = predict(sc, c)
        print(f"call {i}: {n} messages predicted, " + ("all exact" if not bad else f"{len(bad)} wrong"))
        for b in bad[:10]: print("   " + b)
        conf += not bad
    if any(c["ip"] != calls[0]["ip"] for c in calls): print("note: calls from more than one station; the script is the first one's")
    with open(sys.argv[3], "w") as f:
        f.write("# lancap-relay lobby call script (INTERCOM_RELAY.md §12): one real call's messages. PRIVATE (addresses,\n"
                "# building number): never commit. Made by tests/call_script.py from a capture.\n")
        f.write(f"CONF={conf}\nCALLER={'.'.join(map(str, calls[0]['ip']))}\n")
        for k in sorted(sc):
            if k == "IDS": f.write("IDS=" + ",".join(map(str, sc[k])) + "\n")
            else: f.write(f"{k}={sc[k].hex()}\n")
    print(f"script written: {sys.argv[3]} (confirmed by {conf} later call(s))")

if __name__ == "__main__":
    main()
