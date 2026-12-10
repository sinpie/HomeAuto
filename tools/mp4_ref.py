"""Checks HomePanel/mp4.cpp (the lobby call clip's MP4 writer and reader) with ffmpeg (WSL: g++, ffmpeg, ffprobe).

Makes a CIF H.264 stream (one AUD per access unit, as the P4's encoder output is split per picture) and an 8 kHz
mono AAC-LC stream with ffmpeg, builds tools/mp4_test.cpp with HomePanel/mp4.cpp, writes an MP4 with them, reads
its video track back (every sample compared), then lets ffprobe/ffmpeg check the file: two streams, the durations,
and a full decode without errors.

  py -3 tools\\mp4_ref.py
"""
import json
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def wsl_path(p):
    p = os.path.abspath(p)
    return '/mnt/' + p[0].lower() + p[2:].replace('\\', '/') if os.name == 'nt' else p


def run(cmd, **kw):
    if os.name == 'nt' and not shutil.which('g++'):
        cmd = ['wsl', '-e'] + cmd
    return subprocess.run(cmd, capture_output=True, text=True, encoding='utf-8', errors='replace', **kw)


def main():
    tmp = tempfile.mkdtemp(prefix='mp4ref_', dir=os.path.join(ROOT, 'build') if os.path.isdir(os.path.join(ROOT, 'build')) else None)
    h264, aac, out, exe = (os.path.join(tmp, n) for n in ('in.h264', 'in.aac', 'out.mp4', 'mp4_test'))
    fps = 7.5   # the lobby station's picture rate
    r = run(['ffmpeg', '-v', 'error', '-y', '-f', 'lavfi', '-i', f'testsrc2=size=352x288:rate={fps}:duration=10',
             '-c:v', 'libx264', '-profile:v', 'baseline', '-g', '15', '-bf', '0', '-x264-params', 'aud=1',
             '-bsf:v', 'h264_mp4toannexb', '-f', 'h264', wsl_path(h264)])
    if r.returncode: sys.exit('ffmpeg h264: ' + r.stderr)
    r = run(['ffmpeg', '-v', 'error', '-y', '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=8000:duration=10',
             '-c:a', 'aac', '-b:a', '16k', '-ac', '1', '-f', 'adts', wsl_path(aac)])
    if r.returncode: sys.exit('ffmpeg aac: ' + r.stderr)
    r = run(['g++', '-O2', '-Wall', '-Wextra', '-o', wsl_path(exe), wsl_path(os.path.join(ROOT, 'tools', 'mp4_test.cpp')),
             wsl_path(os.path.join(ROOT, 'HomePanel', 'mp4.cpp'))])
    if r.returncode: sys.exit('g++: ' + r.stderr)
    if r.stderr.strip(): print('g++ warnings:\n' + r.stderr.strip())
    r = run([wsl_path(exe), wsl_path(h264), wsl_path(aac), wsl_path(out), str(int(1000 / fps))])
    print(r.stdout.strip() or r.stderr.strip())
    if r.returncode: sys.exit('mp4_test failed')
    r = run(['ffprobe', '-v', 'error', '-show_streams', '-show_format', '-of', 'json', wsl_path(out)])
    if r.returncode: sys.exit('ffprobe: ' + r.stderr)
    info = json.loads(r.stdout)
    streams = {s['codec_type']: s for s in info['streams']}
    v, a = streams.get('video'), streams.get('audio')
    print(f"ffprobe: video {v and v['codec_name']} {v and v['width']}x{v and v['height']} {v and v.get('nb_frames')} frames "
          f"{v and v.get('duration')} s; audio {a and a['codec_name']} {a and a['sample_rate']} Hz {a and a.get('duration')} s")
    if not v or not a or v['codec_name'] != 'h264' or a['codec_name'] != 'aac':
        sys.exit('streams wrong')
    r = run(['ffmpeg', '-v', 'error', '-i', wsl_path(out), '-f', 'null', '-'])
    if r.returncode or r.stderr.strip():
        sys.exit('decode errors: ' + r.stderr[:2000])
    print('ffmpeg decode: no errors')
    shutil.rmtree(tmp, ignore_errors=True)
    print('OK')


if __name__ == '__main__':
    main()
