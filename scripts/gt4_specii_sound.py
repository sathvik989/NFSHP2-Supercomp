#!/usr/bin/env python3
"""Gran Turismo 4 Spec II's car sounds for our GT4 cars (the lead, 2026-12-13: "implementing the audio improvements
introduced by the Gran Turismo 4 Spec II mod for the GT4 cars. Just the audio of the cars").

Spec II (v1.10, an xdelta on the GT4 Online Public Beta; exports/gt4_specii/extracted, NATIVE_PORT.md 2026-12-13) keeps
GT4's ENGN bank format and changes: ENGINE.soundNum of many cars (new recordings: bank numbers 60000+), 42 of the old
engine banks, and the exhaust - carsound/exh0..3/<soundNum> (the muffler grade; one set for turbo and non-turbo: its boot
code renames the program's normal0..3 / turbo0..3 folder names to exh0..3).

    gt4_specii_sound.py            the table: each of our cars with a GT4 model, its bank before / in Spec II, what differs
    gt4_specii_sound.py --rows     native/roster/specii_sound_rows.inc (the game's table)
    gt4_specii_sound.py --wav <file>...   the level of the engine's own output (NFS_GT3_SOUND_WAV: raw 48 kHz stereo
                                   s16): seconds, RMS and peak in dB below full scale, the samples at the rails, the
                                   loudest second

No game data is copied: the game reads the banks from the extracted volume.
"""
import hashlib
import os
import re
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import gt4_specdb as sdb  # noqa: E402

ROOT = os.path.dirname(HERE)
ROSTER = os.environ.get('NFS_ROSTER_DIR') or os.path.join(ROOT, 'native/roster')  # (the setup's made tables: NFS_ROSTER_DIR)
EXPORTS = os.environ.get('NFS_EXPORTS_DIR') or os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))), 'other_game_sources/exports')
RETAIL = os.environ.get('GT4_EXTRACTED') or os.path.join(EXPORTS, 'gt4/extracted')
SPECII = os.environ.get('GT4_SPECII_EXTRACTED') or os.path.join(EXPORTS, 'gt4_specii/extracted')
DB = {'retail': os.path.join(RETAIL, 'specdb/GT4_US2560'), 'specii': os.path.join(SPECII, 'specdb/GT4_PREMIUM_US2560')}


def cars():
    """[(type, export id, GT4 label, name, exhaust folder now)]: the sound rows (gt3_engine.cpp kSoundCars) of the cars with
    a GT4 model - the GT4 imports (exports/<code>/import.txt names the label) and the GT3 roster cars on a GT4 body
    (gt3_body.cpp kGt4Bodies: the label in its comment)"""
    rows = {}
    for f in ('native/gt3_engine.cpp', os.path.join(ROSTER, 'gt3_engine_rows.inc')):
        for m in re.finditer(r'^\s*\{(\d+), "(\w+)", "(\d+)", "([^"]+)"(?:, "(\w+)")?\}', open(os.path.join(ROOT, f)).read(), re.M):
            rows[int(m.group(1))] = (m.group(2), m.group(3), m.group(4), m.group(5) or 'normal0')
    label = {}
    for m in re.finditer(r'^\s*\{(\d+), "(\w+)", [^}]*\},\s*//.*?GT4 (\w+) for', open(os.path.join(ROOT, 'native/gt3_body.cpp')).read(), re.M):
        label[int(m.group(1))] = m.group(3)
    twin = {130: 82, 136: 109}  # (the twins: their comment has no label)
    out = []
    for t, (code, bank, name, exh) in sorted(rows.items()):
        lab = label.get(t) or label.get(twin.get(t))
        if not lab:
            imp = os.path.join(EXPORTS, code, 'import.txt')
            m = os.path.exists(imp) and re.search(r'GT4 (\w+) \(', open(imp).readline())
            lab = m.group(1) if m else None
        if lab:
            out.append((t, code, lab, name, bank, exh))
    return out


def sound_num(which, label):
    idi, dbt = sdb.Idi(os.path.join(DB[which], 'ENGINE.idi')), sdb.Dbt(os.path.join(DB[which], 'ENGINE.dbt'))
    ids = dict(idi.labels())
    key = f'en_{label}_a'
    if key not in ids:
        return None
    return struct.unpack_from('<H', dbt.row(dbt.index_of(ids[key])), 24)[0]


def md5(p):
    return hashlib.md5(open(p, 'rb').read()).hexdigest() if os.path.exists(p) else None


def table():
    out = []
    for t, code, lab, name, bank, exh in cars():
        a, b = sound_num('retail', lab), sound_num('specii', lab)
        grade = exh[-1]
        new = dict(engine=os.path.join(SPECII, 'carsound/engine', f'{b:05d}') if b is not None else None,
                   exhaust=os.path.join(SPECII, f'carsound/exh{grade}', f'{b:05d}') if b is not None else None)
        own = os.path.join(EXPORTS, code, 'raw/sound')
        old = dict(engine=os.path.join(own, 'engine', bank), exhaust=os.path.join(own, exh, bank))
        out.append(dict(type=t, code=code, label=lab, name=name, bank=bank, exh=exh, retail=a, specii=b, new=new, old=old,
                        engine_same=md5(new['engine']) == md5(old['engine']) if new['engine'] else None,
                        exhaust_same=md5(new['exhaust']) == md5(old['exhaust']) if new['exhaust'] else None))
    return out


def wav_levels(path):
    import array
    import math
    a = array.array('h')
    with open(path, 'rb') as f:
        data = f.read()
    a.frombytes(data[:len(data) // 4 * 4])
    if sys.byteorder == 'big':
        a.byteswap()
    if not a:
        return f'{os.path.basename(path)}: empty'
    db = lambda v: 20 * math.log10(max(v, 1e-9) / 32768.0)  # noqa: E731
    step, total, sec, peak, rails = 96000, 0, [], 0, 0  # (a second: 48000 frames x 2 channels)
    for i in range(0, len(a), step):
        part = a[i:i + step]
        sq = sum(v * v for v in part)
        total += sq
        if len(part) == step:
            sec.append(math.sqrt(sq / step))
        peak = max(peak, max(part), -min(part))
        rails += sum(1 for v in part if v >= 32767 or v <= -32768)
    rms = math.sqrt(total / len(a))
    return (f'{os.path.basename(path):28s} {len(a) / 96000:6.1f} s  RMS {db(rms):6.1f} dB  '
            f'loudest second {db(max(sec or [rms])):6.1f} dB  peak {db(peak):6.1f} dB  at the rails {rails}')


if __name__ == '__main__':
    if '--wav' in sys.argv:  # (before the table: that opens both SpecDBs per car)
        for f in sys.argv[sys.argv.index('--wav') + 1:]:
            print(wav_levels(f))
        sys.exit(0)
    rows = table()
    if '--rows' in sys.argv:
        path = os.path.join(ROSTER, 'specii_sound_rows.inc')
        with open(path, 'w') as f:
            f.write('// generated by scripts/gt4_specii_sound.py --rows: Gran Turismo 4 Spec II\'s bank of each car with a GT4 model\n'
                    '// {type, ENGINE.soundNum in Spec II, the muffler grade (carsound/exh<n>)}; do not edit by hand\n')
            for r in rows:
                if r['type'] != 68 and r['specii'] is not None and os.path.exists(r['new']['engine']) and os.path.exists(r['new']['exhaust']):
                    f.write(f'    {{{r["type"]}, "{r["specii"]:05d}", {r["exh"][-1]}}},  // {r["name"]} ({r["label"]}): was {r["bank"]} {r["exh"]}\n')
        print('wrote', path)
    for r in rows:
        print(f'{r["type"]:4d} {r["code"]:9s} {r["label"]:24s} ours {r["bank"]} {r["exh"]:7s} retail {r["retail"]} specii {r["specii"]}  '
              f'engine {"same" if r["engine_same"] else "DIFFERENT"}  exhaust {"same" if r["exhaust_same"] else "DIFFERENT"}'
              f'{"" if r["new"]["engine"] and os.path.exists(r["new"]["engine"]) and os.path.exists(r["new"]["exhaust"]) else "  (FILES MISSING)"}')
