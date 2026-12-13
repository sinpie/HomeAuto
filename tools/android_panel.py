"""PC tool for the Android tablet panel (android/): settings push and the debug port.

The tablet app listens on a local socket (homepanel-debug) that only adb may open; `adb forward` puts it on
127.0.0.1:8890 of this PC.
Nothing private is in the APK: the EW11 address, LANcap key and the configured place are read here from
HomePanel/local_config.h (not in git) and pushed into the app's private storage.

  py -3 tools/android_panel.py config            # push local_config.h settings (EW11, LANcap, place)
  py -3 tools/android_panel.py cmd NET DEV STATE # send debug lines, print the replies
  py -3 tools/android_panel.py shot out.png      # screenshot (adb screencap)
  py -3 tools/android_panel.py tap 512 300       # touch at design coordinates (through the wake rule)
  py -3 tools/android_panel.py publish --host ADDR   # put the built release APK on LANcap (the tablet fetches it there)

publish runs LANcap/ebyte/tools/padota_put.py: ssh as root with ~/.ssh/lancap_root (--key; load it into ssh-agent first).
Options: -s SERIAL (adb device), --port 8890.
"""
import argparse
import atexit
import json
import re
import socket
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEBUG_PORT = 8890                 # on this PC; on the tablet the app listens on a local socket only adb may open
DEBUG_SOCKET = 'homepanel-debug'


def adb(serial, *args, **kw):
    cmd = ['adb'] + (['-s', serial] if serial else []) + list(args)
    return subprocess.run(cmd, check=True, **kw)


def read_local_config(path=ROOT / 'HomePanel' / 'local_config.h'):
    """Values of the #define lines (strings unquoted, numbers as text; a trailing f dropped)."""
    values = {}
    for line in path.read_text(encoding='utf-8').splitlines():
        m = re.match(r'\s*#define\s+(\w+)\s+(.+?)\s*(//.*)?$', line)
        if not m:
            continue
        v = m.group(2).strip()
        if v.startswith('"') and v.endswith('"'):
            v = v[1:-1]
        elif re.fullmatch(r'-?\d+(\.\d+)?f', v):
            v = v[:-1]
        values[m.group(1)] = v
    return values


def config_lines(values):
    """CONFIG lines for the app (only the values that are set)."""
    lines = []
    host = values.get('WALLPAD_EW11_HOST', '')
    if host:
        lines.append(f"CONFIG|ew11|{host}|{values.get('WALLPAD_EW11_PORT', '8899')}")
    key = values.get('LANCAP_KEY', '')
    if key:
        lines.append(f"CONFIG|lancap|{key}|{values.get('LANCAP_BEACON_PORT', '8892')}")
    place = values.get('WEATHER_PLACE', '')
    if place:
        lines.append(f"CONFIG|place|{place.replace('|', ' ')}|{values.get('WEATHER_LAT', '0')}|{values.get('WEATHER_LON', '0')}")
    return lines


class Link:
    def __init__(self, serial=None, port=DEBUG_PORT):
        adb(serial, 'forward', f'tcp:{port}', f'localabstract:{DEBUG_SOCKET}', capture_output=True)
        # the forward listens on the PC's loopback only while this tool runs
        atexit.register(subprocess.run, ['adb'] + (['-s', serial] if serial else []) + ['forward', '--remove', f'tcp:{port}'], capture_output=True)
        self.sock = socket.create_connection(('127.0.0.1', port), timeout=10)
        self.buf = b''

    def lines(self, timeout=1.0):
        """Lines received until nothing comes for `timeout` seconds."""
        out = []
        self.sock.settimeout(timeout)
        while True:
            while b'\n' in self.buf:
                line, self.buf = self.buf.split(b'\n', 1)
                out.append(line.decode('utf-8', 'replace'))
            try:
                data = self.sock.recv(65536)
            except socket.timeout:
                return out
            if not data:
                return out
            self.buf += data

    def ask(self, line, timeout=1.0):
        self.sock.sendall(line.encode('utf-8') + b'\n')
        return self.lines(timeout)

    def close(self):
        self.sock.close()


RELEASE = ROOT / 'android' / 'app' / 'build' / 'outputs' / 'apk' / 'release'
PADOTA_PUT = ROOT / 'LANcap' / 'ebyte' / 'tools' / 'padota_put.py'


def release_apk(folder=RELEASE):
    """(path, version code, version name) of the built release APK."""
    meta = json.loads((folder / 'output-metadata.json').read_text(encoding='utf-8'))
    e = meta['elements'][0]
    return folder / e['outputFile'], int(e['versionCode']), e['versionName']


def publish_command(host, key, apk, code, name):
    """LANcap's own upload tool, for the tab app's file (it checks the name, the size and the hash)."""
    return [sys.executable, str(PADOTA_PUT), '--host', host, '--key', key, '--target', 'tab', '--build', str(code), '--name', name, str(apk)]


def publish(host, key):
    apk, code, name = release_apk()
    print(f'{apk.name}: version {name} ({code}), {apk.stat().st_size} bytes', flush=True)
    sys.exit(subprocess.run(publish_command(host, key, apk, code, name)).returncode)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('-s', '--serial')
    ap.add_argument('--port', type=int, default=DEBUG_PORT)
    sub = ap.add_subparsers(dest='what', required=True)
    sub.add_parser('config')
    c = sub.add_parser('cmd'); c.add_argument('lines', nargs='+')
    s = sub.add_parser('shot'); s.add_argument('out')
    t = sub.add_parser('tap'); t.add_argument('x'); t.add_argument('y')
    b = sub.add_parser('publish'); b.add_argument('--host', required=True); b.add_argument('--key', default='~/.ssh/lancap_root')
    a = ap.parse_args()
    if a.what == 'publish':
        return publish(a.host, a.key)
    if a.what == 'shot':
        png = adb(a.serial, 'exec-out', 'screencap', '-p', capture_output=True).stdout
        Path(a.out).write_bytes(png)
        print(f'{a.out} ({len(png)} bytes)')
        return
    link = Link(a.serial, a.port)
    try:
        if a.what == 'config':
            lines = config_lines(read_local_config())
            if not lines:
                sys.exit('local_config.h has no values to push')
            for line in lines:
                reply = link.ask(line)
                print(line.split('|')[1], '->', ' '.join(reply))   # the values themselves are not printed
            print(' '.join(link.ask('CONFIG|show')))
        elif a.what == 'cmd':
            for line in a.lines:
                for r in link.ask(line, 1.5):
                    print(r)
        elif a.what == 'tap':
            print(' '.join(link.ask(f'TAP|{a.x}|{a.y}')))
            time.sleep(0.2)
    finally:
        link.close()


if __name__ == '__main__':
    main()
