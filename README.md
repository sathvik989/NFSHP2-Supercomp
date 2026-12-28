# NFSHP2 Supercomp

**Need for Speed: Hot Pursuit 2 (PS2), rebuilt as a native PC game.** The original game's code, translated to run natively on
Windows, macOS and Linux (and as a PS5 package), with a modern renderer around it: any resolution, ultrawide, high frame rates,
and ray-traced reflections and lighting.

> Alpha 0.1. Expect rough edges.

## What you get

**Graphics**
- Native PC renderer: Windows, macOS and Linux
- Any resolution, from 720p up to 4K and beyond
- Any aspect ratio: 4:3, 16:9, 21:9 and 32:9 ultrawide
- Windowed, fullscreen or borderless window
- Up to 120 fps, natively (no frame generation)
- HDR output
- A Graphics page in Options: presets, resolution, aspect ratio, ray tracing on or off
- Ray-traced reflections on every car
- Ray-traced sun shadows
- Ray-traced bounce light
- Car headlights, fog lights, tail, brake and reverse lights that light the road at night
- Photo mode, from the pause menu

**Cars**
- Dozens of added cars from Gran Turismo 4, Gran Turismo 4 Spec II, Gran Turismo 3 and Ford Street Racing (from your own discs)
- Police versions of the added cars, with their own liveries
- Each added car with its own engine sound
- Backfire: Gran Turismo 4's exhaust flame and sound, on gear changes and lifting off the throttle
- Customize: rims from Gran Turismo 4's wheel makers, in small, medium and large (L1 in the car select)
- Number plates, damage and scuffs on the added cars
- Japanese number plates on the Japanese cars
- Working lamps on every added car, with fog lights and pop-up headlights where the car has them

**Tracks**
- New tracks: Palm City Street, Parkland Curve, Canyon Circuit and Wine Country, each with its own other time of day
- Snow versions of the Parklands and Alpine tracks, and of National Forest
- Night versions of Palm City and Alpine Trail (needs ray tracing)
- Track Editor, in Extras
- Test maps with baked lighting, in Extras (needs ray tracing)

**Modes**
- Up to 16 cars in a race
- Split screen for up to 4 players, with player colours
- LAN play: host or join between Windows, macOS and Linux, with a lobby, a track vote and every player's own car
- Ghost car in Free Run: race against your own best lap
- New Championship events: mixed knockout, time to beat and more
- Records by car class, kept in your save

**Controls and menus**
- Keyboard support, with separate layouts for the menus and for driving
- Button prompts that follow the device you use: DualSense, Xbox controller or keyboard
- Controller and keyboard as one player or as two (the Controller page's Manage row)
- Names for players 3 and 4
- Four save slots, with autosave

**Sound**
- Discrete surround sound, from 3.1 up to 9.1.4
- Your own MP3s in races (D-pad down for the next song)

**Install**
- One installer for each system that builds the game from your discs
- A PS5 package, made by the same installer

## What you need

**You need your own discs.** No game files are included or downloaded; the installer builds everything from the disc images you
dump yourself.

| Disc | Needed for |
|---|---|
| Need for Speed: Hot Pursuit 2 (PS2; the USA, Europe, Korea or Asia disc) | the game itself - **required** |
| Gran Turismo 4 (USA, v2.00) | the added cars |
| Gran Turismo 4 Spec II **v1.10** (the image, or the GT4 Online Beta SCUS-97436 with the Spec II v1.10 `.xdelta` in the Mods folder) | more added cars and their engine sounds |
| Gran Turismo 3: A-Spec (USA, v1.10) | more added cars, the Porsche 911 GT3 among them |
| Ford Street Racing (Europe) | the Ford GT90 |

The images as `.iso`; Ford Street Racing, a CD, also as `.bin` with its `.cue`.

## Install

1. Download the installer for your system from **Releases** (Windows `.zip`, macOS `.dmg`, Linux `.AppImage`: Ubuntu 22.04
   or as new).
2. Run it, point it at the folder with your disc images, and choose where to install.
3. It downloads its build tools, builds the game on your machine and installs a **Need For Speed Hot Pursuit 2** folder you start
   like any PC game. The first install takes a while; later updates are much quicker.

The PS5 package is made by the same installer (tick *PS5 package*).

## Status

Alpha. Known issues are listed in the Issues tab.

## Reporting a problem

**Problem report:** when the game starts, tick **Diagnostics** in its start window, then play until the problem happens again. When
the game closes (or crashes), it saves a problem report: a zip in the game's `Saves/reports` folder (**Open the reports folder** in the
start window). Attach the newest one to your issue. It holds your system details, the game's settings and log and your controller
presses - folder paths, your account and computer names are removed.

Open a new issue in the **Issues** tab (choose *Bug report*) and include:

1. **Your PC**: CPU, graphics card, RAM, operating system and version (e.g. Windows 11 24H2, macOS 15, SteamOS / Ubuntu 24.04),
   graphics driver version if you know it
2. **Where it happened**: the installer (which page) or the game (which menu, mode, track and car)
3. **Your settings**: resolution, aspect ratio, display mode (windowed / fullscreen / borderless), Ray Tracing on or off
4. **What happened**, and what you expected instead
5. **How to make it happen again**, step by step, if you can
6. **A screenshot or short video**, if it helps

One problem per issue, please. Suggestions are welcome too: choose *Suggestion*.

## Credits

Built on the work of these projects - thank you:

- [ps2-native-recomp](https://github.com/exoteric33/ps2-native-recomp) by Samir Nuri (MIT) - the PS2 recompiler this port is built on
- [Play!](https://github.com/jpd002/Play-) by Jean-Philip Desjardins (BSD) - the video decoder's tables
- [GTPS2ModelTool](https://github.com/Nenkai/GTPS2ModelTool) and [PDTools](https://github.com/Nenkai/PDTools) by Nenkai - reading the Gran Turismo car models
- [GT4-revisited](https://github.com/matt-pulsipher/GT4-revisited) and [GT3-revisited](https://github.com/matt-pulsipher/GT3-revisited) (MIT) - Gran Turismo's formats
- [wgpu](https://github.com/gfx-rs/wgpu-native) and naga - the renderer's graphics layer and shaders
- [SDL](https://github.com/libsdl-org/SDL) - windows, controllers and sound
- [MoltenVK](https://github.com/KhronosGroup/MoltenVK) and [Vulkan-Headers](https://github.com/KhronosGroup/Vulkan-Headers) - Vulkan, and Vulkan on macOS
- [minimp3](https://github.com/lieff/minimp3) - your own MP3s in races
- [SIMDe](https://github.com/simd-everywhere/simde), [zlib](https://github.com/madler/zlib), [libchdr](https://github.com/rtissera/libchdr), [xdelta](https://github.com/jmacd/xdelta), [jemalloc](https://github.com/jemalloc/jemalloc), [libexpat](https://github.com/libexpat/libexpat), [libxkbcommon](https://github.com/xkbcommon/libxkbcommon), the [Mozilla CA certificate list](https://curl.se/docs/caextract.html) (MPL-2.0, the installer's fallback for downloads)
- The build tools the installer downloads: [LLVM](https://github.com/llvm/llvm-project), [llvm-mingw](https://github.com/mstorsjo/llvm-mingw), [Zig](https://ziglang.org), [Rust](https://www.rust-lang.org), [CMake](https://github.com/Kitware/CMake), [Ninja](https://github.com/ninja-build/ninja), [python-build-standalone](https://github.com/astral-sh/python-build-standalone), .NET
- The PS5 package: [ps5-pkgkit](https://github.com/BlackBearRevived/ps5-pkgkit), and mihawk-99's [PS5 Payload SDK](https://github.com/mihawk-99/PS5_PayloadSDK), [PS5 Mesa](https://github.com/mihawk-99/PS5_Mesa) and [PS5 Vulkan](https://github.com/mihawk-99/PS5_Vulkan)
- Button prompts: [Kenney](https://kenney.nl) Input Prompts (CC0)
- Fonts: URW base35 (Nimbus Sans) and Noto CJK

## Legal

This is a fan project, not affiliated with or endorsed by Electronic Arts, Sony Interactive Entertainment, Polyphony Digital,
Empire Interactive or Ford. It contains no game code or data from any of these games; you must own the original discs. Need for Speed and Hot
Pursuit are trademarks of Electronic Arts; Gran Turismo is a trademark of Sony Interactive Entertainment.

