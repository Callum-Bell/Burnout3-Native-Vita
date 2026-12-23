#!/usr/bin/env python3
"""regen.py: gen/native and gen/native_nm regenerated from the decomp, on Windows, macOS or Linux (source release M1/M3).

The Makefile's `native-bundle` recipe plus the native-mode step, without make, rsync, `env -u` or WSL, and without a
host compiler: decomp2host's check compiles are replayed from release/replay/check_compiles.jsonl.gz (see
tools/decomp2host/replay.py), so the output does not depend on whatever compiler is installed. Python 3.10+, stdlib.

  python -X utf8 -I tools/release/regen.py --decomp <decomp> [--elf <SLUS_210.50>] --out <dir>
        generate <dir>/native and <dir>/native_nm (<dir> must not exist or be empty), then check every file against
        release/manifest/gen.sha256 (exit 1 on a difference; --no-verify skips the check)
  python -X utf8 -I tools/release/regen.py --verify <dir>        only the check
  python -X utf8 -I tools/release/regen.py --install <dir>       copy a checked <dir> over the repo's gen/native and
                                                                gen/native_nm (removes files not in <dir>)
  python -X utf8 -I tools/release/regen.py --write-manifest <dir>   (owner side) write release/manifest/gen.sha256

Inputs: the decomp at the pinned commit (DECOMP_PIN; its assembly/, src/, include/, config/), the game's ELF (default
<decomp>/orig/SLUS_210.50; copied there when given elsewhere, as decomp2host reads it from there), and the port's
game-derived libraries (src/libs, include/gtmath; --port-libs, default this repo).

Owner side, re-recording the replay after a generator / config / pin change (needs the check compiler):
  regen.py ... --record release/replay/check_compiles.jsonl.gz --cxx "g++" [--nm nm --cxxfilt c++filt]

Steps (as Makefile native-bundle): native_select.py; decomp2host.py --keep-going (DECOMP2HOST_SPLIT_ARRAYS,
_NATIVE_ROWS, _T31C, _VUBIND as the Makefile; no cache); gen_table.py; the VU generators from the ELF (vu0_aot,
vu0_spec plain / --native / --audit, vu0_lazy, vu0_sphere16, vu1_aot_particles); SNAPSHOT; bundle_check.py --elf;
then decomp2host --mode native (native_nm.py) with the kept arena sites. check_returns.py (it needs a host compiler) is
owner side only: the user's gate is the manifest.
"""
import argparse
import hashlib
import os
import shutil
import subprocess
import sys
import time

REPO = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))
DECOMP_PIN = "8742f8a069de989bc4ab326868dc5771f9d1e06d"   # u0rhs/burnout3-retail-decomp main (public)
DECOMP_LABEL = "burnout3-retail-decomp"
ELF_SHA256 = "e118dba952bf9fde6a04ee284bb1f06fa0bb49c9e04bbe762af1039dcc443c66"   # SLUS_210.50 (NTSC-U)
REPLAY = os.path.join(REPO, "release", "replay", "check_compiles.jsonl.gz")
MANIFEST = os.path.join(REPO, "release", "manifest", "gen.sha256")
ARENA_SITES = ["config/arena_sites.tsv", "gen/native_nm/arena_sites.tsv"]   # the kept N5 sites (first that exists)
GEN_DIRS = ("native", "native_nm")


# ---------------------------------------------------------------- the tools as on Linux (run inside --exec)
def _posix_shim():
    """On Windows: the generators' paths with forward slashes (os.path results, os.sep), text written with LF. Their
    output (manifest paths, relative names, the files themselves) is then the same as on Linux."""
    if os.name != "nt":
        return
    import builtins
    import ntpath
    import types

    def fs(f):
        def w(*a, **k):
            r = f(*a, **k)
            return r.replace("\\", "/") if isinstance(r, str) else r
        return w
    # a copy of ntpath as os.path, its results with forward slashes; ntpath itself stays as it is (its functions call
    # each other and split on "\\")
    proxy = types.ModuleType("ntpath")
    proxy.__dict__.update(ntpath.__dict__)
    for n in ("join", "normpath", "abspath", "relpath", "realpath", "dirname", "expanduser"):
        setattr(proxy, n, fs(getattr(ntpath, n)))
    os.path = proxy
    sys.modules["os.path"] = proxy
    os.sep = "/"
    real_open = builtins.open

    def lf_open(file, mode="r", buffering=-1, encoding=None, errors=None, newline=None, closefd=True, opener=None):
        if "b" not in mode and newline is None and any(c in mode for c in "wax+"):
            newline = "\n"
        return real_open(file, mode, buffering, encoding, errors, newline, closefd, opener)
    builtins.open = lf_open
    import io
    io.open = lf_open


def _exec(script, args):
    _posix_shim()
    import runpy
    sys.argv = [script] + list(args)
    sys.path.insert(0, os.path.dirname(os.path.abspath(script)))
    libs = os.environ.get("DECOMP2HOST_PORT_LIBS")
    if libs and os.path.basename(script) == "native_select.py":
        # native_select.py finds the port tracks' `// 0xADDR` markers under decomp2host.PORT_ROOT: there, the libraries
        sys.path.insert(0, os.path.join(REPO, "tools", "decomp2host"))
        import decomp2host
        decomp2host.PORT_ROOT = os.path.abspath(libs)
    runpy.run_path(script, run_name="__main__")


# ---------------------------------------------------------------- driver
def _sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def _step(label, script, args, env=None, log=None):
    t0 = time.time()
    cmd = [sys.executable, "-X", "utf8", "-I", os.path.abspath(__file__), "--exec", os.path.join(REPO, script)] + list(args)
    e = dict(os.environ)
    for k in list(e):
        if k.startswith("DECOMP2HOST_"):
            del e[k]   # as `env -u DECOMP2HOST_CACHE`: only what this driver sets
    e.update(env or {})
    e["PYTHONUTF8"] = "1"
    print("regen: %s ..." % label, flush=True)
    with open(log, "ab") if log else open(os.devnull, "wb") as lf:
        p = subprocess.run(cmd, cwd=REPO, env=e, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT)
        lf.write(p.stdout)
    if p.returncode:
        sys.stdout.write(p.stdout.decode("utf-8", "replace")[-4000:])
        sys.exit("regen: %s failed (exit %d)%s" % (label, p.returncode, (", log " + log) if log else ""))
    print("regen: %s done (%.0f s)" % (label, time.time() - t0), flush=True)


def generate(a):
    decomp = os.path.abspath(a.decomp)
    out = os.path.abspath(a.out)
    for need in ("assembly/asm", "src", "include", "config"):
        if not os.path.isdir(os.path.join(decomp, need)):
            sys.exit("regen: %s is not the decomp (no %s/)" % (decomp, need))
    elf = os.path.abspath(a.elf) if a.elf else os.path.join(decomp, "orig", "SLUS_210.50")
    if not os.path.isfile(elf):
        sys.exit("regen: no ELF at %s (--elf <SLUS_210.50>)" % elf)
    if _sha256(elf) != ELF_SHA256:
        sys.exit("regen: %s is not the NTSC-U SLUS-21050 ELF (sha256 %s expected)" % (elf, ELF_SHA256))
    orig = os.path.join(decomp, "orig", "SLUS_210.50")
    if os.path.normcase(elf) != os.path.normcase(orig):
        os.makedirs(os.path.dirname(orig), exist_ok=True)
        if not os.path.exists(orig) or _sha256(orig) != ELF_SHA256:
            shutil.copyfile(elf, orig)
    if os.path.exists(out) and os.listdir(out):
        sys.exit("regen: %s is not empty" % out)
    os.makedirs(out, exist_ok=True)
    work = out + ".work"
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    log = os.path.join(work, "regen.log")
    nat, nm = os.path.join(out, "native"), os.path.join(out, "native_nm")
    t0 = time.time()
    libs = {"DECOMP2HOST_PORT_LIBS": os.path.abspath(a.port_libs)} if a.port_libs else {}
    _step("native_select", "tools/native/native_select.py",
          ["--base", "config/native_select.txt", "--out", os.path.join(work, "select.txt")], libs, log)
    env = {"DECOMP2HOST_SPLIT_ARRAYS": "config/split_arrays.tsv", "DECOMP2HOST_NATIVE_ROWS": "1",
           "DECOMP2HOST_T31C": "1", "DECOMP2HOST_VUBIND": "config/vubind_native.txt",
           "DECOMP2HOST_JOBS": str(a.jobs), **libs}
    if a.record:
        env["DECOMP2HOST_RECORD"] = os.path.abspath(a.record)
        env["DECOMP2HOST_CXX"] = a.cxx
        env["DECOMP2HOST_NM"] = a.nm
        env["DECOMP2HOST_CXXFILT"] = a.cxxfilt
        if a.replay_base:
            env["DECOMP2HOST_REPLAY"] = os.path.abspath(a.replay_base)
        if a.foreign:
            env["DECOMP2HOST_RECORD_FOREIGN"] = "1"
    else:
        if not os.path.isfile(a.replay):
            sys.exit("regen: no replay file %s" % a.replay)
        env["DECOMP2HOST_REPLAY"] = os.path.abspath(a.replay)
    if a.trace:
        env["DECOMP2HOST_REPLAY_TRACE"] = os.path.abspath(a.trace)
    _step("decomp2host (gen/native units)", "tools/decomp2host/decomp2host.py",
          ["--decomp", decomp, "--out", nat, "--select", os.path.join(work, "select.txt"), "--keep-going"], env, log)
    # gen_table.py stamps the table with <decomp>/SNAPSHOT_REV (a snapshot's file); a plain checkout has none: the
    # pin's, only for this step
    rev_file = os.path.join(decomp, "SNAPSHOT_REV")
    made_rev = not os.path.exists(rev_file)
    if made_rev:
        with open(rev_file, "w", encoding="utf-8", newline="\n") as f:
            f.write(a.decomp_commit + "\n")
    try:
        _step("gen_table", "tools/native/gen_table.py", ["--decomp", decomp, "--out", os.path.join(nat, "table")], log=log)
    finally:
        if made_rev:
            os.remove(rev_file)
    vu0, vu1 = os.path.join(nat, "vu0"), os.path.join(nat, "vu1")
    os.makedirs(vu0, exist_ok=True)
    os.makedirs(vu1, exist_ok=True)
    _step("vu0_aot", "tools/native/vu0_aot.py", ["--elf", elf, os.path.join(vu0, "vu0_aot_gen.cpp")], log=log)
    _step("vu0_spec", "tools/native/vu0_spec.py", ["--elf", elf, os.path.join(vu0, "vu0_spec_gen.h")], log=log)
    _step("vu0_spec --native", "tools/native/vu0_spec.py",
          ["--native", "--elf", elf, os.path.join(vu0, "vu0_native_gen.h")], log=log)
    _step("vu0_spec --audit", "tools/native/vu0_spec.py",
          ["--audit", "--elf", elf, os.path.join(vu0, "vu0_residue_gen.h")], log=log)
    _step("vu0_lazy", "tools/native/vu0_lazy.py",
          [os.path.join(vu0, "vu0_native_gen.h"), os.path.join(vu0, "vu0_lazy_gen.h")], log=log)
    _step("vu0_sphere16", "tools/native/vu0_sphere16.py",
          [os.path.join(vu0, "vu0_lazy_gen.h"), os.path.join(vu0, "vu0_sphere16_gen.h")], log=log)
    _step("vu1_aot_particles", "tools/render/vu1_aot_particles.py",
          ["--elf", elf, os.path.join(vu1, "particle_aot_gen.h")], log=log)
    with open(os.path.join(nat, "SNAPSHOT"), "w", encoding="utf-8", newline="\n") as f:
        f.write("%s %s\n" % (DECOMP_LABEL, a.decomp_commit))
    _step("bundle_check", "tools/native/bundle_check.py", ["--elf", elf, nat], log=log)
    # native mode N5 + N6: the kept arena sites are read from the output folder (native_nm.py)
    os.makedirs(nm, exist_ok=True)
    sites = [p for p in ([a.arena_sites] if a.arena_sites else ARENA_SITES) if os.path.isfile(os.path.join(REPO, p))]
    if not sites:
        sys.exit("regen: no kept arena sites (%s)" % ", ".join(ARENA_SITES))
    shutil.copyfile(os.path.join(REPO, sites[0]), os.path.join(nm, "arena_sites.tsv"))
    print("regen: arena sites from %s" % sites[0], flush=True)
    _step("native_nm", "tools/decomp2host/decomp2host.py",
          ["--mode", "native", "--bundle", nat, "--out", nm, "--bundle-label", "gen/native"], log=log)
    print("regen: generated %s in %.0f s (log %s)" % (out, time.time() - t0, log), flush=True)
    if not a.no_verify:
        return verify(out)
    return 0


def tree_hashes(root):
    out = {}
    for d in GEN_DIRS:
        base = os.path.join(root, d)
        for dp, dns, fns in os.walk(base):
            dns.sort()
            for fn in sorted(fns):
                p = os.path.join(dp, fn)
                out[os.path.relpath(p, root).replace(os.sep, "/")] = _sha256(p)
    return out


def write_manifest(root, path=MANIFEST):
    h = tree_hashes(root)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write("# sha256 of every generated file under gen/ (native, native_nm), from tools/release/regen.py; "
                "regen.py --verify checks a regenerated tree against it\n")
        for k in sorted(h):
            f.write("%s  %s\n" % (h[k], k))
    print("regen: %d files -> %s" % (len(h), path))
    return 0


def read_manifest(path=MANIFEST):
    want = {}
    for line in open(path, encoding="utf-8"):
        if line.startswith("#") or not line.strip():
            continue
        h, p = line.rstrip("\n").split("  ", 1)
        want[p] = h
    return want


def verify(root):
    if not os.path.isfile(MANIFEST):
        sys.exit("regen: no %s" % MANIFEST)
    want, have = read_manifest(), tree_hashes(root)
    bad = sorted([("differs", p) for p in want if p in have and have[p] != want[p]] +
                 [("missing", p) for p in want if p not in have] + [("extra", p) for p in have if p not in want])
    if bad:
        print("regen: %d of %d generated files do not match release/manifest/gen.sha256:" % (len(bad), len(want)))
        for why, p in bad[:20]:
            print("  %-8s %s" % (why, p))
        if len(bad) > 20:
            print("  ... %d more" % (len(bad) - 20))
        return 1
    print("regen: %s matches release/manifest/gen.sha256 (%d files)" % (root, len(want)))
    return 0


def install(root):
    """the checked tree over the repo's gen/native and gen/native_nm (files not in it removed)"""
    if verify(root):
        sys.exit("regen: not installed")
    for d in GEN_DIRS:
        src, dst = os.path.join(root, d), os.path.join(REPO, "gen", d)
        shutil.rmtree(dst, ignore_errors=True)
        shutil.copytree(src, dst)
    print("regen: installed into %s" % os.path.join(REPO, "gen"))
    return 0


def main():
    if len(sys.argv) > 2 and sys.argv[1] == "--exec":
        return _exec(sys.argv[2], sys.argv[3:])
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--decomp")
    ap.add_argument("--elf", default="")
    ap.add_argument("--out")
    ap.add_argument("--decomp-commit", default=DECOMP_PIN, help="written to gen/native/SNAPSHOT")
    ap.add_argument("--port-libs", default="", help="the port's game-derived libraries (src/libs/<track>, "
                    "include/gtmath at the same relative paths); default: this repo")
    ap.add_argument("--replay", default=REPLAY)
    ap.add_argument("--arena-sites", default="", help="the kept native-mode arena sites (repo-relative)")
    ap.add_argument("--jobs", type=int, default=max(1, min(8, os.cpu_count() or 1)))
    ap.add_argument("--no-verify", action="store_true")
    ap.add_argument("--verify", metavar="DIR")
    ap.add_argument("--install", metavar="DIR")
    ap.add_argument("--write-manifest", metavar="DIR")
    ap.add_argument("--record", default="", help="owner side: compile for real and record the answers")
    ap.add_argument("--replay-base", default="", help="with --record: reuse these answers, compile only the missing")
    ap.add_argument("--cxx", default="g++")
    ap.add_argument("--nm", default="nm")
    ap.add_argument("--cxxfilt", default="c++filt")
    ap.add_argument("--trace", default="", help="owner side: DECOMP2HOST_REPLAY_TRACE (unit, record key per compile)")
    ap.add_argument("--foreign", action="store_true", help="with --record: a non-x86-64 check compiler (drop its EABI "
                    "runtime symbols)")
    a = ap.parse_args()
    if os.name == "nt":   # below normal priority, inherited by every tool and compiler this run starts
        import ctypes
        k32 = ctypes.windll.kernel32
        k32.GetCurrentProcess.restype = ctypes.c_void_p
        k32.SetPriorityClass.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
        k32.SetPriorityClass(k32.GetCurrentProcess(), 0x4000)   # BELOW_NORMAL_PRIORITY_CLASS
    if a.verify:
        return verify(os.path.abspath(a.verify))
    if a.install:
        return install(os.path.abspath(a.install))
    if a.write_manifest:
        return write_manifest(os.path.abspath(a.write_manifest))
    if not a.decomp or not a.out:
        ap.error("--decomp and --out are needed (or --verify / --install / --write-manifest)")
    return generate(a)


if __name__ == "__main__":
    sys.exit(main())
