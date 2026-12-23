# Building the PS Vita VPK from your own disc

This source tree holds only the port's own code. The game's code is regenerated on your PC from the public
decomp and **your own NTSC-U disc image (SLUS-21050)**; nothing from the game is downloaded from this project. The aim is
the same VPK as the official release, byte for byte. Every step checks what it downloads or makes against a pinned
sha256 (or, for the GitHub archives, the hash of the files they unpack to) and stops with an explanation instead of
doing something unverified.

## Building it

1. Unpack the source (the release zip or a clone) into a folder with a short, plain path, e.g.
   `C:\Burnout3-Native-Vita`. Everything the build makes stays in that folder.
2. **Drag your disc image onto `build_from_iso.bat`** (or run `build_from_iso.bat C:\path\to\Burnout3.iso`).
   A plain `.iso`, a raw `.bin` (or the `.cue` beside it) and a folder holding all the disc's files all work;
   compressed images (`.chd`, `.cso`, `.7z`, ...) must be converted to `.iso` first. No admin rights, nothing
   installed system-wide. Leave the window open until it says `Finished.`
3. The VPK is written to **`release\Burnout3-Vita.vpk`** in the source folder, with `build_report.txt` (every input and
   output hash, and the official eboot's sha256 to compare with). When that folder cannot
   be written, both go to `<work>\out` and the log says so. Install the VPK with VitaShell, then copy the disc's files to `ux0:data/burnout3/disc/` as `README.md` says.

**Work folder:** `build\` in the source folder. The cross compilers need a short plain path (ASCII letters, digits, `_ . -`, no
spaces, at most 79 characters), so when the source folder's path is not like that the build says so and
works in `%LOCALAPPDATA%\b3vb`, or `C:\b3vb`, instead (the embeddable Python, when one is needed, still goes to
`build\`, and the VPK to `release\`). Avoid folders that OneDrive or a similar tool syncs: it would upload the work files
and can lock them during the build. A `--root` / `B3VB_WORK` that breaks these rules is refused with the reason. The 79-character
limit comes from Windows' 260-character path limit: CMake shortens object names over 250 characters with a hash, and
the deepest file the compiler writes (a generated unit's `.obj.d`) is then the work folder plus 173 characters. From
80 characters CMake warns that its 250-character object limit is passed, and from 87 the compiler fails; 79 keeps a
margin (measured at `ROOT_MAX_LEN` in `bootstrap.py`; the build step also checks the configured object paths before
compiling). To choose another, `set B3VB_WORK=D:\b3vb` before running the .bat (or pass `--root D:\b3vb` to
`bootstrap.py`). It must be a new or empty folder, or one an earlier run made. Delete it once the VPK is made.

**Disk space:** about 3 GB free on the work folder's drive (a finished work folder holds about 1.7 GB: the toolchain
0.7 GB, the source and build 0.8 GB, the decomp 0.14 GB). Before starting, the bootstrap adds up what the steps
still to run need and **stops** when the drive has less free (a full disk would stop a step part way); `--force`
runs anyway.

**Time:** 1-3 hours, almost all of it compiling about 5,000 generated units (about 650 CPU-minutes: about 80 minutes
with 8 threads, about 3 hours with 4 cores), plus 5-15 minutes for the regen step. The build runs at below-normal
priority, so the PC stays usable. Compile jobs default to the number of cores, limited to one per 1.5 GB of RAM;
`--jobs N` chooses.

**Stopping and continuing.** Close the window or press Ctrl+C at any time, then drag the same image onto the .bat
again: finished steps are skipped, downloads continue where they stopped, and an interrupted build removes its
half-written files and continues.

**What is downloaded.** Each file is checked against the sha256 pinned in `tools/release/toolchain.json` before it is
unpacked or run, and nothing goes outside the work folder. A download that is cut off is retried and resumed. A
download never grows past its pinned size (a longer one is refused and deleted) and gives up after 3 hours; the
decomp's fallback (a GitHub zip that differs from the pinned one, checked by its file tree instead) is capped at 4 x
the pinned size and 30 minutes; the .bat's Python download at 64 MB and 30 minutes.

| Item | Size | From |
|---|---|---|
| Python 3.13 embeddable (only when no Python 3.10+ is installed) | 11 MB | python.org |
| VitaSDK (arm-vita-eabi-gcc 15.2.0, the release's exact snapshot) | 116 MB | github.com/vitasdk/autobuilds |
| CMake 4.4.4, Ninja 1.13.2 | 55 MB | their GitHub releases |
| zlib 1.3.1 sources | 1.5 MB | zlib.net |
| the decomp at the pinned commit | 27 MB | github.com/u0rhs/burnout3-retail-decomp |
| port-libs: the companion repo Burnout3-Vita-Portlibs, its tag `v1.0.0` (see below) | about 3 MB | github.com, the account named in `toolchain.json` |

**From your disc** only the executable `SLUS_210.50` is read. It must have the retail sha256
`e118dba952bf9fde6a04ee284bb1f06fa0bb49c9e04bbe762af1039dcc443c66`, and it never leaves the work folder.

**Steps.** Each one is logged to `<work>\bootstrap.log` (tool output in `<work>\logs\`), and a finished step leaves a
stamp in `<work>\stamps\`, so running again resumes. A step that runs again clears the stamps of the steps after it.

| Step | What it does |
|---|---|
| 1. `iso` | Reads the image with a pure-Python ISO9660 reader (plain 2048-byte `.iso`, or raw 2352-byte sectors), copies out `SLUS_210.50` and checks its sha256. |
| 2. `toolchain` | Downloads, checks and unpacks VitaSDK, CMake, Ninja and zlib (archive members with absolute paths, `..` or links are refused). |
| 3. `decomp` | Fetches the decomp at the pinned commit and checks its tree hash. |
| 4. `portlibs` | Copies the public source tree into `<work>\src`, downloads Burnout3-Vita-Portlibs (or takes `--portlibs-dir`), checks its tree hash and overlays it (`tools/release/portlibs.py overlay`). |
| 5. `regen` | Regenerates `gen/` from the decomp and your ELF (no host compiler needed), then compares every generated file with `release/manifest/gen.sha256`. Any difference stops the run before anything is built. |
| 6. `build` | `cmake --preset vita-release` and the build (the official release's settings, `vita/CMakePresets.json`). |
| 7. `package` | Writes the VPK (title ID `BTRC00001`) and `build_report.txt` to `release\`. The VPK's member dates are set to the version stamp's date, so the same eboot always gives the same VPK bytes (the official VPK is this step's output too). |

**Options** (after the image on the .bat's command line, or to `python -I tools\release\bootstrap.py`): `--list` shows
each step's state; `--from STEP`, `--only STEP`, `--stop-after STEP` and `--redo` choose what runs; `--jobs N`; `--out DIR` (where the VPK
goes); `--root DIR`; `--elf FILE` (an already extracted `SLUS_210.50` instead of the image); `--cache DIR` (a folder of
already downloaded archives, used when their sha256 matches); `--keep-downloads`; `--vitasdk DIR` (an installed
VitaSDK, used only if its `version_info.txt` equals the pin); `--decomp-dir` and `--portlibs-dir` (a local folder or
zip, still hash-checked); `--sce-sys DIR` (your own bubble pictures instead of `vita/livearea`). `--version` / `--build-date` override the
version stamp; the eboot then cannot equal the official one. `--force` skips the free-space check.

**Troubleshooting**

- *"NTSC-U SLUS-21050 required"* or *"does not match the retail NTSC-U executable"*: PAL and Japanese discs, other
  revisions, patched discs and bad dumps cannot work. Re-dump your own disc as a plain `.iso`.
- *"disc image not found"* for a file that exists: Windows cuts a dragged name at `&` or `^` when it has no spaces.
  Rename the image and drag it again.
- *A download fails*: it is retried a few times and continues where it stopped; run the .bat again to continue
  further. *A download has the wrong sha256*: the file is deleted. A mismatch that persists means the server's file
  changed. Do not work around it; report it.
- *"regen: regen.py stopped"*: the regenerated code is not the release's (the first 20 differing files are listed),
  and the build refuses to go on. Run again with `--redo --from decomp`; if it persists, report it with
  `bootstrap.log`.
- *The build stopped part way* (window closed, power cut): run the .bat again and the build continues. If it then
  fails in the same place, run with `--redo --from build`.
- *"build: a compile failed ...; trying once more"*: on a busy PC a compiler process sometimes fails to start
  (code 3221225794) or stops without a message; the build step retries once by itself. A real compile error fails
  the retry too and is reported.
- *"Access is denied"* or *"used by another process"*: usually an antivirus (Windows Defender) scanning the freshly
  unpacked files. The bootstrap retries for a few seconds; if it still fails, wait a minute and run again.
- *"STOPPED before starting: only N GB is free"*: free some space, or set `B3VB_WORK` to a folder on another
  drive (`--force` runs anyway).
- *"The work folder ... cannot be used"*: it has spaces, non-ASCII letters or more than 79 characters; choose a plain
  short one with `B3VB_WORK` / `--root`.
- Attach `<work>\bootstrap.log` to every report.

## Where the port-libs come from

The port-libs (the hand-written files that mirror the game's code) are published apart from this tree, in the
companion repo **Burnout3-Vita-Portlibs** of the same GitHub account. `tools/release/toolchain.json` pins them by
content, not by commit:

- `github_user`: the GitHub account both repos are published under. It is the only place the account is written;
  every `{github_user}` in the file is replaced by it. While it still holds the placeholder, the build stops before
  downloading anything and asks for `--portlibs-dir`.
- `portlibs.archive_url`: the codeload zip of the repo's tag `v1.0.0`;
- `portlibs.tree_sha256`: the sha256 of the port-libs' `PORTLIBS.sha256` list. The zip's own bytes are not pinned
  (GitHub does not keep archive zips byte-stable): every file it unpacks to is re-hashed against that list, files
  not in the list are refused, and the list itself must have this hash. Whatever the tag points at, nothing else is
  accepted.

To build without the download, pass a copy of Burnout3-Vita-Portlibs (folder or zip) with `--portlibs-dir`; it is
checked against the same tree hash.

## What this tree, the port-libs and gen/ each hold

- **This tree** (rules in `tools/release/public_manifest.txt`): the port's code that the Vita build compiles, the
  generators and their inputs, the build-from-ISO tools and the docs.
- **Port-libs** (`tools/release/portlibs.py`, rules in `tools/release/portlibs_manifest.txt`): the 160 hand-written
  files that mirror the game's code and cannot be regenerated. They are `src/libs/` (the RenderWare, RW Audio, SCE and
  lg port tracks), `src/native/native_hot/`, `include/gtmath/`, `src/native/vu0_spec323.h`,
  `src/native/native_render.cpp`, `src/native/native_render_tdlite.cpp`, `src/b3replay/globe.h`
  and `config/arena_sites.tsv` (the native-mode arena sites; `regen.py` and
  `native_nm.py` read them there, falling back to `gen/native_nm/arena_sites.tsv`).
  - It is published as the repo Burnout3-Vita-Portlibs, with the files at their paths in this tree, plus
    `PORTLIBS.sha256` (one `<sha256>  <path>` line per file, sorted) and `PORTLIBS_VERSION`.
  - Its tree hash is the sha256 of `PORTLIBS.sha256`.
  - Every port-libs file is denied by the public manifest, so the two trees never overlap.
- **gen/**: regenerated from the decomp and the ELF, and checked against `release/manifest/gen.sha256`.

This tree, the port-libs overlay and the regenerated `gen/` together hold everything the `vita-release` preset
compiles or includes (checked against the inputs Ninja recorded for a full release build, and by building the
release eboot from exactly these files).
