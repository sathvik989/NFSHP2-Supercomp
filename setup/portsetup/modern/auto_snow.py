"""car_snow_auto.py run with the police step's modules (police.load: the car viewer, livery editor and cop skin scripts on
the setup's folders - the disc files in work/assets/release, the police skins' folder), as the snow lists the police cars
through the livery editor. cars.AutoSnow runs it after the police skins.

The cars are split over several processes (each car's snow is its own file; ~10 s a car, ~3.5 GB a process): the list is
made here as car_snow_auto.py would walk it, every process given its share by name.

    python -m portsetup.modern.auto_snow <source> <police work> <police skins folder> <exports> [workers]
    python -m portsetup.modern.auto_snow <source> <police work> <police skins folder> <exports> --only <code> ...
"""
import os
import runpy
import subprocess
import sys


def cars(source, work, out, exports):
    """The codes car_snow_auto.py makes a snow for, in its order (gt_viewer.garage, one per snow file)."""
    from . import police
    police.load(source, work, out, exports)
    import gt_viewer as g
    codes, seen = [], set()
    for c in g.garage():
        code = c['code']
        of = g.snow_code(code)
        if of is None or (of.startswith('nfs_') and of != code) or of in seen:
            continue
        seen.add(of)
        codes.append(code)
    return codes


def main(argv):
    source, work, out, exports = argv[:4]
    if argv[4:5] == ['--only']:
        from . import police
        police.load(source, work, out, exports)
        sys.argv = ['car_snow_auto.py'] + argv[5:]
        os.chdir(os.path.join(source, 'scripts'))
        runpy.run_path(os.path.join(source, 'scripts', 'car_snow_auto.py'), run_name='__main__')
        return 0
    workers = max(1, int(argv[4])) if len(argv) > 4 else 1
    codes = cars(source, work, out, exports)
    groups = [codes[i::workers] for i in range(workers) if codes[i::workers]]
    print('the automatic snow: %d cars in %d processes' % (len(codes), len(groups)), flush=True)
    procs = [subprocess.Popen([sys.executable, '-m', 'portsetup.modern.auto_snow', source, work, out, exports, '--only'] + g,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True) for g in groups]
    bad = 0
    for p in procs:
        text = p.communicate()[0]
        sys.stdout.write(text)
        bad |= p.returncode != 0
    sys.stdout.flush()
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
