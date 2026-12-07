"""Slice the case STLs with the installed UltiMaker Cura engine, without the Cura window.

Cura's window works out every setting from formulas in its profile files before handing them to CuraEngine;
the engine's command line does not. This script does that step: it loads Cura's own printer definitions
(fdmprinter + Anycubic i3 Mega S), applies the material file and the profile values below in Cura's order
(definition < material < quality < profile), evaluates every formula, and passes the results to CuraEngine.

    py -3 LANcap\\case\\slice_cura.py <model.stl> <out.gcode> --material petg|pla [--cura "C:\\Program Files\\UltiMaker Cura 5.8.1"]

Checked by slicing the old STLs and comparing with G-code the Cura window made from them (see README).
"""
import argparse, json, math, os, re, subprocess, sys, tempfile, time
import xml.etree.ElementTree as ET

# Profile values ("quality changes") the original G-code was made with, read from its ;SETTING_3 block.
# Fix (2026-12-07): no support for either material (the case needs none; supports filled the screw pockets).
PROFILES = {
    'pla': {'adhesion_type': 'brim', 'material_bed_temperature': 60, 'retraction_combing': 'all',
            'support_enable': False, 'support_structure': 'tree', 'support_type': 'buildplate',
            'brim_gap': 0.5, 'coasting_enable': True, 'cool_fan_speed': 100, 'infill_overlap': 30,
            'infill_sparse_density': 30, 'material_print_temperature': 200, 'retraction_amount': 4.5,
            'retraction_speed': 40, 'speed_travel': 180, 'wall_line_count': 5},
    'petg': {'adhesion_type': 'brim', 'material_bed_temperature': 80, 'retraction_combing': 'all',
             'support_enable': False, 'support_structure': 'tree', 'support_type': 'buildplate',
             'brim_gap': 1, 'coasting_enable': True, 'cool_fan_speed': 40, 'infill_overlap': 30,
             'infill_sparse_density': 30, 'material_print_temperature': 230, 'retraction_amount': 4,
             'retraction_speed': 40, 'speed_travel': 180, 'wall_line_count': 5},
}
MATERIAL_FILE = {'pla': 'generic_pla_175.xml.fdm_material', 'petg': 'generic_petg_175.xml.fdm_material'}
QUALITY = {'layer_height': 0.2}   # anycubic_i3_mega_s_normal
# Cura material-file keys -> setting keys (Uranium XmlMaterialProfile map, the ones these files use)
XML_MAP = {'print temperature': 'default_material_print_temperature',
           'heated bed temperature': 'default_material_bed_temperature',
           'standby temperature': 'material_standby_temperature', 'print cooling': 'cool_fan_speed',
           'retraction amount': 'retraction_amount', 'retraction speed': 'retraction_speed',
           'adhesion tendency': 'material_adhesion_tendency', 'surface energy': 'material_surface_energy',
           'build volume temperature': 'build_volume_temperature', 'shrinkage percentage': 'material_shrinkage_percentage_xy'}


def load_def(path, defs_dirs):
    d = json.load(open(path, encoding='utf-8'))
    flat = {}
    if 'inherits' in d:
        for dd in defs_dirs:
            p = os.path.join(dd, d['inherits'] + '.def.json')
            if os.path.exists(p):
                flat = load_def(p, defs_dirs); break

    def walk(node):
        for k, v in node.items():
            if v.get('type') != 'category':
                cur = flat.setdefault(k, {})
                cur.update({a: v[a] for a in ('default_value', 'value', 'type', 'options') if a in v})
            if 'children' in v:
                walk(v['children'])
    walk(d.get('settings', {}))
    for k, v in d.get('overrides', {}).items():
        flat.setdefault(k, {}).update(v)
    return flat


def material(path):
    ns = {'m': 'http://www.ultimaker.com/material'}
    root = ET.parse(path).getroot()
    vals = {}
    for s in root.findall('m:settings/m:setting', ns):        # generic values only (no machine-specific block applies)
        if s.get('key') in XML_MAP:
            vals[XML_MAP[s.get('key')]] = float(s.text)
    md = root.find('m:metadata', ns)
    meta = {'material_guid': md.find('m:GUID', ns).text, 'material_brand': md.find('m:name/m:brand', ns).text,
            'material_name': md.find('m:name/m:material', ns).text}
    props = root.find('m:properties', ns)
    vals['material_diameter'] = float(props.find('m:diameter', ns).text)
    meta['material_density'] = float(props.find('m:density', ns).text)
    return vals, meta


class Stack:
    def __init__(self, defs, layers):
        self.defs, self.layers, self.cache, self.busy = defs, layers, {}, set()

    def get(self, key):
        if key in self.cache:
            return self.cache[key]
        if key in self.busy:
            raise RecursionError(key)
        self.busy.add(key)
        try:
            v = None
            for layer in self.layers:            # highest priority first
                if key in layer:
                    v = layer[key]; break
            else:
                d = self.defs.get(key, {})
                if 'value' in d:
                    v = self.eval(d['value'])
                else:
                    v = d.get('default_value')
            v = self.cast(key, v)
        finally:
            self.busy.discard(key)
        self.cache[key] = v
        return v

    def cast(self, key, v):
        t = self.defs.get(key, {}).get('type')
        try:
            if t == 'float' and v is not None and not isinstance(v, str): return float(v)
            if t == 'int' and v is not None and not isinstance(v, str): return int(round(v))
            if t == 'bool' and v is not None: return bool(v) if not isinstance(v, str) else v == 'True'
        except (TypeError, ValueError):
            pass
        return v

    def eval(self, expr):
        if not isinstance(expr, str):
            return expr
        s = self

        class Names(dict):
            def __missing__(self, name):
                if name in s.defs:
                    return s.get(name)
                if name in g:
                    return g[name]
                raise NameError(name)
        g = {'__builtins__': {}, 'math': math, 'max': max, 'min': min, 'round': round, 'int': int, 'float': float,
             'sum': sum, 'len': len, 'any': any, 'all': all, 'map': map, 'str': str, 'abs': abs, 'list': list,
             'True': True, 'False': False, 'None': None, 'sorted': sorted, 'bool': bool, 'set': set,
             'extruderValue': lambda e, k: s.get(k), 'extruderValues': lambda k: [s.get(k)],
             'resolveOrValue': lambda k: s.get(k), 'valueFromContainer': lambda k, i=0: s.get(k),
             'extruderValueFromContainer': lambda e, k, i=0: s.get(k), 'defaultExtruderPosition': lambda: '0',
             'anyExtruderWithMaterial': lambda k: '0' if s.get(k) else '0',
             'anyExtruderNrWithOrDefault': lambda k: '0', 'getDefaultExtruderPosition': lambda: '0'}
        return eval(expr, g, Names())


def to_engine(v):
    if isinstance(v, bool): return 'True' if v else 'False'
    if isinstance(v, float): return repr(round(v, 9))
    if isinstance(v, (list, tuple)): return json.dumps(v)
    return str(v)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('stl'); ap.add_argument('out')
    ap.add_argument('--material', choices=PROFILES, required=True)
    ap.add_argument('--cura', default=r'C:\Program Files\UltiMaker Cura 5.8.1')
    a = ap.parse_args()
    res = os.path.join(a.cura, 'share', 'cura', 'resources')
    dirs = [os.path.join(res, 'definitions'), os.path.join(res, 'extruders')]
    defs = load_def(os.path.join(res, 'definitions', 'anycubic_i3_mega_s.def.json'), dirs)
    ext = load_def(os.path.join(res, 'extruders', 'anycubic_i3_mega_s_extruder_0.def.json'), dirs)
    for k, v in ext.items():
        defs.setdefault(k, {}).update(v)
    mat, meta = material(os.path.join(res, 'materials', MATERIAL_FILE[a.material]))
    meta['material_id'] = MATERIAL_FILE[a.material].split('.')[0]
    st = Stack(defs, [PROFILES[a.material], QUALITY, mat])
    vals = {}
    for k in defs:
        try:
            v = st.get(k)
        except Exception as e:                    # a formula needing something only the window has: keep the default
            v = defs[k].get('default_value')
            print(f'  ({k}: formula not evaluated: {e!r}; default {v!r})', file=sys.stderr)
        if v is not None:
            vals[k] = v
    # the printer's start code as edited in the Cura window (Preferences > Printers > Machine Settings), if any
    # (read by hand: configparser would drop the ';' lines of the G-code as comments)
    import glob
    for f in sorted(glob.glob(os.path.join(os.environ.get('APPDATA', ''), 'cura', '*', 'definition_changes', '*Mega*S*_settings.inst.cfg'))):
        lines = open(f, encoding='utf-8').read().split('\n')
        for i, l in enumerate(lines):
            if l.startswith('machine_start_gcode = '):
                body = [l[len('machine_start_gcode = '):]]
                for c in lines[i + 1:]:
                    if not c.startswith('\t'):
                        break
                    body.append(c[1:])
                vals['machine_start_gcode'] = '\n'.join(body).rstrip('\n')
                print('start code from', f, file=sys.stderr)
    tokens = dict(vals, **meta, filament_cost='[0.0]', day=time.strftime('%a'), date=time.strftime('%d-%m-%Y'),
                  time=time.strftime('%H:%M'), support=int(bool(vals.get('support_enable'))), travel_speed=vals.get('speed_travel'))
    # like the window: no extra heat-up lines when the start code heats the bed / nozzle itself
    sg = vals['machine_start_gcode']
    vals['material_bed_temp_prepend'] = not re.search(r'\{material_bed_temperature(_layer_0)?\}', sg)
    vals['material_print_temp_prepend'] = not re.search(r'\{(default_)?material_print_temperature(_layer_0)?\}|\{material_initial_print_temperature\}', sg)

    def token(m):
        v = tokens.get(m.group(1))
        if v is None:
            return m.group(0)
        if isinstance(v, float) and v.is_integer():
            v = int(v)
        return to_engine(v)
    for g in ('machine_start_gcode', 'machine_end_gcode'):
        vals[g] = re.sub(r'\{(\w+)\}', token, vals[g])
    js = {'version': 2, 'name': 'flattened', 'metadata': {}, 'settings': {'all': {'type': 'category', 'label': 'all',
          'children': {k: {'type': defs[k].get('type', 'str'), 'label': k, 'default_value': to_engine(v) if isinstance(v, (list, tuple)) else v}
                       for k, v in vals.items()}}}}
    fd, jpath = tempfile.mkstemp(suffix='.def.json'); os.close(fd)
    json.dump(js, open(jpath, 'w', encoding='utf-8'))
    # place the model in the middle of the bed, on the bed (the window does this before slicing)
    cmd = [os.path.join(a.cura, 'CuraEngine.exe'), 'slice', '-j', jpath,
           '-s', 'center_object=True', '-e0', '-l', a.stl, '-o', a.out]
    r = subprocess.run(cmd, capture_output=True, text=True, encoding='utf-8', errors='replace')
    os.unlink(jpath)
    if r.returncode:
        print(r.stdout[-3000:], r.stderr[-3000:]); sys.exit(r.returncode)
    # the command line leaves placeholders in the header (;TIME:6666 ...): fill them in from the engine's report
    # and the printed moves, as the window does
    log = r.stdout + r.stderr
    secs = int(re.search(r'Print time \(s\): (\d+)', log).group(1))
    fil = re.findall(r';Filament used: ([\d.]+m)', log)[-1]
    g = open(a.out, encoding='utf-8').read()
    body = g[g.index(';LAYER:0'):]
    pts = [(float(x), float(y)) for x, y in re.findall(r'^G1 .*?X([\d.]+) Y([\d.]+) E', body, re.M)]
    zs = [float(z) for z in re.findall(r'^G[01] .*?Z([\d.]+)', body, re.M)]
    xs, ys = [p[0] for p in pts], [p[1] for p in pts]
    hdr = {'TIME': str(secs), 'Filament used': fil, 'MINX': f'{min(xs):g}', 'MINY': f'{min(ys):g}', 'MINZ': f'{min(zs):g}',
           'MAXX': f'{max(xs):g}', 'MAXY': f'{max(ys):g}', 'MAXZ': f'{max(zs):g}'}
    head, rest = g.split('\n', 20)[:20], g.split('\n', 20)[20]
    head = [f';{k}:{hdr[k]}' if l.startswith(';') and l[1:].split(':')[0] in hdr and (k := l[1:].split(':')[0]) else l for l in head]
    head = [f';Filament used: {fil}' if l.startswith(';Filament used') else l for l in head]
    open(a.out, 'w', encoding='utf-8', newline='\n').write('\n'.join(head) + '\n' + rest)
    print(f'{a.out}: {secs // 3600}h {secs % 3600 // 60}m, filament {fil}, X {min(xs):g}-{max(xs):g} Y {min(ys):g}-{max(ys):g} Z {max(zs):g}')


if __name__ == '__main__':
    main()
