"""The added cars' code tables (native/roster/*.inc) without disc data in the source: templates and their filling.

The tables hold two kinds of text: ours (car types, donors, classes, fit numbers, the roster's power and top speeds) and
numbers and names read from the user's discs (masses, sizes, torque curves, gear ratios, sound bank numbers, paint names
and colours). The source ships each table as a template (<name>.inc.in): every disc value replaced by a token
@@<type>:<key>@@; the setup reads the same values from the user's discs (values()) and fills the templates back into
the exact tables.

  make_template(text, values) -> (template, report)   run on the development machine (with the discs), once per change
  fill(template, values) -> text                       run by the setup

values: {car type: {key: text}}; a key's text is exactly as it is written in the table (each number in the formats the
generators write it in). A literal the template keeps is ours or not yet explained; report() lists the numbers left in
each car's lines so they can be checked (a disc number written by hand would show up there). Standard library only.
"""
import re

TOKEN = re.compile(r'@@(\d+):([^@]+)@@')
# what marks the lines of one car in a table: its row's first number, a "car N" comment, a kGt4PaintsN table
CAR_MARK = re.compile(r'^\s*\{(\d+),|//\s*car (\d+)\b|kGt4Paints(\d+)\b')
NUMBER = re.compile(r'(?<![\w.])-?\d+\.\d+f?|(?<![\w.])0x[0-9A-Fa-f]{6}\b|(?<![\w.#])\d{3,}\b')
NUMBER2 = re.compile(r'(?<![\w.#])\d{2}\b')        # (with short 2: the two-digit numbers too)
STRING = re.compile(r'"([^"\\]*)"')
FIRST_TYPE = 64     # the added cars' types start here
SHORT = 3          # values shorter than this (0, 1, 0.5, 42) are left as they are: too likely to be ours by chance


# the hand-written cars' tables name no type: their identifiers do (roster/hand_*.inc)
NAMED = {'kGt3Engine': 67, 'kGt3Paints': 67, 'kZondaEngine': 68, 'kZondaPaints': 68, 'kM3GtrEngine': 71,
         'k190EvoEngine': 113, 'kSkylineR34Engine': 72, 'kSkylineR34Paints': 72}
NAMED_MARK = re.compile(r'\b(' + '|'.join(NAMED) + r')\b(?:\[\])? =')


def _car_of(line, current):
    n = NAMED_MARK.search(line)
    if n:
        return NAMED[n.group(1)]
    m = CAR_MARK.search(line)
    if m:
        n = int(next(g for g in m.groups() if g))
        if n >= FIRST_TYPE:            # (a paint row starts with its small index, not a car type)
            return n
    return current


def _keys_by_text(vals, short=SHORT):
    """{text: key} for one car's values (the first key of each text)."""
    out = {}
    for key, text in sorted(vals.items()):
        if len(text) >= short:
            out.setdefault(text, key)
    return out


def make_template(text, values, short=SHORT, only=None):
    """The template of a table and a report: (template, {car: [numbers left in its lines]}). short: the shortest value
    text taken; only: key prefixes taken (None: all) - real_chassis.inc's two-digit front weights take short 2, 'front'."""
    out, left, car = [], {}, None
    for line in text.splitlines(keepends=True):
        car = _car_of(line, car)
        vals = values.get(car) if car is not None else None
        if not vals:
            out.append(line)
            continue
        by_text = _keys_by_text({k: x for k, x in vals.items() if only is None or k.startswith(only)}, short)

        def number(m):
            t = m.group(0)
            if t in by_text:
                return '@@%d:%s@@' % (car, by_text[t])
            if t.endswith('f') and t[:-1] in by_text:
                return '@@%d:%s@@f' % (car, by_text[t[:-1]])
            return t

        def string(m):
            t = m.group(1)
            return '"@@%d:%s@@"' % (car, by_text[t]) if t in by_text and not t.startswith('@@') else m.group(0)

        new = STRING.sub(string, line)
        new = NUMBER.sub(number, new)
        if short < SHORT:
            code, sep, rest_ = new.partition('//')
            new = NUMBER2.sub(number, code) + sep + rest_
        rest = [n for n in NUMBER.findall(TOKEN.sub('', new.split('//')[0])) if sum(c.isdigit() for c in n) >= 3]
        if rest:
            left.setdefault(car, []).extend(rest)
        out.append(new)
    template = ''.join(out)
    if fill(template, values) != text:
        raise ValueError('the template does not give the table back')
    return template, left


def fill(template, values):
    """The table from its template and the user's disc values. Raises KeyError naming a value the discs did not give."""
    def one(m):
        car, key = int(m.group(1)), m.group(2)
        try:
            return values[car][key]
        except KeyError:
            raise KeyError('car %d: %s' % (car, key)) from None
    return TOKEN.sub(one, template)


def tokens(template):
    """{(car, key)} a template needs."""
    return {(int(c), k) for c, k in TOKEN.findall(template)}


# ---- the values, in the generators' formats

def number_texts(prefix, v, scales=(1,)):
    """{key: text} for a number in every format the tables write numbers in."""
    out = {}
    for s in scales:
        x = v / s
        tag = prefix if s == 1 else '%s/%d' % (prefix, s)
        if float(x).is_integer():
            out[tag + ':d'] = '%d' % x
        for d in (1, 2, 3):
            out['%s:.%df' % (tag, d)] = '%.*f' % (d, x)
    return out


def gt3_values(c, paints):
    """A GT3 car's values: c = gt3_import.catalogue(), paints = gt3_import.paints_of() ([(name, 0xBBGGRR)])."""
    v = {'model': c['model'], 'name': c['name'], 'engine': c['engine'], 'sound': c['sound']}
    for k in ('kg', 'l', 'w', 'h', 'wb'):
        v.update(number_texts(k, c[k], (1, 1000)))
    for k in ('ps', 'front', 'kgfm'):
        v.update(number_texts(k, c[k]))
    v.update(number_texts('final', c['final']))
    for i, g in enumerate(c['gears']):
        v.update(number_texts('gear%d' % i, g))
    for rpm, kg in c['curve'].items():
        v.update(number_texts('curve%d' % rpm, kg))
    for i, (name, rgb) in enumerate(paints):
        v['paint%d' % i] = name
        v['rgb%d' % i] = '0x%06X' % rgb
    return v


def gt4_values(label, code, chassis, engine, gears, colours, sound_specii=None):
    """A GT4 car's values (gt4_import.chassis / engine / gears, gt4_paints.colours, gt4_specii_sound.sound_num)."""
    v = {'label': label, 'code': code, 'sound': '%05d' % engine['sound']}
    for k, x in chassis.items():
        v.update(number_texts(k, x, (1, 1000)))
    for k in ('ps', 'torque', 'redline', 'revlimit'):
        v.update(number_texts(k, engine[k]))
    for rpm, kg in engine['points']:
        v.update(number_texts('curve%d' % rpm, kg))
    fwd, rev, final = gears
    for i, g in enumerate(fwd):
        v.update(number_texts('gear%d' % i, g))
    v.update(number_texts('final', final))
    for n, name, (r, g, b) in colours:
        v['paint%d' % n] = name
        v['rgb%d' % n] = '0x%02X%02X%02X' % (b, g, r)
        v['gs%d' % n] = '0x%02X%02X%02X' % (b >> 1, g >> 1, r >> 1)       # GS units (0x80 = 1.0): the paint tables'
    if sound_specii is not None:
        v['specii_sound'] = '%05d' % sound_specii
    return v


def strip_comments(text):
    """The table without its // comments (outside strings); a line that was only a comment is dropped. The shipped
    templates have none: comments of a generated table may carry disc numbers in words ("was 180 mph")."""
    out = []
    for line in text.splitlines(keepends=True):
        code, quoted, i = line, False, 0
        while i < len(line) - 1:
            ch = line[i]
            if ch == '"' and (i == 0 or line[i - 1] != '\\'):
                quoted = not quoted
            elif not quoted and line[i:i + 2] == '//':
                code = line[:i].rstrip() + ('\n' if line.endswith('\n') else '')
                break
            i += 1
        if code.strip() or not line.strip().startswith('//'):
            out.append(code)
    return ''.join(out)
