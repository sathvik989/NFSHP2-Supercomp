"""Cars 67 and 68's GT3 parts (made by hand on 2026-11-10, before gt3_import.py's roster; GT_CAR_PIPELINE.md sections 1-12):
the 911 GT3 (GT3's hidden po0001: body with its paints, wheels, engine banks 22803, GT4's bbs_002w rim on the NFS tyre) and
the Zonda C12S (pg0002: its name logo and banks 34301; its body is GT4's zonda_c12s_00, made with the roster). Through
gt3_import.export_gt3, as the roster's GT3 cars; car_edits then brings them to the development build's files.

Run with the scripts' folder as the current one and the setup's environment (cars.env).
"""
import os
import shutil
import subprocess
import sys

sys.path.insert(0, os.getcwd())
import gt3_import as g3  # noqa: E402

# (model, GT3 label for the name logo ('-': none), sound bank) - native/gt3_engine.cpp kSoundCars[], variant 0 (normal0)
CARS = (('po0001', '-', '22803'), ('pg0002', 'zonda_c12s_00', '34301'))
RIM = ('po0001', 'bbs_002w')          # the 911's GT4 rim: exports/po0001/gt4_bbs_002w.gt3m (NFS_GT4_RIM_FILE)
# GT4 car rims the game names that no roster car makes: the Zonda's other Pagani rims (customize.cpp kOwnRims) and the W12's
# own (gt3_body.cpp g_cars[]): exports/gt4/<code>w.gt3m, as gt3_import.export_rim makes them
CAR_RIMS = ('pgni0001', 'pgni0002', 'pgni0003', 'vw__0008')


def rim(code, out):
    work = os.path.join(g3.EXPORTS, 'gt4', 'hand_' + code)
    os.makedirs(work, exist_ok=True)
    dst = os.path.join(work, code)
    shutil.copy(os.path.join(g3.GT4X, 'wheel', 'menu', code), dst)
    if not os.path.isdir(dst + '_dump'):
        r = g3.dotnet(g3.MODELTOOL, 'dump', '-i', dst)
        if r.returncode:
            sys.exit('GTPS2ModelTool dump %s: %s' % (code, r.stderr[-400:]))
    r = subprocess.run([sys.executable, 'obj_to_gt3m.py', os.path.join(dst + '_dump', 'model0.obj'), out],
                       capture_output=True, text=True)
    if r.returncode:
        sys.exit('obj_to_gt3m %s: %s' % (code, r.stderr[-400:]))
    print('== rim %s' % code)


def main():
    for model, label, sound in CARS:
        print('== %s' % model)
        g3.export_gt3({'model': model, 'label': label, 'variant': 0, 'sound': sound}, os.path.join(g3.EXPORTS, model))
    # the 911's one-paint body too (po0001_body.gt3m, 2026-11-10): the car viewer's garage and car_snow_auto.py make its
    # automatic snow from it (the game draws po0001_body_paints.gt3m)
    m = 'po0001'
    out = os.path.join(g3.EXPORTS, m)
    if not os.path.exists(os.path.join(out, m + '_body.gt3m')):
        r = subprocess.run([sys.executable, 'gt3_model_convert.py', os.path.join(out, 'model', m + '.glb'),
                            os.path.join(out, m + '_body.gt3m'), 'body', '--smooth-cut'], capture_output=True, text=True)
        if r.returncode:
            sys.exit('gt3_model_convert %s: %s' % (m, r.stderr[-400:]))
    car, code = RIM
    rim(code, os.path.join(g3.EXPORTS, car, 'gt4_%s.gt3m' % code))
    for code in CAR_RIMS:
        rim(code, os.path.join(g3.EXPORTS, 'gt4', code + 'w.gt3m'))


if __name__ == '__main__':
    main()
