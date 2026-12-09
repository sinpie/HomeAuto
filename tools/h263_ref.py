"""Checks HomePanel/h263.cpp against ffmpeg's H.263 decoder (both through OpenCV's bundled ffmpeg; nothing downloaded).
Makes test streams with ffmpeg's H.263 encoder (sub-QCIF/QCIF/CIF/4CIF, moving shapes and noise, I and P pictures),
takes the raw pictures out of the AVI, builds tools/h263_test.cpp with g++ (WSL on Windows), decodes, and compares the
luma of every picture with ffmpeg's (PSNR; a parsing error shows as garbage far below 30 dB).
Usage: py -3 tools/h263_ref.py [workdir]     (needs: opencv-python, numpy; g++ in WSL or on PATH)"""
import os, shutil, struct, subprocess, sys
import cv2, numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
work = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, 'build', 'h263_test'))
os.makedirs(work, exist_ok=True)

def wsl_path(p):
    p = os.path.abspath(p).replace('\\', '/')
    return '/mnt/' + p[0].lower() + p[2:] if os.name == 'nt' else p

def run(cmd):
    if os.name == 'nt' and not shutil.which('g++'): cmd = ['wsl', '-e'] + cmd
    return subprocess.run(cmd, capture_output=True, text=True)

def frames(w, h, n):
    rng = np.random.default_rng(1)
    bg = cv2.resize(rng.integers(0, 255, (h // 8, w // 8, 3), dtype=np.uint8), (w, h), interpolation=cv2.INTER_CUBIC)
    for i in range(n):
        f = np.roll(bg, (i * 3) % w, axis=1).copy()                    # panning background: real motion vectors
        cv2.circle(f, (int(w * 0.2 + i * w / 90), h // 2), max(6, h // 7), (30, 200, 250), -1)
        cv2.rectangle(f, (w - 20 - i, 10 + i // 2), (w - 4 - i // 2, 30 + i), (250, 60, 60), -1)
        cv2.putText(f, '%d' % i, (4, h - 6), cv2.FONT_HERSHEY_SIMPLEX, h / 300, (255, 255, 255), 1)
        if i % 17 == 9: f = cv2.GaussianBlur(f, (0, 0), 3)                # a sudden change (many intra MBs)
        yield f

def avi_pictures(path):
    """Raw video chunks ('00dc') of an AVI file, in order."""
    data = open(path, 'rb').read()
    out, i = [], data.find(b'movi')
    while i != -1 and i + 8 <= len(data):
        j = data.find(b'00dc', i)
        if j == -1: break
        n = struct.unpack('<I', data[j + 4:j + 8])[0]
        if n and data[j + 8:j + 10] == b'\x00\x00': out.append(data[j + 8:j + 8 + n])
        i = j + 8 + n + (n & 1)
    return out

def y_of(bgr):   # BT.601 limited-range luma, as ffmpeg's YUV->BGR conversion inverts
    b, g, r = [bgr[:, :, k].astype(np.float64) for k in range(3)]
    return 16 + (65.481 * r + 128.553 * g + 24.966 * b) / 255

exe = os.path.join(work, 'h263_test')
r = run(['g++', '-O2', '-Wall', '-Wextra', '-o', wsl_path(exe), wsl_path(os.path.join(ROOT, 'tools', 'h263_test.cpp')),
         wsl_path(os.path.join(ROOT, 'HomePanel', 'h263.cpp'))])
if r.returncode: sys.exit('g++ failed:\n' + r.stderr)
if r.stderr.strip(): print(r.stderr.strip())

worst_all, gob_fail = 99.0, 0
# OpenCV gives no way to make ffmpeg write GOB headers, so h263_test --gob inserts them into the intra pictures.
for w, h in ((128, 96), (176, 144), (352, 288), (704, 576)):
    name = '%dx%d' % (w, h)
    avi = os.path.join(work, name + '.avi')
    vw = cv2.VideoWriter(avi, cv2.VideoWriter_fourcc(*'H263'), 15, (w, h))
    if not vw.isOpened(): print(name, 'encoder not available'); continue
    for f in frames(w, h, 60): vw.write(f)
    vw.release()
    pics = avi_pictures(avi)
    with open(os.path.join(work, name + '.pics'), 'wb') as o:
        for p in pics: o.write(struct.pack('<I', len(p)) + p)
    cap = cv2.VideoCapture(avi); ref = []
    while True:
        ok, fr = cap.read()
        if not ok: break
        ref.append(y_of(fr))
    r = run([wsl_path(exe), wsl_path(os.path.join(work, name + '.pics')), wsl_path(os.path.join(work, name + '.y')), '--gob'])
    if r.returncode: sys.exit(name + ': decoder failed\n' + r.stdout[-2000:] + r.stderr)
    all_lines = [l for l in r.stdout.split('\n') if l.strip()]
    lines = [l for l in all_lines if not l.startswith('GOB')]
    gob = [l.split()[1:] for l in all_lines if l.startswith('GOB')][0]   # checked, failed
    gob_fail += int(gob[1])
    results = [int(l.split()[1]) for l in lines]
    ys = np.fromfile(os.path.join(work, name + '.y'), np.uint8)
    n = len(ys) // (w * h)
    psnr = []
    for i in range(min(n, len(ref))):
        a = ys[i * w * h:(i + 1) * w * h].reshape(h, w).astype(np.float64)
        mse = np.mean((a - ref[i]) ** 2)
        psnr.append(99.0 if mse == 0 else 10 * np.log10(255 ** 2 / mse))
    bad = [x for x in results if x != 0]
    worst = min(psnr) if psnr else 0
    worst_all = min(worst_all, worst)
    intra = sum(1 for l in lines if l.split()[4] == '1')
    print('%-9s pictures %d (intra %d), decoded %d, not OK %s, PSNR vs ffmpeg min %.1f avg %.1f dB, GOB headers inserted: %s/%s same'
          % (name, len(pics), intra, n, bad[:5] or '-', worst, np.mean(psnr) if psnr else 0, int(gob[0]) - int(gob[1]), gob[0]))
print('RESULT', 'PASS' if worst_all >= 38 and not gob_fail else 'FAIL', '(min PSNR %.1f dB; >= 38 expected, colour conversion rounding limits it)' % worst_all)
