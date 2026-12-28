"""Modern mode: the added cars, made at setup from the user's own discs.

What the game reads for those cars lives in <root>/Output/data/exports (the game's NFS_EXPORTS_DIR): per car
<code>/<code>_body3.gt3m | _body_paints.gt3m | _body.gt3m, _wheel_front / _rear.gt3m, lamps.txt, plates.txt,
name_logo.rgba, raw/sound/...; shared gt4/<rim>w.gt3m, gt4/badges, gt4/wheel_logos, gt4/wheel_mini, plates/<type>.plt,
gt4_specii/extracted/carsound. The code tables native/roster/*.inc are filled from their templates (rows.py) before the
game is built.

The steps (each skipped when done):

  tools   BuildXdelta (xdelta3 from source), BuildGt3tool (GT3 Revisited's command line tool from source, with our two
          patches), BuildModelTool (GTPS2ModelTool + PDTools from source with the .NET SDK, with our two patches)
  discs   PatchSpecII (the mod's .xdelta on the Online Beta, checked by its published MD5; or the patched image as it
          is), ExtractVolumes (GT4.VOL of disc cars_1 and of the patched image: gt4vol.py, only the folders used)
  cars    ImportCars: every car of the rosters through the development scripts (gt3_import.py, gt4_import.py, the
          GT4 extras, fsr_to_gtcar.py), each car's hand steps as fixed recipes (RECIPES, and the shipped data files)
  tables  Tables: the generated tables made by their generators, the batch tables filled from their templates

The development scripts are run as they are (the export copies them; the paths come from the environment: env()).
Standard library only here; the scripts themselves need Pillow and numpy (see NEEDS).

Disc keys (discs.py): cars_1 retail GT4 v2.00, mod_base the Online Beta, mod_patched Spec II v1.10, cars_2 GT3 A-Spec
v1.10, cars_3 the FSR disc.
"""
import csv
import glob
import hashlib
import os
import re
import shutil
import subprocess
import sys
import zlib

from .. import core, download, libs, toolchain as tc
from ..core import Step, StepError
from ..download import Item
from . import errors, gt4vol, patchfile, rows

STAMP = '1'
GH = 'https://github.com/'
SPECII_MD5 = '2c89bc11ccf68dc68f8af39c9e75096a'          # the patched image, as the mod's instructions publish it
BETA_MD5 = '3306538778dda2ded87ceaf52c944a98'            # the Online Beta image the patch is made for
NEEDS = ('PIL', 'numpy')                                  # Python modules the development scripts import

# New error codes (proposed for core.ERRORS / docs/ERRORS.md; M = Modern mode; M701-M705 are errors.py's, shared with the
# other Modern-mode parts: M703 there is "a Python library is missing"). Added to errors.py's table; errors.fail raises them.
ERRORS = {
    'M721': ('A disc for the added cars is missing', 'Put the listed disc image into the ISO folder, or leave the cars out.'),
    'M722': ("The mod's patch is missing", "Put the mod's .xdelta into the Mods folder (or its patched image into ISO)."),
    'M723': ('The patched image is not the expected one', 'The Online Beta image or the .xdelta is not the version needed: '
             'check the image (MD5 %s) and the patch, then start again.' % BETA_MD5),
    'M724': ('A disc volume could not be read', 'Make the disc image again (a plain .iso) and replace the file.'),
    'M725': ('A car could not be made', 'The last lines in the log show which car and why. Please share the log file.'),
    'M726': ("A car table's value was not found on the disc", 'The disc is not the version needed. Please share the log.'),
    'M728': ("Apple's Command Line Tools are needed for the added cars",
             "Open Terminal and run: xcode-select --install - then start the setup again (the base game does not need them)."),
    'M729': ("The backfire's flame could not be made", 'The last lines in the log show why. Please share the log file.'),
    'M727': ("A car did not come out as the release's", 'A disc is not the version needed (its file differs from the one '
             'our edits were made for). Please share the log.'),
}
errors.add(ERRORS)

ITEMS = [
    Item('xdelta3_src', 'xdelta3 (source)', '3.3.0', 'Apache-2.0', "applies the mod's patch (built from source)",
         GH + 'jmacd/xdelta/releases/download/v3.3.0/xdelta3-3.3.0.tar.gz',
         234076, '6e6e8497325b8c06e099fb6be126059c91412fe074ef6db8607c3f93c2b755fb', 'xdelta3-3.3.0'),
    Item('gt3r_src', 'GT3 Revisited (source)', '46189bf', 'MIT', 'reads the GT3 disc (gt3tool, built from source)',
         GH + 'matt-pulsipher/GT3-revisited/archive/46189bf9138eec67d311805a7c2cc504fadd7383.tar.gz',
         4613030, '23707833044fa194804d1177c53920af874dc2a7e47a66a29ea76a233bed1115',
         'GT3-revisited-46189bf9138eec67d311805a7c2cc504fadd7383'),
    Item('libchdr_src', 'libchdr (source)', '0.3.0', 'BSD-3-Clause', 'a part of gt3tool',
         GH + 'rtissera/libchdr/archive/refs/tags/v0.3.0.tar.gz',
         520105, '313f6bf5537e2494daa3daa8a931a2536fc4f2b8312c07e3c3d5324d2052fa20', 'libchdr-0.3.0'),
    Item('sdl3_src', 'SDL3 (source)', '3.4.12', 'zlib', 'a part of gt3tool (no window: a console build)',
         GH + 'libsdl-org/SDL/releases/download/release-3.4.12/SDL3-3.4.12.tar.gz',
         15629574, 'f07b958a9ac5020fb7a44cadb957f658b2149c3c8abb4f63145fac9303249db7', 'SDL3-3.4.12'),
    Item('dotnet', '.NET SDK', '10.0.403', 'MIT', 'builds and runs GTPS2ModelTool (reads the GT4 car models)',
         'https://builds.dotnet.microsoft.com/dotnet/Sdk/10.0.403/dotnet-sdk-10.0.403-linux-x64.tar.gz',
         240199984, 'cd7224fe8e8ba57c15f1601439ff8785a1a72b54ae5c89dd5302a32dcfbddf18'),
    Item('gtps2modeltool_src', 'GTPS2ModelTool (source)', '9595892', 'MIT', 'reads the GT4 car models',
         GH + 'Nenkai/GTPS2ModelTool/archive/9595892f0480fc51052717a3519945ad5017fd53.tar.gz',
         130934, 'ba71b6aa3d31f3dbf5a6bda117a5d7282cbdc0eea6b3fe8d5bb51f72f09983b1',
         'GTPS2ModelTool-9595892f0480fc51052717a3519945ad5017fd53'),
    Item('pdtools_src', 'PDTools (source)', '23afb2c', 'MIT', 'a part of GTPS2ModelTool',
         GH + 'Nenkai/PDTools/archive/23afb2cea05ab83b097feaeadd2ff63460a41c6e.tar.gz',
         400240, '57d8a364b0c8ef4ec05d1264d2bdb7ade189f0dbf6eab0cb436b8d170d0dbf96',
         'PDTools-23afb2cea05ab83b097feaeadd2ff63460a41c6e'),
    Item('font_plates', 'Nimbus Sans Narrow Bold (URW base35)', '20200910',
         'AGPL-3.0 with a font exception (a build input only: the plates are pictures made with it)',
         'the lettering of the added cars\' number plates (hp2_plates.py)',
         'https://raw.githubusercontent.com/ArtifexSoftware/urw-base35-fonts/20200910/fonts/NimbusSansNarrow-Bold.otf',
         81340, '6d7cec07f5a9035e208532dab35a51312aef4a7f26eb524dd614c9fcd97c3264'),
    # (the first Mac run, 2026-12-23: these were read from Linux's system font folder; each the same file as there)
    Item('font_logo', 'Nimbus Sans Bold Italic (URW base35)', '20200910',
         'AGPL-3.0 with a font exception (a build input only: the logo is a picture made with it)',
         "the GT90's name logo (fsr_to_gtcar.py)",
         'https://raw.githubusercontent.com/ArtifexSoftware/urw-base35-fonts/20200910/fonts/NimbusSans-BoldItalic.otf',
         95396, '3f47fb34fcb7de09f8cbc9f305191340ddebf7a068419f4bb5f49287dea59b87'),
    Item('font_jp_sans', 'Noto Sans CJK Bold', '2.004', 'OFL-1.1', 'the Japanese number plates\' lettering (hp2_plates.py)',
         'https://raw.githubusercontent.com/notofonts/noto-cjk/Sans2.004/Sans/OTC/NotoSansCJK-Bold.ttc',
         20050760, 'faa5f3656a78b2e2d450d27fe8382c778bc2b6bb5ea29c986664a6a435056ceb'),
    Item('font_jp_serif', 'Noto Serif CJK Regular', '2.003', 'OFL-1.1', 'the Japanese number plates\' kana (hp2_plates.py)',
         'https://raw.githubusercontent.com/notofonts/noto-cjk/Serif2.003/Serif/OTC/NotoSerifCJK-Regular.ttc',
         26411360, '5d9c31a059600193c9d7968a998bde886ccdc77e934006ad243b41794c496a7d'),
]

# the .NET SDK of each system (Microsoft publishes SHA-512s: each SHA-256 measured on the file whose SHA-512 is theirs)
DOTNET = {
    'macos-arm64': Item('dotnet', '.NET SDK', '10.0.403', 'MIT', 'builds and runs GTPS2ModelTool (reads the GT4 car models)',
                        'https://builds.dotnet.microsoft.com/dotnet/Sdk/10.0.403/dotnet-sdk-10.0.403-osx-arm64.tar.gz',
                        230759804, '826d7ff91fa83b16bccd7edd7822581fe32b5228a4501aabe61d864168129d73'),
    # (2026-12-27, the lead's Intel Mac: without its own entry the Linux SDK came - "Exec format error" at the NuGet restore;
    # SHA-512 Microsoft's, checked; the SHA-256 measured on that file)
    'macos-x86_64': Item('dotnet', '.NET SDK', '10.0.403', 'MIT', 'builds and runs GTPS2ModelTool (reads the GT4 car models)',
                         'https://builds.dotnet.microsoft.com/dotnet/Sdk/10.0.403/dotnet-sdk-10.0.403-osx-x64.tar.gz',
                         238694323, 'cccca37f1ce3a69f99982b80c9546019d149dd2ad26c4ecc01b3b3ab87abeb0e'),
    # (2026-12-24: SHA-512 Microsoft's, checked; the SHA-256 measured on that file)
    'windows': Item('dotnet', '.NET SDK', '10.0.403', 'MIT', 'builds and runs GTPS2ModelTool (reads the GT4 car models)',
                    'https://builds.dotnet.microsoft.com/dotnet/Sdk/10.0.403/dotnet-sdk-10.0.403-win-x64.zip',
                    300745255, 'f398979a9cac2dba760771c4e01f16e431dcd6bcfb2213e3e8f5b3d354095cc0'),
}


def system(cfg):
    """'linux', 'macos-arm64' / 'macos-x86_64' (the Mac's chip), 'windows'."""
    if cfg is not None and getattr(cfg, 'target', None) == 'macos':
        from .. import macos
        return 'macos-' + macos.arch(cfg)
    return getattr(cfg, 'target', None) or 'linux'


def items(cfg=None):
    """ITEMS with this system's .NET SDK."""
    d = DOTNET.get(system(cfg))
    return [d if (d and it.key == 'dotnet') else it for it in ITEMS]

# numpy and Pillow for the development scripts, into Tools/python (wheels unpacked: no pip, nothing installed on the system).
# The versions the reference files were made with (numpy 2.3.5, Pillow 12.1.1; checked byte for byte with these wheels on
# Python 3.14); Python 3.10 has no numpy 2.3 wheel: 2.2.6 there (not checked). Key: the Python's minor version.
PY = 'https://files.pythonhosted.org/packages/'
WHEELS = {
    10: [Item('py/numpy', 'numpy', '2.2.6', 'BSD-3-Clause', 'arrays for the car scripts',
              PY + 'b4/63/3de6a34ad7ad6646ac7d2f55ebc6ad439dbbf9c4370017c50cf403fb19b5/numpy-2.2.6-cp310-cp310-manylinux_2_17_x86_64.manylinux2014_x86_64.whl',
              16801050, 'fc7b73d02efb0e18c000e9ad8b83480dfcd5dfd11065997ed4c6747470ae8915'),
         Item('py/pillow', 'Pillow', '12.1.1', 'MIT-CMU', 'pictures for the car scripts',
              PY + '0c/7b/f9b09a7804ec7336effb96c26d37c29d27225783dc1501b7d62dcef6ae25/pillow-12.1.1-cp310-cp310-manylinux_2_27_x86_64.manylinux_2_28_x86_64.whl',
              7027140, '9f51079765661884a486727f0729d29054242f74b46186026582b4e4769918e4')],
    11: [Item('py/numpy', 'numpy', '2.3.5', 'BSD-3-Clause', 'arrays for the car scripts',
              PY + '65/fb/2b23769462b34398d9326081fad5655198fcf18966fcb1f1e49db44fbf31/numpy-2.3.5-cp311-cp311-manylinux_2_27_x86_64.manylinux_2_28_x86_64.whl',
              16897903, '8cba086a43d54ca804ce711b2a940b16e452807acebe7852ff327f1ecd49b0d4'),
         Item('py/pillow', 'Pillow', '12.1.1', 'MIT-CMU', 'pictures for the car scripts',
              PY + 'a2/c8/46dfeac5825e600579157eea177be43e2f7ff4a99da9d0d0a49533509ac5/pillow-12.1.1-cp311-cp311-manylinux_2_27_x86_64.manylinux_2_28_x86_64.whl',
              7034590, '597bd9c8419bc7c6af5604e55847789b69123bbe25d65cc6ad3012b4f3c98d8b')],
    12: [Item('py/numpy', 'numpy', '2.3.5', 'BSD-3-Clause', 'arrays for the car scripts',
              PY + 'b6/23/2a1b231b8ff672b4c450dac27164a8b2ca7d9b7144f9c02d2396518352eb/numpy-2.3.5-cp312-cp312-manylinux_2_27_x86_64.manylinux_2_28_x86_64.whl',
              16606086, '0d8163f43acde9a73c2a33605353a4f1bc4798745a8b1d73183b28e5b435ae28'),
         Item('py/pillow', 'Pillow', '12.1.1', 'MIT-CMU', 'pictures for the car scripts',
              PY + 'ff/79/6df7b2ee763d619cda2fb4fea498e5f79d984dae304d45a8999b80d6cf5c/pillow-12.1.1-cp312-cp312-manylinux_2_27_x86_64.manylinux_2_28_x86_64.whl',
              7041540, '7aac39bcf8d4770d089588a2e1dd111cbaa42df5a94be3114222057d68336bd0')],
    13: [Item('py/numpy', 'numpy', '2.3.5', 'BSD-3-Clause', 'arrays for the car scripts',
              PY + 'f5/10/ca162f45a102738958dcec8023062dad0cbc17d1ab99d68c4e4a6c45fb2b/numpy-2.3.5-cp313-cp313-manylinux_2_27_x86_64.manylinux_2_28_x86_64.whl',
              16597430, '11e06aa0af8c0f05104d56450d6093ee639e15f24ecf62d417329d06e522e017'),
         Item('py/pillow', 'Pillow', '12.1.1', 'MIT-CMU', 'pictures for the car scripts',
              PY + '71/24/538bff45bde96535d7d998c6fed1a751c75ac7c53c37c90dc2601b243893/pillow-12.1.1-cp313-cp313-manylinux_2_27_x86_64.manylinux_2_28_x86_64.whl',
              7038069, '47b94983da0c642de92ced1702c5b6c292a84bd3a8e1d1702ff923f183594717')],
    14: [Item('py/numpy', 'numpy', '2.3.5', 'BSD-3-Clause', 'arrays for the car scripts',
              PY + 'c8/f6/07ec185b90ec9d7217a00eeeed7383b73d7e709dae2a9a021b051542a708/numpy-2.3.5-cp314-cp314-manylinux_2_27_x86_64.manylinux_2_28_x86_64.whl',
              16597350, 'fffe29a1ef00883599d1dc2c51aa2e5d80afe49523c261a74933df395c15c520'),
         Item('py/pillow', 'Pillow', '12.1.1', 'MIT-CMU', 'pictures for the car scripts',
              PY + 'd1/ee/c85a38a9ab92037a75615aba572c85ea51e605265036e00c5b67dfafbfe2/pillow-12.1.1-cp314-cp314-manylinux_2_27_x86_64.manylinux_2_28_x86_64.whl',
              7039315, 'a37691702ed687799de29a518d63d4682d9016932db66d4e90c345831b02fb4e')],
}


# (the Mac's: numpy 2.3.5 and Pillow 12.1.1 as on Linux, macOS 11 and later; Python 3.12, the setup's on the Mac)
MAC_WHEELS = {
    ('arm64', 12): [Item('py/numpy', 'numpy', '2.3.5', 'BSD-3-Clause', 'arrays for the car scripts',
                         PY + 'c5/65/df0db6c097892c9380851ab9e44b52d4f7ba576b833996e0080181c0c439/numpy-2.3.5-cp312-cp312-macosx_11_0_arm64.whl',
                         12259838, 'ee3888d9ff7c14604052b2ca5535a30216aa0a58e948cdd3eeb8d3415f638769'),
                    Item('py/pillow', 'Pillow', '12.1.1', 'MIT-CMU', 'pictures for the car scripts',
                         PY + 'd6/71/5026395b290ff404b836e636f51d7297e6c83beceaa87c592718747e670f/pillow-12.1.1-cp312-cp312-macosx_11_0_arm64.whl',
                         4657601, 'adebb5bee0f0af4909c30db0d890c773d1a92ffe83da908e2e9e720f8edf3984')],
    ('x86_64', 12): [Item('py/numpy', 'numpy', '2.3.5', 'BSD-3-Clause', 'arrays for the car scripts',
                          PY + '44/37/e669fe6cbb2b96c62f6bbedc6a81c0f3b7362f6a59230b23caa673a85721/numpy-2.3.5-cp312-cp312-macosx_10_13_x86_64.whl',
                          16733873, '74ae7b798248fe62021dbf3c914245ad45d1a6b0cb4a29ecb4b31d0bfbc4cc3e'),
                     Item('py/pillow', 'Pillow', '12.1.1', 'MIT-CMU', 'pictures for the car scripts',
                          PY + '07/d3/8df65da0d4df36b094351dce696f2989bec731d4f10e743b1c5f4da4d3bf/pillow-12.1.1-cp312-cp312-macosx_10_13_x86_64.whl',
                          5262803, 'ab323b787d6e18b3d91a72fc99b1a2c28651e4358749842b8f8dfacd28ef2052')],
}


# (Windows: the packaged setup's own Python 3.12; sizes and SHA-256s from PyPI's list, 2026-12-24)
WIN_WHEELS = {
    12: [Item('py/numpy', 'numpy', '2.3.5', 'BSD-3-Clause', 'arrays for the car scripts',
              PY + '2d/57/8aeaf160312f7f489dea47ab61e430b5cb051f59a98ae68b7133ce8fa06a/numpy-2.3.5-cp312-cp312-win_amd64.whl',
              12782922, '86945f2ee6d10cdfd67bcb4069c1662dd711f7e2a4343db5cecec06b87cf31aa'),
         Item('py/pillow', 'Pillow', '12.1.1', 'MIT-CMU', 'pictures for the car scripts',
              PY + '3d/17/688626d192d7261bbbf98846fc98995726bddc2c945344b65bec3a29d731/pillow-12.1.1-cp312-cp312-win_amd64.whl',
              7033367, '21329ec8c96c6e979cd0dfd29406c40c1d52521a90544463057d2aaa937d66a6')],
}


# (2026-12-24) the PS5 package's fast AES (ps5-pkgkit's AES-XTS through OpenSSL): cryptography with cffi and pycparser, pinned
# from PyPI's lists; without them the package maker's pure-Python cipher (the same bytes, slower). Intel Macs: no current
# cryptography build for them (the pure cipher there)
PS5_WHEELS = {
    ('linux', 10): [Item('py/cryptography', 'cryptography', '51.0.1', 'Apache-2.0 OR BSD-3-Clause', 'fast AES for the PS5 package',
              PY + 'f8/2e/418665987656f48f2cb2085095a7381f53b278f2f1b93061cfdcc92125bf/cryptography-51.0.1-cp39-abi3-manylinux_2_28_x86_64.whl',
              4955939, 'a9ce87e3b7c2c61e1372b350b2456e8944704f816fb1d9c16e884e783bf013e3'),
                    Item('py/cffi', 'cffi', '2.1.1', 'MIT-0', 'a part of cryptography',
              PY + '75/77/60bebf6f818bec84210ac5b6979ce4eeadce6fbbaabc9c7ab23e506d1ce5/cffi-2.1.1-cp310-cp310-manylinux2014_x86_64.manylinux_2_17_x86_64.whl',
              218742, '194cffa889098ced9976c3fc6340305e43f6303657d298da55366907c05c22d6'),
                    Item('py/pycparser', 'pycparser', '3.12', 'BSD-3-Clause', 'a part of cffi',
              PY + 'b6/ae/315bbeee126a769cbde43cf4908acb4b40408d8bf8bbf334dd7368d8dadf/pycparser-3.12-py3-none-any.whl',
              62600, 'a076f3f489b39b43ed13563a1dafe42447445bec2e294154ec5c57fcdda4c85e')],
    ('linux', 11): [Item('py/cryptography', 'cryptography', '51.0.1', 'Apache-2.0 OR BSD-3-Clause', 'fast AES for the PS5 package',
              PY + '80/8f/a699c0a3342b6768ea37952b741634fc60bf541ded9da81ab92daba1f41a/cryptography-51.0.1-cp311-abi3-manylinux_2_28_x86_64.whl',
              4923092, 'da039a0be9bf0d9f45d9993dc73335791f254049fb0acedf83b8af86d6dd99d4'),
                    Item('py/cffi', 'cffi', '2.1.1', 'MIT-0', 'a part of cryptography',
              PY + 'f7/a4/4399daaf8f7dfee9d7c3327fdb0426ee041cc63edc358b93911ceb2bfc7a/cffi-2.1.1-cp311-cp311-manylinux2014_x86_64.manylinux_2_17_x86_64.whl',
              217807, '34e261f78cb6ceaaa36f42f2613f4380d94d9c759a9c73c769ee6e0247364632'),
                    Item('py/pycparser', 'pycparser', '3.12', 'BSD-3-Clause', 'a part of cffi',
              PY + 'b6/ae/315bbeee126a769cbde43cf4908acb4b40408d8bf8bbf334dd7368d8dadf/pycparser-3.12-py3-none-any.whl',
              62600, 'a076f3f489b39b43ed13563a1dafe42447445bec2e294154ec5c57fcdda4c85e')],
    ('linux', 12): [Item('py/cryptography', 'cryptography', '51.0.1', 'Apache-2.0 OR BSD-3-Clause', 'fast AES for the PS5 package',
              PY + '80/8f/a699c0a3342b6768ea37952b741634fc60bf541ded9da81ab92daba1f41a/cryptography-51.0.1-cp311-abi3-manylinux_2_28_x86_64.whl',
              4923092, 'da039a0be9bf0d9f45d9993dc73335791f254049fb0acedf83b8af86d6dd99d4'),
                    Item('py/cffi', 'cffi', '2.1.1', 'MIT-0', 'a part of cryptography',
              PY + 'b1/db/dceb9dd5b231e1da801793f8acc9f3c52a7e1afe40bb1aae37e02b0faad5/cffi-2.1.1-cp312-cp312-manylinux2014_x86_64.manylinux_2_17_x86_64.whl',
              221822, 'c1453022f490d2459a11819d83ad1d586e9ff65a12ac3e705ffebd46d3685dcf'),
                    Item('py/pycparser', 'pycparser', '3.12', 'BSD-3-Clause', 'a part of cffi',
              PY + 'b6/ae/315bbeee126a769cbde43cf4908acb4b40408d8bf8bbf334dd7368d8dadf/pycparser-3.12-py3-none-any.whl',
              62600, 'a076f3f489b39b43ed13563a1dafe42447445bec2e294154ec5c57fcdda4c85e')],
    ('linux', 13): [Item('py/cryptography', 'cryptography', '51.0.1', 'Apache-2.0 OR BSD-3-Clause', 'fast AES for the PS5 package',
              PY + '80/8f/a699c0a3342b6768ea37952b741634fc60bf541ded9da81ab92daba1f41a/cryptography-51.0.1-cp311-abi3-manylinux_2_28_x86_64.whl',
              4923092, 'da039a0be9bf0d9f45d9993dc73335791f254049fb0acedf83b8af86d6dd99d4'),
                    Item('py/cffi', 'cffi', '2.1.1', 'MIT-0', 'a part of cryptography',
              PY + '95/95/86342356ff5953b3fb06f7ef7c5bee212d45e770abc7218d451b9148313c/cffi-2.1.1-cp313-cp313-manylinux2014_x86_64.manylinux_2_17_x86_64.whl',
              221824, 'a931079504ecc49efed7744c476a5c343a92fabf66dec2db95edb1b2fdc770e2'),
                    Item('py/pycparser', 'pycparser', '3.12', 'BSD-3-Clause', 'a part of cffi',
              PY + 'b6/ae/315bbeee126a769cbde43cf4908acb4b40408d8bf8bbf334dd7368d8dadf/pycparser-3.12-py3-none-any.whl',
              62600, 'a076f3f489b39b43ed13563a1dafe42447445bec2e294154ec5c57fcdda4c85e')],
    ('linux', 14): [Item('py/cryptography', 'cryptography', '51.0.1', 'Apache-2.0 OR BSD-3-Clause', 'fast AES for the PS5 package',
              PY + '80/8f/a699c0a3342b6768ea37952b741634fc60bf541ded9da81ab92daba1f41a/cryptography-51.0.1-cp311-abi3-manylinux_2_28_x86_64.whl',
              4923092, 'da039a0be9bf0d9f45d9993dc73335791f254049fb0acedf83b8af86d6dd99d4'),
                    Item('py/cffi', 'cffi', '2.1.1', 'MIT-0', 'a part of cryptography',
              PY + 'e9/02/4e7d553a7ac4b4238b38b3c1b80d486e9d4436f8d2acbf87a0997fe3f402/cffi-2.1.1-cp314-cp314-manylinux2014_x86_64.manylinux_2_17_x86_64.whl',
              221525, 'b0431303acaea1089ad4b3e9ce4e6518193def1118d4073ca848635ee4ea2e96'),
                    Item('py/pycparser', 'pycparser', '3.12', 'BSD-3-Clause', 'a part of cffi',
              PY + 'b6/ae/315bbeee126a769cbde43cf4908acb4b40408d8bf8bbf334dd7368d8dadf/pycparser-3.12-py3-none-any.whl',
              62600, 'a076f3f489b39b43ed13563a1dafe42447445bec2e294154ec5c57fcdda4c85e')],
    ('macos-arm64', 12): [Item('py/cryptography', 'cryptography', '51.0.1', 'Apache-2.0 OR BSD-3-Clause', 'fast AES for the PS5 package',
              PY + '49/7f/8e4e67c45d820ac683a7c99e0542f2f2a30cc7431f1233bda41669edbd29/cryptography-51.0.1-cp311-abi3-macosx_11_0_arm64.whl',
              4032048, 'bd30acaa76c9f3a0037cb2a9250558bf207b98b9fc97dc1322654986f8a789c2'),
                          Item('py/cffi', 'cffi', '2.1.1', 'MIT-0', 'a part of cryptography',
              PY + '54/7d/16e5a096677b5e313ca80cd5e5170efa3ea44624a82bb111925522da64b1/cffi-2.1.1-cp312-cp312-macosx_11_0_arm64.whl',
              184719, 'f81b3b8f3d4e343550fa4baa0e479bba9f2d29ce9c2e9b51d1ce1718d7442fcf'),
                          Item('py/pycparser', 'pycparser', '3.12', 'BSD-3-Clause', 'a part of cffi',
              PY + 'b6/ae/315bbeee126a769cbde43cf4908acb4b40408d8bf8bbf334dd7368d8dadf/pycparser-3.12-py3-none-any.whl',
              62600, 'a076f3f489b39b43ed13563a1dafe42447445bec2e294154ec5c57fcdda4c85e')],
    ('windows', 12): [Item('py/cryptography', 'cryptography', '51.0.1', 'Apache-2.0 OR BSD-3-Clause', 'fast AES for the PS5 package',
              PY + '18/83/bf4889a36372945397435ab22b9129de03c8c3c6ae5f511fdb160e97797f/cryptography-51.0.1-cp311-abi3-win_amd64.whl',
              3968981, '4cff43c6fde29acf0466adca952a9be5832e08fc4486d2e2bc500578b15c4854'),
                      Item('py/cffi', 'cffi', '2.1.1', 'MIT-0', 'a part of cryptography',
              PY + 'd9/79/615cc094e2fb508cade7de88d3b4f6c4ec2bab695c97bce9153dc65aadf5/cffi-2.1.1-cp312-cp312-win_amd64.whl',
              185919, 'f53e442b08449d42821fa4a4fba000095af9f62742a500f978a9f557ec44339a'),
                      Item('py/pycparser', 'pycparser', '3.12', 'BSD-3-Clause', 'a part of cffi',
              PY + 'b6/ae/315bbeee126a769cbde43cf4908acb4b40408d8bf8bbf334dd7368d8dadf/pycparser-3.12-py3-none-any.whl',
              62600, 'a076f3f489b39b43ed13563a1dafe42447445bec2e294154ec5c57fcdda4c85e')],
}


def wheels(minor=None, cfg=None):
    """The numpy / Pillow wheels for this Python on this system (none for one without them: M703 then), and the PS5 package's
    cryptography where there is one."""
    if minor is None:  # (2026-12-25) the scripts' Python (core.use_python: 3.12 everywhere), else this one
        minor = core.PY_MINOR or sys.version_info.minor
    if system(cfg) == 'windows':
        base = WIN_WHEELS.get(minor, [])
    elif system(cfg).startswith('macos-'):
        base = MAC_WHEELS.get((system(cfg)[6:], minor), [])
    else:
        base = WHEELS.get(minor, [])
    return base + (PS5_WHEELS.get((system(cfg), minor), []) if base else [])


# The folders of each volume the scripts read (the rest of the 6 GB is never unpacked)
GT4_FOLDERS = ('car', 'wheel', 'piece', 'sound', 'specdb', 'projects', 'race')  # (race: after_fire.mdl, the backfire's flame - Afterfire)
SPECII_FOLDERS = ('car', 'carsound', 'specdb')

# Our patches to the tools, in the source tree (the development repository's patches/; cars-gt3tool_additive.patch is
# proposed there)
GT3TOOL_PATCHES = ('patches/gt3tool_brake_lamps.patch', 'patches/gt3tool_additive.patch')
# (path, folder inside the tool's source): GTPS2ModelTool's own changes, PDTools' (its submodule), the NuGet lock files
MODELTOOL_PATCHES = (('patches/gtps2modeltool.patch', ''), ('patches/pdtools.patch', 'PDTools'),
                     ('patches/gtps2modeltool_lock.patch', ''))


# ---- paths

def work(cfg, *parts):
    return os.path.join(cfg.output, 'work', *parts)


def exports(cfg, *parts):
    """The game's NFS_EXPORTS_DIR."""
    return os.path.join(cfg.output, 'data', 'exports', *parts)


def tool(cfg, *parts):
    return os.path.join(cfg.root, 'Tools', *parts)


def scripts(cfg):
    return os.path.join(cfg.source, 'scripts')


EXE = '.exe' if sys.platform == 'win32' else ''      # (Windows: the tools' programs)


def gt3tool(cfg):
    return tool(cfg, 'build', 'gt3tool', 'gt3tool' + EXE)


def modeltool(cfg):
    return tool(cfg, 'build', 'gtps2modeltool', 'GTPS2ModelTool.dll')


def xdelta3(cfg):
    return tool(cfg, 'prefix', 'bin', 'xdelta3' + EXE)


def specii_image(cfg):
    """The Spec II image: the user's patched one, else the one PatchSpecII makes."""
    d = cfg.disc('mod_patched')
    return d.path if d else work(cfg, 'specii.iso')


def env(cfg):
    """The environment of every development script (scripts/*: their folders from these variables; cars-paths.patch)."""
    e = dict(os.environ)
    gt3 = cfg.disc('cars_2')
    e.update(NFS_EXPORTS_DIR=exports(cfg), GT3TOOL=gt3tool(cfg), GT3_ISO=gt3.path if gt3 else '',
             GT4_EXTRACTED=work(cfg, 'gt4'), GT4_SPECII_EXTRACTED=work(cfg, 'specii'), GTPS2MODELTOOL=modeltool(cfg),
             DOTNET_ROOT=tool(cfg, 'dotnet'), DOTNET_TMP=work(cfg, 'tmp'), DOTNET_CLI_TELEMETRY_OPTOUT='1',
             DOTNET_NOLOGO='1', NFS_ASSETS=work(cfg, 'nfs'), NFS_TEXTURES=work(cfg, 'nfs_textures'),
             GT_SOURCES=work(cfg, 'none'), PYTHONDONTWRITEBYTECODE='1', PYTHONPATH=tool(cfg, 'python'),
             # (the clean-room run, 2026-12-23: the Corvette ZR-1's body - its parts' order - followed Python's per-run string
             # hashing; one seed gives the same files on every run and every machine, as the track builders have)
             PYTHONHASHSEED='0',
             HP2_PLATE_FONT=tool(cfg, 'font_plates', 'NimbusSansNarrow-Bold.otf'),
             FSR_LOGO_FONT=tool(cfg, 'font_logo', 'NimbusSans-BoldItalic.otf'),
             HP2_JP_FONT=tool(cfg, 'font_jp_sans', 'NotoSansCJK-Bold.ttc'),
             HP2_JP_SERIF=tool(cfg, 'font_jp_serif', 'NotoSerifCJK-Regular.ttc'),
             NFS_ROSTER_DIR=os.path.join(cfg.output, 'tables', 'roster'))
    return e


def stamp_ok(path, text):
    try:
        with open(path) as f:
            return f.read().strip() == text
    except OSError:
        return False


def write_stamp(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'w') as f:
        f.write(text + '\n')


def md5_of(path, cancelled=lambda: False):
    h = hashlib.md5()
    with open(path, 'rb') as f:
        while True:
            if cancelled():
                raise StepError('S000')
            b = f.read(1 << 22)
            if not b:
                return h.hexdigest()
            h.update(b)


def want(cfg):
    """Which car sources this install has: {'gt4': bool, 'specii': bool, 'gt3': bool, 'fsr': bool} - a disc in the ISO
    folder, or its cars made by an earlier run (the lead 2026-12-23: once made, an update or re-install needs only the
    Hot Pursuit 2 disc; a car step to be made again, as after an update of the car scripts, asks for its disc then)."""
    have = {'gt4': bool(cfg.disc('cars_1')), 'specii': bool(cfg.disc('mod_patched') or cfg.disc('mod_base')),
            'gt3': bool(cfg.disc('cars_2')), 'fsr': bool(cfg.disc('cars_3'))}
    made = made_sources(cfg)
    return {k: v or k in made for k, v in have.items()}


def missing_discs(cfg):
    """The car discs Modern mode still needs, in plain words ([] when none). The lead 2026-12-24: Modern needs the car
    discs (with only the Hot Pursuit 2 disc it stopped at the cars' tables, which read every car disc); one an earlier
    run already made the cars of counts as present (want())."""
    from .. import discs
    have = want(cfg)
    out = []
    if not have['gt4']:
        out.append('disc SCUS-97328 (v2.00)')
    if not have['specii']:
        out.append('disc SCUS-97436 (the Online Beta, with the mod\'s .xdelta in Mods, or the patched image)')
    elif not cfg.disc('mod_patched') and 'specii' not in made_sources(cfg) and not discs.find_mod_patch(
            cfg.folder('Mods')):
        out.append("the mod's .xdelta (into the Mods folder)")
    if not have['gt3']:
        out.append('disc PBPX-95503 (v1.10)')
    if not have['fsr']:
        out.append('disc SLES-53639 (or SLUS-21290)')
    return out


class CheckCarDiscs(Step):
    """The first step of a Modern build: every car disc is there (D104 at once, not 20 minutes in at the cars' tables)."""
    name = 'Check the car discs'

    def done(self, cfg):
        return False

    def run(self, cfg, log, progress, cancelled):
        gone = missing_discs(cfg)
        if gone:
            raise StepError('D104', 'Modern mode needs: %s.' % '; '.join(gone))
        log('Every car disc is there.')


def disc_path(cfg, key, name):
    """The disc image's path; M721 naming it when only an earlier run's cars stand for it and it must be read again."""
    d = cfg.disc(key)
    if not d:
        raise errors.fail('M721', 'The %s disc image is needed again (its cars are being made anew): put it into the ISO '
                          'folder.' % name)
    return d.path


def made_sources(cfg):
    """The car sources the last finished car step made (exports/.cars_done: STAMP + their names)."""
    try:
        with open(exports(cfg, '.cars_done')) as f:
            words = f.read().split()
    except OSError:
        return set()
    return set(words[1:]) if words[:1] == [STAMP] else set()


# ---- tools

class BuildXdelta(Step):
    """xdelta3 from its source with Tools' compiler: Tools/prefix/bin/xdelta3 (DJW secondary compression, which the
    mod's patch uses; no lzma, no armor: nothing fetched)."""
    name = 'Build xdelta3'

    def done(self, cfg):
        return os.access(xdelta3(cfg), os.X_OK) and libs.stamped(cfg.root, 'xdelta3', libs.stamp_text(ITEMS[0]))

    def run(self, cfg, log, progress, cancelled):
        need(cfg, 'xdelta3_src')
        cmake, ninja, e, args = native(cfg)
        bdir = tool(cfg, 'build', 'xdelta3')
        if os.path.isdir(bdir):
            shutil.rmtree(bdir)
        tc.run([cmake, '-S', libs.source(cfg.root, 'xdelta3_src'), '-B', bdir, '-G', 'Ninja'] + args +
               ['-DCMAKE_BUILD_TYPE=Release', '-DCMAKE_INSTALL_PREFIX=' + tool(cfg, 'prefix'), '-DCMAKE_INSTALL_LIBDIR=lib',
                '-DXD3_BUILD_TESTS=OFF', '-DXD3_BUILD_LIB=OFF', '-DXD3_LZMA_MODE=off', '-DXD3_ARMOR=OFF'],
               e, log, cancelled, 'CMake (xdelta3)')
        progress(0.2)
        tc.run([cmake, '--build', bdir, '--target', 'install', '-j', str(libs.build.jobs(cfg))], e, log, cancelled,
               'xdelta3', progress=lambda f: progress(0.2 + 0.8 * f))
        libs.write_stamp(cfg.root, 'xdelta3', libs.stamp_text(ITEMS[0]))


def native(cfg):
    """(cmake, ninja, environment, CMake options) for a tool built on this system: Tools' clang on Linux; on the Mac the
    game's own cmake/macos.cmake (zig for every compile and link, the SDK, Tools/prefix; its zlib named: Apple's chips
    keep it in prefix/lib-arm64, which FindZLIB does not search)."""
    if system(cfg).startswith('macos-'):
        # (the first Mac run, 2026-12-23) gt3tool's SDL3 needs Apple's frameworks and their SDK headers, which zig does not
        # carry: Apple's own clang with its SDK (the Command Line Tools or Xcode have both); zig stays for the game
        from .. import macos
        sdk = mac_sdk()
        e = macos.env(cfg)
        for k in ('CC', 'CXX', 'AR', 'PS2_MAC_COMPILER'):
            e.pop(k, None)
        return (macos.cmake_exe(cfg), macos.ninja_exe(cfg), e,
                ['-DCMAKE_MAKE_PROGRAM=' + macos.ninja_exe(cfg), '-DCMAKE_C_COMPILER=/usr/bin/clang',
                 '-DCMAKE_CXX_COMPILER=/usr/bin/clang++', '-DCMAKE_OSX_SYSROOT=' + sdk,
                 '-DCMAKE_OSX_ARCHITECTURES=' + macos.arch(cfg), '-DCMAKE_OSX_DEPLOYMENT_TARGET=13.0',
                 # (the first Mac run: Apple's clang fuses a * b + c into one FMA on ARM, x86-64's baseline cannot - gt3tool's
                 # models came out a few roundings apart; no fusing gives Linux's files)
                 '-DCMAKE_C_FLAGS=-ffp-contract=off', '-DCMAKE_CXX_FLAGS=-ffp-contract=off',
                 '-DZLIB_LIBRARY=' + os.path.join(macos.lib_dir(cfg), 'libz.a'),
                 '-DZLIB_INCLUDE_DIR=' + macos.prefix(cfg, 'include')])
    if system(cfg) == 'windows':
        # (2026-12-24) llvm-mingw as for the translator (a program for this PC), without FMA fusing as on the Mac: the same
        # roundings as Linux's gt3tool
        from .. import windows
        return (windows.cmake_exe(cfg), windows.ninja_exe(cfg), windows.env(cfg),
                ['-DCMAKE_MAKE_PROGRAM=' + windows.ninja_exe(cfg), '-DCMAKE_C_COMPILER=' + windows.clang(cfg),
                 '-DCMAKE_CXX_COMPILER=' + windows.clangxx(cfg), '-DCMAKE_C_FLAGS=-ffp-contract=off',
                 # (the first Windows run, 2026-12-24: GT3 Revisited calls std::atoi / std::strtof in 8 files without
                 # <cstdlib>, which Linux's and the Mac's headers bring in by the way; llvm-mingw's libc++ does not)
                 '-DCMAKE_CXX_FLAGS=-ffp-contract=off -include cstdlib', '-DZLIB_ROOT=' + windows.prefix(cfg),
                 # (the laptop, 2026-12-24: gt3tool.exe stopped with 0xC0000135 - libc++.dll and libunwind.dll are only in
                 # Tools' llvm-mingw) the C++ runtime inside the program
                 '-DCMAKE_EXE_LINKER_FLAGS=-static'])
    libs.need_compiler(cfg)
    return libs.cmake(cfg.root), libs.ninja(cfg.root), tc.env(cfg), tc.cmake_args(cfg)


def mac_sdk():
    """Apple's SDK (Command Line Tools or Xcode), with Apple's clang: the Mac's car tools are built with them (gt3tool's
    SDL3 includes and links Apple's frameworks, which zig does not carry; the first Mac run, 2026-12-23). M728 without."""
    try:
        r = subprocess.run(['xcrun', '--show-sdk-path'], capture_output=True, text=True, timeout=60)
        path = r.stdout.strip()
    except (OSError, subprocess.SubprocessError):
        path = ''
    for p in (path, '/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk'):
        if p and os.path.isdir(os.path.join(p, 'System', 'Library', 'Frameworks')) and os.access('/usr/bin/clang', os.X_OK):
            return p
    raise errors.fail('M728')


def use_tools_python(cfg):
    """The setup's own numpy and Pillow (Tools/python, PythonLibs) importable in the setup's process: the damage and police
    steps run their code here (the first Mac run, 2026-12-23: Linux had them only because the machine had them installed)."""
    d = tool(cfg, 'python')
    if os.path.isdir(d) and d not in sys.path:
        sys.path.insert(0, d)


def import_workers(cfg, gb=2.0):
    """Processes at once: one a core (cfg.jobs), at most one per gb GB of the memory free now (the Mac: half its memory),
    1 .. 12. The GT4 imports ~2 GB each, the automatic snow ~3.5 GB."""
    mem = None
    try:
        if sys.platform == 'darwin':
            mem = int(subprocess.run(['sysctl', '-n', 'hw.memsize'], capture_output=True, text=True).stdout) // 2
        elif sys.platform == 'win32':  # (2026-12-24: the memory free now, as /proc/meminfo's MemAvailable)
            import ctypes

            class Status(ctypes.Structure):
                _fields_ = [('length', ctypes.c_ulong), ('load', ctypes.c_ulong), ('total', ctypes.c_ulonglong),
                            ('avail', ctypes.c_ulonglong), ('pagefile', ctypes.c_ulonglong), ('pagefree', ctypes.c_ulonglong),
                            ('virtual', ctypes.c_ulonglong), ('virtualfree', ctypes.c_ulonglong), ('ext', ctypes.c_ulonglong)]
            st = Status(ctypes.sizeof(Status))
            if ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(st)):
                mem = st.avail
        else:
            for line in open('/proc/meminfo'):
                if line.startswith('MemAvailable:'):
                    mem = int(line.split()[1]) * 1024
    except (OSError, ValueError):
        pass
    by_mem = max(1, int(mem // (gb * (1 << 30)))) if mem else 2
    return max(1, min(int(getattr(cfg, 'jobs', 0) or os.cpu_count() or 2), by_mem, 12))


def jobs_digest(cfg, script='gt4_import.py'):
    """The scripts a car's import runs and imports (uptodate.script_closure; a GT4 car's extras too): a car is made again
    when one of THOSE changed (2026-12-24: before, any script of scripts/ - a track script's change remade all 48 cars)."""
    from .. import uptodate
    entries = [script] + ([a[0] for a in GT4_EXTRAS] if script == 'gt4_import.py' else [])
    h = hashlib.sha256()
    for p in uptodate.script_closure([scripts(cfg)], entries):
        h.update(os.path.basename(p).encode() + b'\0' + uptodate.file_sha256(p).encode())
    return h.hexdigest()


def cars_state(cfg):
    """Which run made the cars now in exports: each car job's stamp and the hand-made cars' (their times: a car made again,
    even the same, is the import's raw file until the edits are applied again). The steps after the cars include it."""
    h = hashlib.sha256()
    for p in sorted(glob.glob(exports(cfg, '.jobs', '*'))) + [exports(cfg, '.cars_done'), exports(cfg, '.hand_done')]:
        try:
            h.update(('%s %d\n' % (os.path.basename(p), os.stat(p).st_mtime_ns)).encode())
        except OSError:
            h.update(('%s -\n' % os.path.basename(p)).encode())
    return h.hexdigest()


def job_stamp(cfg, job, extra, digests):
    """A car job's stamp file and the key it must hold (its script, arguments, environment and its scripts' digest)."""
    if job[0] not in digests:
        digests[job[0]] = jobs_digest(cfg, job[0])
    key = hashlib.sha256(repr((job, sorted(extra.items()), digests[job[0]])).encode()).hexdigest()
    return os.path.join(exports(cfg, '.jobs'), re.sub(r'\W', '_', job[1]) + '.' + job[0][:3]), key


def need(cfg, *keys):
    """Raises T201 when a source folder the downloader makes, or this system's CMake / Ninja, is missing."""
    missing = [k for k in keys if not os.path.isdir(libs.source(cfg.root, k))]
    if missing:
        raise StepError('T201', 'These downloads are missing: %s. Download them again on the Downloads page.'
                        % ', '.join(missing))
    for p in native(cfg)[:2]:
        if not os.access(p, os.X_OK):
            raise StepError('T201', '%s is missing. Download it again on the Downloads page.' % os.path.basename(p))


def _item(key, cfg=None):
    return next(it for it in items(cfg) if it.key == key)


def _fresh_copy(src, dst):
    if os.path.isdir(dst):
        shutil.rmtree(dst)
    shutil.copytree(src, dst, symlinks=True)


GIT_STUB = '#!/bin/sh\n# written by the setup: GT3 Revisited\'s CMake asks for git, which a build from source trees never runs\n' \
           'echo "git version 2.0.0"\n'


class BuildGt3tool(Step):
    """gt3tool from GT3 Revisited's source with our two patches (the brake-lamp branch and the car-lamps command; the
    additive overlays tagged in the glTF), libchdr and SDL3 from their pinned sources (no download during the build),
    SDL3 as a console build: Tools/build/gt3tool/gt3tool. Checked: its output equals a GCC build's, byte for byte."""
    name = 'Build the GT3 reader (gt3tool)'

    def stamp(self):
        return libs.stamp_text(*(_item(k) for k in ('gt3r_src', 'libchdr_src', 'sdl3_src'))) + ' fp-contract-off' + \
            (' static' if sys.platform == 'win32' else '')

    def done(self, cfg):
        return os.access(gt3tool(cfg), os.X_OK) and libs.stamped(cfg.root, 'gt3tool', self.stamp())

    def run(self, cfg, log, progress, cancelled):
        need(cfg, 'gt3r_src', 'libchdr_src', 'sdl3_src')
        cmake, ninja, e, cargs = native(cfg)
        src = tool(cfg, 'build', 'gt3r_src')
        _fresh_copy(libs.source(cfg.root, 'gt3r_src'), src)
        for p in GT3TOOL_PATCHES:
            log('patch: ' + p)
            patchfile.apply_file(os.path.join(cfg.source, p), src)
        bdir = os.path.dirname(gt3tool(cfg))
        if os.path.isdir(bdir):
            shutil.rmtree(bdir)
        stub = tool(cfg, 'build', 'git-stub' + ('.cmd' if sys.platform == 'win32' else ''))
        with open(stub, 'w') as f:
            f.write('@echo git version 2.0.0\r\n' if sys.platform == 'win32' else GIT_STUB)
        os.chmod(stub, 0o755)
        args = [cmake, '-S', src, '-B', bdir, '-G', 'Ninja'] + cargs + [
            '-DCMAKE_BUILD_TYPE=Release', '-DGT3R_BUILD_TESTS=OFF', '-DGT3R_FETCH_SDL=ON', '-DGIT_EXECUTABLE=' + stub,
            '-DFETCHCONTENT_FULLY_DISCONNECTED=ON',
            '-DFETCHCONTENT_SOURCE_DIR_LIBCHDR=' + libs.source(cfg.root, 'libchdr_src'),
            '-DFETCHCONTENT_SOURCE_DIR_SDL3=' + libs.source(cfg.root, 'sdl3_src'),
            '-DCMAKE_PREFIX_PATH=' + libs.prefix(cfg.root), '-DZLIB_USE_STATIC_LIBS=ON',
            '-DSDL_SHARED=OFF', '-DSDL_STATIC=ON', '-DSDL_UNIX_CONSOLE_BUILD=ON', '-DSDL_X11=OFF', '-DSDL_WAYLAND=OFF',
            '-DSDL_KMSDRM=OFF', '-DSDL_OPENGL=OFF', '-DSDL_OPENGLES=OFF', '-DSDL_VULKAN=OFF', '-DSDL_PULSEAUDIO=OFF',
            '-DSDL_ALSA=OFF', '-DSDL_PIPEWIRE=OFF', '-DSDL_JACK=OFF', '-DSDL_SNDIO=OFF', '-DSDL_OSS=OFF',
            '-DSDL_LIBUDEV=OFF', '-DSDL_DBUS=OFF', '-DSDL_IBUS=OFF', '-DSDL_HIDAPI=OFF', '-DSDL_TESTS=OFF',
            '-DSDL_EXAMPLES=OFF', '-DSDL_INSTALL=OFF', '-DSDL_LIBURING=OFF', '-DSDL_CAMERA=OFF']
        tc.run(args, e, log, cancelled, 'CMake (gt3tool)')
        progress(0.1)
        tc.run([ninja, '-C', bdir, '-j', str(libs.build.jobs(cfg)), 'gt3tool'], e, log, cancelled,
               'gt3tool', progress=lambda f: progress(0.1 + 0.9 * f))
        libs.write_stamp(cfg.root, 'gt3tool', self.stamp())


class BuildModelTool(Step):
    """GTPS2ModelTool (with its PDTools) from source, with our patches (every callback and each shape's GIF PRIM dumped;
    GT4's UVs; alphas over 0x80 clamped), built with the .NET SDK in Tools: Tools/build/gtps2modeltool/GTPS2ModelTool.dll.
    Its NuGet packages (nuget.org, into Tools/nuget) are checked against the shipped packages.lock.json files (each
    package's SHA-512) by a locked-mode restore. Checked: its dumps equal the development build's, byte for byte.

    The packages include SixLabors.ImageSharp 3.1.6 (the Six Labors Split License 1.0: Apache-2.0 for open-source use:
    GTPS2ModelTool is MIT; we neither ship nor link it - it is downloaded on the user's machine to build a tool)."""
    name = 'Build the GT4 model reader (GTPS2ModelTool)'

    def stamp(self):
        return libs.stamp_text(*(_item(k, self.cfg) for k in ('dotnet', 'gtps2modeltool_src', 'pdtools_src')))

    def done(self, cfg):
        self.cfg = cfg
        return os.path.exists(modeltool(cfg)) and libs.stamped(cfg.root, 'gtps2modeltool', self.stamp())

    def run(self, cfg, log, progress, cancelled):
        self.cfg = cfg
        need(cfg, 'dotnet', 'gtps2modeltool_src', 'pdtools_src')
        src = tool(cfg, 'build', 'gtps2modeltool_src')
        _fresh_copy(libs.source(cfg.root, 'gtps2modeltool_src'), src)
        pd = os.path.join(src, 'PDTools')
        if os.path.isdir(pd):
            shutil.rmtree(pd)
        shutil.copytree(libs.source(cfg.root, 'pdtools_src'), pd, symlinks=True)
        for p, inside in MODELTOOL_PATCHES:
            log('patch: ' + p)
            patchfile.apply_file(os.path.join(cfg.source, p), os.path.join(src, inside))
        e = env(cfg)
        e['NUGET_PACKAGES'] = tool(cfg, 'nuget')
        os.makedirs(e['DOTNET_TMP'], exist_ok=True)
        e['TMPDIR'] = e['DOTNET_TMP']
        dotnet, project = tool(cfg, 'dotnet', 'dotnet' + EXE), os.path.join(src, 'GTPS2ModelTool', 'GTPS2ModelTool.csproj')
        tc.run([dotnet, 'restore', project, '--locked-mode'], e, log, cancelled, 'NuGet restore (locked)')
        progress(0.5)
        tc.run([dotnet, 'build', '-c', 'Release', project, '--no-restore', '-o', os.path.dirname(modeltool(cfg))],
               e, log, cancelled, 'GTPS2ModelTool')
        libs.write_stamp(cfg.root, 'gtps2modeltool', self.stamp())


class PythonLibs(Step):
    """numpy and Pillow for the car scripts: their wheels (downloaded, checked) unpacked into Tools/python, which the
    scripts get on PYTHONPATH (env()). Nothing is installed into the user's Python."""
    name = 'Unpack numpy and Pillow'

    def stamp(self):
        return ' '.join(it.sha256 for it in wheels(cfg=self.cfg))

    def done(self, cfg):
        self.cfg = cfg
        return bool(wheels(cfg=cfg)) and stamp_ok(tool(cfg, 'python', '.done'), self.stamp())

    def run(self, cfg, log, progress, cancelled):
        import zipfile
        self.cfg = cfg
        if not wheels(cfg=cfg):
            raise errors.fail('M703', 'This Python (3.%d) has no numpy / Pillow in this setup version: Python 3.10 to 3.14 '
                            'is needed for the added cars.' % (core.PY_MINOR or sys.version_info.minor))
        dest = tool(cfg, 'python')
        if os.path.isdir(dest):
            shutil.rmtree(dest)
        os.makedirs(dest)
        base = os.path.realpath(dest)
        for it in wheels(cfg=cfg):
            path = download.fetch(it, download.downloads(cfg.root), log, lambda f: None, cancelled)
            with zipfile.ZipFile(path) as z:
                for name in z.namelist():
                    target = os.path.realpath(os.path.join(dest, name))
                    if not target.startswith(base + os.sep):
                        raise StepError('N303', 'A file in %s points outside its folder: %s' % (it.file, name))
                z.extractall(dest)
            log('%s %s unpacked' % (it.title, it.version))
        write_stamp(tool(cfg, 'python', '.done'), self.stamp())


# ---- discs

class PatchSpecII(Step):
    """The mod's .xdelta (Mods/) applied to the Online Beta image: Output/work/specii.iso, checked by the patched
    image's published MD5. A patched image in ISO/ is used as it is (then this step does nothing)."""
    name = "Apply the mod's patch"

    def done(self, cfg):
        if cfg.disc('mod_patched'):
            return True
        return os.path.exists(work(cfg, 'specii.iso')) and stamp_ok(work(cfg, 'specii.iso.md5'), SPECII_MD5)

    def run(self, cfg, log, progress, cancelled):
        from .. import discs
        beta = cfg.disc('mod_base')
        if not beta:
            raise errors.fail('M721', 'The Online Beta image (disc SCUS-97436) is needed for the mod.')
        patch = discs.find_mod_patch(cfg.folder('Mods'))
        if not patch:
            raise errors.fail('M722')
        if not os.access(xdelta3(cfg), os.X_OK):
            raise StepError('T201', 'xdelta3 is not in Tools: run the downloads again.')
        out = work(cfg, 'specii.iso')
        os.makedirs(os.path.dirname(out), exist_ok=True)
        tc.run([xdelta3(cfg), '-d', '-f', '-s', beta.path, patch, out + '.part'], dict(os.environ), log, cancelled,
               'xdelta3')
        progress(0.8)
        log('checking the patched image')
        got = md5_of(out + '.part', cancelled)
        if got != SPECII_MD5:
            os.remove(out + '.part')
            raise errors.fail('M723', 'The patched image has MD5 %s, not %s.' % (got, SPECII_MD5))
        os.replace(out + '.part', out)
        write_stamp(work(cfg, 'specii.iso.md5'), SPECII_MD5)


class ExtractVolume(Step):
    """The folders the car scripts read, out of a GT4 volume (gt4vol.py, GT4 Revisited's reader in Python)."""

    def __init__(self, which):
        self.which = which                     # 'gt4' (disc cars_1) or 'specii'
        self.name = 'Unpack the %s volume' % ('first car disc\'s' if which == 'gt4' else "mod's")

    def image(self, cfg):
        if self.which == 'gt4':
            d = cfg.disc('cars_1')
            return d.path if d else None
        return specii_image(cfg)

    def folders(self):
        return GT4_FOLDERS if self.which == 'gt4' else SPECII_FOLDERS

    def stamp(self, cfg):
        img = self.image(cfg)
        return '%s %s %s' % (STAMP, os.path.getsize(img) if img and os.path.exists(img) else 0, ','.join(self.folders()))

    def done(self, cfg):
        return stamp_ok(work(cfg, self.which, '.done'), self.stamp(cfg))

    def run(self, cfg, log, progress, cancelled):
        img = self.image(cfg)
        if not img or not os.path.exists(img):
            raise errors.fail('M721', 'The disc image for %s is missing.' % self.which)
        try:
            n = gt4vol.extract(img, work(cfg, self.which), self.folders(), log, progress, cancelled)
        except KeyboardInterrupt:
            raise StepError('S000')
        except (gt4vol.FormatError, OSError) as e:
            raise errors.fail('M724', str(e))
        log('%d files unpacked' % n)
        write_stamp(work(cfg, self.which, '.done'), self.stamp(cfg))


def fsr_file(image, name):
    """A file of the FSR disc's archive by its name: FILES.HDR holds each "<name>;1", padding to 4, ffffffff, u32 sector,
    u32 size; the sectors are FILES.DAT's (2048 bytes)."""
    from .. import discs
    iso = discs.read_iso(image)
    if iso is None:
        raise StepError('D102', '%s could not be read as a disc image.' % image)
    hdr = iso.read('FILES.HDR')
    m = re.search(rb'\0' + re.escape(name.encode()) + rb';1', hdr, re.I)
    if not m:
        raise errors.fail('M724', 'The FSR disc has no %s.' % name)
    at = hdr.index(b'\xff\xff\xff\xff', m.end()) + 4
    sector, size = int.from_bytes(hdr[at:at + 4], 'little'), int.from_bytes(hdr[at + 4:at + 8], 'little')
    extent, total = iso.files()[iso.find('FILES.DAT')]
    if sector * 2048 + size > total:
        raise errors.fail('M724', '%s lies outside FILES.DAT.' % name)
    with discs.open_image(image) as f:
        f.seek(extent * 2048 + sector * 2048)
        return f.read(size)


def fsr_unpack(data):
    """A Ford Street Racing model file (3DDATA/*.ps2: u32 size + zlib) unpacked."""
    size = int.from_bytes(data[:4], 'little')
    out = zlib.decompress(data[4:])
    if len(out) != size:
        raise errors.fail('M724', 'The FSR car unpacked to %d bytes, not %d.' % (len(out), size))
    return out


# ---- the cars

def roster(path):
    with open(path) as f:
        return list(csv.DictReader((ln for ln in f if not ln.startswith('#')), delimiter='\t'))


# The hand steps of GT_CAR_PIPELINE.md as fixed recipes: per car, the commands after its import (scripts/<name> with
# arguments; {code} the car's folder). Data files they read are ours and shipped (fills.txt from tuning/gt4_fills,
# badge crops, the roster files). The GT4 cars' extras run for every GT4 car (lamps, lamp eyes, paints, plate parts).
GT4_EXTRAS = (('gt4_lamps.py', '{code}'), ('gt4_lamp_eyes.py', '{code}'), ('gt4_paints.py', '{code}'),
              ('gt4_plate_parts.py', '{code}'))
SHARED = (('gt4_wheels.py',), ('gt4_badges.py',), ('hp2_plates.py',))
TABLE_GENERATORS = (('gt4_specii_sound.py', '--rows'), ('gt4_paints.py', '--tables'), ('swatch_colours.py',),
                    ('addon_chassis.py', '{gt3db}'))


SPECII_BODIES = ('m3_gtr_alms_01',)
NO_RIM = ('slk230_komp_98',)            # (its GT4 rim's dump fails: the GT3 car keeps its own rim)
W12_WHEELS = (('front', ('0.83', '0.34', '-1.315', '0.34', '0.25')), ('rear', ('0.83', '0.35', '1.315', '0.35', '0.30')))
BADGES = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'badge_crops.json')     # the lead's crops (ours)
SETUP_DIR = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def nfs_files(cfg, log, cancelled):
    """The main disc's files the car scripts read: GLOBAL/GLOBALB.BUN (the physics wheels, the skin table: work/nfs) and
    its textures, and CARS/TEXTURES.BIN's (the plates' templates, the NFS cars' rim pictures: work/nfs_textures, as
    nfs_textures.py exports them). Checked: the plate templates equal the development build's."""
    from . import nfsdisc
    disc = nfsdisc.Archive(cfg.disc('main').path)
    # (the first installer run, 2026-12-23) every stand-in car's model too: gt3_import.nfs_tyres reads
    # NFS_ASSETS/CARS/<model car>/GEOMETRY.BIN for the roster's model cars (the 360 Spider's for the Saleen S7)
    models = {r['model_car'] for r in roster(os.path.join(scripts(cfg), 'gt4_roster.tsv'))} | {'CORVETTE'}
    for car in sorted(models):
        f = work(cfg, 'nfs', 'CARS', car, 'GEOMETRY.BIN')
        if not os.path.exists(f):
            os.makedirs(os.path.dirname(f), exist_ok=True)
            with open(f, 'wb') as o:
                o.write(disc.read('CARS\\%s\\GEOMETRY.BIN' % car))
    for path, out in (('GLOBAL\\GLOBALB.BUN', ('GLOBAL', 'GLOBALB')), ('CARS\\TEXTURES.BIN', ('CARS', 'TEXTURES'))):
        f = work(cfg, 'nfs', *path.split('\\'))
        os.makedirs(os.path.dirname(f), exist_ok=True)
        with open(f, 'wb') as o:
            o.write(disc.read(path))
        dest = work(cfg, 'nfs_textures', *out)
        os.makedirs(dest, exist_ok=True)
        tc.run([*core.PY, os.path.join(scripts(cfg), 'nfs_textures.py'), 'export', f, dest], env(cfg), log,
               cancelled, 'nfs_textures.py (%s)' % path)


def body_labels():
    """GT4 labels whose body is made besides the GT4 roster: car_sources.tsv's GT4BODY rows and its GT4 cars made by
    hand (71, 113; 70 has its own recipe), each once."""
    out = []
    with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'car_sources.tsv')) as f:
        for line in f:
            p = line.split('#')[0].split()
            if len(p) >= 3 and (p[1] == 'GT4BODY' or (p[1] == 'GT4' and p[0] in ('71', '113'))) and p[2] not in out:
                out.append(p[2])
    return out


def gt4_code(cfg, label):
    """A GT4 label's model code (gt4_specdb.py's model join, as gt4_import.py finds it)."""
    r = subprocess.run([*core.PY, os.path.join(scripts(cfg), 'gt4_specdb.py'),
                        os.path.join(work(cfg, 'gt4'), 'specdb', 'GT4_US2560'), 'model', label],
                       capture_output=True, text=True, env=core.child_env(env(cfg)))
    m = re.search(r"-> \['(\w+)'", r.stdout)
    if not m:
        raise errors.fail('M725', '%s: no GT4 model code' % label)
    return m.group(1)     # GT4 roster cars whose body comes from the mod's volume (its car/lod)


def run_script(cfg, args, log, cancelled, what, extra=None):
    cmd = [*core.PY, os.path.join(scripts(cfg), args[0])] + list(args[1:])
    e = env(cfg)
    e.update(extra or {})
    tc.run(cmd, e, log, cancelled, what, cwd=scripts(cfg))


def check_modules(cfg):
    missing = [m for m in NEEDS if not glob.glob(tool(cfg, 'python', m, '__init__.py'))]
    if missing:
        raise errors.fail('M703', 'Missing: %s.' % ', '.join(missing))


class ImportCars(Step):
    """Every roster car the user's discs allow: GT3 cars (gt3_import.py), GT4 cars (gt4_import.py, retail or Spec II
    volume as the roster says), the FSR car, then the GT4 extras and the shared files."""
    name = 'Make the added cars'

    def done(self, cfg):
        have = want(cfg)
        if not stamp_ok(exports(cfg, '.cars_done'), STAMP + ' ' + ' '.join(k for k, v in sorted(have.items()) if v)):
            return False
        # (2026-12-24) and every car made from its scripts as they are now: a changed import script makes its cars again
        digests = {}
        for job, extra in self.job_list(cfg, have):
            path, key = job_stamp(cfg, job, extra, digests)
            if not stamp_ok(path, key):
                return False
        return True

    def job_list(self, cfg, have):
        """The import jobs: [((script, label, args...), environment)], in the rosters' order."""
        jobs = []
        if have['gt3']:
            for r in roster(os.path.join(scripts(cfg), 'gt3_roster.tsv')):
                jobs.append(('gt3_import.py', r['label']))
        if have['gt4']:
            for r in roster(os.path.join(scripts(cfg), 'gt4_roster.tsv')):
                specii = r['label'] in SPECII_BODIES
                if specii and not have['specii']:
                    continue
                # (gt4_batch.py's command line; the type is given by the tables, not taken from the code)
                t = type_of(r['label'])
                job = ('gt4_import.py', r['label']) + (('--type', str(t)) if t else ()) + (
                       '--class', r['class'], '--hp', r['hp'], '--model-car', r['model_car'],
                       '--handling', r['handling_car'], '--name', r['name'], '--zero60', r['zero60'],
                       '--source', r.get('source') or 'lod') + (('--popup',) if r.get('popup') == 'yes' else ()) + (
                    ('--gears', r['gears']) if r.get('gears') else ()) + (('--top-mph', r['top_mph']) if r.get('top_mph') else ())
                jobs.append((job, {'GT4_CAR_VOLUME': work(cfg, 'specii')} if specii else {}))
        jobs = [j if isinstance(j[1], dict) else (j, {}) for j in jobs]
        if have['gt4']:
            # the GT4 bodies of GT3 cars (car_sources.tsv GT4BODY) and the GT4 cars made by hand before the batch (71, 113):
            # the body only matters (their rows come from the tables), so one fixed set of donors; the SLK's rim cannot be
            # dumped: body only, as its import of 2026-11-19 (gt4_import.py --no-rim: cars-paths.patch)
            for label in body_labels():
                jobs.append((('gt4_import.py', label, '--class', 'C1', '--hp', '300', '--model-car', 'CORVETTE', '--handling',
                              'CORVETTE', '--type', '200', '--name', 'x', '--zero60', '5') +
                             (('--no-rim',) if label in NO_RIM else ()), {}))
        return jobs

    def run(self, cfg, log, progress, cancelled):
        check_modules(cfg)
        nfs_files(cfg, log, cancelled)
        have = want(cfg)
        os.makedirs(exports(cfg), exist_ok=True)
        if have['gt3']:
            gt3_database(cfg, log, cancelled)
        jobs = self.job_list(cfg, have)
        # (the first full runs, 2026-12-23) the W12, the GT90, the aftermarket wheels (~250, side by side inside), the badges
        # and the plates beside the imports: none reads what an import writes, nor writes what one reads
        import threading
        side_lines, side_error = [], []

        def side():
            try:
                if have['gt4']:
                    self.w12(cfg, side_lines.append, cancelled)
                if have['fsr']:
                    self.fsr(cfg, side_lines.append, cancelled)
                if have['gt4']:
                    for args in SHARED:
                        run_script(cfg, args, side_lines.append, cancelled, args[0])
                    tc.run([*core.PY, '-m', 'portsetup.modern.badges', BADGES], env(cfg), side_lines.append, cancelled,
                           'the badges', cwd=SETUP_DIR)
            except StepError as e:
                side_error.append(e)
        t = threading.Thread(target=side, daemon=True)
        t.start()
        try:
            self.run_jobs(cfg, jobs, log, progress, cancelled)
        finally:
            t.join()
            log('== the W12, the GT90, the wheels, the badges and the plates')
            for line in side_lines:
                log(line)
        if side_error:
            raise side_error[0]
        # swatch_rgb.inc: the paints' swatches measured on the made bodies (swatch_colours.py)
        if have['gt3'] or have['gt4']:
            r = subprocess.run([*core.PY, os.path.join(scripts(cfg), 'swatch_colours.py')], env=core.child_env(env(cfg)),
                               capture_output=True, text=True)
            if r.returncode:
                raise errors.fail('M725', 'swatch_colours.py: ' + r.stderr[-400:])
            with open(os.path.join(env(cfg)['NFS_ROSTER_DIR'], 'swatch_rgb.inc'), 'w') as f:
                f.write(r.stdout)
        write_stamp(exports(cfg, '.cars_done'), STAMP + ' ' + ' '.join(k for k, v in sorted(have.items()) if v))

    def run_jobs(self, cfg, jobs, log, progress, cancelled):
        """The import jobs: the GT3 cars side by side (2026-12-24: one after another they took 2 min here, 8 on the laptop;
        each writes its own car's folder, a rim they share is made under a lock in gt3_import.export_rim), then the GT4
        imports side by side (each writes only its own car's folders; ~40 s each; after the GT3 cars: their rims are GT4's
        too) - one worker a core, as memory allows (~80 MB measured).
        A car made with the same scripts and arguments is skipped (jobs_digest: a stopped run resumes where it was)."""
        import threading
        from concurrent.futures import ThreadPoolExecutor
        digests = {}
        os.makedirs(exports(cfg, '.jobs'), exist_ok=True)
        lock, state = threading.Lock(), {'n': 0, 'error': None}

        def stamp_of(job, extra):
            with lock:
                return job_stamp(cfg, job, extra, digests)

        def one(job, extra):
            if state['error'] or cancelled():
                return
            path, key = stamp_of(job, extra)
            if stamp_ok(path, key):
                with lock:
                    state['n'] += 1
                    log('== car %d / %d: %s (made before)' % (state['n'], len(jobs), job[1]))
                return
            lines = []
            try:
                run_script(cfg, job, lines.append, cancelled, job[0], extra)
                if job[0] == 'gt4_import.py':          # the GT4 extras: lamps, lamp eyes, every paint, its plates
                    code = gt4_code(cfg, job[1])
                    for args in GT4_EXTRAS:
                        run_script(cfg, tuple(a.format(code=code) for a in args), lines.append, cancelled, args[0], extra)
                write_stamp(path, key)
            except StepError as e:
                with lock:
                    if not state['error']:
                        state['error'] = e if e.code == 'S000' else errors.fail('M725', '%s %s: %s' % (job[0], job[1], e))
            with lock:                                  # (each car's lines together in the log)
                state['n'] += 1
                log('== car %d / %d: %s' % (state['n'], len(jobs), job[1]))
                for line in lines:
                    log(line)
                progress(0.9 * state['n'] / max(1, len(jobs)))

        gt3 = [j for j in jobs if j[0][0] != 'gt4_import.py']
        gt4 = [j for j in jobs if j[0][0] == 'gt4_import.py']
        workers = import_workers(cfg, 0.5)       # (measured: a GT4 import peaks near 80 MB; the cores are the limit)
        log('the GT3 cars, then the GT4 cars: %d at once' % workers)
        for group in (gt3, gt4):
            with ThreadPoolExecutor(max_workers=workers) as pool:
                list(pool.map(lambda j: one(*j), group))
        if cancelled():
            raise StepError('S000')
        if state['error']:
            raise state['error']

    def w12(self, cfg, log, cancelled):
        """Car 70 (GT4 w12_tmv_01 / vw__0008), the first GT4 car, made by hand (GT_CAR_PIPELINE.md section 14) - its recipe:
        the showroom model (car/menu) dumped without callbacks, obj_to_gt3m.py with the hand options at GT4's size, the
        stand-in wheels with the hand numbers, GT4's logo, the lamp table of car/lod at scale 1 (2026-12-13). Checked:
        wheels, lamps and logo byte-identical; the body is today's converter's (the 11-11 one differs in 16 bytes too)."""
        code, label = 'vw__0008', 'w12_tmv_01'
        out, w = exports(cfg, code), work(cfg, 'w12')
        os.makedirs(out, exist_ok=True)
        os.makedirs(w, exist_ok=True)
        shutil.copy(work(cfg, 'gt4', 'car', 'menu', code), os.path.join(w, code))
        e = env(cfg)
        e['GT_DUMP_CALLBACKS'] = '0'
        tc.run([tool(cfg, 'dotnet', 'dotnet' + EXE), modeltool(cfg), 'dump', '-i', os.path.join(w, code)], e, log, cancelled,
               'GTPS2ModelTool (car 70)')
        d = os.path.join(w, code + '_dump')
        run_script(cfg, ('obj_to_gt3m.py', os.path.join(d, 'model0.obj'), os.path.join(out, code + '_body.gt3m'), '--yaml',
                         os.path.join(d, 'model_set.yaml'), '--double', '--colour', '1.0', '--glass-alpha', '140'),
                   log, cancelled, 'obj_to_gt3m.py (car 70)')
        for axle, nums in W12_WHEELS:
            run_script(cfg, ('gt_wheel_stub.py', os.path.join(out, '%s_wheel_%s.gt3m' % (code, axle))) + nums,
                       log, cancelled, 'gt_wheel_stub.py (car 70)')
        shutil.copy(work(cfg, 'gt4', 'piece', 'car_logo2', label + '.img'), os.path.join(w, 'car_logo2.img'))
        tc.run([tool(cfg, 'dotnet', 'dotnet' + EXE), modeltool(cfg), 'dump', '-i', os.path.join(w, 'car_logo2.img')], e, log,
               cancelled, 'GTPS2ModelTool (car 70 logo)')
        png = sorted(f for f in os.listdir(w) if f.startswith('car_logo2') and f.endswith('.png'))[0]
        run_script(cfg, ('png_to_rgba.py', os.path.join(w, png), os.path.join(out, 'name_logo.rgba')), log, cancelled,
                   'png_to_rgba.py (car 70)')
        code_py = ('import gt4_lamps as gl, sys\nraw = gl.lamps(%r)\nopen(sys.argv[1], "w").write("".join('
                   '"%%s %%.5f %%.5f %%.5f\\n" %% (n, r["pos"][0], r["pos"][1], r["pos"][2]) for n in gl.LISTS for r in raw[n]))'
                   % code)
        tc.run([*core.PY, '-c', code_py, os.path.join(out, 'lamps.txt')], env(cfg), log, cancelled,
               'the lamp table (car 70)', cwd=scripts(cfg))

    def fsr(self, cfg, log, cancelled):
        """The FSR car (exports/gt90/): its model unpacked from the disc's archive, converted (fsr_to_gtcar.py, the
        default scale), its engine banks taken out and made into sound/engine.fsr (fsr_sound.py; it also writes WAVs
        for listening into work/, never played)."""
        image = disc_path(cfg, 'cars_3', 'Ford Street Racing')
        os.makedirs(work(cfg, 'fsr'), exist_ok=True)
        model = work(cfg, 'fsr', FSR_CAR + '.unpacked')
        with open(model, 'wb') as f:
            f.write(fsr_unpack(fsr_file(image, FSR_CAR + '.ps2')))
        run_script(cfg, ('fsr_to_gtcar.py', model, FSR_CAR), log, cancelled, 'fsr_to_gtcar.py')
        sound = exports(cfg, FSR_CAR, 'sound')
        os.makedirs(sound, exist_ok=True)
        for bank in FSR_BANKS:
            for ext in ('msb', 'msh', 'nps'):
                with open(os.path.join(sound, '%s.%s' % (bank, ext)), 'wb') as f:
                    f.write(fsr_file(image, '%s.%s' % (bank, ext)))
        run_script(cfg, ('fsr_sound.py', sound, FSR_BANKS[0], work(cfg, 'fsr', 'wav')), log, cancelled, 'fsr_sound.py')


FSR_CAR = 'gt90'                        # the FSR disc's car (its 3DDATA model file's name) and our folder for it
FSR_BANKS = ('engine7', 'engine7a')     # its engine banks (fsr_sound.py reads the first; checked: engine.fsr identical)


class HandCars(Step):
    """Cars 67 and 68's GT3 parts (hand_cars.py: the 911 GT3 and the Zonda's, made by hand before the roster)."""
    name = 'Make the two hand-made cars'

    def done(self, cfg):
        return stamp_ok(exports(cfg, '.hand_done'), STAMP)

    def run(self, cfg, log, progress, cancelled):
        # (2026-12-24, the laptop: a packaged Setup has no .py files beside its modules) the source tree's copy first
        script = os.path.join(cfg.source, 'setup', 'portsetup', 'modern', 'hand_cars.py')
        if not os.path.isfile(script):
            script = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'hand_cars.py')
        tc.run([*core.PY, script], env(cfg), log, cancelled, 'hand_cars.py', cwd=scripts(cfg))
        write_stamp(exports(cfg, '.hand_done'), STAMP)


class TestMapBakes(Step):
    """(the lead 2026-12-25: "ship them compressed like the auto snow") the test maps' baked lighting and shadows, ours, shipped
    (data/modern/test_map_bakes.tar.xz + test_map_bakes.json, each file's SHA-256): unpacked into data/bakes/ (looks/<look>/,
    shadows/) where the game reads them (paths::data("bakes/looks")); without them the test maps show EA's lighting."""
    name = 'Put the test maps\' baked lighting in place'

    def pack(self, cfg):
        return os.path.join(cfg.source, 'data', 'modern', 'test_map_bakes.tar.xz')

    def done(self, cfg):
        return not os.path.isfile(self.pack(cfg)) or stamp_ok(os.path.join(cfg.output, 'data', 'bakes', '.bakes_done'), STAMP + ' ' + md5_of(self.pack(cfg)))

    def run(self, cfg, log, progress, cancelled):
        import json
        import tarfile
        with open(os.path.join(cfg.source, 'data', 'modern', 'test_map_bakes.json')) as f:
            shas = json.load(f)
        out = os.path.join(cfg.output, 'data', 'bakes')
        with tarfile.open(self.pack(cfg), 'r:xz') as t:
            for m in t.getmembers():
                parts = m.name.split('/')
                if not m.isfile() or m.name not in shas or '..' in parts or '\\' in m.name or parts[0] not in ('looks', 'shadows'):
                    raise errors.fail('M727', 'test_map_bakes.tar.xz: %s is not in its list' % m.name)
                data = t.extractfile(m).read()
                if hashlib.sha256(data).hexdigest() != shas[m.name]:
                    raise errors.fail('M727', 'test_map_bakes.tar.xz: %s is not the shipped file' % m.name)
                target = os.path.join(out, *parts)
                os.makedirs(os.path.dirname(target), exist_ok=True)
                with open(target + '.tmp', 'wb') as f:
                    f.write(data)
                os.replace(target + '.tmp', target)
        log('the test maps\' bakes: %d files' % len(shas))
        write_stamp(os.path.join(out, '.bakes_done'), STAMP + ' ' + md5_of(self.pack(cfg)))


class Afterfire(Step):
    """(the lead 2026-12-25: the backfire did not work in the PS5 version) Gran Turismo 4's afterfire - its flame, glow and two
    sounds - for the backfire (scripts/gt4_afterfire.py -> exports/backfire/afterfire.bin; without it the game has no backfire).
    Made from the first car disc's race/after_fire.mdl and sound banks, never shipped."""
    name = 'Make the backfire\'s flame and sounds'

    def done(self, cfg):
        # (mix1, 2026-12-25: the sounds as played are made here and written in the file - an older file is made again)
        return stamp_ok(exports(cfg, '.afterfire_done'), STAMP + ' mix1') and os.path.isfile(exports(cfg, os.path.join('backfire', 'afterfire.bin')))

    def run(self, cfg, log, progress, cancelled):
        tc.run([*core.PY, os.path.join(scripts(cfg), 'gt4_afterfire.py')], env(cfg), log, cancelled, 'gt4_afterfire.py', cwd=scripts(cfg))
        if not os.path.isfile(exports(cfg, os.path.join('backfire', 'afterfire.bin'))):
            raise errors.fail('M729', 'gt4_afterfire.py made no exports/backfire/afterfire.bin')
        write_stamp(exports(cfg, '.afterfire_done'), STAMP + ' mix1')


class Exhausts(Step):
    """(the lead 2026-12-25: "while porting the evo I think we forgot its exhaust flame placement from GT4") Gran Turismo 4's own exhaust ends for every
    GT4 car body (scripts/gt4_exhausts.py -> exports/<code>/exhaust.txt; the backfire's flames come out of them - without the file a car's flames come out
    of the pipes of the game's car it is built on). A step of its own: the cars are not made again for it."""
    name = 'Place the GT4 cars\' exhaust flames'

    def done(self, cfg):
        return stamp_ok(exports(cfg, '.exhausts_done'), STAMP + ' exhausts1')

    def run(self, cfg, log, progress, cancelled):
        # (every body: the retail volume's cars, then the Spec II volume's - as their imports read them; a body the volume has not is passed over)
        tc.run([*core.PY, os.path.join(scripts(cfg), 'gt4_exhausts.py')], env(cfg), log, cancelled, 'gt4_exhausts.py', cwd=scripts(cfg))
        if os.path.isdir(work(cfg, 'specii')):
            e = env(cfg)
            e['GT4_CAR_VOLUME'] = work(cfg, 'specii')
            tc.run([*core.PY, os.path.join(scripts(cfg), 'gt4_exhausts.py')], e, log, cancelled, 'gt4_exhausts.py (Spec II)', cwd=scripts(cfg))
        write_stamp(exports(cfg, '.exhausts_done'), STAMP + ' exhausts1')


def edits_dir(cfg):
    return os.path.join(cfg.source, 'data', 'modern', 'car_edits')


class CarEdits(Step):
    """The development build's car files from the setup's own (car_edits.py: our edits to each car, as data, on the end
    of the import; each checked against the file it was made for)."""
    name = 'Apply our edits to the added cars'

    def done(self, cfg):
        return stamp_ok(exports(cfg, '.edits_done'), self.stamp(cfg))

    def stamp(self, cfg):  # (2026-12-24: and the cars they were applied to - made again, they need them again)
        return STAMP + ' ' + md5_of(os.path.join(edits_dir(cfg), 'edits.json')) + ' ' + cars_state(cfg)

    def run(self, cfg, log, progress, cancelled):
        from . import car_edits
        try:
            car_edits.apply(exports(cfg), edits_dir(cfg), log)
        except ValueError as e:
            raise errors.fail('M727', str(e))
        write_stamp(exports(cfg, '.edits_done'), self.stamp(cfg))


class AutoSnow(Step):
    """The automatic snow of every car, ours, shipped (data/modern/auto_snow.tar.xz + auto_snow.json, each file's SHA-256):
    unpacked into exports/auto_snow/ (the lead 2026-12-23: "since they are not game models we can ship it" - computed on
    the player's machine it differed from ours: numpy's maths are not the same on every processor)."""
    name = 'Put the cars\' automatic snow in place'

    def pack(self, cfg):
        return os.path.join(cfg.source, 'data', 'modern', 'auto_snow.tar.xz')

    def done(self, cfg):
        return stamp_ok(exports(cfg, '.auto_snow_done'), STAMP + ' ' + md5_of(self.pack(cfg)))

    def run(self, cfg, log, progress, cancelled):
        import json
        import tarfile
        with open(os.path.join(cfg.source, 'data', 'modern', 'auto_snow.json')) as f:
            shas = json.load(f)
        out = exports(cfg, 'auto_snow')
        os.makedirs(out, exist_ok=True)
        with tarfile.open(self.pack(cfg), 'r:xz') as t:
            for m in t.getmembers():
                if not m.isfile() or m.name not in shas or '/' in m.name or '\\' in m.name:
                    raise errors.fail('M727', 'auto_snow.tar.xz: %s is not in its list' % m.name)
                data = t.extractfile(m).read()
                if hashlib.sha256(data).hexdigest() != shas[m.name]:
                    raise errors.fail('M727', 'auto_snow.tar.xz: %s is not the shipped file' % m.name)
                with open(os.path.join(out, m.name + '.tmp'), 'wb') as f:
                    f.write(data)
                os.replace(os.path.join(out, m.name + '.tmp'), os.path.join(out, m.name))
        log('the automatic snow: %d cars' % len(shas))
        write_stamp(exports(cfg, '.auto_snow_done'), STAMP + ' ' + md5_of(self.pack(cfg)))


class FolderEdits(Step):
    """Our edits to one folder of made files (car_edits.make_folder): the automatic snow, the police skins."""
    def __init__(self, name, what, folder, edits):
        self.name, self.what, self._folder, self._edits = name, what, folder, edits

    def edits(self, cfg):
        return os.path.join(cfg.source, 'data', 'modern', self._edits)

    def stamp(self, cfg):
        return os.path.join(self._folder(cfg), '.edits_done')

    def done(self, cfg):
        m = os.path.join(self.edits(cfg), 'edits.json')
        return not os.path.exists(m) or stamp_ok(self.stamp(cfg), STAMP + ' ' + md5_of(m))

    def run(self, cfg, log, progress, cancelled):
        from . import car_edits
        try:
            car_edits.apply(self._folder(cfg), self.edits(cfg), lambda t: log('%s: %s' % (self.what, t)))
        except ValueError as e:
            raise errors.fail('M727', str(e))
        write_stamp(self.stamp(cfg), STAMP + ' ' + md5_of(os.path.join(self.edits(cfg), 'edits.json')))


def police_edits():
    from . import layout
    return FolderEdits('Apply our edits to the police skins', 'police', layout.cop_skins, 'police_edits')


def snow_edits():
    return FolderEdits("Apply our edits to the cars' snow", 'snow', lambda cfg: exports(cfg, 'auto_snow'), 'snow_edits')


class SpecIISounds(Step):
    """The mod's engine sound banks where the game reads them: exports/gt4_specii/extracted/carsound."""
    name = "Place the mod's engine sounds"

    def done(self, cfg):
        return stamp_ok(exports(cfg, 'gt4_specii', '.done'), STAMP)

    def run(self, cfg, log, progress, cancelled):
        src, dst = work(cfg, 'specii', 'carsound'), exports(cfg, 'gt4_specii', 'extracted', 'carsound')
        if not os.path.isdir(src):
            raise errors.fail('M721', "The mod's volume was not unpacked.")
        if os.path.isdir(dst):
            shutil.rmtree(dst)
        shutil.copytree(src, dst)
        write_stamp(exports(cfg, 'gt4_specii', '.done'), STAMP)


TEMPLATES = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'tables')     # <name>.inc.in, shipped (ours)
SOURCES = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'car_sources.tsv')


def tables(cfg, *parts):
    """Output/tables/roster: the filled tables. The game's build gets Output/tables on its include path, so
    native/*.cpp's #include "roster/<name>.inc" finds them (the source tree has none: without them Original builds,
    __has_include, and Modern has no added cars)."""
    return os.path.join(cfg.output, 'tables', 'roster', *parts)


def type_of(label):
    """The car type car_sources.tsv gives a GT4 label (its import.txt then names the type the tables give it), or None."""
    for line in open(SOURCES):
        p = line.split()
        if len(p) >= 3 and not line.startswith('#') and p[1] == 'GT4' and p[2] == label:
            return int(p[0])
    return None


def gt3_database(cfg, log, cancelled):
    """GT3's colour database and car list (exports/gt3db) off the GT3 disc, once: the tables step reads them before the import."""
    if os.path.isfile(exports(cfg, 'gt3db', 'database', 'carcolor.db')) and os.path.isfile(exports(cfg, 'gt3db', 'csv', 'cars.csv')):
        return
    tc.run([gt3tool(cfg), 'extract', disc_path(cfg, 'cars_2', 'Gran Turismo 3'), 'database/carcolor', exports(cfg, 'gt3db')],
           env(cfg), log, cancelled, 'gt3tool extract')
    tc.run([gt3tool(cfg), 'db', cfg.disc('cars_2').path, exports(cfg, 'gt3db', 'csv')],
           env(cfg), log, cancelled, 'gt3tool db')


class Tables(Step):
    """native/roster/*.inc for the game build, into Output/tables/roster: every template (tables/*.inc.in) filled with
    the values read from the user's discs (cartables.py: the development scripts' own readers and formulas: the
    catalogue's and SpecDB's numbers, paint names and colours, sound banks, the redlines, curves and gears their
    generators derive); swatch_rgb.inc by swatch_colours.py from the made bodies. Checked on this machine's discs:
    each table equals the development repository's, its comments left out (they may carry disc numbers in words)."""
    name = "Write the added cars' tables"

    def stamp(self):
        h = hashlib.sha256()
        for name in sorted(os.listdir(TEMPLATES)) + [SOURCES]:
            with open(os.path.join(TEMPLATES, name) if not os.path.isabs(name) else name, 'rb') as f:
                h.update(f.read())
        return STAMP + ' ' + h.hexdigest()

    def done(self, cfg):
        return stamp_ok(tables(cfg, '.done'), self.stamp())

    def run(self, cfg, log, progress, cancelled):
        import json
        from . import nfsdisc
        os.makedirs(tables(cfg), exist_ok=True)
        if want(cfg)['gt3']:
            gt3_database(cfg, log, cancelled)   # (the GT3 rows' paints and sizes: read before the import makes the cars)
        # the main disc's physics table (the scripts' physics_radius / nfs_skins read GLOBAL/GLOBALB.BUN)
        glob_b = work(cfg, 'nfs', 'GLOBAL', 'GLOBALB.BUN')
        if not os.path.exists(glob_b):
            os.makedirs(os.path.dirname(glob_b), exist_ok=True)
            with open(glob_b, 'wb') as f:
                f.write(nfsdisc.Archive(cfg.disc('main').path).read('GLOBAL\\GLOBALB.BUN'))
        out = work(cfg, 'table_values.json')
        cmd = [*core.PY, '-m', 'portsetup.modern.cartables', scripts(cfg), SOURCES, out]
        tc.run(cmd, env(cfg), log, cancelled, 'the cars\' table values',
               cwd=os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
        progress(0.6)
        with open(out) as f:
            vals = {int(k): v for k, v in json.load(f).items()}
        for name in sorted(os.listdir(TEMPLATES)):
            if not name.endswith('.inc.in'):
                continue
            with open(os.path.join(TEMPLATES, name)) as f:
                tpl = f.read()
            try:
                text = rows.fill(tpl, vals)
            except KeyError as e:
                raise errors.fail('M726', '%s: %s' % (name, e))
            with open(tables(cfg, name[:-3]) + '.tmp', 'w') as f:
                f.write(text)
            os.replace(tables(cfg, name[:-3]) + '.tmp', tables(cfg, name[:-3]))
            log('written: roster/' + name[:-3])
        write_stamp(tables(cfg, '.done'), self.stamp())


def download_steps(cfg):
    """The downloads for the cars (only when Modern mode is chosen)."""
    # (2026-12-25) the tools' sources left out when this system's ready-built tools are in the setup (prebuilt.py)
    from .. import prebuilt
    skip = prebuilt.replaced_downloads(cfg)
    return [download.Download(it) for it in items(cfg) if it.key not in skip]   # (the wheels: fetched by PythonLibs, by the Python in use)


def build_steps(cfg):
    """After toolchain.ClangConfig and libs.BuildZlib (Tools' compiler and zlib), before build.Translate (the tables)."""
    have = want(cfg)
    steps = [BuildXdelta()] if have['specii'] and not cfg.disc('mod_patched') else []
    if have['gt3']:
        steps.append(BuildGt3tool())
    if have['gt4']:
        steps += [BuildModelTool(), ExtractVolume('gt4')]
    if have['specii']:
        steps += [PatchSpecII(), ExtractVolume('specii'), SpecIISounds()]
    steps += [PythonLibs(), Tables(), ImportCars()]
    if have['gt3'] and have['gt4']:
        steps.append(HandCars())
    # (the edits are made against the import of every car disc: with one left out, its cars are not ours anyway)
    if all(have.values()):
        steps.append(CarEdits())
    return steps
