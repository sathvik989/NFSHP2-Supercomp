"""The Ford GT90's wheel built anew (H160, the lead 2026-12-16: "Why do the wheels look like they are a photograph? And why is it not a perfect circle for
the rims?"): Ford Street Racing's is a 128 x 128 picture on flat 12-sided discs. Here the same wheel as geometry, its sizes measured off that picture: a round
lip and dish, the blue face with its three oval holes open (the brake shows), the three-bladed spinner and the hub cap, whose Ford script is the picture's own.

build(picture) -> (positions, normals, uvs, triangles, atlas): metres as FSR's wheel (the axle at 0, the outer face toward -x), one 512 x 512 atlas."""
import numpy as np
from PIL import Image, ImageDraw

SEG = 60
METAL, BLUE, DARK = (128, 127, 131), (52, 48, 124), (20, 20, 22)


def atlas(picture):
    im = Image.new('RGB', (1024, 1024), METAL)
    d = ImageDraw.Draw(im)
    d.rectangle((0, 0, 639, 639), fill=BLUE)  # the face: 0.40 m square, its middle at 320
    px = 640 / 0.40
    for i in range(36):  # the rivets round it
        a = 2 * np.pi * i / 36
        x, y = 320 + 0.178 * px * np.cos(a), 320 + 0.178 * px * np.sin(a)
        d.ellipse((x - 5, y - 5, x + 5, y + 5), fill=(30, 28, 70))
        d.ellipse((x - 4, y - 5, x + 3, y + 2), fill=(84, 80, 160))
    cap = Image.fromarray(picture[..., :3]).crop((75, 78, 124, 127)).resize((320, 320), Image.LANCZOS)
    grey = np.asarray(cap.convert('L')).astype(float)
    grey = np.clip((grey - 120) * 0.9 + 165, 70, 225).astype('u1')
    im.paste(Image.fromarray(grey).convert('RGB'), (660, 10))
    d.rectangle((660, 400, 1023, 620), fill=DARK)
    d.rectangle((660, 630, 1023, 720), fill=(26, 26, 27))
    return im.resize((512, 512), Image.LANCZOS)


class Mesh:
    def __init__(self):
        self.p, self.n, self.u, self.t = [], [], [], []

    def grid(self, p, n, uv):  # rows x columns
        base, (r, c) = len(self.p), p.shape[:2]
        self.p += p.reshape(-1, 3).tolist()
        self.n += n.reshape(-1, 3).tolist()
        self.u += uv.reshape(-1, 2).tolist()
        for i in range(r - 1):
            for j in range(c - 1):
                a, b = base + i * c + j, base + (i + 1) * c + j
                self.t += [(a, b, a + 1), (a + 1, b, b + 1)]

    def done(self):
        p, n, u, t = np.array(self.p), np.array(self.n), np.array(self.u), np.array(self.t)
        n = n / np.maximum(np.linalg.norm(n, axis=1, keepdims=True), 1e-9)
        g = np.cross(p[t[:, 1]] - p[t[:, 0]], p[t[:, 2]] - p[t[:, 0]])
        turn = (g * n[t].mean(1)).sum(1) < 0
        t[turn] = t[turn][:, [0, 2, 1]]
        t = t[np.linalg.norm(g, axis=1) > 1e-10]
        return p * [-1, 1, 1], n * [-1, 1, 1], u, t[:, [0, 2, 1]]


FACE = ((0.0, 0.048), (0.07, 0.046), (0.13, 0.040), (0.180, 0.030), (0.190, 0.024))


def face_x(r):
    return np.interp(r, [a for a, _ in FACE], [b for _, b in FACE])


def build(picture):
    m, a = Mesh(), np.linspace(0, 2 * np.pi, SEG + 1)

    def ring(profile, uv):
        prof = np.array(profile)
        d = np.gradient(prof, axis=0)
        p = np.stack([np.broadcast_to(prof[:, 1:2], (len(prof), len(a))), prof[:, :1] * np.cos(a), prof[:, :1] * np.sin(a)], -1)
        n = np.stack([np.broadcast_to(d[:, :1], (len(prof), len(a))), -d[:, 1:2] * np.cos(a), -d[:, 1:2] * np.sin(a)], -1)
        m.grid(p, n, np.broadcast_to(np.array(uv), p.shape[:2] + (2,)))
    metal, dark = (0.8, 0.8), (0.8, 0.5)
    # from the lip's back over its round edge and down the dish to the blue face; d of the profile turned a quarter is the normal: toward the outside
    ring([(0.281, 0.050), (0.281, 0.066), (0.279, 0.072), (0.275, 0.076), (0.270, 0.0765), (0.266, 0.074), (0.263, 0.068)][::-1], metal)
    ring([(0.263, 0.068), (0.260, 0.050), (0.254, 0.030), (0.244, 0.016), (0.232, 0.010)][::-1], metal)
    ring([(0.232, 0.010), (0.229, 0.016), (0.224, 0.0185), (0.208, 0.0185), (0.203, 0.016), (0.200, 0.010), (0.192, 0.010)][::-1], metal)
    ring([(0.192, 0.010), (0.1915, 0.020), (0.190, 0.024), (0.187, 0.0262)][::-1], (0.02, 0.02))
    ring([(0.281, 0.068), (0.2825, 0.0755), (0.286, 0.0785), (0.297, 0.0785), (0.303, 0.074), (0.306, 0.062)][::-1], (0.8, 0.66))  # rubber: NFS's tyre has a coarse inner edge, its corners cut into the lip
    ring([(0.268, -0.10), (0.262, 0.0), (0.258, 0.04)], dark)  # the barrel behind, for what the holes show of it
    face_uv = lambda y, z: np.stack([(320 + y * 1600) / 1024, (320 + z * 1600) / 1024], -1)
    th = np.linspace(0, 2 * np.pi, 41)
    for k in range(3):  # a third of the face each: from its hole's edge out to the third's own edge
        mid = 2 * np.pi * k / 3
        oy, oz = 0.027 * np.cos(th), 0.068 * np.sin(th)
        oy = oy + 0.126 - 2.6 * oz ** 2  # (the hole bends round the axle)
        edge = []
        for c, s in zip(np.cos(th), np.sin(th)):  # the ray from the hole's middle to the sector's border
            q = np.linspace(0.02, 0.35, 1200)
            y, z = 0.126 + q * c * 0.5, q * s
            r = np.hypot(y, z)
            out = (r > 0.187) | (r < 0.055) | (np.abs(np.arctan2(z, y)) > np.pi / 3)
            i = int(np.argmax(out))
            edge.append((y[i], z[i]))
        edge = np.array(edge)
        # the border's exact corners, so that the thirds meet
        for cy, cz in ((0.187 * 0.5, 0.187 * 0.8660254), (0.055 * 0.5, 0.055 * 0.8660254), (0.187 * 0.5, -0.187 * 0.8660254), (0.055 * 0.5, -0.055 * 0.8660254)):
            edge[int(np.argmin(np.hypot(edge[:, 0] - cy, edge[:, 1] - cz)))] = cy, cz
        edge[-1] = edge[0]
        rows = np.array([0, 0.04, 0.12, 0.4, 0.7, 1.0])[:, None]
        y, z = oy + (edge[:, 0] - oy) * rows, oz + (edge[:, 1] - oz) * rows
        r = np.hypot(y, z)
        x = face_x(r) - np.where(rows < 0.01, 0.004, np.where(rows < 0.05, 0.001, 0))  # (the hole's edge rounded in)
        cm, sm = np.cos(mid), np.sin(mid)
        yy, zz = y * cm - z * sm, y * sm + z * cm
        slope = (face_x(r + 0.002) - face_x(r - 0.002)) / 0.004
        m.grid(np.stack([x, yy, zz], -1), np.stack([np.ones_like(r), -slope * yy / r, -slope * zz / r], -1), face_uv(yy, zz))
        wx = np.stack([x[0], x[0] - 0.022])  # the hole's wall
        ty, tz = np.gradient(yy[0]), np.gradient(zz[0])
        ny, nz = tz, -ty
        inward = np.sign((yy[0].mean() - yy[0]) * ny + (zz[0].mean() - zz[0]) * nz)
        m.grid(np.stack([wx, np.stack([yy[0]] * 2), np.stack([zz[0]] * 2)], -1), np.stack([np.zeros((2, 41)), np.stack([ny * inward] * 2), np.stack([nz * inward] * 2)], -1),
               np.broadcast_to(np.array((0.02, 0.02)), (2, 41, 2)))
        # a spinner blade, half way between two holes
        b = mid + np.pi / 3
        rs = np.array([0.040, 0.060, 0.110, 0.134, 0.142])
        half, top = np.array([0.0155, 0.015, 0.0125, 0.0115, 0.007]), np.array([0.073, 0.071, 0.064, 0.059, 0.050])
        prof = [(-1.0, -1), (-1.0, -0.004), (-0.72, 0), (-0.5, 0), (-0.42, -0.0035), (0.42, -0.0035), (0.5, 0), (0.72, 0), (1.0, -0.004), (1.0, -1)]
        pts = np.array([[(0.034 if h == -1 else t + h, rad, w * hw) for w, h in prof] for rad, hw, t in zip(rs, half, top)])
        for j in range(len(prof) - 1):  # each strip of it flat-shaded
            q = pts[:, j:j + 2]
            nn = np.cross(q[1, 0] - q[0, 0], q[0, 1] - q[0, 0])
            nn = nn * (1 if nn[0] > 1e-6 else -1 if nn[0] < -1e-6 else np.sign(nn[2]) * np.sign(prof[j][0]))
            c, s = np.cos(b), np.sin(b)
            w = np.stack([q[..., 0], q[..., 1] * c - q[..., 2] * s, q[..., 1] * s + q[..., 2] * c], -1)
            nw = np.broadcast_to([nn[0], nn[1] * c - nn[2] * s, nn[1] * s + nn[2] * c], w.shape)
            m.grid(w, nw, np.broadcast_to(np.array(metal), w.shape[:2] + (2,)))
    # the hub cap: a dome, the picture on it
    rr = np.array([0.0, 0.015, 0.03, 0.042, 0.050, 0.055, 0.058, 0.058])
    x = np.array([0.087, 0.0863, 0.084, 0.0805, 0.0765, 0.072, 0.066, 0.040])
    c2 = np.linspace(0, 2 * np.pi, 37)
    p = np.stack([np.broadcast_to(x[:, None], (8, 37)), rr[:, None] * np.cos(c2), rr[:, None] * np.sin(c2)], -1)
    d1, d2 = np.gradient(rr), np.gradient(x)
    n = np.stack([np.broadcast_to(d1[:, None], (8, 37)), -d2[:, None] * np.cos(c2), -d2[:, None] * np.sin(c2)], -1)
    s = np.minimum(rr, 0.0575) / 0.058 * 152
    uv = np.stack([(820 + s[:, None] * np.sin(c2)) / 1024, (170 - s[:, None] * np.cos(c2)) / 1024], -1)
    m.grid(p, n, uv)
    return (*m.done(), atlas(picture))
