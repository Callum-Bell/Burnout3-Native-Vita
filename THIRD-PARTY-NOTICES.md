# Third-party notices

The port's own code is MIT licensed ([LICENSE](LICENSE)). The components below are compiled into the Vita eboot that
`build_from_iso.bat` builds, and keep their own licences. Their licence texts are in this repository
beside each component, or (for what the build downloads) in the downloaded package.

| Component | Where | Licence |
|---|---|---|
| [burnout3-native](https://github.com/u0rhs/burnout3-native) (u0rhs and its contributors): the port this one is built on | `src/`, `include/`, `tools/`, `config/`, `docs/` | MIT: [LICENSE](LICENSE) (its copyright notice) |
| zlib 1.3.1 (Jean-loup Gailly, Mark Adler) | downloaded by the build (zlib.net), compiled in | zlib licence |
| Lua 5.4.9 (Lua.org, PUC-Rio): script mods | `src/third_party/lua-5.4.9/` | MIT: `src/third_party/lua-5.4.9/LICENSE.txt` |
| libchdr (Romain Tisserand; MAME's CHD code by Aaron Giles): `.chd` disc images | `src/native/third_party/libchdr/` | BSD 3-clause: `LICENSE-libchdr.txt` |
| LZMA SDK decoder (Igor Pavlov), bundled with libchdr | `src/native/third_party/libchdr/deps/lzma-26.02/` | public domain: `libchdr/LICENSE-lzma.txt` |
| miniz (Rich Geldreich, RAD Game Tools, Valve), bundled with libchdr | `src/native/third_party/libchdr/deps/miniz-3.1.2/` | MIT: `libchdr/LICENSE-miniz.txt` |
| zstd decoder (Meta Platforms), bundled with libchdr | `src/native/third_party/libchdr/deps/zstd-1.5.7/` | BSD 3-clause: `libchdr/LICENSE-zstd.txt` |
| dr_mp3, dr_flac, dr_wav (David Reid): your own music | `src/native/third_party/` | public domain (Unlicense) or MIT-0: `LICENSE-dr_libs.txt` |
| minimp3 (lieff), inside dr_mp3 | `src/native/third_party/dr_mp3.h` | CC0: `LICENSE-minimp3.txt` |
| stb_vorbis (Sean Barrett): your own music | `src/native/third_party/stb_vorbis.c` | MIT or public domain: `LICENSE-stb_vorbis.txt` |
| fdlibm (through newlib): the structure of the bit-exact PS2 maths functions | `include/b3libm/` | notice below |
| VitaSDK runtime: newlib, libstdc++ / libgcc, pthread-embedded, the vita-headers library stubs | downloaded by the build (the pinned VitaSDK) | their own licences (see the VitaSDK sources); libstdc++ / libgcc: GPL 3 with the GCC Runtime Library Exception, `tools/release/licenses/GCC-RUNTIME-LIBRARY-EXCEPTION.txt` |

`include/b3libm` reproduces, bit for bit, the single-precision maths functions the game links from newlib, whose
fdlibm code carries this notice:

> Copyright (C) 1993 by Sun Microsystems, Inc. All rights reserved.
>
> Developed at SunPro, a Sun Microsystems, Inc. business.
> Permission to use, copy, modify, and distribute this software is freely granted, provided that this notice
> is preserved.

## Not covered by the MIT licence

- **The game.** Burnout 3: Takedown, its code, data, names and logos belong to their owners. The bubble's
  pictures (`vita/livearea`) and the pictures in `docs/vita` show the game's artwork, which is not under MIT. No game code or
  disc files are in this repository; the build reads your own disc's executable and the game reads your own disc's
  files on the Vita.
- **The regenerated game code** (`gen/`, made on your PC from the public decompilation and your disc's executable) is
  the game's own code in another form. It is not in this repository and is not offered under MIT.
- **The companion repo Burnout3-Vita-Portlibs** (the RenderWare, RenderWare Audio, Sony and Logitech library ports
  and the other hand-written files that mirror the game's code) is not offered under MIT either;
  see its README.
