"""Modern mode: the police skins, made on the user's machine from their own disc and the shipped livery saves.

What ships (ours, data/modern/cop_skins/): per car the livery editor's save (<CAR>_livery.json: the ground, the decal
placements, the light bar, the sizes), the paint layer (<CAR>_livery_paint.png: the strokes only, the rest clear), the
decal boxes (<CAR>_COP_CUTS.txt) and, for a car on a GT4 body, the decal layer (<CAR>_COP_DECALS.json); the recipes
(colours, door outlines, decal places) are in the source tree's scripts/cop_skin.py.

What is made here (export/cop_skins/, the files the game reads, native/cop_skins.cpp):
  <CAR>_COP_SKIN1.rgba, _COP_SKIN1B.rgba   the finished skin and its small picture: the car's skin turned black (or the
                                          recipe's police look), the paint layer, EA's police decals cut from the disc's
                                          police skins at the saved places
  <CAR>_COP_BAR.bin                       the light bar cut from the disc's police car, placed as saved
  <CAR>_COP_LOGO.rgba                     the car select's name logo with the police line and star
  <CAR>_COP_UV.bin                        the re-laid skin's layout (F50, 360 Spider): made from the disc's model and the
                                          recipe's colours alone - no hand changes, so nothing of it ships
  XJ220_COP_BODY3.gt3m                    the GT4 body's police body: needs the added car's body (the cars step) first

The drawing code is the livery editor's own (scripts/cop_skin.py, livery_editor.py, gt_cop_atlas.py and the disc
readers nfs_formats / nfs_models / nfs_textures of the source tree), run here without its web page. It needs PIL.

  python3 -m portsetup.modern.police make  <disc image> <source tree> <shipped folder> <out folder> [CAR ...]
  python3 -m portsetup.modern.police check <disc image> <source tree> <shipped folder>       (the paint-layer check)
"""
import importlib
import json
import os
import tempfile
import shutil
import sys
import types

from .. import core
from ..core import Step, StepError
from . import errors
from .nfsdisc import Archive

# our police cars on EA's models, and on GT4 bodies (car -> the added car's code)
CARS = ('DIABLO', '911TURBO', 'VIPERGTS', 'F50', 'SPIDER')
# the police cars on an added car's body: none in the release (the XJ220's, 136 on jagu0004, cut 2026-12-22: cut_cars.inc)
GT_CARS = {}
# the disc's police cars whose light bars the editor offers (livery_editor.BAR_CARS)
BAR_SOURCES = ('LAMBOCOP', 'CORVETTECOP', 'BMWM5COP', 'MUSTANGCOP', 'CROWNVIC')
DISC_FILES = (['CARS\\TEXTURES.BIN', 'GLOBAL\\GLOBALB.BUN', 'FRONTEND\\FRONTB.BUN'] +
              ['CARS\\%s\\GEOMETRY.BIN' % c for c in CARS + BAR_SOURCES])
SHIPPED = ('_livery.json', '_livery_paint.png', '_COP_CUTS.txt', '_COP_DECALS.json')
MADE = ('_COP_SKIN1.rgba', '_COP_SKIN1B.rgba', '_COP_BAR.bin', '_COP_LOGO.rgba', '_COP_UV.bin', '_COP_BODY3.gt3m')
# Saved before the editor's roof line changed (2026-12-13: the roof as the page's profile, 2 cm slots): their bars sit on
# the roof as the editor found it then - its highest body point within 0.45 m of the middle between the bar's ends. Kept so
# the made bar equals the saved one (with today's roof line the Viper's bar would sit 3.9 cm, the Spider's 2.8 cm off).
# (the Spider's livery saved again 2026-12-22 22:27, after the change: today's roof line; its bar then equals ours)
LEGACY_ROOF = ('VIPERGTS',)


def legacy_roof_top(x, x0, x1):
    return max(p[2] for st in x['strips'] for p in st['pos'] if x0 <= p[0] <= x1 and abs(p[1]) < 0.45)


SCRIPTS = ('nfs_formats', 'nfs_models', 'nfs_textures', 'cop_skin', 'livery_editor', 'gt_cop_atlas')


def extract(image, work, log=print):
    """The disc's files the skins are drawn from, under work/assets/release/ (as the scripts expect them)."""
    arc = Archive(image)
    dest = os.path.join(work, 'assets', 'release')
    for path in DISC_FILES:
        target = os.path.join(dest, *path.split('\\'))
        if not os.path.exists(target):
            if not arc.has(path):
                raise StepError('D103', 'The disc has no %s: is it the right image?' % path)
            arc.extract(path, dest)
    log('police: %d files of the disc ready' % len(DISC_FILES))
    return dest


def load(source, work, out, exports=None):
    """The editor's modules from the source tree's scripts/, pointed at the extracted disc (work) and the out folder.
    No bytecode is written into the source tree. Without the car viewer's server (gt_viewer, not part of the release) a
    stand-in lets the NFS cars be made; the GT4-bodied car then reports that it needs it."""
    sys.dont_write_bytecode = True
    folder = os.path.join(source, 'scripts')
    if folder not in sys.path:
        sys.path.insert(0, folder)
    try:
        importlib.import_module('gt_viewer')
    except Exception:
        stub = types.ModuleType('gt_viewer')
        stub.STUB = True

        def missing(*_a, **_k):
            raise errors.fail('M702', 'the GT4-bodied police car needs the added cars (the cars step) first')
        stub.game_car = stub.nfs_car = missing
        stub.EXPORTS = exports or ''
        sys.modules['gt_viewer'] = stub
    gv = sys.modules['gt_viewer']
    if not getattr(gv, 'STUB', False):   # (the car viewer's code, shipped from the workbench: the setup's folders)
        if exports:
            gv.EXPORTS = exports
        gv.NFS_ASSETS = os.path.join(work, 'assets', 'release')
    mods = {name: importlib.import_module(name) for name in SCRIPTS}
    mods['cop_skin'].ROOT = work
    mods['livery_editor'].ROOT = work
    mods['livery_editor'].OUT = out
    mods['livery_editor']._c.clear()
    if exports:
        mods['gt_cop_atlas'].EXPORTS = exports
    return mods


def write_rgba(path, im):
    """'COPS', u32 width, height, RGBA8 rows (cop_skin.py's format)"""
    import struct
    with open(path + '.tmp', 'wb') as f:
        f.write(b'COPS' + struct.pack('<II', im.width, im.height) + im.convert('RGBA').tobytes())
    os.replace(path + '.tmp', path)


def make_recipe_only(m, car, out):
    """A car with no hand-painted livery (the Diablo): cop_skin.py's recipe as its main() makes it, without the preview."""
    from PIL import Image
    cs = m['cop_skin']
    tx = m['livery_editor'].tx()
    skin, big = cs.make(car, tx)
    big.save(os.path.join(out, car + '_COP_SKIN1_big.png'))
    skin.save(os.path.join(out, car + '_COP_SKIN1.png'))
    small = os.path.join(out, car + '_COP_SKIN1B.png')
    skin.resize((skin.width // 4, skin.height // 4), Image.LANCZOS).quantize(16, dither=Image.Dither.NONE).convert('RGB').save(small)
    write_rgba(os.path.join(out, car + '_COP_SKIN1.rgba'), big)
    write_rgba(os.path.join(out, car + '_COP_SKIN1B.rgba'), Image.open(small))
    cs.bar(car, tx, os.path.join(out, car + '_COP_BAR.bin'))


def make_car(m, car, shipped, out, log=print):
    """Every file the game reads for one police car, in out/."""
    le, cs = m['livery_editor'], m['cop_skin']
    for end in SHIPPED:
        p = os.path.join(shipped, car + end)
        if os.path.exists(p):
            shutil.copyfile(p, os.path.join(out, car + end))
    if not os.path.exists(os.path.join(out, car + '_livery.json')):
        if car in GT_CARS or cs.RECIPES.get(car, {}).get('manual'):
            raise errors.fail('M701', 'the livery of the %s is missing from the setup\'s data' % car)
        make_recipe_only(m, car, out)
    else:
        le.recompose(car)                     # the ground of the save + the paint layer + the decals -> the skin files
        st = le.state(car) or {}
        bar = st.get('bar') or {}
        opts = {k: bar[k] for k in ('source', 'x', 'scale', 'lift') if k in bar}
        opts.update({k: st[k] for k in ('push', 'plate') if isinstance(st.get(k), dict)})
        today = cs.roof_top
        if car in LEGACY_ROOF:
            cs.roof_top = legacy_roof_top
        try:
            cs.bar(car, le.tx(), os.path.join(out, car + '_COP_BAR.bin'), opts)
        finally:
            cs.roof_top = today
        if le.relaid(car):
            m['gt_cop_atlas'].nfs_uv_file(car, os.path.join(out, car + '_COP_UV.bin'))
        if car in GT_CARS:
            log('police: ' + str(le.gt_body(car)))
    if car not in GT_CARS:
        cs.logo(car, os.path.join(out, car + '_COP_LOGO.rgba'))
    made = [car + e for e in MADE if os.path.exists(os.path.join(out, car + e))]
    log('police: %s: %s' % (car, ', '.join(made)))
    return made


def tidy(out):
    """Only what the game reads stays: the pictures for people (.png) go, the shipped saves stay beside the skins."""
    for name in os.listdir(out):
        if name.endswith('.png') and not name.endswith('_livery_paint.png'):
            os.remove(os.path.join(out, name))


# ---- the paint-layer check: a paint layer must hold only strokes, never texels copied from the disc's pictures
def check_paint(m, car, paint_path):
    """-> dict of counts for the paint layer's opaque texels: how many equal the same texel of the disc-derived grounds
    (the black ground, the stock skin enlarged, the recipe's made skin), and how many distinct colours they hold.
    Strokes are a few flat colours with soft edges; copied texels would match a ground texel for texel."""
    from PIL import Image
    le = m['livery_editor']
    paint = Image.open(paint_path).convert('RGBA')
    import io
    grounds = {}
    for kind in ('black', 'stock', 'made'):
        try:
            g = Image.open(io.BytesIO(le.base(car, kind))).convert('RGB')
        except Exception:
            continue
        if g.size == paint.size:
            grounds[kind] = g.tobytes()
    px = paint.tobytes()
    opaque = solid = 0
    same = {k: 0 for k in grounds}
    colours = {}
    for i in range(0, len(px), 4):
        a = px[i + 3]
        if not a:
            continue
        opaque += 1
        if a < 255:
            continue
        solid += 1
        rgb = px[i:i + 3]
        colours[rgb] = colours.get(rgb, 0) + 1
        j = i // 4 * 3
        for k, g in grounds.items():
            if g[j:j + 3] == rgb:
                same[k] += 1
    top = sorted(colours.items(), key=lambda kv: -kv[1])[:8]
    return {'car': car, 'size': paint.size, 'opaque': opaque, 'solid': solid, 'colours': len(colours),
            'top_colours': [(list(c), n) for c, n in top],
            'top8_share': round(sum(n for _c, n in top) / max(1, solid), 4),
            'same_as_ground': same}


def made_from(cfg):
    """The police skins' inputs as one fingerprint: the shipped liveries (data/modern/cop_skins) and our edits to the skins (police_edits)"""
    import hashlib
    from . import layout
    h = hashlib.sha256()
    shipped = layout.shipped(cfg, 'cop_skins')
    for name in sorted(os.listdir(shipped)) if os.path.isdir(shipped) else []:
        p = os.path.join(shipped, name)
        if os.path.isfile(p):
            h.update(name.encode() + b'\0')
            with open(p, 'rb') as f:
                h.update(hashlib.sha256(f.read()).digest())
    edits = os.path.join(cfg.source, 'data', 'modern', 'police_edits', 'edits.json')
    if os.path.isfile(edits):
        with open(edits, 'rb') as f:
            h.update(b'edits\0' + hashlib.sha256(f.read()).digest())
    return 'skins1 ' + h.hexdigest()


class PoliceSkins(Step):
    """The Modern-mode police skins into <data>/export/cop_skins (layout.py's data folder)."""
    name = 'Make the police skins (Modern mode)'

    def run(self, cfg, log, progress, cancelled):
        if core.in_scripts_python(self, cfg, log, progress, cancelled):   # (numpy / Pillow: the scripts' Python)
            return
        from . import layout
        d = cfg.disc('main')
        if not d:
            raise StepError('D101')
        from . import cars
        cars.use_tools_python(cfg)
        try:
            import PIL  # noqa: F401
        except ImportError:
            raise errors.fail('M703', 'Python\'s picture library (PIL / Pillow) is needed for the police skins')
        out = layout.cop_skins(cfg)
        work = layout.work(cfg, 'police')
        os.makedirs(out, exist_ok=True)
        extract(d.path, work, log)
        m = load(cfg.source, work, out, layout.exports(cfg))
        shipped = layout.shipped(cfg, 'cop_skins')
        cars = list(CARS) + [c for c in GT_CARS if os.path.exists(os.path.join(layout.exports(cfg), GT_CARS[c]))]
        for i, car in enumerate(cars):
            if cancelled():
                raise StepError('S000')
            make_car(m, car, shipped, out, log)
            progress((i + 1) / len(cars))
        tidy(out)
        # (2026-12-26) what they were made from, and our edits applied again on top of the new skins (their step's stamp emptied)
        with open(os.path.join(out, '.edits_done'), 'w'):
            pass
        with open(os.path.join(out, '.skins_done'), 'w') as f:
            f.write(made_from(cfg))


    def done(self, cfg):
        from . import layout
        out = layout.cop_skins(cfg)
        # (the GT-bodied ones too, when their added car is made: a run stopped at one left the NFS cars' skins done)
        cars = list(CARS) + [c for c in GT_CARS if os.path.exists(os.path.join(layout.exports(cfg), GT_CARS[c]))]
        if not all(os.path.exists(os.path.join(out, c + '_COP_SKIN1.rgba')) for c in cars):
            return False
        # (2026-12-26, the clean Mac install: the 360 Spider's skin black from an old edit; the skins counted as made whatever the setup
        # shipped) made again when the shipped liveries or our edits to them changed
        try:
            with open(os.path.join(out, '.skins_done')) as f:
                return f.read() == made_from(cfg)
        except OSError:
            return False


def main(argv):
    if len(argv) < 4 or argv[0] not in ('make', 'check'):
        sys.exit(__doc__)
    image, source, shipped = argv[1:4]
    work = os.path.join(os.environ.get('TMPDIR') or tempfile.gettempdir(), 'police_work')   # (Windows has no /tmp)
    if argv[0] == 'make':
        out = argv[4]
        os.makedirs(out, exist_ok=True)
        extract(image, work)
        m = load(source, work, out)
        for car in argv[5:] or CARS:
            make_car(m, car, shipped, out)
        return
    m = load(source, work, os.path.join(work, 'out'))
    extract(image, work)
    for car in CARS + tuple(GT_CARS):
        p = os.path.join(shipped, car + '_livery_paint.png')
        if os.path.exists(p):
            print(json.dumps(check_paint(m, car, p)))


if __name__ == '__main__':
    main(sys.argv[1:])
