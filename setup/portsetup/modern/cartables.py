"""The added cars' table values from the user's discs, for rows.fill: every number and name the tables hold that comes from
a disc, read and derived with the development scripts' own functions (gt3_import.catalogue / paints_of / curve15 /
geared / physics_radius, gt4_import.chassis / engine / gears / curve_at, gt4_paints.colours, gt4_specii_sound.sound_num).

Run in the scripts' environment (cars.env: the folders, numpy / Pillow on PYTHONPATH):

  python3 -m portsetup.modern.cartables <scripts folder> <car_sources.tsv> <out.json>

car_sources.tsv (ours, shipped): per added car type its source: "<type> GT3 <model> <roster label or ->" or
"<type> GT4 <label>", and optional "<type> GT4BODY <label>" (a GT3 car drawn with a GT4 body: its GT4 values too, keys
prefixed g4.). Standard library here; the scripts need numpy / Pillow.
"""
import csv
import json
import os
import sys

from . import rows


def read_sources(path):
    out = {}
    with open(path) as f:
        for line in f:
            p = line.split('#')[0].split()
            if len(p) >= 3:
                out.setdefault(int(p[0]), []).append(p[1:])
    return out


def gt3_derived(g3, c, row):
    """What gt3_import.batch() writes for a roster car, from the disc's catalogue: the redline, the curve's points, the
    gears (respaced to the roster's top speed when GT3's box is far from it) and the top speed at the redline."""
    v = {}
    end = max(c['curve'])
    redline = min(g3.REDLINE.get(row['label'], end - 500), end, 10000)
    v.update(rows.number_texts('redline', redline))
    v.update(rows.number_texts('maxrpm', redline + 500))
    points = min(19, max(15, (min(end, 10000) - 1000) // 500 + 1))
    for k, x in enumerate(g3.curve15(c['curve'], 1000 + 500 * (points - 1))):
        v['c15_%d:.2f' % k] = '%.2f' % x
    gears = [g for g in c['gears'] if g > 0]
    if len(gears) >= 4 and c['final'] > 0:
        out, vmax, _note = g3.geared(gears, c['final'], redline, g3.physics_radius(g3.NFS[row['model_car']]),
                                     float(row['top_mph']))
        for k, g in enumerate(out):
            v['geared%d:.3f' % k] = '%.3f' % g
        v['vmax:.0f'] = '%.0f' % vmax
    return v


def gt4_derived(g3, g4, en, fwd, final, model_car):
    """What gt4_import.py writes from GT4's ENGINE / GEAR rows: the redline, the curve at 1000 .. by 500, the top speed."""
    v = {}
    redline = min(en['redline'] or 7000, 10000)
    v.update(rows.number_texts('redline', redline))
    v.update(rows.number_texts('maxrpm', redline + 500))
    end = min(max(p for p, _ in en['points']), 10000)
    npoints = min(19, max(15, (end - 1000) // 500 + 1))
    for k in range(npoints):
        v['c15_%d:.2f' % k] = '%.2f' % g4.curve_at(en['points'], 1000 + 500 * k)
    if fwd and final and model_car:
        radius = g3.physics_radius(g3.NFS[model_car])
        vmax = redline / 60 * 2 * 3.14159265 * radius / (fwd[-1] * final) * 2.23694
        v['vmax:d'] = '%d' % round(vmax)
    return v


def values(scripts, sources):
    sys.path.insert(0, scripts)
    import gt3_import as g3
    import gt4_import as g4
    import gt4_paints as gp
    import gt4_specii_sound as ss
    roster3 = {r['label']: r for r in csv.DictReader(
        (ln for ln in open(os.path.join(scripts, 'gt3_roster.tsv')) if not ln.startswith('#')), delimiter='\t')}
    with open(os.path.join(scripts, 'gt4_roster.tsv')) as f:
        roster4 = {r['label']: r for r in csv.DictReader((ln for ln in f if not ln.startswith('#')), delimiter='\t')}
    out = {}
    for t, srcs in sorted(sources.items()):
        v = {}
        for src in srcs:
            kind, key = src[0], src[1]
            if kind == 'GT3':
                c = g3.catalogue(key)
                v.update(rows.gt3_values(c, g3.paints_of(c['model'])))
                for k, x in enumerate(g3.curve15(c['curve'], 10000)):      # (the hand-made cars: one decimal)
                    v['c15x_%d:.1f' % k] = '%.1f' % x
                label = src[2] if len(src) > 2 and src[2] != '-' else None
                if label in roster3:
                    v.update(gt3_derived(g3, c, roster3[label]))
            elif kind in ('GT4', 'GT4BODY'):
                code, _ = g4.model_code(key)
                en, (fwd, rev, final) = g4.engine(key), g4.gears(key)
                g = rows.gt4_values(key, code, g4.chassis(key), en, (fwd, rev, final), gp.colours(key),
                                    ss.sound_num('specii', key))
                g['front:d'] = '%d' % g4.row_of('CHASSIS', 'ch_%s_a' % key)[28]   # (addon_chassis.py: the front weight %)
                r = roster4.get(key)
                g.update(gt4_derived(g3, g4, en, fwd, final, r['model_car'] if r else None))
                v.update({('g4.' + k if kind == 'GT4BODY' else k): x for k, x in g.items()})
        out[t] = v
    return out


def main(argv):
    if len(argv) != 3:
        print(__doc__)
        return 2
    vals = values(argv[0], read_sources(argv[1]))
    with open(argv[2] + '.tmp', 'w') as f:
        json.dump({str(k): v for k, v in vals.items()}, f, indent=0, sort_keys=True)
    os.replace(argv[2] + '.tmp', argv[2])
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
