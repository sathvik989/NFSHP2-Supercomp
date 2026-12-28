"""The game's disc of every region: which ones there are, and each one's own program put into the US layout.

The game is one and the same on every disc; the setup's lists (hooks, toggles, the native code's addresses) are made for the US
program, SLUS_203.62. Measured 2026-12-28:
- Europe / Australia v1.00: its program is the US one, byte for byte.
- Europe / Australia v2.00: two functions differ (the reward screens' constructors: larger stack frames, the same places). They are
  translated as they are on the disc.
- Korea and Asia: one program (they differ only in the memory card save's name). No function lies elsewhere and one differs, the
  one that puts the save's name together; but two of its strings are missing, so what follows them lies 16 and 8 bytes lower, and the
  addresses of it in the code and the data are as much smaller. us_layout() puts it back: the two runs of data moved up, 8 or 16 added at
  the places asia_moves.py lists, the save's two names set as on the US disc (so a save fits every region's game). The
  function that differs stays the player's own. The result is checked (its SHA-1): anything else is refused.

Nothing of the game is in here: names of discs, places and sizes. Standard library only.
"""
import hashlib
import struct
from collections import namedtuple

BOOT = 'SLUS_203.62'            # the program's name in Output/game/disc and in the installed game, whatever the disc
US_SHA1 = '6397d4425d55056678ed5a405cc81542f7d4d2ee'
ASIA_AS_US = '1acfa2bb23ab06bf9dbdc40d6b162be69fd890e8'           # what us_layout() must give for Korea and for Asia

# title; the boot program on the disc; its SHA-1; how it is turned into the US layout ('' as it is, 'asia')
Region = namedtuple('Region', 'name title boot sha1 way')
REGIONS = [
    Region('US', 'Disc SLUS-20362', 'SLUS_203.62', US_SHA1, ''),
    Region('Europe v1.00', 'Disc SLES-50731 (v1.00)', 'SLES_507.31', US_SHA1, ''),
    Region('Europe v2.00', 'Disc SLES-50731 (v2.00)', 'SLES_507.31', 'e8983ff7e3517fd6fce5c1ca3673b71619c777f5', ''),
    Region('Korea', 'Disc SLPM-67527', 'SLPM_675.27', '548fbe75a6096231a72254aea539fd0bea4406dc', 'asia'),
    Region('Asia', 'Disc SLPM-65181', 'SLPM_651.81', 'ffcfeedaba5deeec3b80c9f700739c2e080343f5', 'asia'),
]
ANY = 'SLUS-20362, SLES-50731, SLPM-67527 or SLPM-65181'    # (any one of them, in messages)


def find(sha1, boot):
    """The Region of a boot program (its SHA-1, and its name on the disc where two regions share the program), or None."""
    same = [r for r in REGIONS if r.sha1 == sha1]
    for r in same:
        if r.boot == boot.upper():
            return r
    return same[0] if same else None


# ---- Korea / Asia

SIZE = 2321608
FILE = ((0x00100000, 0x1000), (0x002AB000, 0x1AC000))   # where the two loaded parts lie: address, place in the file
# (first address on the US disc, the end, how much lower it lies in the Asian program)
MOVED = ((0x002AD6D8, 0x002C72BE, 16), (0x0032FDC8, 0x0033241B, 8))
HEADER = ((0x64, 8), (0x236994, 16), (0x236A5C, 8))     # the file's own sizes of those parts
# the save's names, the four strings the US program has in place of the Asian one's two
NAMES = ((0x002AD6C8, b'SLES-50731', 16), (0x002AD6D8, b'SLUS-20362', 16), (0x0032FDB0, b'BE', 8), (0x0032FDC0, b'BA', 8))


def place(address):
    start, at = FILE[address >= FILE[1][0]]
    return address - start + at


def us_layout(program):
    """The Korean or Asian program in the US layout (bytes); ValueError when it is not one of them."""
    from . import asia_moves
    if len(program) != SIZE:
        raise ValueError('not the size expected (%d)' % len(program))
    out = bytearray(program)
    for start, end, by in MOVED:
        out[place(start):place(end)] = program[place(start) - by:place(end) - by]
    for address, name, room in NAMES:
        out[place(address):place(address) + room] = name.ljust(room, b'\0')
    for at, by in HEADER:
        struct.pack_into('<I', out, at, struct.unpack_from('<I', out, at)[0] + by)
    for by, code, addresses in asia_moves.lists():
        for a in addresses:
            at = place(a)
            if code:            # an instruction: its lower 16 bits are the address's
                struct.pack_into('<H', out, at, (struct.unpack_from('<H', out, at)[0] + by) & 0xFFFF)
            else:               # a pointer in the data
                struct.pack_into('<I', out, at, struct.unpack_from('<I', out, at)[0] + by)
    out = bytes(out)
    if hashlib.sha1(out).hexdigest() != ASIA_AS_US:
        raise ValueError('the result is not the one expected')
    return out


def program_in_us_layout(region, program):
    return us_layout(program) if region and region.way == 'asia' else program
