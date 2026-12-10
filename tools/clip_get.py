"""Copies a lobby call recording off the panel's microSD card over USB serial (CLIP GET), for checking it on the PC.

  py -3 tools\\clip_get.py                       # the newest recording's jpg and mp4 into the current folder
  py -3 tools\\clip_get.py --id 1765281234567 --port COM3 --out recs
Close the serial monitor and the bridge first. Asks for 8 KB at a time; every line carries its file offset and a
damaged part is asked for again (the USB link has been seen to drop bytes under load).
"""
import argparse
import base64
import binascii
import os
import sys
import time

import serial

CHUNK = 8192


def command(s, line, until, timeout):
    s.reset_input_buffer()
    s.write((line + '\n').encode())
    out, t, buf = [], time.time(), b''
    while time.time() - t < timeout:
        buf += s.read(8192)
        while b'\n' in buf:
            raw, buf = buf.split(b'\n', 1)
            text = raw.decode('utf-8', 'replace').strip()
            if text.startswith('CLIP|'):
                out.append(text)
                t = time.time()
                if until(text):
                    return out
    return out


def part(s, ident, kind, offset, size):
    """(file size, bytes of [offset, offset+size)) or (None, None) if the file is not there; bytes None if damaged."""
    lines = command(s, f'CLIP GET {ident} {kind} {offset} {size}',
                    lambda l: l in ('CLIP|get|end', 'CLIP|get|none'), 10)
    if 'CLIP|get|none' in lines:
        return None, None
    head = next((l for l in lines if l.startswith('CLIP|get|') and l.split('|')[2].isdigit()), None)
    if not head or not lines or lines[-1] != 'CLIP|get|end':
        return (int(head.split('|')[2]) if head else -1), None
    total = int(head.split('|')[2])
    data, at = bytearray(), offset
    for l in lines:
        if not l.startswith('CLIP|b|'):
            continue
        f = l.split('|')
        if len(f) != 4 or not f[2].isdigit() or int(f[2]) != at:
            return total, None
        try:
            b = base64.b64decode(f[3], validate=True)
        except (binascii.Error, ValueError):
            return total, None
        data += b
        at += len(b)
    if at != min(total, offset + size):
        return total, None
    return total, bytes(data)


def get(s, ident, kind, folder):
    total, first = None, None
    for _ in range(5):
        total, first = part(s, ident, kind, 0, CHUNK)
        if total is None or first is not None:
            break
    if total is None:
        print(f'{kind}: not on the card')
        return None
    if first is None:
        sys.exit(f'{kind}: the first part kept arriving damaged')
    data, retries = bytearray(first), 0
    while len(data) < total:
        for attempt in range(8):
            _, b = part(s, ident, kind, len(data), CHUNK)
            if b is not None:
                break
            retries += 1
        else:
            sys.exit(f'{kind}: the part at {len(data)} kept arriving damaged')
        data += b
        print(f'\r{kind}: {len(data)}/{total} bytes', end='', flush=True)
    path = os.path.join(folder, f'c{ident}.{kind}')
    with open(path, 'wb') as f:
        f.write(data)
    print(f'\rsaved {path} ({total} bytes, {retries} parts asked again)')
    return path


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--port', default='COM3')
    ap.add_argument('--id', help='recording id (CLIP lists the newest three); default: the newest')
    ap.add_argument('--out', default='.')
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    s = serial.Serial()   # DTR/RTS stay low: toggling them resets the board
    s.port, s.baudrate, s.timeout, s.dtr, s.rts = a.port, 115200, 0.2, False, False
    s.open()
    with s:
        ident = a.id
        if not ident:
            lines = command(s, 'CLIP', lambda l: l.startswith('CLIP|view|'), 5)
            entries = [l.split('|')[2] for l in lines if l.startswith('CLIP|entry|')]
            if not entries:
                sys.exit('no recordings on the card')
            ident = entries[0]
        get(s, ident, 'jpg', a.out)
        get(s, ident, 'mp4', a.out)


if __name__ == '__main__':
    main()
