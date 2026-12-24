#!/usr/bin/env python3
"""Ford Street Racing's engine banks (H160): SOUND's <bank>.msb (SPU ADPCM), .msh (per sample 16 bytes from 0x10: size, offset .. see read()), .nps (names, 64 bytes each).

  fsr_sound.py <folder of the bank> <bank> <out folder>    each loop as a WAV, and rev.wav: a run up the revs and back, blended by ENGSND.DAT's GT90 rules

ENGSND.DAT, per sample: edit points (fade in from a to b, full to c, out at d, as a share of the rev range; loud from b), rate factors at two rpms (played
at 22050 x the factor, linear between), a top volume."""
import os
import struct
import sys
import wave

import numpy as np

# name: edit points, rate factors, at rpms, volume (ENGSND.DAT, :NAME GT90)
GT90 = {
    'HIGH_LOADED': ((0.42, 0.76, 1.00, 1.00), (0.40, 0.68), (4000, 8008), 1.00),
    'HIGH_UNLOADED': ((0.42, 0.76, 1.00, 1.00), (0.40, 0.68), (4000, 8004), 0.81),
    'LOW_LOADED': ((0.14, 0.29, 0.42, 0.76), (0.70, 1.01), (2200, 6000), 0.91),
    'LOW_UNLOADED': ((0.14, 0.29, 0.42, 0.76), (0.70, 1.01), (2200, 6000), 0.67),
    'TICKOVER': ((0.0, 0.0, 0.14, 0.29), (1.0, 1.0), (2501, 2501), 0.68),
}
TOP = 8008.0


def adpcm(b):
    k = ((0, 0), (60, 0), (115, -52), (98, -55), (122, -60))
    out, p, q = [], 0, 0
    for o in range(0, len(b) - 15, 16):
        shift, f = b[o] & 15, k[min(b[o] >> 4, 4)]
        for x in b[o + 2:o + 16]:
            for n in (x & 15, x >> 4):
                v = ((n - 16 if n > 7 else n) << 12) >> shift
                v = max(-32768, min(32767, v + (p * f[0] + q * f[1] + 32) // 64))
                out.append(v)
                p, q = v, p
    return np.array(out, np.int16)


def read(folder, bank):
    files = {f.lower(): os.path.join(folder, f) for f in os.listdir(folder)}
    msb, msh, nps = (open(files[f'{bank.lower()}.{e}'], 'rb').read() for e in ('msb', 'msh', 'nps'))
    count = struct.unpack_from('<I', msh, 8)[0]
    starts = [struct.unpack_from('<I', msh, 0x14 + 16 * i)[0] for i in range(count)] + [len(msb)]
    out = {}
    for i in range(count):
        name = nps[4 + 64 * i:68 + 64 * i].split(b'\0')[0].decode().replace('ENGINE_SAMPLE_TYPE_', '')
        out[name] = (adpcm(msb[starts[i]:starts[i + 1]]), struct.unpack_from('<I', msh, 0x18 + 16 * i)[0])
    return out


def loop_at(x, pos, step, taps=32):
    """a loop (-1..1 or s16) at the fractional positions `pos`, `step` source samples an output sample: the game's resampler (native/carsound/mixer.cpp: a Kaiser
    windowed sinc, beta 9, band-limited when the loop is pitched above the output's rate)"""
    x, out = np.asarray(x, np.float64), np.zeros(len(pos))
    step = np.broadcast_to(step, len(pos))
    for a in range(0, len(pos), 20000):
        p, cut = pos[a:a + 20000], np.minimum(1.0, 1.0 / step[a:a + 20000])[:, None]
        half = int(np.ceil(taps / 2 / cut.min()))
        base = np.floor(p).astype(int)
        k = np.arange(-half + 1, half + 1)
        u = (k[None, :] - (p - base)[:, None]) * cut
        r = np.clip(1 - (u / (taps / 2)) ** 2, 0, 1)
        out[a:a + 20000] = (x[(base[:, None] + k) % len(x)] * np.sinc(u) * np.where(r > 0, np.i0(9.0 * np.sqrt(r)), 0)).sum(1) * cut[:, 0] / np.i0(9.0)
    return out


def save(path, x, rate):
    with wave.open(path, 'wb') as w:
        w.setnchannels(1), w.setsampwidth(2), w.setframerate(rate)
        w.writeframes(np.clip(x, -32768, 32767).astype('<i2').tobytes())


def rev(samples, rules, rate=44100, higher=1.0):  # higher: the loops' pitch at the top of the revs, idle kept
    t = np.arange(0, 12, 1 / rate)
    rpm = np.interp(t, (0, 1.5, 6.5, 7, 10.5, 12), (1000, 1000, TOP, TOP, 1000, 1000))
    load = np.interp(t, (0, 1.4, 1.6, 6.9, 7.1, 12), (0, 0, 1, 1, 0, 0))
    mix = np.zeros(len(t))
    for name, (edit, factor, at, volume) in rules.items():
        x, hz = samples[name]
        step = hz / rate * (factor[0] if at[0] == at[1] else factor[0] + (factor[1] - factor[0]) * (rpm - at[0]) / (at[1] - at[0]))
        step = step * (1 + (higher - 1) * np.clip((rpm - 1000) / (TOP - 1000), 0, 1))
        pos = np.cumsum(np.broadcast_to(step, t.shape)) % len(x)
        s = rpm / TOP
        a, b, c, d = edit
        gain = np.clip((s - a) / (b - a), 0, 1) if b > a else np.ones(len(t))
        gain = gain * (np.clip((d - s) / (d - c), 0, 1) if d > c else 1)
        side = load if name.endswith('_LOADED') else 1 - load if name.endswith('_UNLOADED') else 1
        mix += loop_at(x, pos, step) * np.sqrt(gain * side) * volume
    return mix * 0.6


def game_file(path, samples, rules, redline, higher):
    """what native/gt3_engine.cpp plays: "FSR1", u32 loops; each i32 side (0 always, 1 on the throttle, 2 off it), f32 x 4 fade points (rpm), f32 x 4 rpm a, Hz at a,
    rpm b, Hz at b, f32 volume, u32 samples, s16 samples; then f32 the pitch's rise at the redline, f32 the rpm it starts at, f32 the redline"""
    k = redline / TOP
    with open(path, 'wb') as f:
        f.write(b'FSR1' + struct.pack('<I', len(rules)))
        for name, (edit, factor, at, volume) in rules.items():
            x, hz = samples[name]
            side = 1 if name.endswith('_LOADED') else 2 if name.endswith('_UNLOADED') else 0
            f.write(struct.pack('<i4f4ffI', side, *(e * redline for e in edit), at[0] * k, hz * factor[0], at[1] * k, hz * factor[1], volume, len(x)) + x.astype('<i2').tobytes())
        f.write(struct.pack('<3f', higher, 1000 * k, redline))


def main():
    folder, bank, out = sys.argv[1:4]
    samples = read(folder, bank)
    os.makedirs(out, exist_ok=True)
    for n, (x, hz) in samples.items():
        save(f'{out}/{bank}_{n}.wav', x, hz)
        f = np.abs(np.fft.rfft(x * np.hanning(len(x))))
        top = np.argsort(f[:int(600 * len(x) / hz)])[::-1][:4] * hz / len(x)
        print(f'{n}: {len(x) / hz:.2f} s at {hz} Hz, loudness {np.sqrt(np.mean(x.astype(float) ** 2)):.0f}, seam {abs(int(x[0]) - int(x[-1]))}, strongest {np.round(top)} Hz')
    if all(n in samples for n in GT90):
        game_file(os.path.join(folder, 'engine.fsr'), samples, GT90, 8200.0, 1.75)  # (the lead: 8,200 rpm; "75 baby")
        save(f'{out}/rev.wav', rev(samples, GT90), 44100)
        for h in (1.25, 1.5, 1.69, 1.75):
            save(f'{out}/rev_{round((h - 1) * 100)}_higher.wav', rev(samples, GT90, higher=h), 44100)


if __name__ == '__main__':
    main()
