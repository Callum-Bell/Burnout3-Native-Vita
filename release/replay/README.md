# release/replay: decomp2host's check compiles, replayed

`check_compiles.jsonl.gz` holds the answers decomp2host's host check compiles gave when the reference `gen/native`
was generated. `tools/release/regen.py` sets `DECOMP2HOST_REPLAY` to it, so regenerating `gen/` needs no C++ compiler,
`nm` or `c++filt`, and the output does not depend on the compiler a user has installed
(`tools/decomp2host/replay.py`).

One JSON object per line, sorted by key:

| field | meaning |
|---|---|
| `k` | sha256 of the generated unit's text as it was compiled (plus extra flags, none today) |
| `rc` | 0 = the unit compiled, 1 = it did not |
| `err` | GCC's diagnostic lines (paths as `@OUT@` / `@PORT@`; the source excerpt lines GCC prints are dropped) |
| `und` | `nm -u` of the object: `[mangled, demangled]` pairs (only when `rc` is 0) |
| `dfn` | `nm --defined-only` text symbols of the object (only when `rc` is 0) |

No code is stored: a record is keyed by a hash and holds diagnostics and symbol names only.

The file belongs to one decomp pin (`regen.py` `DECOMP_PIN`), one generator (`tools/decomp2host`) and one `config/`.
When any of them changes, a compile the file does not hold stops the regeneration (exit 3) and the replay has to be
recorded again, owner side, with the check compiler:

    python -X utf8 -I tools/release/regen.py --decomp <decomp> --out <scratch> --no-verify \
        --record release/replay/check_compiles.jsonl.gz --trace <scratch>/trace.tsv --cxx g++

then `regen.py --write-manifest <scratch>` once the regenerated tree is accepted as the reference.

## How the committed file was made

The reference answers are x86-64 Linux GCC's (the committed `gen/` was generated with it). No such compiler is on the
release PC, so the recording was made with VitaSDK's `arm-vita-eabi-g++` 15.2 (`--foreign`: its EABI runtime symbols
are dropped) and then brought to the reference answers by `tools/decomp2host/replay_fix.py`, whose rules are listed
in its docstring (LP64 `long` spellings of the call-stub signatures; `malloc` / `free` from today's
`include/b3host/call.h`, which the reference generation predates; one-off diagnostics only a 64-bit host prints).
The proof is the regeneration itself: `regen.py --verify` against `release/manifest/gen.sha256`.
