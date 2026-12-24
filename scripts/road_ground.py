#!/usr/bin/env python3
"""M-WC (the lead 2026-12-10, Parkland Curve: roads on his lap with no collision, traffic / AI off their road): the
collision of roads a route file MODELS but never drives, made OFFLINE from the file's own scenery - what
native/road_collision.inc makes at the race's start, but from every section of the file instead of only those loaded at
that moment (a road far from the start line got nothing).

From the route file (track_maps.unpacked): every scenery instance (sections 0x80034100: infos 0x28 - the model's name hash
at +0 -, instances 0x30 - the info at +0xC, ExcludeFlags +0xE (0x200: already in world space), Position +0x10, rows of
s16 / 2^14 at +0x1C) of a road piece (RD_*, RDDRT*), terrain piece (TRN_*) or wall (XW*) within `reach` of a road point;
its solid decoded (nfs_models.decode_solid: LOD 0, the strips' triangles); each strip classified by its texture's name
(TEX<n>TRACK / TEX<n>LOCATION packs, by hash) as road_collision.inc does:
  - a road piece's texture that is not a plant -> ROAD ground (TerrainType 1; DIRT in the name or an RDDRT piece: 3);
  - SIDEWALK / CURB -> SIDEWALK (12); GRASS on a road / terrain piece -> GRASS_SHOULDER (22); W_ / BUSH / LEAVES / MULCH
    and everything else on a terrain piece: nothing (terrain is the hills: not ground the car should find here);
  - a GUARDRAIL texture -> a SOLID_WALL (17) along the triangle's long edge, its height.
Terrain pieces' other strips (mulch, dirt banks, bushes: the hills) -> DIRT (2) / GRASS (6) only within
corridor_width of the corridor (the drawn lap where no road is under it). Ground triangles not steep (|n.z| >= 0.6 |n|) and only where the file has no ground within 3 of their height. Returns
(ground [(type, verts3)], walls [((x0, y0), (x1, y1), zlo, zhi)], road triangles for the AI [((x, y, z) x 3)]).
"""
import math
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(__file__))
import nfs_models  # noqa: E402
import nfs_textures as nt  # noqa: E402
import stitch_track as st  # noqa: E402
import track_maps as tm  # noqa: E402


def texture_names(route):
    """hash -> name for the route's track and location texture packs"""
    out = {}
    for kind in ('TRACK', 'LOCATION'):
        path = os.path.join(tm.DISC, 'TRACKS', f'TEX{route}{kind}.BIN')
        if not os.path.exists(path):
            continue
        d = open(path, 'rb').read()
        for _depth, off, cid, size in nt.walk(d):
            if cid != 0xB0300001:
                continue
            kids = [(o, c, s) for depth, o, c, s in nt.walk(d, off + 8, off + 8 + size, 1) if depth == 1]
            if len(kids) < 2:
                continue
            table = kids[1]
            for i in range(table[2] // 0xA4):
                e = table[0] + 8 + i * 0xA4
                name = d[e + 8:e + 0x20].split(b'\0')[0].decode('latin-1')
                out[struct.unpack_from('<I', d, e + 0x20)[0]] = name
    return out


def build(route, points, reach=450.0, base_grid=None, corridor=(), corridor_width=14.0):
    d = tm.unpacked(route)
    texnames = texture_names(route)
    wanted = ('RD_', 'RDDRT', 'TRN_', 'XW')
    # the solids by name hash (only the kinds wanted), decoded once
    by_hash = {}
    names = st.solid_names(d)
    want_hashes = {h for h, (n, _a) in names.items() if n.startswith(wanted)}
    for s in nfs_models.solids(d):
        if nfs_models.SOLID_HDR not in s:
            continue
        h = nfs_models.aligned(s[nfs_models.SOLID_HDR][0])
        hsh = struct.unpack_from('<I', d, h + 8)[0]
        if hsh in want_hashes and hsh not in by_hash:
            try:
                by_hash[hsh] = nfs_models.decode_solid(d, s)
            except Exception:  # (a solid the decoder does not take: left out)
                pass
    cgrid = {}
    for q in corridor:
        cgrid.setdefault((int(q[0] // 32), int(q[1] // 32)), []).append(q)

    def in_corridor(x, y):
        return any(math.dist((x, y), q[:2]) <= corridor_width for i in (-1, 0, 1) for j in (-1, 0, 1)
                   for q in cgrid.get((int(x // 32) + i, int(y // 32) + j), ()))
    ground, walls, road_tris, terrain_tris = [], [], [], []
    seen = set()
    pieces = 0
    for cid, o, sz in st.top(d):
        if cid != 0x80034100:
            continue
        sec = st.section(d, o, sz)
        for inst in sec.get('insts', []):
            info = sec['infos'][struct.unpack_from('<h', inst, 0xC)[0]]
            hsh = struct.unpack_from('<I', info, 0)[0]
            model = by_hash.get(hsh)
            if model is None:
                continue
            pos = st.inst_pos(inst)
            world_space = struct.unpack_from('<H', inst, 0xE)[0] & 0x200
            if not world_space and min(math.dist(pos[:2], p) for p in points + list(corridor[::8])) > reach + 200:
                continue
            key = (hsh, round(pos[0], 1), round(pos[1], 1), round(pos[2], 1))
            if key in seen:
                continue
            seen.add(key)
            rows = [[1, 0, 0], [0, 1, 0], [0, 0, 1]] if world_space else st.inst_rows(inst)
            p0 = (0.0, 0.0, 0.0) if world_space else pos
            name = model['name']
            is_road_model, is_path_model, is_wall_model = name.startswith(('RD_', 'RDDRT')), name.startswith('TRN_'), name.startswith('XW')
            pieces += 1
            for strip in model['strips']:
                tex = texnames.get(strip.get('texture'), '') if strip.get('texture') is not None else ''
                plant = tex.startswith('W_') or any(k in tex for k in ('BUSH', 'LEAVES', 'MULCH'))
                grass = 'GRASS' in tex and (is_road_model or is_path_model)
                if is_wall_model:  # (guardrails by texture; railings by name: XW_1WALLRAIL / XW_1WALLBRIDGE - the runtime's rails)
                    kind = 'rail' if ('GUARDRAIL' in tex or 'RAIL' in name or 'BRIDGE' in name) else None
                elif grass:
                    kind = 22
                elif is_road_model and tex and not plant:
                    kind = 3 if ('DIRT' in tex or name.startswith('RDDRT')) else 1
                elif tex in ('SIDEWALK', 'CURB'):
                    kind = 12
                else:
                    kind = None
                corridor_only = False
                if kind is None and (is_path_model or is_road_model) and corridor:
                    # (the drawn lap over the hills between two roads: the terrain under it as DIRT (2) / GRASS (6) ground)
                    kind, corridor_only = (2 if any(k in tex for k in ('MULCH', 'DIRT', 'MUD')) else 6), True
                if kind is None:
                    continue
                P = strip['pos']

                def world(v):
                    return (v[0] * rows[0][0] + v[1] * rows[1][0] + v[2] * rows[2][0] + p0[0],
                            v[0] * rows[0][1] + v[1] * rows[1][1] + v[2] * rows[2][1] + p0[1],
                            v[0] * rows[0][2] + v[1] * rows[1][2] + v[2] * rows[2][2] + p0[2])
                for a, b, c in strip['tris']:
                    A, B, C = world(P[a]), world(P[b]), world(P[c])
                    mid = ((A[0] + B[0] + C[0]) / 3, (A[1] + B[1] + C[1]) / 3, (A[2] + B[2] + C[2]) / 3)
                    if corridor_only:
                        if not in_corridor(mid[0], mid[1]):
                            continue
                    elif min(math.dist(mid[:2], p) for p in points) > reach:
                        continue
                    if kind == 'rail':
                        es = sorted(((math.dist(A[:2], B[:2]), A, B), (math.dist(B[:2], C[:2]), B, C), (math.dist(A[:2], C[:2]), A, C)), key=lambda t: -t[0])
                        if es[0][0] < 0.5:
                            continue
                        zl, zh = min(A[2], B[2], C[2]), max(A[2], B[2], C[2])
                        walls.append((es[0][1][:2], es[0][2][:2], zl, zh))
                        continue
                    ux, uy, uz = B[0] - A[0], B[1] - A[1], B[2] - A[2]
                    vx, vy, vz = C[0] - A[0], C[1] - A[1], C[2] - A[2]
                    nx, ny, nz = uy * vz - uz * vy, uz * vx - ux * vz, ux * vy - uy * vx
                    L = math.sqrt(nx * nx + ny * ny + nz * nz)
                    if L < 1e-4 or abs(nz) < 0.6 * L:
                        continue
                    if kind in (1, 3):
                        road_tris.append((A, B, C))
                    elif corridor_only:
                        terrain_tris.append((A, B, C))
                    if base_grid is not None and base_grid.ground_at(mid[0], mid[1], mid[2], 3.0) is not None:
                        continue
                    if nz < 0:
                        B, C = C, B
                    ground.append((kind, (A, B, C)))
    return ground, walls, road_tris, terrain_tris, pieces
