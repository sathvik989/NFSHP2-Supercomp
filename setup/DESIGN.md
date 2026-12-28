# The setup: design

A simple, universal window (Tkinter; Python 3 standard library only) that turns the user's own disc images into the
PC game. Version 1: Original mode, Linux; it needs only one disc (the game, of any region: SLUS-20362, SLES-50731, SLPM-67527, SLPM-65181; `portsetup/regions.py` puts its program into the US layout). The other discs are
recognised and listed for Modern mode (a later version).

## Files

    setup/
      port_setup.py          the entry: `python3 setup/port_setup.py [--cli] [--root FOLDER]` (window by default)
      setup.sh, Setup.command, Setup.cmd   start files for Linux, macOS, Windows
      portsetup/core.py       Config, Disc, the user's folders, Step / run_steps (a thread, a log, cancel), setup.json
      portsetup/discs.py      reads ISO 9660 images, identifies a disc by its boot program's SHA-1
      portsetup/build.py      the build steps (check tools, the disc's program, translate, runtime, game, launcher)
      portsetup/gui.py        the window: Welcome, Your discs, Options, Build, Done
      tests/                unittest, one file per module

## What the setup reads from the source tree

`native/` (with the release's lists entries / hooks / toggles / remaps), `tools/ps2-native-recomp/` (the translator
and the runtime), `scripts/fast_regions.py` and `scripts/iop_recomp.py` (standard library only).

## The user's folder (made on the first run)

    <root>/ISO/        disc images (any names)
    <root>/Mods/       the mod's .xdelta and later mods
    <root>/Tools/      the build tools the setup downloads (removable after the build)
    <root>/Output/     what the setup makes: build/, generated/, game/, run/, play.sh
    <root>/Logs/       one log per run (setup-<date>-<time>.log): no user names or folders in it, safe to share
    <root>/Saves/      the memory card
    <root>/setup.json  what was found and built

## Rules for the code

- Standard library only, Python 3.10+. Plain, short code; comments describe what the code does.
- Never change the user's system: no installs, nothing written outside <root> and the setup's own folder.
- Game data never goes into the source: the only facts about the discs are the boot programs' names and SHA-1s.
- Tests never start the game and never write outside temporary folders.
- Every failure raises StepError(code, text) with a code from core.ERRORS (docs/ERRORS.md lists them); the code, its
  title and what to do are in the log and on screen. Codes are never reused or renumbered.
