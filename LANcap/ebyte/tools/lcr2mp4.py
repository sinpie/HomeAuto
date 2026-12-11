"""LANcap call recordings (.lcr, events/rec.c, WALLPAD_PROXY.md 7.5) to MP4 on a PC.

The recording keeps the caller's H.263 pictures and two G.723.1 voices (A = the caller, B = the home: the wallpad or the
pad that answered) as they came, each with the time it arrived. The MP4 gets H.264 video at a constant frame rate
(each picture held until the next one, so gaps and uneven arrival keep the call's timing) and AAC audio.

  py -3 tools/lcr2mp4.py FILE.lcr [FILE2.lcr ...] [-o OUT_DIR] [--audio mix|stereo|tracks] [--fps 15]
  py -3 tools/lcr2mp4.py --list HOST                  the recordings on the board (ssh, read only)
  py -3 tools/lcr2mp4.py --get HOST ID [ID ...] [-o OUT_DIR]   copy them from the board (ssh) and convert

--audio mix (default): both voices mixed into one mono track, as the pads play them (user 2026-12-11).
        stereo: the caller on the left, the home on the right.   tracks: two mono tracks (caller first, home second).
--keep: keep the .lcr copied from the board next to the MP4.
Needs ffmpeg and ffprobe (with the h263 and g723_1 decoders and libx264) in PATH, or FFMPEG=/path/to/ffmpeg.
--get/--list use ssh root@HOST with your usual key (-i KEY to pick one); nothing on the board is changed.
"""
import argparse, array, os, shutil, struct, subprocess, sys, tempfile, threading

HDR = 64
F_NAMES = [(1, "pictures"), (2, "caller's voice"), (4, "home's voice"), (8, "answered on a pad"), (16, "answered on the wallpad"),
           (32, "door opened"), (64, "not finished (power cut?)")]
REC_DIR = "/run/lancap-rec"


def ffbin(name):
    if os.environ.get("FFMPEG"):
        d = os.path.dirname(os.environ["FFMPEG"])
        p = os.path.join(d, name + (".exe" if os.name == "nt" and not name.endswith(".exe") else ""))
        if name == "ffmpeg":
            return os.environ["FFMPEG"]
        if os.path.exists(p):
            return p
    p = shutil.which(name)
    if not p:
        sys.exit(f"{name} not found: install ffmpeg (https://ffmpeg.org) or set FFMPEG=/path/to/ffmpeg")
    return p


_FPS_OPT = None


def passthrough(ff):
    """-fps_mode (ffmpeg 5.1 and later; 7.x dropped -vsync) or -vsync (older)"""
    global _FPS_OPT
    if _FPS_OPT is None:
        r = subprocess.run([ff, "-hide_banner", "-loglevel", "error", "-f", "lavfi", "-i", "nullsrc=s=16x16:d=0.1", "-fps_mode", "passthrough",
                            "-f", "null", "-"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        _FPS_OPT = ["-fps_mode", "passthrough"] if r.returncode == 0 else ["-vsync", "passthrough"]
    return _FPS_OPT


def read_lcr(path):
    """head, [(kind, ms, payload)]; a file cut short ends at its last whole record"""
    with open(path, "rb") as f:
        b = f.read()
    if len(b) < HDR or b[:4] != b"LCR1" or struct.unpack("<I", b[4:8])[0] != 1:
        raise ValueError(f"{path}: not a LANcap recording")
    rid, = struct.unpack("<Q", b[8:16])
    station = b[16:32].split(b"\0")[0].decode(errors="replace")
    ms, flags = struct.unpack("<II", b[32:40])
    recs, pos = [], HDR
    while pos + 8 <= len(b):
        k = b[pos:pos + 1]
        ln = int.from_bytes(b[pos + 1:pos + 4], "little")
        t, = struct.unpack("<I", b[pos + 4:pos + 8])
        if k not in (b"F", b"A", b"B") or pos + 8 + ln > len(b):
            break
        recs.append((k, t, b[pos + 8:pos + 8 + ln]))
        pos += 8 + ln
    cut = pos != len(b)
    if recs:   # a file cut short (or still being written) ends at its last record, whatever the header said
        ms = recs[-1][1] if cut or flags & 64 else max(ms, recs[-1][1])
    return {"id": rid, "station": station, "ms": ms, "flags": flags, "cut": cut}, recs


def g723_frames(payload):
    """the 30 ms frames of one RTP payload (the frame size from the 2 low bits of its first byte)"""
    sz = (24, 20, 4, 1)
    out, i = [], 0
    while i < len(payload):
        n = sz[payload[i] & 3]
        if i + n > len(payload):
            break
        out.append(payload[i:i + n])
        i += n
    return out


def decode_voice(recs, kind, total_ms, tmp, ff):
    """16-bit 8 kHz samples of one voice on the call's timeline (silence where nothing came)"""
    frames = []   # (ms, frame)
    for k, t, d in recs:
        if k == kind:
            for j, f in enumerate(g723_frames(d)):
                frames.append((t + 30 * j, f))
    n_total = (total_ms + 1000) * 8
    out = array.array("h", bytes(2 * n_total))
    if not frames:
        return out, 0
    raw = os.path.join(tmp, f"{kind.decode()}.g723")
    with open(raw, "wb") as f:
        for _, fr in frames:
            f.write(fr)
    pcm = subprocess.run([ff, "-hide_banner", "-loglevel", "error", "-f", "g723_1", "-i", raw, "-f", "s16le", "-ac", "1", "-ar", "8000", "-"],
                         check=True, stdout=subprocess.PIPE).stdout
    s = array.array("h")
    s.frombytes(pcm[:len(pcm) // 2 * 2])
    if sys.byteorder != "little":
        s.byteswap()
    per = len(s) // len(frames) if frames else 240   # 240 samples a frame (30 ms at 8 kHz)
    per = 240 if abs(per - 240) <= 1 else per
    for i, (t, _) in enumerate(frames):
        a, o = i * per, t * 8
        seg = s[a:a + per]
        if o + len(seg) > n_total:
            seg = seg[:max(0, n_total - o)]
        out[o:o + len(seg)] = seg
    return out, len(frames)


def write_wav(path, chans, rate=8000):
    n = min(len(c) for c in chans)
    nc = len(chans)
    data = array.array("h", bytes(2 * n * nc))
    for ci, c in enumerate(chans):
        data[ci::nc] = c[:n]
    if sys.byteorder != "little":
        data.byteswap()
    with open(path, "wb") as f:
        f.write(b"RIFF" + struct.pack("<I", 36 + 2 * n * nc) + b"WAVEfmt " + struct.pack("<IHHIIHH", 16, 1, nc, rate, rate * 2 * nc, 2 * nc, 16)
                + b"data" + struct.pack("<I", 2 * n * nc))
        f.write(data.tobytes())


def convert(path, out_dir, audio="mix", fps=15, quiet=False):
    ff, fp = ffbin("ffmpeg"), ffbin("ffprobe")
    head, recs = read_lcr(path)
    pics = [(t, d) for k, t, d in recs if k == b"F" and len(d) > 5]
    total = head["ms"]
    name = os.path.join(out_dir, f"{head['id']}.mp4")
    tmp = tempfile.mkdtemp(prefix="lcr2mp4-")
    try:
        args = [ff, "-hide_banner", "-loglevel", "error", "-y"]
        maps, n_in = [], 0
        if pics:
            h263 = os.path.join(tmp, "v.h263")
            with open(h263, "wb") as f:
                for _, d in pics:
                    f.write(d[5:])
            wh = subprocess.run([fp, "-v", "error", "-f", "h263", "-select_streams", "v:0", "-show_entries", "stream=width,height", "-of", "csv=p=0", h263],
                                check=True, stdout=subprocess.PIPE, text=True).stdout.strip().split(",")
            w, h = int(wh[0]), int(wh[1])
            fsize = w * h * 3 // 2
            # decoded pictures, one per recorded picture, in order (no rate guessing)
            dec = subprocess.Popen([ff, "-hide_banner", "-loglevel", "error", "-f", "h263", "-i", h263, *passthrough(ff),
                                    "-f", "rawvideo", "-pix_fmt", "yuv420p", "-"], stdout=subprocess.PIPE)
            args += ["-f", "rawvideo", "-pix_fmt", "yuv420p", "-s", f"{w}x{h}", "-r", str(fps), "-i", "-"]
            maps += ["-map", f"{n_in}:v"]
            n_in += 1
        voices = {}
        for k in (b"A", b"B"):
            voices[k] = decode_voice(recs, k, total, tmp, ff)
        has_a, has_b = voices[b"A"][1] > 0, voices[b"B"][1] > 0
        wavs = []
        if has_a or has_b:
            a, b = voices[b"A"][0], voices[b"B"][0]
            if audio == "mix":
                m = array.array("h", (max(-32768, min(32767, x + y)) for x, y in zip(a, b)))
                wavs.append(("mix", [m]))
            elif audio == "stereo":
                wavs.append(("stereo", [a, b]))
            else:
                wavs.append(("caller", [a]))
                wavs.append(("home", [b]))
        for label, chans in wavs:
            wp = os.path.join(tmp, f"{label}.wav")
            write_wav(wp, chans)
            args += ["-i", wp]
            maps += ["-map", f"{n_in}:a"]
            n_in += 1
        args += maps
        if pics:
            args += ["-c:v", "libx264", "-preset", "veryfast", "-crf", "23", "-pix_fmt", "yuv420p", "-movflags", "+faststart"]
        if wavs:
            args += ["-c:a", "aac", "-b:a", "48k"]
            for i, (label, _) in enumerate(wavs):
                args += [f"-metadata:s:a:{i}", "title=" + {"mix": "caller + home", "stereo": "caller (L) / home (R)",
                                                           "caller": "caller", "home": "home"}[label]]
        args += ["-metadata", f"title=LANcap call {head['id']} station {head['station']}", "-t", f"{total / 1000 + 0.05:.3f}", name]
        if not pics and not wavs:
            raise ValueError(f"{path}: nothing in it to convert")
        enc = subprocess.Popen(args, stdin=subprocess.PIPE if pics else None)
        if pics:
            # each picture is held until the next one arrived: the output frame at time t shows the last picture before t
            n_out = int(total * fps / 1000) + 1
            cur, nxt, idx, ndec = None, None, 0, 0
            err = []

            def pump():
                nonlocal cur, nxt, idx, ndec
                try:
                    for j in range(n_out):
                        t = j * 1000 / fps
                        while idx < len(pics) and pics[idx][0] <= t:
                            fr = dec.stdout.read(fsize)
                            if len(fr) < fsize:
                                idx = len(pics)   # the decoder gave fewer pictures (a damaged one): the last one stays
                                break
                            cur = fr
                            ndec += 1
                            idx += 1
                        enc.stdin.write(cur if cur is not None else bytes(w * h) + bytes([128]) * (w * h // 2))
                except (BrokenPipeError, OSError) as e:
                    err.append(e)
                finally:
                    try:
                        enc.stdin.close()
                    except OSError:
                        pass
            th = threading.Thread(target=pump)
            th.start()
            th.join()
            dec.stdout.close()
            if dec.wait() != 0 and ndec == 0:
                enc.wait()
                raise RuntimeError(f"{path}: the pictures could not be decoded (ffmpeg {dec.returncode})")
        rc = enc.wait()
        if rc != 0:
            raise RuntimeError(f"{path}: ffmpeg failed ({rc})")
        fl = ", ".join(n for b, n in F_NAMES if head["flags"] & b)
        if not quiet:
            print(f"{name}: {total / 1000:.1f} s, station {head['station']}, {len(pics)} pictures, voices: "
                  f"{'caller' if has_a else '-'} / {'home' if has_b else '-'} ({audio}){'; file cut short' if head['cut'] else ''}"
                  f"{'; ' + fl if fl else ''}")
        return name
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def ssh_cmd(host, key):
    c = ["ssh", "-o", "BatchMode=yes"]
    if key:
        c += ["-i", key]
    return c + [f"root@{host}"]


def main():
    ap = argparse.ArgumentParser(description="LANcap call recordings (.lcr) to MP4")
    ap.add_argument("files", nargs="*")
    ap.add_argument("-o", "--out", default=".")
    ap.add_argument("--audio", choices=("mix", "stereo", "tracks"), default="mix")
    ap.add_argument("--fps", type=int, default=15)
    ap.add_argument("--list", metavar="HOST")
    ap.add_argument("--get", nargs="+", metavar=("HOST", "ID"))
    ap.add_argument("-i", "--key")
    ap.add_argument("--keep", action="store_true")
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    if a.list:
        r = subprocess.run(ssh_cmd(a.list, a.key) + [f"ls -l {REC_DIR}/*.lcr 2>/dev/null | awk '{{print $5, $NF}}'"],
                           stdout=subprocess.PIPE, text=True, stdin=subprocess.DEVNULL)
        for line in r.stdout.split("\n"):
            if line.strip():
                size, p = line.split(" ", 1)
                print(f"{os.path.basename(p)[:-4]}  {int(size) // 1024} kB")
        return 0
    files = list(a.files)
    fetched = []
    if a.get:
        host, ids = a.get[0], a.get[1:]
        for i in ids:
            if not i.isdigit():
                sys.exit(f"bad id {i}")
            dst = os.path.join(a.out, f"{i}.lcr")
            with open(dst, "wb") as f:
                r = subprocess.run(ssh_cmd(host, a.key) + [f"cat {REC_DIR}/{i}.lcr"], stdout=f, stdin=subprocess.DEVNULL)
            if r.returncode != 0 or os.path.getsize(dst) < HDR:
                os.remove(dst)
                print(f"{i}: not on the board", file=sys.stderr)
                continue
            files.append(dst)
            fetched.append(dst)
    if not files:
        ap.print_help()
        return 2
    rc = 0
    for p in files:
        try:
            convert(p, a.out, a.audio, a.fps)
        except (ValueError, RuntimeError, subprocess.CalledProcessError) as e:
            print(e, file=sys.stderr)
            rc = 1
    if not a.keep:
        for p in fetched:
            os.remove(p)
    return rc


if __name__ == "__main__":
    sys.exit(main())
