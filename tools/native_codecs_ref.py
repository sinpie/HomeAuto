"""Checks the Android app's own codecs (android/app/src/main/cpp) against ffmpeg on the PC (the PC build of the same C
files, never the tablet):
  G.723.1: encodes and decodes a test signal with ffmpeg and with test/g723_tool.c; frames and samples must be identical
           (ffmpeg only adds one padded frame at the end of an encode).
  H.263:   decodes ffmpeg-encoded streams (sub-QCIF..4CIF, I and P pictures, GOB headers, long P runs) with
           test/h263_tool.c and compares every picture with ffmpeg's (PSNR: IDCT rounding keeps it near 60 dB; a parsing
           error falls far below 40). Also prints the decode time per picture.
Needs gcc and ffmpeg in WSL (Windows) or on PATH, and numpy.  Usage: py -3 tools/native_codecs_ref.py [workdir]"""
import os, shutil, subprocess, sys
import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CPP = os.path.join(ROOT, 'android', 'app', 'src', 'main', 'cpp')
work = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, 'build', 'native_codec_test'))
os.makedirs(work, exist_ok=True)
USE_WSL = os.name == 'nt' and not shutil.which('gcc')

def wp(p):   # path as the tools see it
    p = os.path.abspath(p).replace('\\', '/')
    return '/mnt/' + p[0].lower() + p[2:] if USE_WSL else p

def run(cmd):
    r = subprocess.run((['wsl', '-e'] if USE_WSL else []) + cmd, capture_output=True, text=True)
    if r.returncode:
        print(' '.join(cmd)); print(r.stdout + r.stderr); sys.exit(1)
    return r.stdout

def w(name): return os.path.join(work, name)

# the app build's options (android/app/src/main/cpp/CMakeLists.txt), with its quiet warnings for FFmpeg's G.723.1 code
FLAGS = ['-O2', '-Wall', '-Wno-parentheses', '-Wno-unused-variable', '-Wno-unused-function']
g723_src = [wp(os.path.join(CPP, 'g723', f)) for f in ('g723_1.c', 'g723_1dec.c', 'g723_1enc.c')]
run(['gcc', *FLAGS, '-I' + wp(os.path.join(CPP, 'g723')), '-I' + wp(os.path.join(CPP, 'g723', 'shim')), '-o', wp(w('g723_tool')),
     wp(os.path.join(CPP, 'test', 'g723_tool.c')), *g723_src, '-lm'])
run(['gcc', *FLAGS, '-o', wp(w('h263_tool')), wp(os.path.join(CPP, 'test', 'h263_tool.c')), wp(os.path.join(CPP, 'h263', 'h263dec.c')), '-lm'])
FF = ['ffmpeg', '-loglevel', 'error', '-y']
failed = 0

# ---- G.723.1 ----
run(FF + ['-f', 'lavfi', '-i', 'aevalsrc=0.3*sin(2*PI*220*t)*(0.6+0.4*sin(2*PI*3*t))+0.05*(random(0)-0.5):s=8000:d=8',
          '-ac', '1', '-f', 's16le', wp(w('in.s16'))])
run(FF + ['-f', 's16le', '-ar', '8000', '-ac', '1', '-i', wp(w('in.s16')), '-c:a', 'g723_1', '-b:a', '6300', '-f', 'g723_1', wp(w('ref.g723'))])
run([wp(w('g723_tool')), 'enc', wp(w('in.s16')), wp(w('our.g723'))])
ref, our = open(w('ref.g723'), 'rb').read(), open(w('our.g723'), 'rb').read()
enc_ok = len(our) > 0 and ref[:len(our)] == our and len(ref) - len(our) <= 24
run(FF + ['-f', 'g723_1', '-i', wp(w('ref.g723')), '-f', 's16le', wp(w('ref.s16'))])
run([wp(w('g723_tool')), 'dec', wp(w('ref.g723')), wp(w('our.s16'))])
rs, os_ = open(w('ref.s16'), 'rb').read(), open(w('our.s16'), 'rb').read()
dec_ok = len(os_) > 0 and rs == os_
print(f'G.723.1 encode: {len(our) // 24} frames, {"identical to ffmpeg" if enc_ok else "DIFFERENT from ffmpeg"}')
print(f'G.723.1 decode: {len(os_) // 480} frames, {"identical to ffmpeg" if dec_ok else "DIFFERENT from ffmpeg"}')
failed += (not enc_ok) + (not dec_ok)
print(run([wp(w('g723_tool')), 'bench', '10']).strip())

# ---- H.263 ----
CASES = [   # name, size, encoder options
    ('cif_gop12', '352x288', ['-g', '12', '-q:v', '5']),
    ('cif_fine', '352x288', ['-g', '30', '-q:v', '2']),
    ('cif_coarse_long_p', '352x288', ['-g', '300', '-q:v', '20']),
    ('qcif', '176x144', ['-g', '15', '-b:v', '64k']),
    ('subqcif', '128x96', ['-g', '15', '-b:v', '32k']),
    ('cif_gob_headers', '352x288', ['-g', '15', '-ps', '500', '-q:v', '4']),
    ('4cif', '704x576', ['-g', '15', '-q:v', '6']),
    ('cif_rd_trellis', '352x288', ['-g', '15', '-mbd', 'rd', '-trellis', '1', '-q:v', '4']),
]
for name, size, opts in CASES:
    width, height = map(int, size.split('x'))
    s = w(name + '.h263')
    run(FF + ['-f', 'lavfi', '-i', f'testsrc2=size={size}:rate=15,noise=alls=12:allf=t', '-t', '4', '-c:v', 'h263', *opts, '-f', 'h263', wp(s)])
    run(FF + ['-i', wp(s), '-f', 'rawvideo', '-pix_fmt', 'yuv420p', wp(w(name + '.ref.yuv'))])
    log = run([wp(w('h263_tool')), wp(s), wp(w(name + '.out.yuv'))]).splitlines()
    fs = width * height * 3 // 2
    a = np.fromfile(w(name + '.ref.yuv'), np.uint8); b = np.fromfile(w(name + '.out.yuv'), np.uint8)
    n = min(len(a), len(b)) // fs
    worst = 99.0
    for k in range(n):
        d = a[k * fs:(k + 1) * fs].astype(np.int32) - b[k * fs:(k + 1) * fs].astype(np.int32)
        se = float((d * d).sum())
        worst = min(worst, 99.0 if se == 0 else 10 * np.log10(255 * 255 * fs / se))
    bad = sum(1 for l in log if ' rc 0 ' not in l)
    ok = n > 0 and len(a) == len(b) and bad == 0 and worst >= 50
    failed += not ok
    print(f'H.263 {name:18s} {n} pictures, {bad} not OK, worst PSNR vs ffmpeg {worst:.1f} dB  {"ok" if ok else "FAILED"}')
print('H.263 speed (cif_gop12, about 2.6 Mbit/s):', run([wp(w('h263_tool')), 'bench', wp(w('cif_gop12.h263')), '5']).strip())
print('FAILED' if failed else 'all ok')
sys.exit(1 if failed else 0)
