<div align="center">

<!-- Header image: change only this line -->
<img src="docs/vita/logo.png" alt="Burnout 3: Takedown" width="480">

### Burnout 3: Takedown, native on the PS Vita

The PS2 game as a real PS Vita program: the Vita's full 960x544 screen, up to 60 frames a second,<br>
your own music and saves. **No emulator.**

**Built on [burnout3-native](https://github.com/u0rhs/burnout3-native) by [u0rhs](https://github.com/u0rhs)** (MIT licence)

<p align="center">
  <a href="#how-it-works"><img alt="Game code: native ARM" src="https://img.shields.io/badge/game%20code-native%20ARM-2ea043?style=for-the-badge&labelColor=0d1117"></a>
  <a href="#how-it-works"><img alt="Emulation: none" src="https://img.shields.io/badge/emulation-none-a371f7?style=for-the-badge&labelColor=0d1117"></a>
  <a href="#build-it-yourself"><img alt="Builds: reproducible" src="https://img.shields.io/badge/builds-reproducible-388bfd?style=for-the-badge&labelColor=0d1117"></a>
</p>

<p align="center">
  <a href="#what-you-need"><img alt="PS Vita and PS TV: GXM" src="https://img.shields.io/badge/PS%20Vita-GXM-0070d1?style=flat-square&labelColor=0d1117"></a>
  <a href="#what-you-need"><img alt="Game disc: NTSC-U" src="https://img.shields.io/badge/disc-NTSC--U%20SLUS--21050-f0b400?style=flat-square&labelColor=0d1117"></a>
  <a href="LICENSE"><img alt="License: MIT (the port's own code)" src="https://img.shields.io/badge/license-MIT-2ea043?style=flat-square&labelColor=0d1117"></a>
</p>

<p align="center">
  <a href="../../releases"><b>⬇️ Download</b></a> &nbsp;·&nbsp;
  <a href="#install-and-play"><b>Install</b></a> &nbsp;·&nbsp;
  <a href="#screenshots">Screenshots</a> &nbsp;·&nbsp;
  <a href="#controls">Controls</a> &nbsp;·&nbsp;
  <a href="#settings">Settings</a> &nbsp;·&nbsp;
  <a href="#known-issues">Known issues</a> &nbsp;·&nbsp;
  <a href="#build-it-yourself">Build it yourself</a> &nbsp;·&nbsp;
  <a href="#credits">Credits</a>
</p>

</div>

| 🧬 **0** | 🖥️ **960 x 544** | ⚡ **Up to 60** | ✨ **2x** |
|:-:|:-:|:-:|:-:|
| <sub>chips emulated: the game's code is compiled for the Vita's own processor</sub> | <sub>the Vita's full resolution, never lowered</sub> | <sub>frames a second; busy scenes and crashes run slower</sub> | <sub>anti-aliasing</sub> |

> [!IMPORTANT]
> **You need your own copy of the game.** We don't supply the ISO or any game files: the port reads the files of your own
> Burnout 3: Takedown disc (PS2, **USA / NTSC-U, SLUS-21050**). PAL and Japanese discs do not work.

## Screenshots

<p align="center">
  <img src="docs/vita/road-rage.jpg" alt="Road Rage: grinding a rival on the highway" width="49%">
  <img src="docs/vita/crash-mode.jpg" alt="Crash Mode: a taxi flips over the car" width="49%">
  <img src="docs/vita/sunset.jpg" alt="A race through an Asian city at sunset" width="49%">
  <img src="docs/vita/snow.jpg" alt="Drifting through a snowy European city" width="49%">
  <img src="docs/vita/tanker.jpg" alt="Crash Mode: heading for a fuel tanker" width="49%">
  <img src="docs/vita/coast.jpg" alt="Near misses at 188 mph on the European coast" width="49%">
</p>

<sub>Captured on a PS Vita at 960x544. The game's own assets come from the player's disc and are shown here only to
illustrate the port.</sub>

## What you need

- A PS Vita or PS TV with homebrew enabled (HENkaku / h-encore / Enso) and VitaShell.
- `libshacccg.suprx` (the system's shader compiler) at `ur0:data/external/libshacccg.suprx`: install ShaRKF00D (from
  VitaDB) and run it once; it extracts the file for you.
- About 2.7 GB free on `ux0:` for the disc's files, plus at least 300 MB for caches, saves and logs.

> [!TIP]
> **Strongly recommended: the [CapUnlocker](https://github.com/GrapheneCt/CapUnlocker) plugin.** It lets the game use the
> Vita's fourth processor core. Put its `.skprx` file in `ur0:tai/`, add its path under `*KERNEL` in
> `ur0:tai/config.txt` and restart the Vita. The game runs without it, but slower: two test races averaged about 45 and
> 36 fps instead of 57 and 53.

## Install and play

1. Get `Burnout3-Vita-v1.0.0.vpk` from the [Releases page](../../releases) (or [build it yourself](#build-it-yourself))
   and install it with VitaShell. The bubble is called "Burnout 3" (title ID BTRC00001).
2. On the PC, open your Burnout 3 ISO with 7-Zip (or similar) and copy **all** of its files and folders (`SYSTEM.CNF`,
   `SLUS_210.50`, `DATA`, `TRACKS`, `SOUND`, ...) to the Vita, into

   ```
   ux0:data/burnout3/disc/
   ```

   (VitaShell's FTP or USB mode). When you are done, `ux0:data/burnout3/disc/SYSTEM.CNF` must exist. Copy the files
   inside the ISO, not the `.iso` file itself.
3. Start "Burnout 3". The first start shows BUILDING CACHE for a few minutes (the shaders are compiled once and
   kept), and the first race on each track loads longer (its cache is made once).

If the shader compiler or the game files are missing, or the disc is not the NTSC-U one, the game shows a screen that
says what is wrong, then exits when you press a button.

## Controls

| | PS Vita |
|:--|:--|
| Accelerate / brake | Cross / Square |
| Steer | Left stick or D-pad |
| Boost | R |
| Crashbreaker | R while it is on offer, or the top right of the rear touch panel |
| Camera / look back | Triangle / L |
| Skip the music track | Top left of the rear touch panel |
| Pause | Start |

The buttons can be changed in SETTINGS > CONTROLS > BINDINGS, and the rear touch panel can be switched off on the
CONTROLS page.

## Settings

**SETTINGS > DISPLAY > FRAME RATE:**

| | |
|:--|:--|
| **60** (the default) | Up to 60 frames a second |
| **45** | At most 45, evenly paced |
| **30** | A steady 30 |
| **60/30** | 60, dropping to a steady 30 while the picture is too heavy |

The game always runs at full speed. The other graphics options are fixed at the Vita's tuned defaults.

Everything is under `ux0:data/burnout3/`:

| | |
|:--|:--|
| `card/` | Your saves: back this up |
| `music/` | Your own music: MP3, FLAC, Ogg Vorbis or WAV (SETTINGS > AUDIO > MUSIC FOLDER) |
| `vita_settings.ini` | Your settings; delete it to go back to the defaults |
| `shadercache/`, `cache/`, `carsets/` | Caches, safe to delete |
| `logs/` | Logs for bug reports |

## Known issues

- Takedowns, crash replays and very big crashes / pile-ups can drop to about 30 frames a second (FRAME RATE 60/30
  then holds a steady 30 and returns to 60 by itself).
- FRAME RATE 45 can look uneven for a moment at the start of a race and in crashes.
- The first race on each track loads longer (its cache and traffic cars are prepared once).
- One player only: there is no MULTIPLAYER entry.
- Photo mode and ONLINE are hidden: they are not available on the Vita.

**Reporting a bug:** if the game closes or stops, the reason is in `ux0:data/burnout3/logs/` (`run_play.log`,
`last_crash.txt`, ...). Please attach those files, and `build_report.txt` if you built the VPK yourself.

## Build it yourself

You make the VPK on a Windows PC from **your own** disc image. The build reads one file from it, regenerates the game's
code from the public decompilation and compiles it. **No game code and none of the disc's files are in this
repository**; the only game artwork is the bubble's pictures (`vita/livearea`) and this page's. The build is reproducible: your
`eboot.bin` comes out byte for byte the same as the official one.

You need Windows 10 1803 or newer (64-bit), about 3 GB of free disk space, an internet connection and 1-3 hours, almost
all of it compiling. No admin rights are needed and nothing is installed system-wide.

1. Download this repository (Code > Download ZIP, or `git clone`) and unpack it into a folder with a short, plain path,
   e.g. `C:\Burnout3-Native-Vita` (no spaces).
2. **Drag your disc image onto `build_from_iso.bat`** in that folder, or run

   ```
   build_from_iso.bat C:\path\to\Burnout3.iso
   ```

   A plain `.iso`, a raw `.bin` / `.cue` or a folder with the disc's files works.
3. Leave the window open until it says `Finished.` You can close it at any time and drag the same image onto the
   `.bat` again later: it continues where it stopped.
4. The finished `Burnout3-Vita.vpk` is in the `release\` folder, with `build_report.txt`. When the report says
   `official eboot.bin sha256 ...: SAME`, your build is byte for byte the official one.

<details>
<summary><b>What it downloads, and where it works</b></summary>
<br>

Everything the build downloads (VitaSDK, CMake, Ninja, zlib, the public decompilation, the companion repo
**Burnout3-Vita-Portlibs** and, if no Python 3.10+ is installed, a pinned Python) is checked against a hash pinned in
`tools/release/toolchain.json` before it is used.

Only `SLUS_210.50` is read from your disc, and it never leaves the work folder. That is `build\` in this folder (about
1.7 GB; delete it once the VPK is made). If this folder's path is too long for the compilers or has spaces, the build says
so and works in `%LOCALAPPDATA%\b3vb` or `C:\b3vb` instead.

Options, the steps, the work folder rules and troubleshooting: [docs/BUILDING.md](docs/BUILDING.md).

</details>

<details>
<summary><b>What is where in this repository</b></summary>
<br>

| Folder | What it holds |
|---|---|
| `build_from_iso.bat` | drag your disc image onto this to build |
| `build/`, `release/Burnout3-Vita.vpk` | made by the build: the work folder and the finished VPK |
| `tools/release/` | `bootstrap.py` (the build, step by step) and its pins (`toolchain.json`) |
| `vita/` | the Vita build (`CMakeLists.txt`, the `vita-release` preset in `CMakePresets.json`), the GXM renderer, shaders |
| `src/`, `include/` | the port: platform layer, renderer, audio, settings, asset readers |
| `tools/native/`, `tools/decomp2host/`, `config/`, `release/` | the generators that turn the decomp and your disc's executable into the game's C++ (`gen/`), their settings, and the hashes the regenerated code is checked against |
| `docs/` | `BUILDING.md` and this page's pictures |

The game-derived port code (the RenderWare / Sony library ports, the hand-written native hot paths and a few headers
that mirror the game's code) is kept in the companion repo **Burnout3-Vita-Portlibs**, which `build_from_iso.bat`
downloads and checks by its content hash. The game's own code (`gen/`) is regenerated on your PC and never published.

</details>

## How it works

- 🧩 **Game code**: the game's code from the public decompilation, translated to C++ and compiled ahead of time for the
  Vita's ARM processor. There is no PS2 emulator inside.
- 🖥️ **Platform layer**: threads, timers, files, pads, saves, movies and sound, from
  [burnout3-native](https://github.com/u0rhs/burnout3-native), adapted to the Vita.
- 🎨 **Renderer**: reads each frame's scene from the game's memory and draws it with GXM, the Vita's own graphics
  interface.
- ⚙️ **Vita work**: the game's threads, drawing and memory use were reworked to fit the Vita's processor cores, GPU and
  memory.

## Credits

**This port is built on [burnout3-native](https://github.com/u0rhs/burnout3-native) by
[u0rhs](https://github.com/u0rhs) and its contributors**, the native Windows, Linux and macOS port of the game. Its
platform layer, game code translation, settings and tools are the base of this one, used under its MIT licence. If you want to
play on a computer, get it there. Please report problems with the Vita version here, not to them.

Thank you also to:

- the [burnout3-retail-decomp](https://github.com/u0rhs/burnout3-retail-decomp) decompilation, which the game's code is
  regenerated from;
- everyone in [burnout3-native's acknowledgements](https://github.com/u0rhs/burnout3-native#acknowledgements), whose
  work that project stands on;
- [VitaSDK](https://github.com/vitasdk) and the PS Vita homebrew community;
- [GrapheneCt](https://github.com/GrapheneCt) for CapUnlocker.

## License

The port's own code in this repository is released under the [MIT licence](LICENSE), like burnout3-native, whose
copyright notice it keeps. Third-party components keep their own licences
([THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md)). The licence does not cover the game, its code, data, names, logos or
the pictures of it on this page and in `vita/livearea`, which belong to their owners; nor the companion repo's game-derived code, nor the
regenerated `gen/`.

Burnout 3: Takedown is a trademark of Electronic Arts. This project is not affiliated with or endorsed by Electronic
Arts or Criterion Games. None of the disc's files are included or distributed.
