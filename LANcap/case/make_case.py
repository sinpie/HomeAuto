"""ECB41-PGE1N2-N (LANcap) 3D-print case: base + lid, STL output.

Board frame (mm): x 0..85 left->right, y 0..56 with y=0 = edge with the two USB-C,
z up. Source: Ebyte ECK41-E datasheet V1.0 p.14 drawing + photos, user measurements
(2026-12-06): RJ45 13.5 high, USB-A 6 wide x 13.5 high (+1 for the flared shell lip),
connectors stick out 3-3.5, parts under the PCB ~4, TF card sticks out ~3.

Assembly: board sits on base standoffs; 4x M2.5x12 screws (self-tapping, ~5.8 mm into the lid post) from underneath go through
the base, the PCB and into the lid posts. The screws clamp base post - PCB - lid post; the lid walls stop SEAM_GAP above
the base walls, so the clamp does not depend on the (unmeasured) PCB thickness: the base tongue hides the seam.

Requires: manifold3d, numpy.  Run:  python make_case.py [out_dir]
"""
import sys, os, struct
import numpy as np
from manifold3d import Manifold, CrossSection, JoinType

# ---- parameters ----
GAP = 0.8          # PCB edge to inner wall (all four sides)
WALL = 2.4         # 3 perimeters beside the groove (lip 1.2) on a 0.4 nozzle
FLOOR = 3.0
STANDOFF = 5.0     # under-PCB clearance (parts ~4)
PCB_T = 1.0        # NOT measured; the clamp does not depend on it (see SEAM_GAP)
TOP = 2.0
CLR = 0.2          # fit clearance between printed parts
B = FLOOR + STANDOFF   # PCB bottom z
T = B + PCB_T          # PCB top z
INNER_TOP = T + 15.0   # tallest part (USB-A with flare 14.5) + margin
H = INNER_TOP + TOP
SPLIT = T              # base/lid split height (top of the base walls)
SEAM_GAP = 0.4         # lid walls end this far above SPLIT: posts (on the PCB) set the lid height, not the walls
TONGUE_W = 1.0         # tongue on the inner side of the base wall
TONGUE_H = 2.5         # tongue height above SPLIT (overlap with the lid lip: TONGUE_H - SEAM_GAP)
BW, BD = 85.0, 56.0
HOLES = [(3.5, 3.5), (61.5, 3.5), (3.5, 52.5), (61.5, 52.5)]
R_OUT = WALL       # outer corners = inner corners offset by WALL: same thickness all round
SEG = 48


def box(x0, x1, y0, y1, z0, z1):
    return Manifold.cube([x1 - x0, y1 - y0, z1 - z0]).translate([x0, y0, z0])


def rbox(x0, x1, y0, y1, z0, z1, r):
    cs = CrossSection.square([x1 - x0 - 2 * r, y1 - y0 - 2 * r]).translate([r, r])
    cs = cs.offset(r, JoinType.Round, circular_segments=SEG)
    return cs.extrude(z1 - z0).translate([x0, y0, z0])


def cyl(x, y, z0, z1, d):
    return Manifold.cylinder(z1 - z0, d / 2, d / 2, SEG).translate([x, y, z0])


def ycyl(x, z, y0, y1, d):  # cylinder along y
    return Manifold.cylinder(y1 - y0, d / 2, d / 2, SEG).rotate([-90, 0, 0]).translate([x, y0, z])


def xcyl(y, z, x0, x1, d):  # cylinder along x
    return Manifold.cylinder(x1 - x0, d / 2, d / 2, SEG).rotate([0, 90, 0]).translate([x0, y, z])


def rslot_y(xc, zc, w, h, y0, y1):  # rounded opening through a y-facing wall
    r = min(w, h) / 2 - 0.01
    cs = CrossSection.square([w - 2 * r, h - 2 * r]).translate([-(w / 2 - r), -(h / 2 - r)])
    cs = cs.offset(r, JoinType.Round, circular_segments=SEG)
    return cs.extrude(y1 - y0).rotate([90, 0, 0]).translate([xc, y1, zc])


# inner cavity and outer shell
IX0, IX1, IY0, IY1 = -GAP, BW + GAP, -GAP, BD + GAP
OX0, OX1, OY0, OY1 = IX0 - WALL, IX1 + WALL, IY0 - WALL, IY1 + WALL

shell = rbox(OX0, OX1, OY0, OY1, 0, H, R_OUT) - box(IX0, IX1, IY0, IY1, FLOOR, INNER_TOP)

# ---- openings (through the wall: span IX/IY +-3) ----
cut = []
# right wall: 2-port RJ45  (y 18.3..51.5, 13.5 high)
cut.append(box(IX1 - 1, OX1 + 1, 18.3 - 0.5, 51.5 + 0.5, T - 0.3, T + 13.5 + 0.5))
# right wall: vertical USB-A, centre y 8.55, 6 wide/13.5 high + 1 flare
cut.append(box(IX1 - 1, OX1 + 1, 8.55 - 4.0, 8.55 + 4.0, T - 0.3, T + 14.5 + 0.4))
# front wall (y=0): USB-C 5V IN (x 13.2) and UART (x 27.9); room for cable overmould
for xc in (13.2, 27.9):
    cut.append(rslot_y(xc, T + 1.6, 12.5, 7.0, OY0 - 1, IY0 + 1))
# front wall: recovery button is pressed through the lid top (below)
# left wall: TF card under the PCB (y 12..27.2), card sticks out ~3
# one notch also exposes RESET (side button, y 18.4) and PWR&RUN LED (y 13.4); it reaches
# above the base wall + tongue so the board (with card inserted) can drop in from above
cut.append(box(OX0 - 1, IX0 + 1, 11.2, 28.0, B - 3.5, T + 3.0))
# back wall (y=56): small slot for RS485 power/GND/UART wires near GPIO pins 2..10
cut.append(rslot_y(16.0, INNER_TOP - 3.5, 10.0, 5.0, IY1 - 1, OY1 + 1))
# lid top: recovery pin hole (x 35.9, y 3.7)
cut.append(cyl(35.9, 3.7, INNER_TOP - 1, H + 1, 3.0))
# lid top: vent slots over the core board / PHYs
for i in range(8):
    x = 19.0 + i * 5.0
    cut.append(rbox(x, x + 2.2, 14.0, 44.0, INNER_TOP - 1, H + 1, 1.0))
# base floor: vent slots, and under each one a channel to the front and back edges so air still
# reaches them when the case stands on a table (2.2 mm bridge, no support)
CHANNEL_H = 1.5
for i in range(6):
    x = 20.0 + i * 6.0
    cut.append(rbox(x, x + 2.2, 14.0, 42.0, -1, FLOOR + 1, 1.0))
    cut.append(box(x, x + 2.2, OY0 - 1, OY1 + 1, -1, CHANNEL_H))

for c in cut:
    shell = shell - c

# ---- split ----
def ring(d_out, d_in, z0, z1):   # band round the cavity, d_in..d_out outside the inner wall (round corners)
    cav = CrossSection.square([IX1 - IX0, IY1 - IY0]).translate([IX0, IY0])
    outer = cav.offset(d_out, JoinType.Round, circular_segments=SEG)
    inner = cav.offset(d_in, JoinType.Round, circular_segments=SEG) if d_in > 0 else cav.offset(d_in, JoinType.Miter)
    return (outer - inner).extrude(z1 - z0).translate([0, 0, z0])


tongue = ring(TONGUE_W, 0, SPLIT - 1, SPLIT + TONGUE_H)
groove = ring(TONGUE_W + CLR, -CLR, SPLIT - 1, SPLIT + TONGUE_H + CLR)   # a ring only: the posts inside stay whole
below = box(OX0 - 5, OX1 + 5, OY0 - 5, OY1 + 5, -5, SPLIT)
below_lid = box(OX0 - 5, OX1 + 5, OY0 - 5, OY1 + 5, -5, SPLIT + SEAM_GAP)

base = shell ^ (below + tongue)
lid = shell - below_lid - groove

# ---- standoffs / posts / screw holes ----
# Each post is joined to the nearest wall(s) by a web as wide as the post (2D hull of the
# post circle and the wall strip). Webs keep clear of the PCB: base webs stop WEB_GAP_B
# below the PCB bottom, lid webs start WEB_GAP_T above the PCB top (only the round post
# itself touches the board, inside the 6 mm Pi-style keep-out around each hole).
POST_D = 6.0
WEB_GAP_B = 1.5
WEB_GAP_T = 1.5
PILOT_D = 2.3          # M2.5 self-tapping in PLA (2.2 tended to split posts)


def post_web(x, y):
    r = POST_D / 2
    parts = [CrossSection.circle(r, SEG).translate([x, y])]
    near_x = IX0 if x < BW / 2 else IX1        # left/right wall
    near_y = IY0 if y < BD / 2 else IY1        # front/back wall
    if abs(x - near_x) < 8:                    # corner post: web into both walls
        wx0, wx1 = sorted((near_x - 0.5 if near_x == IX0 else near_x + 0.5, x))
        wy0, wy1 = sorted((near_y - 0.5 if near_y == IY0 else near_y + 0.5, y))
        parts.append(CrossSection.square([wx1 - wx0, wy1 - wy0]).translate([wx0, wy0]))
    else:                                      # mid post: web into front/back wall
        wy = near_y - 0.5 if near_y == IY0 else near_y + 0.5
        parts.append(CrossSection.square([POST_D, 0.01]).translate([x - r, wy]))
    return CrossSection.batch_hull(parts)


def root_fillet(x, y, z_wide, z_narrow, d_wide):   # cone between post and floor/ceiling
    h = abs(z_narrow - z_wide)
    c = Manifold.cylinder(h, d_wide / 2, POST_D / 2, SEG)
    if z_narrow < z_wide:
        c = c.mirror([0, 0, 1]).translate([0, 0, h])
    return c.translate([x, y, min(z_wide, z_narrow)])


for (x, y) in HOLES:
    web = post_web(x, y)
    base = base + cyl(x, y, FLOOR - 0.5, B, POST_D)
    base = base + web.extrude(B - WEB_GAP_B - (FLOOR - 0.5)).translate([0, 0, FLOOR - 0.5])
    base = base + root_fillet(x, y, FLOOR, FLOOR + 1.0, 9.0)
    base = base - cyl(x, y, -1, B + 1, 2.9)            # M2.5 clearance
    base = base - cyl(x, y, -1, 2.8, 5.4)              # head pocket: socket cap 2.5 high + 0.3 (its ceiling is the post)
    lid = lid + cyl(x, y, T, INNER_TOP + 0.5, POST_D)  # rests on the PCB top: clamps the board
    lid = lid + web.extrude(INNER_TOP + 0.5 - (T + WEB_GAP_T)).translate([0, 0, T + WEB_GAP_T])
    lid = lid + root_fillet(x, y, INNER_TOP, INNER_TOP - 4.0, 11.0)
    lid = lid - cyl(x, y, T - 1, T + 10.5, PILOT_D)    # pilot for self-tapping M2.5
lid = lid - groove                                     # keep the base tongue groove clear (cuts webs only)

# ---- board + parts (for clash check / preview only) ----
def board_model():
    m = box(0, BW, 0, BD, B, T)
    m += box(72.3, 88.0, 18.3, 51.5, T, T + 13.5)               # RJ45 x2
    m += box(72.0, 88.5, 8.55 - 3.5, 8.55 + 3.5, T, T + 14.5)   # USB-A incl. flare
    for xc in (13.2, 27.9):
        m += box(xc - 4.5, xc + 4.5, -1.5, 6.0, T, T + 3.2)     # USB-C
    m += box(6.9, 57.8, 49.8, 55.0, T, T + 8.5)                 # 40-pin header
    m += box(0, 15.0, 12.0, 27.2, B - 2.0, B)                   # TF socket
    m += box(-3.0, 12.0, 14.0, 25.0, B - 1.2, B - 0.2)          # TF card out 3 mm
    m += box(5.0, 80.0, 5.0, 50.0, B - 4.0, B)                  # bottom parts envelope (4 mm)
    for (x, y) in HOLES:
        m -= cyl(x, y, B - 5, T + 1, 2.7)
        m -= cyl(x, y, B - 5, B, POST_D + 2 * CLR)              # assumed part keep-out round each hole (not measured)
    return m


def lid_print():
    # (x, y, z) -> (x, OY0 + OY1 - y, H - z): proper rotation, top face on the bed
    return lid.rotate([180, 0, 0]).translate([0, OY0 + OY1, H])


def write_stl(m, path):
    mesh = m.to_mesh()
    v = np.asarray(mesh.vert_properties)[:, :3]
    f = np.asarray(mesh.tri_verts)
    tri = v[f]
    n = np.cross(tri[:, 1] - tri[:, 0], tri[:, 2] - tri[:, 0])
    n /= np.linalg.norm(n, axis=1, keepdims=True) + 1e-12
    data = np.zeros(len(f), dtype=[('n', '<f4', 3), ('v', '<f4', (3, 3)), ('a', '<u2')])
    data['n'] = n
    data['v'] = tri
    with open(path, 'wb') as fh:
        fh.write(b'ECB41 LANcap case'.ljust(80, b' '))
        fh.write(struct.pack('<I', len(f)))
        fh.write(data.tobytes())


if __name__ == '__main__':
    out = sys.argv[1] if len(sys.argv) > 1 else os.path.dirname(os.path.abspath(__file__))
    bm = board_model()
    print(f'outer {OX1-OX0:.1f} x {OY1-OY0:.1f} x {H:.1f} mm, split z={SPLIT}')
    for name, part in (('base', base), ('lid', lid)):
        clash = (part ^ bm).volume()
        print(f'{name}: volume {part.volume()/1000:.1f} cm3, genus {part.genus()}, clash with board {clash:.3f} mm3')
    # base/lid overlap check
    print(f'base^lid overlap {(base ^ lid).volume():.3f} mm3')
    write_stl(base, os.path.join(out, 'ecb41_case_base.stl'))
    # lid printed upside down: ROTATE 180 deg about x (a mirror would make it chiral/wrong)
    write_stl(lid_print(), os.path.join(out, 'ecb41_case_lid.stl'))
    if len(sys.argv) > 2:  # optional: dump meshes for a preview render
        import pickle
        meshes = {}
        for name, part in (('base', base), ('lid', lid), ('board', bm)):
            mm = part.to_mesh()
            meshes[name] = (np.asarray(mm.vert_properties)[:, :3], np.asarray(mm.tri_verts))
        with open(sys.argv[2], 'wb') as fh:
            pickle.dump(meshes, fh)
