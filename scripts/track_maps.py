#!/usr/bin/env python3
"""H110 (the lead 2026-11-22): every route's start / finish / split checkpoints and route-closing barriers, read STATICALLY
from the disc's track data (no R1 saves), for the track map web UI (scripts/track_map_ui.py).

Read from the game's own files (scripts/zzdata.py extract -> track_editor/disc/):
  - the track list: GLOBAL/GLOBALB.BUN chunk 0x34201, the TrackInfo table (release rows 0xA4 bytes, row = track - 1; the
    beta's 0xA0, LoaderTrackGeometry): +0 name ("Coastal Parklands T11": the menu's LOGOTRACK picture shows it without the
    " T11"), +0x41 TrackNumber, +0x42 SameAsTrackNumber, +0x43 point to point, +0x44 time of day, +0x84 location name;
  - each route's TRACKS/TRACKB<n>.LZC (COMP, nfs_formats.lzc_decompress):
      0x34146 TrackPositionMarkers (0x18 each: bNode, NameHash, Param, Position x y; LoaderTrackGeometry), by bStringHash name;
      0x80034147 TrackPath (0x34148: TrackPath 0x28 each, 0x34149: TrackPathPoint 0x14 each; TrackPathManager::Loader);
      0x34132 TopologyTreePolygons (0x20 each: Type +2, Flags +3 (2 vertical), ZBase +4, VX / VY / VZ s16 [4]; the roads);
      0x80034100 scenery sections (0x34102 SceneryInfo 0x28: NameHash[3] +0; 0x34103 instances 0x30, 16-aligned: info +0xC,
        flags +0xE, position +0x10, rotation rows s16 / 2^14 +0x1C) and the Solids' names (0x34003 eSolid: name +0x10 ...):
        the route-closing barriers are the XS_TRACK_BARRIER pieces (barriers.cpp).
How the game uses them (Race::FigureOutBoundaries, AddBoundaryPosition): start = ForwardStartLine (BackwardStartLine
reversed); splits = SplitTimeBoundary1 / 2 (3) when the route has them, else the start's distance round the lap + 33 / 66 %
(the path's RatioAroundTrack x 100); finish = the start line on a loop, ForwardFinishLine / BackwardFinishLine point to point.

    track_maps.py [--out track_editor/maps]      (writes tracks.json and <location>.png; game data: never in git)
"""
import argparse
import json
import math
import os
import re
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
import nfs_formats  # noqa: E402

DISC = os.path.join(ROOT, 'track_editor', 'disc')
ROW = 0xA4


def bhash(s):
    h = 0xFFFFFFFF
    for c in s.encode('latin1'):
        h = (h * 33 + c) & 0xFFFFFFFF
    return h


MARKERS = ['ForwardStartingPosition', 'BackwardStartingPosition', 'ForwardStartLine', 'BackwardStartLine', 'FinishLine',
           'ForwardFinishLine', 'BackwardFinishLine', 'CrossFinishLine', 'SplitTimeBoundary1', 'SplitTimeBoundary2',
           'SplitTimeBoundary3', 'NitroStart']
MARKER_OF = {bhash(n): n for n in MARKERS}


def chunks(d, a=0, b=None):
    b = len(d) if b is None else b
    while a + 8 <= b:
        cid, size = struct.unpack_from('<Ii', d, a)
        if size < 0 or a + 8 + size > b:
            return
        yield cid, a + 8, size
        if cid & 0x80000000:
            yield from chunks(d, a + 8, a + 8 + size)
        a += 8 + size


def track_table():
    d = open(os.path.join(DISC, 'GLOBAL', 'GLOBALB.BUN'), 'rb').read()
    for cid, o, size in chunks(d):
        if cid == 0x34201:
            break
    else:
        sys.exit('no TrackInfo table in GLOBALB.BUN')
    out = []
    for i in range(size // ROW):
        r = d[o + i * ROW:o + (i + 1) * ROW]
        name = r[:32].split(b'\0')[0].decode('latin1')
        number, same, p2p, tod = r[0x41], r[0x42], r[0x43], r[0x44]
        loc = r[0x84:0xA4].split(b'\0')[0].decode('latin1')
        if not name or number != i + 1 or not re.search(r' T\d\d$', name):
            continue
        # (the lead 2026-12-10) the name the game SHOWS is the language text of TrackInfo +0x48 (+0x4C reversed), not the
        # table's own name: 21 Wild Water is shown "Desert Heat", 31 Wine Country "Ancient Ruins", 63 "Tropical Circuit"
        shown_id, shown_rev_id = struct.unpack_from('<II', r, 0x48)
        out.append(dict(number=number, same_as=same, name=re.sub(r' T\d\d$', '', name), table_name=name,
                        shown=shown_names().get(shown_id, ''), shown_reversed=shown_names().get(shown_rev_id, ''),
                        point_to_point=bool(p2p), time_of_day=tod, location=loc))
    return out


_shown = None


def shown_names():
    """LanguageID -> text from the release's FE_ENGLISH.BIN (menu_screens.language)"""
    global _shown
    if _shown is None:
        import menu_screens
        _shown = menu_screens.language('release')
    return _shown


def unpacked(number):
    cache = os.path.join(DISC, 'unpacked', f'TRACKB{number}.BUN')
    if not os.path.exists(cache):
        src = os.path.join(DISC, 'TRACKS', f'TRACKB{number}.LZC')
        os.makedirs(os.path.dirname(cache), exist_ok=True)
        open(cache, 'wb').write(nfs_formats.lzc_decompress(open(src, 'rb').read()))
    return open(cache, 'rb').read()


def read_route(d):
    r = dict(markers=[], paths=[], points=[], barriers=[], ground=[], walls=0)
    solid_names = {}
    sections = []
    for cid, o, size in chunks(d):
        if cid == 0x34146:
            for k in range(size // 0x18):
                nh, par, x, y = struct.unpack_from('<Iiff', d, o + k * 0x18 + 8)
                r['markers'].append(dict(name=MARKER_OF.get(nh, f'{nh:08X}'), param=par, x=round(x, 2), y=round(y, 2)))
        elif cid == 0x34148:
            for k in range(size // 0x28):
                p = o + k * 0x28
                num, loop, first, last, n = struct.unpack_from('<bbhhh', d, p)
                r['paths'].append(dict(number=num, looping=loop, first=first, last=last, points=n))
        elif cid == 0x34149:
            for k in range(size // 0x14):
                p = o + k * 0x14
                x, y = struct.unpack_from('<ff', d, p)
                path = struct.unpack_from('<b', d, p + 8)[0]
                nb = list(struct.unpack_from('<hhh', d, p + 0xA))
                r['points'].append(dict(x=round(x, 2), y=round(y, 2), path=path, neighbours=nb,
                                        distance=round(struct.unpack_from('<f', d, p + 0x10)[0], 2)))
        elif cid == 0x34132:
            for k in range(size // 0x20):
                p = o + k * 0x20
                ptype, flags = struct.unpack_from('<BB', d, p + 2)
                if flags & 2:  # (vertical: walls)
                    r['walls'] += 1
                    continue
                nv = 4 if flags & 0x10 else 3
                vx, vy = struct.unpack_from('<4h', d, p + 8), struct.unpack_from('<4h', d, p + 0x10)
                r['ground'].append([(vx[i] / 8, vy[i] / 8) for i in range(nv)])
        elif cid == 0x34003:
            a = (o + 0xF) & ~0xF  # (the eSolid 16-aligned after the chunk's 0x11 padding: its name at +0x10)
            m = re.match(rb'[\x20-\x7e]{3,}', d[a + 0x10:a + 0x50])
            if m:  # (the name is cut short at 0x1C bytes; the eSolid's NameHash +8 is the full name's, as SceneryInfo names it)
                solid_names[struct.unpack_from('<I', d, a + 8)[0]] = m.group().decode()
        elif cid == 0x80034100:
            sec = dict(infos=[], insts=[])
            for c2, o2, s2 in chunks(d, o, o + size):
                if c2 == 0x34102:
                    sec['infos'] = [struct.unpack_from('<I', d, o2 + k * 0x28)[0] for k in range(s2 // 0x28)]
                elif c2 == 0x34103:
                    a = (o2 + 8 + 3) & ~0xF  # (as the loader: &chunk[2].Size + 3, 16-aligned)
                    for k in range((s2 - (a - o2)) // 0x30):
                        p = a + k * 0x30
                        info, flags = struct.unpack_from('<hH', d, p + 0xC)
                        x, y, z = struct.unpack_from('<fff', d, p + 0x10)
                        rows = struct.unpack_from('<9h', d, p + 0x1C)
                        sec['insts'].append((info, flags, x, y, z, rows))
            sections.append(sec)
    for sec in sections:
        for info, flags, x, y, z, rows in sec['insts']:
            if not (0 <= info < len(sec['infos'])):
                continue
            name = solid_names.get(sec['infos'][info], '')
            if name.startswith('XS_TRACK_BARRIER'):
                fx, fy = rows[0] / 16384, rows[1] / 16384  # (the model's x axis in the world: along the wall)
                r['barriers'].append(dict(model=name, x=round(x, 2), y=round(y, 2), dx=round(fx, 3), dy=round(fy, 3)))
    return r


def lap_point(points, path_len, ratio):
    """The point on path 0 at ratio (0..1) of the lap distance."""
    p0 = [p for p in points if p['path'] == 0]
    if not p0 or path_len <= 0:
        return None
    want = (ratio % 1.0) * path_len
    for a, b in zip(p0, p0[1:] + p0[:1]):
        da, db = a['distance'], b['distance'] if b['distance'] > a['distance'] else path_len
        if da <= want <= db:
            t = 0 if db == da else (want - da) / (db - da)
            return dict(x=round(a['x'] + (b['x'] - a['x']) * t, 2), y=round(a['y'] + (b['y'] - a['y']) * t, 2))
    return dict(x=p0[0]['x'], y=p0[0]['y'])


def ratio_of(points, path_len, x, y):
    p0 = [p for p in points if p['path'] == 0]
    best = min(p0, key=lambda p: (p['x'] - x) ** 2 + (p['y'] - y) ** 2)
    return best['distance'] / path_len if path_len > 0 else 0


def race_layout(t, r):
    """What the race uses, as Race::FigureOutBoundaries does, for each direction."""
    by = {}
    for m in r['markers']:
        by.setdefault(m['name'], []).append(m)
    p0 = [p for p in r['points'] if p['path'] == 0]
    lap = max((p['distance'] for p in p0), default=0)
    if p0:  # (the closing leg back to the first point)
        lap += math.hypot(p0[-1]['x'] - p0[0]['x'], p0[-1]['y'] - p0[0]['y']) if not t['point_to_point'] else 0
    out = {}
    for direction, start_name, splits, finish_name in (('forward', 'ForwardStartLine', (1, 2, 3), 'ForwardFinishLine'),
                                                       ('backward', 'BackwardStartLine', (3, 2, 1), 'BackwardFinishLine')):
        s = by.get(start_name)
        if not s:
            continue
        start = dict(x=s[0]['x'], y=s[0]['y'])
        sr = ratio_of(r['points'], lap, start['x'], start['y'])
        sp = []
        for k, n in enumerate(splits):
            m = by.get(f'SplitTimeBoundary{n}')
            if m:
                sp.append(dict(n=k + 1, x=m[0]['x'], y=m[0]['y'], source=f'SplitTimeBoundary{n} marker'))
            elif k < 2:  # (the game's default: 33 / 66 % on from the start; a third only from a marker)
                q = lap_point(r['points'], lap, sr + (0.33 if k == 0 else 0.66) * (1 if direction == 'forward' else -1))
                if q:
                    sp.append(dict(n=k + 1, x=q['x'], y=q['y'], source=f'{33 if k == 0 else 66} % of the lap (no marker)'))
        if t['point_to_point']:
            f = by.get(finish_name) or by.get('FinishLine')
            finish = dict(x=f[0]['x'], y=f[0]['y'], source=f[0]['name']) if f else None
        else:
            finish = dict(start, source='the start line (a loop)')
        grid = sorted((m for m in by.get('ForwardStartingPosition' if direction == 'forward' else 'BackwardStartingPosition', [])),
                      key=lambda m: m['param'])
        out[direction] = dict(start=start, splits=sp, finish=finish, grid=[dict(x=m['x'], y=m['y'], place=m['param']) for m in grid])
    return out, lap


def custom_tracks():
    """Our added tracks (native/new_tracks.cpp kNew) and the track editor's saved changes (track_editor/*<N>.txt)."""
    src = open(os.path.join(ROOT, 'native', 'new_tracks.cpp')).read()
    out = []
    for m in re.finditer(r'\{(\d+), (\d+), "([^"]+)", \{([^}]*(?:\}[^}]*)*?)\}, (\d+)(, (?:true|false))?(, "([^"]+)")?[^{}\n]*\}', src):  # (rows grew: map calibration, loop, length, ... after the file)
        number, base, name = int(m.group(1)), int(m.group(2)), m.group(3)
        opened = [dict(x=float(a), y=float(b)) for a, b in re.findall(r'\{(-?[\d.]+)f, (-?[\d.]+)f\}', m.group(4))]
        e = dict(number=number, base=base, name=name, night=m.group(6) == ', true', opened=opened, placed=[], race=[], file=m.group(8))
        for kind, fname in (('placed', f'barriers{number}.txt'), ('race', f'race{number}.txt')):
            p = os.path.join(ROOT, 'track_editor', fname)
            if os.path.exists(p):
                for line in open(p):
                    q = line.split()
                    if not q or line.startswith('#'):
                        continue
                    if kind == 'placed' and q[0] == 'barrier':
                        e['placed'].append(dict(x0=float(q[1]), y0=float(q[2]), x1=float(q[3]), y1=float(q[4])))
                    elif kind == 'race' and q[0] in ('start', 'checkpoint', 'finish'):
                        e['race'].append(dict(kind=q[0], v=[float(v) for v in q[1:6]]))
        out.append(e)
    return out


def draw_location(loc, routes, out_png):
    from PIL import Image, ImageDraw
    xs = [x for r in routes for poly in r['ground'] for x, _ in poly]
    ys = [y for r in routes for poly in r['ground'] for _, y in poly]
    if not xs:
        return None
    pad = 40
    x0, x1, y0, y1 = min(xs) - pad, max(xs) + pad, min(ys) - pad, max(ys) + pad
    scale = 2400 / max(x1 - x0, y1 - y0)
    w, h = int((x1 - x0) * scale), int((y1 - y0) * scale)
    im = Image.new('RGBA', (w, h), (0, 0, 0, 0))
    dr = ImageDraw.Draw(im)
    for r in routes:
        for poly in r['ground']:
            dr.polygon([((x - x0) * scale, (y1 - y) * scale) for x, y in poly], fill=(150, 156, 168, 255))
    im.save(out_png)
    # world -> picture: px = (x - x0) * scale, py = (y1 - y) * scale (the game's y up the map)
    return dict(file=os.path.basename(out_png), x0=x0, y1=y1, scale=scale, width=w, height=h)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', default=os.path.join(ROOT, 'track_editor', 'maps'))
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    table = track_table()
    routes = {}
    for t in table:
        r = read_route(unpacked(t['number']))
        layout, lap = race_layout(t, r)
        p0 = [p for p in r['points'] if p['path'] == 0]
        routes[t['number']] = r
        t.update(layout=layout, lap_length=round(lap, 1), barriers=r['barriers'],
                 path=[[p['x'], p['y']] for p in p0],
                 branches=[[[p['x'], p['y']] for p in r['points'] if p['path'] == n['number']] for n in r['paths'] if n['number'] > 0],
                 markers=r['markers'])
        print(f"{t['number']} {t['name']:<24} {t['location']:<9} {'p2p ' if t['point_to_point'] else 'loop'} lap {lap:7.0f}: "
              f"{len(r['markers'])} markers, splits {[s['source'][:6] for s in layout.get('forward', {}).get('splits', [])]}, "
              f"{len(r['barriers'])} barrier pieces, {len(r['ground'])} ground polygons")
    locations = {}
    for loc in sorted({t['location'] for t in table}):
        rs = [routes[t['number']] for t in table if t['location'] == loc]
        locations[loc] = draw_location(loc, rs, os.path.join(a.out, f'{loc}.png'))
    custom = custom_tracks()
    for c in custom:
        base = next((t for t in table if t['number'] == c['base']), None)
        c['location'] = base['location'] if base else ''
        # (H111) a stitched track: its own route file (scripts/stitch_track.py), read as the game's are
        f = os.path.join(ROOT, 'track_editor', 'stitched', (c.get('file') or '').replace('.LZC', '.BUN'))
        if c.get('file') and os.path.exists(f):
            r = read_route(open(f, 'rb').read())
            own = dict(number=c['number'], same_as=c['number'], name=c['name'], point_to_point=False, location=c['location'])
            layout, lap = race_layout(own, r)
            p0 = [p for p in r['points'] if p['path'] == 0]
            own.update(layout=layout, lap_length=round(lap, 1), barriers=r['barriers'], markers=r['markers'],
                       path=[[p['x'], p['y']] for p in p0[:-1]], branches=[])
            c['own'] = own
            routes[c['number']] = r
            print(f"{c['number']} {c['name']:<24} stitched: lap {lap:7.0f}, {len(r['markers'])} markers, {len(r['barriers'])} barrier pieces")
    json.dump(dict(tracks=table, custom=custom, locations=locations), open(os.path.join(a.out, 'tracks.json'), 'w'), indent=0)
    print(f"{len(table)} tracks, {len(custom)} of ours, {len(locations)} locations -> {a.out}")


if __name__ == '__main__':
    main()
