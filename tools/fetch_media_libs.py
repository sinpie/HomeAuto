"""Fetch Espressif's H.264 and audio codec components and lay them out as Arduino libraries (the lobby call clip).

The Arduino core 3.3.7 has no H.264 or AAC encoder for the ESP32-P4. The panel uses two components from the
Espressif component registry (components.espressif.com), pinned by version and SHA-256:

  esp_h264 1.5.1          Apache-2.0   P4 hardware H.264 encoder (sources) + tinyh264 software decoder (prebuilt)
  esp_audio_codec 2.7.0   Espressif Modified MIT (Espressif chips only)   AAC-LC encoder (prebuilt)

They go to <arduino user dir>/libraries (arduino-cli.yaml `directories.user`, default .arduino/), not into git.
Arduino adds only a library's src/ to the include path, so every source and header is copied flat into src/;
the prebuilt archives go to src/esp32p4/ (precompiled=true). PATCHES below are applied after copying (each one
must match exactly once, or the script stops).

  py -3 tools/fetch_media_libs.py            # download if missing, then lay out (idempotent)
  py -3 tools/fetch_media_libs.py --zips DIR # use zips already downloaded to DIR
"""
import argparse
import hashlib
import io
import shutil
import sys
import urllib.request
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BASE = 'https://components-file.espressif.com/components/espressif'

COMPONENTS = {
    'esp_h264': {
        'version': '1.5.1',
        'sha256': '473f5670e8eafc78565dfac755df36e8bfaae1884f60a48aba1399151231f4c5',
        # folders copied flat into src/ (as esp_h264's CMakeLists.txt for esp32p4, chip v3+: hw_ver3)
        'dirs': ['interface/include', 'interface/src', 'port/include', 'port/inc', 'port/src', 'sw/include', 'sw/src',
                 'sw/libs/tinyh264_inc', 'sw/libs/openh264_inc', 'hw/include', 'hw/src', 'hw/hal/esp32p4',
                 'hw/soc/esp32p4/hw_ver3'],
        'files': ['hw/soc/esp32p4/h264_config.h', 'LICENSE'],
        'skip': ['esp_h264_alloc_less_than_5_3.c'],   # IDF < 5.3 only
        'libs': ['sw/libs/esp32p4/libtinyh264.a', 'sw/libs/esp32p4/libopenh264.a'],
        'ldflags': '-ltinyh264 -lopenh264',
        'sentence': 'Espressif H.264 encoder (ESP32-P4 hardware) and decoder',
        'patches': [
            # The deblocking buffer (about 150 KB at CIF) was taken from internal RAM whenever a block that large was
            # free (measured on the panel: internal free 287 KB -> 105 KB while a clip recorded), PSRAM otherwise.
            # PSRAM first: the encoder's own fallback, so a placement it supports; internal RAM stays for Wi-Fi/TLS.
            ('esp_h264_enc_hw_param.c',
             'max_db_buffer_size(param->mb_width, param->mb_height), &actual_size, ESP_H264_MEM_INTERNAL_DMA, ESP_H264_MEM_SPIRAM);',
             'max_db_buffer_size(param->mb_width, param->mb_height), &actual_size, ESP_H264_MEM_SPIRAM, ESP_H264_MEM_INTERNAL_DMA);'),
        ],
    },
    'esp_audio_codec': {
        'version': '2.7.0',
        'sha256': '359981fbfc8b7d46c987582dd25e8b3680576f6b079261f997ab57773afdc529',
        'dirs': ['include', 'include/decoder', 'include/decoder/impl', 'include/encoder', 'include/encoder/impl',
                 'include/simple_dec', 'include/simple_dec/impl'],
        'files': ['LICENSE'],
        'skip': [],   # src/*_reg.c (registries by Kconfig) not used: the panel calls esp_aac_enc_* directly
        'libs': ['lib/esp32p4/libesp_audio_codec.a'],
        'ldflags': '-lesp_audio_codec',
        'sentence': 'Espressif audio encoders and decoders (AAC)',
        'patches': [],
    },
}


def user_dir():
    cfg = ROOT/'arduino-cli.yaml'
    if cfg.is_file():
        for line in cfg.read_text(encoding='utf-8').splitlines():
            if line.strip().startswith('user:'):
                return Path(line.split(':', 1)[1].strip())
    return ROOT/'.arduino'


def fetch(name, spec, zips):
    file = f'espressif__{name}-v{spec["version"]}.zip'
    local = zips/file if zips else None
    if local and local.is_file():
        data = local.read_bytes()
    else:
        url = f'{BASE}/{name}/{spec["version"]}/{file}'
        print('download', url)
        with urllib.request.urlopen(url, timeout=120) as r:
            data = r.read()
    digest = hashlib.sha256(data).hexdigest()
    if digest != spec['sha256']:
        raise SystemExit(f'{name}: SHA-256 {digest} does not match the pinned {spec["sha256"]}')
    return zipfile.ZipFile(io.BytesIO(data))


def stamp_of(spec):   # the zip and the patches applied to it
    return spec['sha256'] + ('+patches:' + hashlib.sha256(repr(spec['patches']).encode()).hexdigest()[:12]
                             if spec['patches'] else '')


def lay_out(name, spec, z, libraries):
    dst = libraries/name
    stamp = dst/'.version'
    if stamp.is_file() and stamp.read_text().strip() == stamp_of(spec):
        print(f'{name} {spec["version"]}: up to date')
        return
    if dst.exists():
        shutil.rmtree(dst)
    src = dst/'src'
    (src/'esp32p4').mkdir(parents=True)
    names = z.namelist()
    picked = 0
    for n in names:
        if n.endswith('/'):
            continue
        folder, _, base = n.rpartition('/')
        if base in spec['skip']:
            continue
        if folder in spec['dirs'] or n in spec['files']:
            if not base.endswith(('.c', '.h', 'LICENSE')):
                continue
            target = dst/base if base == 'LICENSE' else src/base
            if target.exists():
                raise SystemExit(f'{name}: two files named {base}')
            target.write_bytes(z.read(n)); picked += 1
    for lib in spec['libs']:
        (src/'esp32p4'/Path(lib).name).write_bytes(z.read(lib))
    for file, old, new in spec['patches']:
        f = src/file
        text = f.read_text(encoding='utf-8')
        if text.count(old) != 1:
            raise SystemExit(f'{name}: patch for {file} does not match exactly once')
        f.write_text(text.replace(old, new), encoding='utf-8')
    (dst/'library.properties').write_text('\n'.join([
        f'name={name}', f'version={spec["version"]}', 'author=Espressif Systems', 'maintainer=Espressif Systems',
        f'sentence={spec["sentence"]}', 'paragraph=Laid out by HomeAuto tools/fetch_media_libs.py',
        'category=Other', 'url=https://components.espressif.com', 'architectures=esp32',
        'precompiled=true', f'ldflags={spec["ldflags"]}', '']), encoding='utf-8')
    stamp.write_text(stamp_of(spec))
    print(f'{name} {spec["version"]}: {picked} files, {len(spec["libs"])} archives, {len(spec["patches"])} patches -> {dst}')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--zips', type=Path, help='folder with the component zips already downloaded')
    a = ap.parse_args()
    libraries = user_dir()/'libraries'
    libraries.mkdir(parents=True, exist_ok=True)
    for name, spec in COMPONENTS.items():
        stamp = libraries/name/'.version'
        if stamp.is_file() and stamp.read_text().strip() == stamp_of(spec):
            print(f'{name} {spec["version"]}: up to date')
            continue
        lay_out(name, spec, fetch(name, spec, a.zips), libraries)


if __name__ == '__main__':
    sys.exit(main())
