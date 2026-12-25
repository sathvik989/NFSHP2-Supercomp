#!/usr/bin/env python3
"""Gran Turismo 4's shared sound effects (the lead 2026-12-13: "search gt4 for the transmission sounds ... the shifting
noise of a sequential dogbox"): sound/gt4se.inf (Spec II: sound_gt/sound/se.inf) names each effect - "GTSE", u32 1, u32 0,
u32 count, then count x (u32 name offset, u8 note, u8 program, u8 sequence flag, u8 bank) - and the banks are INST files
(PDTools InsHeader / JamHeader / JamProgChunk): bank 0 gt4sys.ins, 1 gt4race.ins, 2 gt4count.ins, 3 gt4race2.ins,
4 gt4shutter.ins. An INST file: EsHeader (+8 header size = where the sample body starts), at 0x20 the Jam header (u32
size, u32 body size, u32, "SShd", then six offsets from 0x20: programs, velocity, LFO, SE sequences, ?, SE programs); a
program list: s16 count - 1, s16 offsets[count]; a program: 8 bytes (count or 0xFF, volume, .., range min, range max) then
its splits, 16 bytes each (note min, note max, base note, fine tune, flags, u8 + u16: the sample's offset / 8 in the body
(NOT / 16 as PDTools' comment says: at x 8 every retail gt4race2 sample starts on its zero frame, at x 16 one of 20), three
s16, u8, the LFO); a program offset of -1: an effect with no sample (Spec II's shift_change, program 15 of gt4race2.ins); a sample: PS2 ADPCM frames (16 bytes: shift | filter << 4, flags: 1 end, 28 samples) to its end flag.

    gt4_se.py [--specii] list                 every effect: bank, program, its splits and sample lengths
    gt4_se.py [--specii] wav <name> <out.wav> [rate]   the effect's first split as a WAV
    gt4_se.py [--specii] all <folder>         every effect of the two race banks that has a sample, <bank>_<name>.wav
The rate is NOT in the file: taken as 48000 Hz x 2^((note - base note) / 12) - the SPU's pitch 0x1000 at the base note
(an ASSUMPTION, not read from GT4's code; a WAV's pitch may be off by a fixed ratio).
No game data is copied into git: the WAVs go where you say (exports/ or the scratchpad).
"""
import os
import struct
import sys
import wave

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import gt3_import as g3  # noqa: E402  (the shared paths: NFS_EXPORTS_DIR, else the workspace's)
EXPORTS = g3.EXPORTS
RETAIL = (os.path.join(os.environ.get('GT4_EXTRACTED') or os.path.join(EXPORTS, 'gt4/extracted'), 'sound'), 'gt4se.inf')
SPECII = (os.path.join(os.environ.get('GT4_SPECII_EXTRACTED') or os.path.join(EXPORTS, 'gt4_specii/extracted'), 'sound_gt/sound'), 'se.inf')
BANKS = ['gt4sys.ins', 'gt4race.ins', 'gt4count.ins', 'gt4race2.ins', 'gt4shutter.ins']
COEF = [(0, 0), (60, 0), (115, -52), (98, -55), (122, -60)]


def effects(root, inf):
    d = open(os.path.join(root, inf), 'rb').read()
    out = []
    for i in range(struct.unpack_from('<I', d, 12)[0]):
        off, note, prog, seq, bank = struct.unpack_from('<I4B', d, 16 + 8 * i)
        out.append((d[off:d.index(b'\0', off)].decode(), note, prog, seq, bank))
    return out


def programs(d, which=0):
    """which: 0 the programs, 5 the SE programs. [(program header bytes, [split bytes])]"""
    off = struct.unpack_from('<i', d, 0x30 + 4 * which)[0]
    if off < 0:
        return []
    base = 0x20 + off
    n = struct.unpack_from('<h', d, base)[0] + 1
    out = []
    for o in struct.unpack_from(f'<{n}h', d, base + 2):
        if o < 0:  # (no program: the effect has no sample)
            out.append(None)
            continue
        p = base + o
        head = d[p:p + 8]
        cnt = head[7] - head[6] + 1 if head[0] == 0xFF else (head[0] & 0xF) + 1
        out.append((head, [d[p + 8 + 16 * k:p + 24 + 16 * k] for k in range(cnt)]))
    return out


def sample(d, split):
    body = struct.unpack_from('<I', d, 8)[0]
    at = body + ((split[5] << 16) | struct.unpack_from('<H', split, 6)[0]) * 8
    end = at
    while end < len(d):
        end += 16
        if d[end - 15] in (1, 3):
            break
    return d[at:end]


def decode(adpcm):
    out, h1, h2 = [], 0, 0
    for at in range(0, len(adpcm), 16):
        shift, filt = adpcm[at] & 0xF, min(4, adpcm[at] >> 4)
        c1, c2 = COEF[filt]
        for k in range(28):
            b = adpcm[at + 2 + k // 2]
            nib = (b >> 4) if k & 1 else (b & 0xF)
            s = ((nib << 12) - (0x10000 if nib & 8 else 0)) >> shift
            s = max(-32768, min(32767, s + ((h1 * c1 + h2 * c2 + 32) >> 6)))
            out.append(s)
            h2, h1 = h1, s
    return out


def main():
    a = sys.argv[1:]
    root, inf = SPECII if '--specii' in a else RETAIL
    a = [x for x in a if x != '--specii']
    fx = effects(root, inf)
    files = {}

    def bank(b):
        if b not in files:
            files[b] = open(os.path.join(root, BANKS[b]), 'rb').read()
        return files[b]
    if not a or a[0] == 'list':
        for name, note, prog, seq, b in fx:
            d = bank(b)
            ps = programs(d, 5 if seq else 0)
            p = ps[prog] if prog < len(ps) else None
            if seq or not p:
                print(f'{name:22s} {BANKS[b]:15s} {"sequence" if seq else "program"} {prog}')
                continue
            print(f'{name:22s} {BANKS[b]:15s} program {prog:2d} note {note} head {p[0].hex()}: ' + '; '.join(
                f'notes {s[0]}-{s[1]} base {s[2]} [{s[3]:02x} {s[4]:02x}] {struct.unpack_from("<3h", s, 8)} {s[14]:02x} lfo {s[15]:02x} '
                f'{len(sample(d, s)) // 16 * 28} samples' for s in p[1]))
    elif a[0] == 'all':
        os.makedirs(a[1], exist_ok=True)
        for name, note, prog, seq, b in fx:
            if seq or b not in (1, 3):
                continue
            p = programs(bank(b), 0)[prog]
            if not p:
                print(f'{name}: no program (no sample)')
                continue
            pcm = decode(sample(bank(b), p[1][0]))
            rate = round(48000 * 2 ** ((note - p[1][0][2]) / 12))
            out = os.path.join(a[1], f'{BANKS[b][:-4]}_{name}.wav')
            with wave.open(out, 'wb') as w:
                w.setnchannels(1), w.setsampwidth(2), w.setframerate(rate)
                w.writeframes(struct.pack(f'<{len(pcm)}h', *pcm))
            peak = max(1, max(abs(v) for v in pcm))
            print(f'{name:22s} {len(pcm) / rate:6.2f} s at {rate} Hz, peak {peak}, flags of its last frame {sample(bank(b), p[1][0])[-15]}')
    elif a[0] == 'wav':
        name, note, prog, seq, b = next(f for f in fx if f[0] == a[1])
        d = bank(b)
        p = programs(d, 0)[prog]
        pcm = decode(sample(d, p[1][int(a[4]) if len(a) > 4 else 0]))
        with wave.open(a[2], 'wb') as w:
            w.setnchannels(1), w.setsampwidth(2), w.setframerate(int(a[3]) if len(a) > 3 else 22050)
            w.writeframes(struct.pack(f'<{len(pcm)}h', *pcm))
        print(f'{name}: {len(pcm)} samples -> {a[2]}')


if __name__ == '__main__':
    main()
