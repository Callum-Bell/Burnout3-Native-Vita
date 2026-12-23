"""Tests for bootstrap.py's steps 2-7, with tiny fake archives, fake trees and fake tools (no network, no build).

    python -I tools/release/test_bootstrap.py        (B3_TEST_TMP=<dir> to choose where temp files go)
"""

import hashlib
import io
import json
import os
import shutil
import struct
import sys
import tarfile
import tempfile
import time
import unittest
import zipfile
from contextlib import redirect_stdout

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)

import bootstrap  # noqa: E402
REAL_MANIFEST = bootstrap.MANIFEST   # tools/release/toolchain.json; the tests read it through a neutral copy (Case.setUp)
import portlibs  # noqa: E402
import test_iso9660 as tiso  # noqa: E402

COMMIT = "0123456789abcdef0123456789abcdef01234567"


def sha(b):
    return hashlib.sha256(b).hexdigest()


def file_url(path):
    return "file:///" + os.path.abspath(path).replace("\\", "/").lstrip("/")


def make_zip(path, members, symlink=None):
    """members: {name: bytes | None (a folder)}; symlink: a member name stored as a link."""
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as z:
        for name, data in members.items():
            if data is None:
                z.writestr(zipfile.ZipInfo(name.rstrip("/") + "/"), b"")
            else:
                z.writestr(name, data)
        if symlink:
            zi = zipfile.ZipInfo(symlink)
            zi.external_attr = (0o120777 << 16)
            z.writestr(zi, b"/etc/passwd")
    return path


def make_tar(path, members, mode="w:gz", special=None):
    """special: [(name, tarfile type, linkname)]"""
    with tarfile.open(path, mode) as t:
        for name, data in members.items():
            ti = tarfile.TarInfo(name)
            if data is None:
                ti.type = tarfile.DIRTYPE
                t.addfile(ti)
            else:
                ti.size = len(data)
                t.addfile(ti, io.BytesIO(data))
        for name, typ, link in special or []:
            ti = tarfile.TarInfo(name)
            ti.type = typ
            ti.linkname = link
            t.addfile(ti)
    return path


def load_json(path):
    with open(path, encoding="utf-8") as f:
        return json.load(f)


def tree_hash(files):
    return bootstrap.tree_hash_lines([(k, sha(v)) for k, v in files.items()])[0]


def write_tree(root, files):
    for rel, data in files.items():
        p = os.path.join(root, *rel.split("/"))
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "wb") as f:
            f.write(data)


def ninja_deps(paths, deps, cut=0, bad_checksum_at=None):
    """A .ninja_deps v4: path records for `paths`, then deps records (out_id, [ids])."""
    out = bytearray(b"# ninjadeps\n" + struct.pack("<i", 4))
    for i, p in enumerate(paths):
        b = p.encode()
        b += b"\0" * ((4 - len(b) % 4) % 4)
        chk = (~i) & 0xFFFFFFFF
        if bad_checksum_at == i:
            chk ^= 1
        out += struct.pack("<I", len(b) + 4) + b + struct.pack("<I", chk)
    for o, ids in deps:
        body = struct.pack("<iII", o, 1, 0) + b"".join(struct.pack("<i", i) for i in ids)
        out += struct.pack("<I", 0x80000000 | len(body)) + body
    return bytes(out[:len(out) - cut] if cut else out)


def elf_object(complete=True):
    """A 32-bit little-endian ELF relocatable with its section header table at the end."""
    body = b"\x00" * 200
    shoff, shentsize, shnum = 52 + len(body), 40, 3
    hdr = bytearray(52)
    hdr[0:4] = b"\x7fELF"
    hdr[4], hdr[5], hdr[6] = 1, 1, 1
    struct.pack_into("<HHI", hdr, 16, 1, 40, 1)
    struct.pack_into("<I", hdr, 32, shoff)
    struct.pack_into("<HH", hdr, 46, shentsize, shnum)
    data = bytes(hdr) + body + b"\x00" * (shentsize * shnum)
    return data if complete else data[:shoff + 10]


class Case(unittest.TestCase):
    def setUp(self):
        base = os.environ.get("B3_TEST_TMP") or None
        if base:
            os.makedirs(base, exist_ok=True)
        self._td = tempfile.TemporaryDirectory(dir=base)
        self.tmp = self._td.name
        self._saved = {}
        # temp folders can be long; the root check has its own test
        self.patch("path_is_safe", lambda p, max_len=60: True)
        # the tests never depend on what a published tree pins: the real toolchain.json with the GitHub account, the
        # port-libs tree hash and the release pins unset (also what a run without --pins reads)
        with open(REAL_MANIFEST, encoding="utf-8") as f:
            data = json.load(f)
        data["github_user"] = bootstrap.GITHUB_USER_PLACEHOLDER
        data["portlibs"] = dict(data.get("portlibs", {}), tree_sha256="TODO-test", tree_files="TODO-test")
        data["package"] = dict(data.get("package", {}), version="TODO (test)", build_date="TODO (test)",
                               official_eboot_sha256="TODO (test)", app_ver="TODO (test)")
        neutral = self.p("pins-neutral.json")
        with open(neutral, "w", encoding="utf-8") as f:
            json.dump(data, f)
        self.patch("MANIFEST", neutral)

    def tearDown(self):
        for k, v in self._saved.items():
            setattr(bootstrap, k, v)
        self._td.cleanup()

    def patch(self, name, value):
        if name not in self._saved:
            self._saved[name] = getattr(bootstrap, name)
        setattr(bootstrap, name, value)

    def p(self, *parts):
        return os.path.join(self.tmp, *parts)

    def run_bs(self, *args):
        buf = io.StringIO()
        with redirect_stdout(buf):
            rc = bootstrap.run(list(args))
        return rc, buf.getvalue()

    def pins(self, **over):
        with open(bootstrap.MANIFEST, encoding="utf-8") as f:
            data = json.load(f)
        data.update(over)
        path = self.p("pins-%d.json" % len(os.listdir(self.tmp)))
        with open(path, "w", encoding="utf-8") as f:
            json.dump(data, f)
        return path


# --------------------------------------------------------------------------

class ExtractTests(Case):
    def test_zip_strip_top_and_hashes(self):
        files = {"a.txt": b"A", "sub/b.bin": b"B" * 3000, "sub/deep/c": b""}
        z = make_zip(self.p("t.zip"), dict({"top/": None}, **{"top/" + k: v for k, v in files.items()}))
        got = bootstrap.extract_archive(z, self.p("out"), strip_top=True)
        self.assertEqual(sorted(got), sorted((k, sha(v)) for k, v in files.items()))
        with open(self.p("out", "sub", "b.bin"), "rb") as f:
            self.assertEqual(f.read(), b"B" * 3000)
        self.assertEqual(bootstrap.tree_hash_lines(got)[0], tree_hash(files))
        self.assertEqual(bootstrap.tree_hash_dir(self.p("out")), (tree_hash(files), 3))

    def test_tar_variants(self):
        files = {"zlib-1.3.1/zlib.h": b"/* z */", "zlib-1.3.1/adler32.c": b"int x;"}
        for mode, ext in (("w:gz", "tgz"), ("w:bz2", "tbz"), ("w", "tar")):
            t = make_tar(self.p("t." + ext), files, mode)
            got = bootstrap.extract_archive(t, self.p("o" + ext))
            self.assertEqual(sorted(got), sorted((k, sha(v)) for k, v in files.items()))

    def test_unsafe_names_refused(self):
        for bad in ("../evil", "/abs/x", "C:/x", "a/../../b", "a\\..\\..\\b", "c:x", "a/b:stream"):
            for kind in ("zip", "tar"):
                arc = self.p("bad.%s" % kind)
                if kind == "zip":
                    make_zip(arc, {"ok.txt": b"1", bad: b"x"})
                else:
                    make_tar(arc, {"ok.txt": b"1", bad: b"x"})
                with self.assertRaises(bootstrap.StepFailed, msg=bad):
                    bootstrap.extract_archive(arc, self.p("out"))
                self.assertFalse(os.path.exists(self.p("out")), "nothing written before the check")
                self.assertFalse(os.path.exists(os.path.join(os.path.dirname(self.tmp), "evil")))

    def test_links_and_devices_refused(self):
        z = make_zip(self.p("l.zip"), {"ok.txt": b"1"}, symlink="link")
        with self.assertRaisesRegex(bootstrap.StepFailed, "link"):
            bootstrap.extract_archive(z, self.p("o1"))
        for typ in (tarfile.SYMTYPE, tarfile.LNKTYPE, tarfile.CHRTYPE, tarfile.FIFOTYPE):
            t = make_tar(self.p("l%s.tar" % typ.decode()), {"ok.txt": b"1"}, "w", special=[("x", typ, "ok.txt")])
            with self.assertRaises(bootstrap.StepFailed):
                bootstrap.extract_archive(t, self.p("o2"))
            self.assertFalse(os.path.exists(self.p("o2")))

    def test_case_clash_and_tops(self):
        z = make_zip(self.p("c.zip"), {"d/A.txt": b"1", "d/a.txt": b"2"})
        with self.assertRaisesRegex(bootstrap.StepFailed, "two members"):
            bootstrap.extract_archive(z, self.p("o"))
        z = make_zip(self.p("t.zip"), {"one/a": b"1", "two/b": b"2"})
        with self.assertRaisesRegex(bootstrap.StepFailed, "one top folder"):
            bootstrap.extract_archive(z, self.p("o"), strip_top=True)

    def test_tree_hash_definition(self):
        # b3vb-tree-v1 written out by hand: sorted by UTF-8 bytes ('B' < 'a' < 'é')
        files = {"a": b"1", "B": b"2", "\u00e9/x": b"3"}
        lines = "".join("%s  %s\n" % (sha(files[k]), k) for k in ("B", "a", "\u00e9/x"))
        self.assertEqual(tree_hash(files), sha(lines.encode("utf-8")))


class DownloadTests(Case):
    def ctx(self, **opts):
        import argparse
        return bootstrap.Ctx(self.p("root"), None, argparse.Namespace(**opts))

    def test_file_url_and_checks(self):
        data = b"payload" * 100
        src = self.p("src.bin")
        with open(src, "wb") as f:
            f.write(data)
        c = self.ctx()
        try:
            dest = self.p("dl", "x.bin")
            with redirect_stdout(io.StringIO()):
                bootstrap.download(c, file_url(src), sha(data), dest, len(data))
            with open(dest, "rb") as f:
                self.assertEqual(f.read(), data)
            with redirect_stdout(io.StringIO()):
                with self.assertRaisesRegex(bootstrap.StepFailed, "expected"):
                    bootstrap.download(c, file_url(src), sha(b"other"), self.p("dl", "y.bin"))
                self.assertFalse(os.path.exists(self.p("dl", "y.bin")))
                self.assertFalse(os.path.exists(self.p("dl", "y.bin.part")))
                with self.assertRaisesRegex(bootstrap.StepFailed, "not a pinned hash"):
                    bootstrap.download(c, file_url(src), "TODO-verify", self.p("dl", "z.bin"))
        finally:
            c.close()

    def test_download_caps(self):
        data = b"z" * 5000
        src = self.p("big.bin")
        with open(src, "wb") as f:
            f.write(data)
        c = self.ctx()
        try:
            # a pinned size smaller than what arrives: refused, not retried, nothing left behind
            with redirect_stdout(io.StringIO()):
                with self.assertRaisesRegex(bootstrap.StepFailed, "refused"):
                    bootstrap.download(c, file_url(src), sha(data), self.p("dl", "a.bin"), 4000)
            self.assertFalse(os.path.exists(self.p("dl", "a.bin.part")))
            # the unchecked (decomp fallback) fetch: capped
            self.patch("UNCHECKED_CAP_MIN_BYTES", 1000)
            os.makedirs(self.p("dl"), exist_ok=True)
            with redirect_stdout(io.StringIO()):
                with self.assertRaisesRegex(bootstrap.StepFailed, "expected"):
                    bootstrap._fetch_unchecked(c, file_url(src), self.p("dl", "u.zip"), 100)
                self.assertFalse(os.path.exists(self.p("dl", "u.zip")))
                self.patch("UNCHECKED_CAP_MIN_BYTES", 1 << 20)
                got = bootstrap._fetch_unchecked(c, file_url(src), self.p("dl", "u.zip"), 100)
            with open(got, "rb") as f:
                self.assertEqual(f.read(), data)
            # an unpinned size uses the general cap
            self.patch("DOWNLOAD_CAP_BYTES", 1000)
            with redirect_stdout(io.StringIO()):
                with self.assertRaisesRegex(bootstrap.StepFailed, "refused"):
                    bootstrap.download(c, file_url(src), sha(data), self.p("dl", "b.bin"))
            # a deadline already passed: a TimeoutError (kept .part, the next run resumes)
            req = bootstrap.urllib.request.Request(file_url(src))
            with self.assertRaises(TimeoutError):
                bootstrap._fetch_to(req, self.p("dl", "c.part"), 0, len(data), deadline=time.time() - 1)
        finally:
            c.close()

    def test_cache_folder_no_network(self):
        data = b"cached archive"
        os.makedirs(self.p("cache", "sub"))
        with open(self.p("cache", "sub", "whatever.zip"), "wb") as f:
            f.write(data)
        with open(self.p("cache", "decoy.zip"), "wb") as f:
            f.write(b"x" * len(data))   # same size, other bytes
        c = self.ctx(cache=[self.p("cache")])
        try:
            dest = self.p("dl", "a.zip")
            with redirect_stdout(io.StringIO()):
                bootstrap.download(c, "https://invalid.invalid/never", sha(data), dest, len(data))
            with open(dest, "rb") as f:
                self.assertEqual(f.read(), data)
        finally:
            c.close()

    def test_run_tool_logs_and_exit_code(self):
        c = self.ctx()
        try:
            buf = io.StringIO()
            with redirect_stdout(buf):
                rc = bootstrap.run_tool(c, [sys.executable, "-I", "-c", "import sys; print('h\u00e9llo'); sys.exit(3)"],
                                        "t.log")
            self.assertEqual(rc, 3)
            with open(self.p("root", "logs", "t.log"), "rb") as f:
                self.assertIn(b"h", f.read())
        finally:
            c.close()


# --------------------------------------------------------------------------
# fake inputs shared by the step tests

def fake_toolchain(t):
    """Archives under t.p('arc') and the 'tools' pins pointing at them (file:// URLs)."""
    os.makedirs(t.p("arc"), exist_ok=True)
    vi = ("Built at 2026-08-25 12:49:54\nnewlib            64aa7aa33d4f380451a1f100d19589226cdad334\n"
          "pthread-embedded  11d2e5722d98c86f33c908fc47b2cf6e55205db5\n"
          "samples           fe8fbef570f3280586c0c20157146e3faefb2181\n"
          "vita-headers      ebc8f4f7ac8313fe4f74ca95724116b224bad184\n"
          "vita-toolchain    c527abce028df33f5281e9ed4994c25fcef53c7d\n").encode()
    sdk = make_tar(t.p("arc", "vitasdk.tar.bz2"), {"vitasdk/version_info.txt": vi,
                                                   "vitasdk/share/vita.toolchain.cmake": b"# tc",
                                                   "vitasdk/bin/vita-mksfoex.exe": b"MZ",
                                                   "vitasdk/bin/vita-pack-vpk.exe": b"MZ"}, "w:bz2")
    cm = make_zip(t.p("arc", "cmake.zip"), {"cmake-x/bin/cmake.exe": b"MZ", "cmake-x/share/x": b"1"})
    nj = make_zip(t.p("arc", "ninja-win.zip"), {"ninja.exe": b"MZ"})
    zl = make_tar(t.p("arc", "zlib.tar.gz"), {"zlib-1.3.1/zlib.h": b"/* zlib */"})
    with open(bootstrap.MANIFEST, encoding="utf-8") as f:
        real = json.load(f)["tools"]

    def ent(path, **kw):
        with open(path, "rb") as f:
            b = f.read()
        return dict(url=file_url(path), sha256=sha(b), size=len(b), **kw)
    return {
        "vitasdk": ent(sdk, version="test", dir="vitasdk", bin="vitasdk/bin", version_info=real["vitasdk"]["version_info"]),
        "cmake": ent(cm, version="4.4.4", dir="cmake-x", bin="cmake-x/bin"),
        "ninja": ent(nj, version="1.13.2", dir=".", bin="."),
        "zlib": ent(zl, version="1.3.1", dir="zlib-1.3.1"),
    }


DECOMP_FILES = {"assembly/asm/a.s": b"nop\n", "src/main.c": b"int main;\n", "include/x.h": b"#pragma once\n",
                "config/splat.yaml": b"name: x\n", "README.md": b"decomp\n"}


def fake_decomp_zip(t, files=DECOMP_FILES, name="decomp.zip", compress=zipfile.ZIP_DEFLATED):
    path = t.p("arc", name)
    os.makedirs(t.p("arc"), exist_ok=True)
    with zipfile.ZipFile(path, "w", compress) as z:
        z.writestr(zipfile.ZipInfo("burnout3-retail-decomp-%s/" % COMMIT), b"")
        for k, v in files.items():
            z.writestr("burnout3-retail-decomp-%s/%s" % (COMMIT, k), v)
    return path


def decomp_pins(t, zip_path, tree_files=DECOMP_FILES):
    with open(zip_path, "rb") as f:
        b = f.read()
    return {"repo": "x", "commit": COMMIT, "archive_url": file_url(zip_path),
            "sha256": sha(b), "size": len(b), "tree_sha256": tree_hash(tree_files), "tree_files": len(tree_files),
            "snapshot_name": "burnout3-retail-decomp"}


def own_root(root):
    """mark a test root as a bootstrap work folder (run() refuses a non-empty folder that is not one)"""
    os.makedirs(root, exist_ok=True)
    open(os.path.join(root, bootstrap.ROOT_MARKER), "w").close()


def put_elf(t, root):
    own_root(root)
    os.makedirs(os.path.join(root, "elf"), exist_ok=True)
    with open(os.path.join(root, "elf", bootstrap.ELF_NAME), "wb") as f:
        f.write(tiso.FAKE_ELF)


FAKE_REGEN = r'''
import os, sys
a = sys.argv[1:]
if "--verify" in a:
    d = a[a.index("--verify") + 1]
    ok = os.path.isfile(os.path.join(d, "native", "SNAPSHOT"))
    print("regen: verify", "ok" if ok else "missing")
    sys.exit(0 if ok else 1)
out = a[a.index("--out") + 1]
if os.environ.get("FAKE_REGEN_FAIL"):
    print("regen: 1 of 3 generated files do not match release/manifest/gen.sha256:")
    print("  differs  native/units/x.cpp")
    sys.exit(1)
for d in ("native", "native_nm"):
    os.makedirs(os.path.join(out, d), exist_ok=True)
with open(os.path.join(out, "native", "SNAPSHOT"), "w") as f:
    f.write("burnout3-retail-decomp %s\n" % a[a.index("--decomp-commit") + 1])
with open(os.path.join(out, "native_nm", "arena_sites.tsv"), "w") as f:
    f.write("sites\n")
print("regen: generated; jobs", a[a.index("--jobs") + 1], "elf", os.path.isfile(a[a.index("--elf") + 1]))
'''


def fake_source(t, name="source"):
    """A public source tree: the real public / port-libs manifests, a fake regen.py, the release files, the preset;
    plus files the public manifest denies (which the copy must leave out)."""
    root = t.p(name)
    with open(os.path.join(HERE, "public_manifest.txt"), "rb") as f:
        pub = f.read()
    with open(os.path.join(HERE, "portlibs_manifest.txt"), "rb") as f:
        plm = f.read()
    presets = json.dumps({"version": 3, "configurePresets": [{"name": "vita-release"}]}).encode()
    write_tree(root, {
        "tools/release/public_manifest.txt": pub,
        "tools/release/portlibs_manifest.txt": plm,
        "tools/release/regen.py": FAKE_REGEN.encode(),
        "tools/release/__pycache__/x.cpython-313.pyc": b"pyc",
        "release/manifest/gen.sha256": b"# hashes\n" + b"0" * 64 + b"  native/SNAPSHOT\n",
        "release/replay/check_compiles.jsonl.gz": b"gz",
        "vita/CMakePresets.json": presets,
        "vita/CMakeLists.txt": b"project(x)\n",
        "src/b3host/host.cpp": b"// port code\n",
        "README.md": b"readme\n",
        # denied: never copied
        "gen/native/units/old.cpp": b"old gen",
        "src/libs/rw/dev_copy.c": b"a dev tree's own copy",
        "build-nm/CMakeCache.txt": b"x",
        "NOTES-private.md": b"private",
        ".git/config": b"[core]",
    })
    return root


PL_FILES = {"src/libs/rw/rw_a.c": b"// 0x1000\nint a;\n", "include/gtmath/b3/GtMath.h": b"#pragma once\n",
            "src/native/native_hot/hot.cpp": b"int hot;\n", "config/arena_sites.tsv": b"sites\n"}


def fake_portlibs(t, name="portlibs", files=PL_FILES):
    root = t.p(name)
    write_tree(root, files)
    rows = {k: sha(v) for k, v in files.items()}
    text = portlibs.sums_text(rows).encode()
    with open(os.path.join(root, "PORTLIBS.sha256"), "wb") as f:
        f.write(text)
    with open(os.path.join(root, "PORTLIBS_VERSION"), "w") as f:
        f.write("portlibs test\nfiles %d\ntree_sha256 %s\n" % (len(rows), sha(text)))
    return root, sha(text)


# --------------------------------------------------------------------------

class ToolchainStepTests(Case):
    def test_fetch_unpack_resume(self):
        tools = fake_toolchain(self)
        pins = self.pins(tools=tools)
        root = self.p("root")
        rc, out = self.run_bs("--root", root, "--only", "toolchain", "--pins", pins, "--allow-foreign-host")
        self.assertEqual(rc, 0, out)
        st = load_json(os.path.join(root, "stamps", "toolchain.done"))
        self.assertTrue(os.path.isfile(os.path.join(st["tools"]["vitasdk"]["home"], "share", "vita.toolchain.cmake")))
        self.assertTrue(os.path.isfile(os.path.join(st["tools"]["cmake"]["bin"], "cmake.exe")))
        self.assertTrue(os.path.isfile(os.path.join(st["tools"]["ninja"]["bin"], "ninja.exe")))
        self.assertTrue(os.path.isfile(os.path.join(st["tools"]["zlib"]["home"], "zlib.h")))
        self.assertFalse(os.listdir(os.path.join(root, "downloads")), "archives removed after unpacking")
        rc, out = self.run_bs("--root", root, "--only", "toolchain", "--pins", pins, "--allow-foreign-host")
        self.assertIn("toolchain: already done", out)
        # a changed pin invalidates the stamp; the unpacked tools with an unchanged sha are kept (no download)
        tools["cmake"]["version"] = "4.4.5"
        pins2 = self.pins(tools=tools)
        os.remove(self.p("arc", "ninja-win.zip"))
        rc, out = self.run_bs("--root", root, "--only", "toolchain", "--pins", pins2, "--allow-foreign-host")
        self.assertEqual(rc, 0, out)
        self.assertNotIn("fetching", out)

    def test_bad_archive_hash(self):
        tools = fake_toolchain(self)
        tools["zlib"]["sha256"] = "1" * 64
        rc, out = self.run_bs("--root", self.p("root"), "--only", "toolchain", "--pins", self.pins(tools=tools),
                              "--allow-foreign-host")
        self.assertEqual(rc, 1)
        self.assertIn("expected " + "1" * 64, out)
        self.assertFalse(os.path.exists(self.p("root", "ext", "zlib")))

    def test_unpinned_refused(self):
        tools = fake_toolchain(self)
        tools["cmake"]["sha256"] = "TODO-verify"
        rc, out = self.run_bs("--root", self.p("root"), "--only", "toolchain", "--pins", self.pins(tools=tools),
                              "--allow-foreign-host")
        self.assertEqual(rc, 1)
        self.assertIn("cmake", out)
        self.assertIn("no verified URL + sha256", out)

    def test_own_vitasdk(self):
        tools = fake_toolchain(self)
        sdk = self.p("mysdk")
        bootstrap.extract_archive(self.p("arc", "vitasdk.tar.bz2"), self.p("sdkx"))
        shutil.move(self.p("sdkx", "vitasdk"), sdk)
        os.remove(self.p("arc", "vitasdk.tar.bz2"))   # proves it is not downloaded
        pins = self.pins(tools=tools)
        rc, out = self.run_bs("--root", self.p("root"), "--only", "toolchain", "--pins", pins, "--vitasdk", sdk,
                              "--allow-foreign-host")
        self.assertEqual(rc, 0, out)
        self.assertIn("version_info matches", out)
        vi = os.path.join(sdk, "version_info.txt")
        with open(vi) as f:
            text = f.read()
        with open(vi, "w") as f:
            f.write(text.replace("c527abce", "deadbeef"))
        rc, out = self.run_bs("--root", self.p("root2"), "--only", "toolchain", "--pins", pins, "--vitasdk", sdk,
                              "--allow-foreign-host")
        self.assertEqual(rc, 1)
        self.assertIn("vita-toolchain", out)
        self.assertIn("not the pinned one", out)


class DecompStepTests(Case):
    def setUp(self):
        super().setUp()
        self.root = self.p("root")
        put_elf(self, self.root)

    def go(self, pins, *extra):
        return self.run_bs("--root", self.root, "--only", "decomp", "--pins", pins, *extra)

    def check_ok(self, out):
        snap = os.path.join(self.root, "decomp", "SNAPSHOT")
        with open(snap, encoding="ascii") as f:
            self.assertEqual(f.read(), "burnout3-retail-decomp %s\n" % COMMIT)
        with open(os.path.join(self.root, "decomp", "orig", bootstrap.ELF_NAME), "rb") as f:
            self.assertEqual(f.read(), tiso.FAKE_ELF)
        with open(os.path.join(self.root, "decomp", "src", "main.c"), "rb") as f:
            self.assertEqual(f.read(), DECOMP_FILES["src/main.c"])

    def test_download_zip_sha(self):
        z = fake_decomp_zip(self)
        rc, out = self.go(self.pins(decomp=decomp_pins(self, z)))
        self.assertEqual(rc, 0, out)
        self.assertIn("checked by zip sha256", out)
        self.check_ok(out)

    def test_other_zip_same_tree(self):
        z = fake_decomp_zip(self)
        pins = self.pins(decomp=decomp_pins(self, z))
        alt = fake_decomp_zip(self, name="alt.zip", compress=zipfile.ZIP_STORED)   # other bytes, same files
        rc, out = self.go(pins, "--decomp-dir", alt)
        self.assertEqual(rc, 0, out)
        self.assertIn("checked by tree hash", out)
        self.check_ok(out)

    def test_changed_file_refused(self):
        z = fake_decomp_zip(self)
        pins = self.pins(decomp=decomp_pins(self, z))
        bad = fake_decomp_zip(self, dict(DECOMP_FILES, **{"src/main.c": b"int evil;\n"}), name="bad.zip")
        rc, out = self.go(pins, "--decomp-dir", bad)
        self.assertEqual(rc, 1)
        self.assertIn("not the pinned decomp", out)
        self.assertFalse(os.path.exists(os.path.join(self.root, "decomp")))

    def test_local_folder(self):
        z = fake_decomp_zip(self)
        pins = self.pins(decomp=decomp_pins(self, z))
        local = self.p("checkout")
        write_tree(local, dict(DECOMP_FILES, **{".git/HEAD": b"ref", "orig/SLUS_210.50": b"x", ".complete": b"c"}))
        rc, out = self.go(pins, "--decomp-dir", local)
        self.assertEqual(rc, 0, out)
        self.check_ok(out)
        self.assertFalse(os.path.exists(os.path.join(self.root, "decomp", ".git")))
        write_tree(local, {"src/extra.c": b"1"})
        rc, out = self.go(pins, "--decomp-dir", local, "--redo")
        self.assertEqual(rc, 1)
        self.assertIn("not the pinned decomp", out)


class PortlibsStepTests(Case):
    def setUp(self):
        super().setUp()
        self.src = fake_source(self)
        self.pl, self.pl_tree = fake_portlibs(self)
        self.root = self.p("root")
        own_root(self.root)

    def go(self, *extra, pins=None):
        return self.run_bs("--root", self.root, "--only", "portlibs", "--source", self.src,
                           "--pins", pins or self.pins(), *extra)

    def test_copy_and_overlay(self):
        os.makedirs(os.path.join(self.root, "src", "build", "vita-release"))
        write_tree(os.path.join(self.root, "src"), {"build/vita-release/keep.obj": b"o", "stale/old.txt": b"x",
                                                     "gen/native/units/u.cpp": b"old"})
        rc, out = self.go("--portlibs-dir", self.pl)
        self.assertEqual(rc, 0, out)
        self.assertIn("pins no port-libs tree hash", out)
        s = os.path.join(self.root, "src")
        for rel in ("README.md", "src/b3host/host.cpp", "vita/CMakePresets.json", "release/manifest/gen.sha256",
                    "release/replay/check_compiles.jsonl.gz", "build/vita-release/keep.obj"):
            self.assertTrue(os.path.isfile(os.path.join(s, *rel.split("/"))), rel)
        for rel in ("gen/native/units/old.cpp", "gen/native/units/u.cpp", "src/libs/rw/dev_copy.c",
                    "build-nm/CMakeCache.txt", "NOTES-private.md", ".git/config", "stale/old.txt",
                    "tools/release/__pycache__/x.cpython-313.pyc"):
            self.assertFalse(os.path.exists(os.path.join(s, *rel.split("/"))), rel)
        for rel, data in PL_FILES.items():
            with open(os.path.join(s, *rel.split("/")), "rb") as f:
                self.assertEqual(f.read(), data)
        st = load_json(os.path.join(self.root, "stamps", "portlibs.done"))
        self.assertEqual(st["tree_sha256"], self.pl_tree)
        self.assertFalse(st["pinned"])
        rc, out = self.go("--portlibs-dir", self.pl)
        self.assertIn("portlibs: already done", out)
        write_tree(self.src, {"src/b3host/new.cpp": b"new"})   # a changed source tree runs the step again
        rc, out = self.go("--portlibs-dir", self.pl)
        self.assertNotIn("already done", out)
        self.assertTrue(os.path.isfile(os.path.join(s, "src", "b3host", "new.cpp")))

    def test_pinned_tree(self):
        pins = self.pins(portlibs={"tree_sha256": self.pl_tree})
        rc, out = self.go("--portlibs-dir", self.pl, pins=pins)
        self.assertEqual(rc, 0, out)
        pins = self.pins(portlibs={"tree_sha256": "2" * 64})
        rc, out = self.go("--portlibs-dir", self.pl, "--redo", pins=pins)
        self.assertEqual(rc, 1)
        self.assertIn("expected " + "2" * 64, out)

    def test_zip_and_tamper(self):
        z = self.p("pl.zip")
        with zipfile.ZipFile(z, "w") as zf:
            for dp, _, fns in os.walk(self.pl):
                for fn in fns:
                    full = os.path.join(dp, fn)
                    zf.write(full, "repo-abc/" + os.path.relpath(full, self.pl).replace(os.sep, "/"))
        rc, out = self.go("--portlibs-dir", z)
        self.assertEqual(rc, 0, out)
        with open(os.path.join(self.pl, "src", "libs", "rw", "rw_a.c"), "ab") as f:
            f.write(b"// changed")
        rc, out = self.go("--portlibs-dir", self.pl, "--redo")
        self.assertEqual(rc, 1)
        self.assertIn("hash differs: src/libs/rw/rw_a.c", out)

    def test_placeholder_user_refused(self):
        # github_user still the placeholder -> refused before anything runs
        rc, out = self.go()
        self.assertEqual(rc, 2)
        self.assertIn("STOPPED before starting", out)
        self.assertIn('placeholder github_user "%s"' % bootstrap.GITHUB_USER_PLACEHOLDER, out)
        self.assertIn("--portlibs-dir", out)
        self.assertFalse(os.path.exists(os.path.join(self.root, "src")))
        # ... also when the tree hash is pinned; --portlibs-dir still works with the placeholder
        pins = self.pins(portlibs=dict(self.pl_pins(), tree_sha256=self.pl_tree))
        rc, out = self.go(pins=pins)
        self.assertEqual(rc, 2)
        rc, out = self.go("--portlibs-dir", self.pl, pins=pins)
        self.assertEqual(rc, 0, out)

    def pl_pins(self, user="some-user", tree=None):
        return {"repo": "https://github.com/{github_user}/Burnout3-Vita-Portlibs", "tag": "v1.0.0",
                "archive_url": "file:///" + self.p("gh", "{github_user}", "pl-v1.0.0.zip").replace("\\", "/").lstrip("/"),
                "tree_sha256": tree or self.pl_tree, "tree_files": len(PL_FILES)}

    def pl_zip(self, user="some-user"):
        d = self.p("gh", user)
        os.makedirs(d, exist_ok=True)
        with zipfile.ZipFile(os.path.join(d, "pl-v1.0.0.zip"), "w") as zf:
            for dp, _, fns in os.walk(self.pl):
                for fn in fns:
                    full = os.path.join(dp, fn)
                    zf.write(full, "Burnout3-Vita-Portlibs-1.0.0/" + os.path.relpath(full, self.pl).replace(os.sep, "/"))

    def test_download_by_tree_hash(self):
        self.pl_zip()
        pins = self.pins(github_user="some-user", portlibs=self.pl_pins())
        rc, out = self.go(pins=pins)
        self.assertEqual(rc, 0, out)
        self.assertIn("download some-user v1.0.0", out)
        st = load_json(os.path.join(self.root, "stamps", "portlibs.done"))
        self.assertEqual(st["tree_sha256"], self.pl_tree)
        self.assertTrue(st["pinned"])
        for rel, data in PL_FILES.items():
            with open(os.path.join(self.root, "src", *rel.split("/")), "rb") as f:
                self.assertEqual(f.read(), data)
        self.assertFalse(os.path.exists(os.path.join(self.root, "downloads", "portlibs.zip")))
        # other content behind the tag: refused by the tree hash
        rc, out = self.go("--redo", pins=self.pins(github_user="some-user", portlibs=self.pl_pins(tree="3" * 64)))
        self.assertEqual(rc, 1)
        self.assertIn("expected " + "3" * 64, out)

    def test_bad_user_and_unpinned_tree(self):
        for user in ("bad user", "-x", "a" * 40, "a--b"):
            rc, out = self.go(pins=self.pins(github_user=user, portlibs=self.pl_pins()))
            self.assertEqual(rc, 2, user)
            self.assertIn("is not a GitHub user", out)
        rc, out = self.go(pins=self.pins(github_user="some-user",
                                         portlibs=dict(self.pl_pins(), tree_sha256="TODO-export")))
        self.assertEqual(rc, 2)
        self.assertIn("pins no port-libs tree_sha256", out)


class RegenStepTests(Case):
    def setUp(self):
        super().setUp()
        self.root = self.p("root")
        put_elf(self, self.root)
        os.makedirs(os.path.join(self.root, "decomp", "src"))
        src = fake_source(self)
        shutil.copytree(src, os.path.join(self.root, "src"))
        write_tree(os.path.join(self.root, "src"), {"gen/native/old.txt": b"old"})

    def test_ok_and_install(self):
        rc, out = self.run_bs("--root", self.root, "--only", "regen", "--jobs", "3")
        self.assertEqual(rc, 0, out)
        self.assertIn("jobs 3 elf True", out)
        g = os.path.join(self.root, "src", "gen")
        self.assertTrue(os.path.isfile(os.path.join(g, "native", "SNAPSHOT")))
        self.assertFalse(os.path.exists(os.path.join(g, "native", "old.txt")))
        self.assertFalse(os.path.exists(os.path.join(self.root, "gen.new")))
        with open(bootstrap.MANIFEST, encoding="utf-8") as f:
            commit = json.load(f)["decomp"]["commit"]
        with open(os.path.join(g, "native", "SNAPSHOT")) as f:
            self.assertIn(commit, f.read())

    def test_mismatch_stops(self):
        os.environ["FAKE_REGEN_FAIL"] = "1"
        try:
            rc, out = self.run_bs("--root", self.root, "--only", "regen")
        finally:
            del os.environ["FAKE_REGEN_FAIL"]
        self.assertEqual(rc, 1)
        self.assertIn("differs  native/units/x.cpp", out)
        self.assertIn("never built", out)
        self.assertTrue(os.path.isfile(os.path.join(self.root, "src", "gen", "native", "old.txt")), "gen/ untouched")


class FakeTools:
    """Stands in for bootstrap.run_tool: records each command, simulates cmake / vita-mksfoex / vita-pack-vpk."""

    def __init__(self, test, build_rc=0, interrupt=False):
        self.t = test
        self.calls = []
        self.build_rc = build_rc
        self.interrupt = interrupt

    def __call__(self, ctx, cmd, logname, cwd=None, env=None):
        self.calls.append((cmd, env))
        exe = os.path.basename(cmd[0]).lower()
        if exe.startswith("cmake") and "--preset" in cmd:
            os.makedirs(cmd[cmd.index("-B") + 1], exist_ok=True)
            return 0
        if exe.startswith("cmake") and "--build" in cmd:
            b = cmd[cmd.index("--build") + 1]
            write_tree(b, {"CMakeFiles/b3gen.dir/u1.cpp.obj": elf_object(True)})
            if self.interrupt:
                write_tree(b, {"CMakeFiles/b3gen.dir/u2.cpp.obj": elf_object(False), "b3native": b"half"})
                raise KeyboardInterrupt
            rc = self.build_rc.pop(0) if isinstance(self.build_rc, list) else self.build_rc
            if rc:
                return rc
            write_tree(b, {"eboot.bin": b"SCE eboot", "b3native": b"ELF"})
            return 0
        if exe.startswith("vita-mksfoex"):
            with open(cmd[-1], "wb") as f:
                f.write(b"\0PSF" + " ".join(cmd[1:-1]).encode())
            return 0
        if exe.startswith("vita-pack-vpk"):
            sfo, eboot = cmd[cmd.index("-s") + 1], cmd[cmd.index("-b") + 1]
            with zipfile.ZipFile(cmd[-1], "w") as z:
                z.write(eboot, "eboot.bin")
                z.write(sfo, "sce_sys/param.sfo")
                for i, a in enumerate(cmd):
                    if a == "-a":
                        s, d = cmd[i + 1].split("=", 1)
                        z.write(s, d)
            return 0
        raise AssertionError("unexpected tool %s" % cmd)


def fake_toolchain_stamp(t, root):
    tools = {}
    for name, files in (("vitasdk", ["bin/vita-mksfoex.exe", "bin/vita-pack-vpk.exe", "version_info.txt"]),
                        ("cmake", ["bin/cmake.exe"]), ("ninja", ["ninja.exe"]), ("zlib", ["zlib.h"])):
        home = os.path.join(root, "ext", name)
        write_tree(home, {f: b"x" for f in files})
        tools[name] = {"home": home, "sha256": "a" * 64, "version": "v"}
        tools[name]["bin"] = home if name == "ninja" else os.path.join(home, "bin")
    os.makedirs(os.path.join(root, "stamps"), exist_ok=True)
    with open(os.path.join(root, "stamps", "toolchain.done"), "w") as f:
        json.dump({"tools": tools}, f)


class BuildStepTests(Case):
    def setUp(self):
        super().setUp()
        self.root = self.p("root")
        fake_toolchain_stamp(self, self.root)
        write_tree(os.path.join(self.root, "src"), {
            "gen/native/SNAPSHOT": b"x", "vita/CMakePresets.json":
                json.dumps({"configurePresets": [{"name": "vita-release"}]}).encode()})

    def test_configure_build_env(self):
        tools = FakeTools(self)
        self.patch("run_tool", tools)
        rc, out = self.run_bs("--root", self.root, "--only", "build", "--jobs", "5")
        self.assertEqual(rc, 0, out)
        (conf, env), (build, _) = tools.calls
        self.assertEqual(conf[1:3], ["--preset", "vita-release"])
        self.assertIn("-DCMAKE_MAKE_PROGRAM=" + bootstrap.fwd(os.path.join(self.root, "ext", "ninja", "ninja.exe")), conf)
        self.assertTrue(any(c.startswith("-DPython3_EXECUTABLE=") for c in conf))
        self.assertEqual(conf[conf.index("-B") + 1], bootstrap.fwd(os.path.join(self.root, "src", "build", "vita-release")))
        self.assertEqual(env["VITASDK"], bootstrap.fwd(os.path.join(self.root, "ext", "vitasdk")))
        self.assertEqual(env["B3VITA_ZLIB_DIR"], bootstrap.fwd(os.path.join(self.root, "ext", "zlib")))
        self.assertEqual((env["B3VITA_VERSION"], env["B3VITA_BUILD_DATE"]), ("0.0.0-unofficial", "2000-01-01"))
        self.assertNotIn("SOURCE_DATE_EPOCH", env)
        self.assertTrue(env["PATH"].startswith(os.path.join(self.root, "ext", "vitasdk", "bin")))
        self.assertEqual(build[-2:], ["--parallel", "5"])
        self.assertIn("cannot equal the official one", out)
        st = load_json(os.path.join(self.root, "stamps", "build.done"))
        self.assertEqual(st["eboot_sha256"], sha(b"SCE eboot"))
        self.assertFalse(os.path.exists(os.path.join(self.root, "stamps", "build.running")))

    def test_pinned_version(self):
        tools = FakeTools(self)
        self.patch("run_tool", tools)
        with open(bootstrap.MANIFEST, encoding="utf-8") as f:
            pk = json.load(f)["package"]
        pk.update(version="1.0.0", build_date="2026-12-20")
        rc, out = self.run_bs("--root", self.root, "--only", "build", "--pins", self.pins(package=pk))
        self.assertEqual(rc, 0, out)
        env = tools.calls[0][1]
        self.assertEqual((env["B3VITA_VERSION"], env["B3VITA_BUILD_DATE"]), ("1.0.0", "2026-12-20"))
        self.assertNotIn("cannot equal", out)

    def test_transient_failure_retried(self):
        tools = FakeTools(self, build_rc=[1, 0])
        self.patch("run_tool", tools)
        rc, out = self.run_bs("--root", self.root, "--only", "build")
        self.assertEqual(rc, 0, out)
        self.assertIn("trying once more", out)
        self.assertIn("build: ok", out)

    def test_failure_and_interrupt_recovery(self):
        tools_failed = FakeTools(self, build_rc=2)
        self.patch("run_tool", tools_failed)
        rc, out = self.run_bs("--root", self.root, "--only", "build")
        self.assertEqual(rc, 1)
        self.assertIn("Run again to continue", out)
        self.assertIn("trying once more", out)
        builds = [c for c, _ in tools_failed.calls if "--build" in c]
        self.assertEqual(len(builds), 2)
        self.patch("run_tool", FakeTools(self, interrupt=True))
        rc, out = self.run_bs("--root", self.root, "--only", "build")
        self.assertEqual(rc, 130)
        b = os.path.join(self.root, "src", "build", "vita-release")
        self.assertTrue(os.path.isfile(os.path.join(self.root, "stamps", "build.running")))
        old = os.path.join(b, "CMakeFiles", "b3gen.dir", "old.obj")
        write_tree(b, {"CMakeFiles/b3gen.dir/old.obj": b"not an object but old",
                       ".ninja_deps": ninja_deps(["a.obj", "a.cpp", "b.obj"], [(0, [1])], cut=3)})
        past = time.time() - 3600
        os.utime(old, (past, past))
        tools = FakeTools(self)
        self.patch("run_tool", tools)
        rc, out = self.run_bs("--root", self.root, "--only", "build")
        self.assertEqual(rc, 0, out)
        self.assertIn("interrupted", out)
        self.assertIn("CMakeFiles/b3gen.dir/u2.cpp.obj", out)
        self.assertIn("b3native", out)
        self.assertTrue(os.path.isfile(old))
        self.assertEqual(bootstrap.check_ninja_deps(os.path.join(b, ".ninja_deps"))[0], "ok")


class NinjaAndObjectTests(Case):
    def write(self, name, data):
        p = self.p(name)
        with open(p, "wb") as f:
            f.write(data)
        return p

    def test_deps_states(self):
        good = ninja_deps(["a.o", "a.c", "a.h"], [(0, [1, 2])])
        self.assertEqual(bootstrap.check_ninja_deps(self.write("ok", good)), ("ok", len(good)))
        st, end = bootstrap.check_ninja_deps(self.write("cut", good[:-2]))
        self.assertEqual(st, "truncated")
        self.assertEqual(end, len(ninja_deps(["a.o", "a.c", "a.h"], [])))
        self.assertEqual(bootstrap.check_ninja_deps(self.write("chk", ninja_deps(["a", "b"], [], bad_checksum_at=1)))[0],
                         "corrupt")
        self.assertEqual(bootstrap.check_ninja_deps(self.write("ids", ninja_deps(["a"], [(0, [7])])))[0], "corrupt")
        self.assertEqual(bootstrap.check_ninja_deps(self.write("hdr", b"# ninjadeps\n" + struct.pack("<i", 3)))[0],
                         "badheader")
        self.assertEqual(bootstrap.check_ninja_deps(self.write("junk", b"\0" * 40))[0], "badheader")

    def test_object_complete(self):
        self.assertTrue(bootstrap.object_complete(self.write("a.obj", elf_object(True))))
        self.assertFalse(bootstrap.object_complete(self.write("b.obj", elf_object(False))))
        self.assertFalse(bootstrap.object_complete(self.write("c.obj", b"")))
        ar = b"!<arch>\n" + b"a.o/            0           0     0     644     4         `\n" + b"abcd"
        self.assertTrue(bootstrap.object_complete(self.write("l.a", ar)))
        self.assertFalse(bootstrap.object_complete(self.write("m.a", ar[:70])))


class PackageStepTests(Case):
    def setUp(self):
        super().setUp()
        self.root = self.p("root")
        fake_toolchain_stamp(self, self.root)
        self.isodir = self.p("Mein \u00d6rdner (x) & co")
        os.makedirs(self.isodir)
        self.iso = os.path.join(self.isodir, "Burnout 3 \u00e9.iso")
        self.patch("REPO", self.p("repo"))
        self.outdir = self.p("repo", "release")   # the default place of the VPK
        write_tree(self.p("repo", "vita", "livearea"), {f: f.encode() for f in bootstrap.SCE_SYS_PICTURES})
        with open(self.iso, "wb") as f:
            f.write(b"iso")
        eboot = os.path.join(self.root, "src", "build", "vita-release", "eboot.bin")
        write_tree(os.path.dirname(eboot), {"eboot.bin": b"SCE eboot"})
        with open(os.path.join(self.root, "stamps", "build.done"), "w") as f:
            json.dump({"eboot": eboot, "eboot_sha256": sha(b"SCE eboot"), "eboot_size": 9, "version": "1.0.0",
                       "build_date": "2026-12-20", "elf_sha256": "e" * 64}, f)
        with open(os.path.join(self.root, "stamps", "iso.done"), "w") as f:
            json.dump({"sha256": bootstrap.RETAIL_ELF_SHA256, "iso_dir": self.isodir}, f)

    def test_vpk_in_release_folder(self):
        tools = FakeTools(self)
        self.patch("run_tool", tools)
        rc, out = self.run_bs("--root", self.root, "--only", "package")
        self.assertEqual(rc, 0, out)
        sfo_cmd = tools.calls[0][0]
        self.assertIn("TITLE_ID=BTRC00001", sfo_cmd)
        self.assertIn("APP_VER=01.00", sfo_cmd)
        self.assertIn("ATTRIBUTE2=12", sfo_cmd)
        vpk = os.path.join(self.outdir, "Burnout3-Vita.vpk")
        with zipfile.ZipFile(vpk) as z:
            self.assertEqual(sorted(z.namelist()), sorted(
                ["eboot.bin", "sce_sys/param.sfo"] + ["sce_sys/" + f for f in bootstrap.SCE_SYS_PICTURES]))
        with open(os.path.join(self.outdir, "build_report.txt"), encoding="utf-8") as f:
            rep = f.read()
        self.assertIn(sha(b"SCE eboot"), rep)
        self.assertIn("not published", rep)
        self.assertIn("version stamp 1.0.0 (2026-12-20)", rep)
        self.assertNotIn(self.tmp, rep, "no local paths in the report")
        rc, out = self.run_bs("--root", self.root, "--only", "package")
        self.assertIn("package: already done", out)

    def test_official_hash_and_out(self):
        self.patch("run_tool", FakeTools(self))
        with open(bootstrap.MANIFEST, encoding="utf-8") as f:
            pk = json.load(f)["package"]
        pk["official_eboot_sha256"] = sha(b"SCE eboot")
        os.makedirs(self.p("sce", "livearea", "contents"))
        write_tree(self.p("sce"), {"icon0.png": b"png"})
        rc, out = self.run_bs(self.iso, "--root", self.root, "--only", "package", "--out", self.p("out dir"),
                              "--sce-sys", self.p("sce"), "--pins", self.pins(package=pk))
        self.assertEqual(rc, 0, out)
        with zipfile.ZipFile(self.p("out dir", "Burnout3-Vita.vpk")) as z:
            self.assertIn("sce_sys/icon0.png", z.namelist())
        with open(self.p("out dir", "build_report.txt"), encoding="utf-8") as f:
            self.assertIn("SAME", f.read())

    def test_vpk_reproducible(self):
        # vita-pack-vpk writes the files' mtimes: two runs at different times must still give the same VPK
        shas = []
        for when in (1_000_000_000, 1_700_000_000):
            self.patch("run_tool", FakeTools(self))
            eboot = os.path.join(self.root, "src", "build", "vita-release", "eboot.bin")
            os.utime(eboot, (when, when))
            rc, out = self.run_bs("--root", self.root, "--only", "package", "--redo")
            self.assertEqual(rc, 0, out)
            vpk = os.path.join(self.outdir, "Burnout3-Vita.vpk")
            with zipfile.ZipFile(vpk) as z:
                self.assertIsNone(z.testzip())
                self.assertEqual({i.date_time for i in z.infolist()}, {(2026, 12, 20, 0, 0, 0)})
                self.assertEqual(z.read("eboot.bin"), b"SCE eboot")
            shas.append(bootstrap.sha256_file(vpk))
        self.assertEqual(shas[0], shas[1])

    def test_changed_eboot_refused(self):
        self.patch("run_tool", FakeTools(self))
        with open(os.path.join(self.root, "src", "build", "vita-release", "eboot.bin"), "ab") as f:
            f.write(b"!")
        rc, out = self.run_bs("--root", self.root, "--only", "package")
        self.assertEqual(rc, 1)
        self.assertIn("changed since the build step", out)


class SmallTests(Case):
    def test_app_ver(self):
        f = bootstrap.app_ver_for
        self.assertEqual(f("1.0.0"), "01.00")
        self.assertEqual(f("0.2.3+abc"), "00.23")
        self.assertEqual(f("1.4.2-rc1"), "01.42")
        self.assertEqual(f("0.0.0-unofficial"), "00.00")
        self.assertEqual(f("weird"), "00.01")
        self.assertEqual(f("1.0.0", "02.05"), "02.05")
        self.assertEqual(f("1.0.0", "TODO-pin"), "01.00")

    def test_root_paths(self):
        safe = self._saved["path_is_safe"]
        self.assertTrue(safe(r"C:\Home\sam\AppData\Local\b3vb"))
        self.assertFalse(safe(r"C:\Home\Sam Smith\AppData\Local\b3vb"))
        self.assertFalse(safe("C:\\Home\\j\u00fcrgen\\AppData\\Local\\b3vb"))
        self.assertFalse(safe("C:\\" + "x" * 77))                # 80 characters
        self.assertTrue(safe("C:\\" + "x" * 76))                 # 79: ROOT_MAX_LEN
        self.assertFalse(safe(r"C:\Home\a(b)\x"))
        self.assertIn("80 characters long", bootstrap.root_problem("C:\\" + "x" * 77))
        self.assertIn("space", bootstrap.root_problem(r"C:\Home\Sam Smith\b3vb"))
        self.assertIn("\u00fc", bootstrap.root_problem("C:\\j\u00fcrgen\\b3vb"))
        self.assertIsNone(bootstrap.root_problem(r"C:\b3vb"))
        self.patch("path_is_safe", safe)
        too_long = self.p("x" * 80)       # refused before anything is created
        rc, out = self.run_bs("--root", too_long, "--list")
        self.assertEqual(rc, 2)
        self.assertIn("%d characters long" % len(too_long), out)
        self.assertFalse(os.path.exists(too_long))
        old = os.environ.get("LOCALAPPDATA")
        os.environ["LOCALAPPDATA"] = "C:\\Home\\j\u00fcrgen\\AppData\\Local"
        self.patch("path_is_safe", safe)
        try:
            self.patch("REPO", r"C:\Burnout3-Native-Vita")   # the source folder's own build\ when it is short and plain
            self.assertEqual(bootstrap.default_root(), os.path.join(r"C:\Burnout3-Native-Vita", "build"))
            self.patch("REPO", "C:\\" + "x" * 80)             # else a short plain folder
            r = bootstrap.default_root()
            self.assertTrue(safe(r), r)
            self.assertTrue(r.lower().endswith("b3vb"))
        finally:
            if old is None:
                del os.environ["LOCALAPPDATA"]
            else:
                os.environ["LOCALAPPDATA"] = old
        rc, out = self.run_bs("--root", self.p("with space"), "--list")
        self.assertEqual(rc, 2)
        self.assertIn("--root", out)

    def test_long_build_paths(self):
        b = self.p("b")
        os.makedirs(b)
        short = "CMakeFiles/b3gen.dir/0123abcd/u.cpp.obj"
        long_ = "CMakeFiles/b3gen.dir/C_/" + "y" * 250 + "/u.cpp.obj"
        with open(os.path.join(b, "build.ninja"), "w", encoding="utf-8") as f:
            f.write("build %s: CXX_COMPILER__b3gen_unscanned_Release C$:/x/u.cpp || cmake_object_order\n" % short)
            f.write("build %s: CXX_COMPILER__b3gen_unscanned_Release C$:/x/u.cpp\n" % long_)
            f.write("build b3native: CXX_EXECUTABLE_LINKER__b3native_Release %s\n" % short)
        got = bootstrap.long_build_paths(b)
        self.assertEqual(len(got), 1)
        self.assertTrue(got[0][1].endswith(long_.replace("/", os.sep)) or got[0][1].endswith(long_))
        self.assertEqual(bootstrap.long_build_paths(self.p("none")), [])

    def test_disk_space_preflight(self):
        class DU:
            def __init__(self, free):
                self.free = free
        rc, out = self.run_bs("--root", self.p("r0"), "--list")
        self.assertEqual(rc, 0, out)
        real = bootstrap.shutil.disk_usage
        try:
            bootstrap.shutil.disk_usage = lambda p: DU(int(0.5 * (1 << 30)))
            e = self.p("SLUS_210.50")
            with open(e, "wb") as f:
                f.write(tiso.FAKE_ELF)
            self.patch("RETAIL_ELF_SHA256", sha(tiso.FAKE_ELF))
            rc, out = self.run_bs("--root", self.p("r1"), "--only", "iso", "--elf", e)
            self.assertEqual(rc, 1, out)
            self.assertIn("STOPPED before starting", out)
            self.assertIn("--force", out)
            self.assertFalse(os.path.exists(self.p("r1", "stamps", "iso.done")))
            rc, out = self.run_bs("--root", self.p("r1"), "--only", "iso", "--elf", e, "--force")
            self.assertEqual(rc, 0, out)
            self.assertIn("Continuing because of --force", out)
            # nothing left to run: no space needed
            rc, out = self.run_bs("--root", self.p("r1"), "--only", "iso", "--elf", e)
            self.assertEqual(rc, 0, out)
            self.assertIn("iso: already done", out)
            bootstrap.shutil.disk_usage = lambda p: DU(4 << 30)
            rc, out = self.run_bs("--root", self.p("r2"), "--only", "iso", "--elf", e)
            self.assertEqual(rc, 0, out)
        finally:
            bootstrap.shutil.disk_usage = real
        c = bootstrap.Ctx(self.p("r3"), None)
        try:
            full = bootstrap.space_needed_gb(c, bootstrap.STEPS)
            self.assertAlmostEqual(full, sum(bootstrap.STEP_SPACE_GB.values()) + bootstrap.FREE_SPACE_MARGIN_GB)
            self.assertLessEqual(full, bootstrap.FREE_SPACE_GB + 0.5)
        finally:
            c.close()

    def test_stop_after(self):
        e = self.p("SLUS_210.50")
        with open(e, "wb") as f:
            f.write(tiso.FAKE_ELF)
        self.patch("RETAIL_ELF_SHA256", sha(tiso.FAKE_ELF))
        rc, out = self.run_bs("--root", self.p("r"), "--elf", e, "--stop-after", "iso")
        self.assertEqual(rc, 0, out)
        self.assertIn("steps iso (log", out)
        self.assertIn("stopped after step 'iso'", out)
        self.assertNotIn("toolchain:", out)

    def test_foreign_root_refused(self):
        ours = bootstrap.root_is_ours
        self.assertTrue(ours(self.p("new")))
        os.makedirs(self.p("py", "python-3.13.15"))
        self.assertTrue(ours(self.p("py")))                     # build_from_iso.bat's embeddable Python only
        write_tree(self.p("proj"), {"src/main.c": b"mine", "notes.txt": b"x"})
        self.assertFalse(ours(self.p("proj")))
        write_tree(self.p("half"), {"src/main.c": b"mine"})
        self.assertFalse(ours(self.p("half")))
        rc, out = self.run_bs("--root", self.p("proj"), "--only", "portlibs")
        self.assertEqual(rc, 2, out)
        self.assertTrue(os.path.isfile(self.p("proj", "src", "main.c")))
        self.assertFalse(os.path.exists(self.p("proj", bootstrap.ROOT_MARKER)))
        rc, out = self.run_bs("--root", self.p("new"), "--list")
        self.assertEqual(rc, 0, out)
        self.assertTrue(os.path.isfile(self.p("new", bootstrap.ROOT_MARKER)))
        self.assertTrue(ours(self.p("new")))

    def test_report_has_no_local_paths(self):
        ctx = bootstrap.Ctx(self.p("r"), os.path.join(self.p("Disc Folder"), "b3.iso"), source=self.p("srcx"))
        try:
            w = "x under %s; cannot write %s; %s" % (self.p("r", "out"), self.p("Disc Folder").replace("\\", "/"),
                                                    os.path.join(os.path.expanduser("~"), "Downloads"))
            got = bootstrap._no_local_paths(ctx, w)
        finally:
            ctx.close()
        self.assertNotIn(self.tmp, got)
        self.assertNotIn(os.path.expanduser("~"), got)
        self.assertIn("<root>", got)
        self.assertIn("<disc folder>", got)
        self.assertIn("<home>", got)

    def test_elf_option(self):
        e = self.p("SLUS_210.50")
        with open(e, "wb") as f:
            f.write(tiso.FAKE_ELF)
        rc, out = self.run_bs("--root", self.p("root"), "--only", "iso", "--elf", e)
        self.assertEqual(rc, 1)
        self.assertIn("not the retail NTSC-U", out)
        self.patch("RETAIL_ELF_SHA256", sha(tiso.FAKE_ELF))
        rc, out = self.run_bs("--root", self.p("root"), "--only", "iso", "--elf", e)
        self.assertEqual(rc, 0, out)
        rc, out = self.run_bs("--root", self.p("root"), "--only", "iso")
        self.assertIn("iso: already done", out)

    def test_later_stamps_cleared(self):
        root = self.p("root")
        os.makedirs(os.path.join(root, "stamps"))
        for s in ("regen", "build", "package"):
            with open(os.path.join(root, "stamps", s + ".done"), "w") as f:
                f.write("{}")
        p = os.path.join(self.tmp, "t.iso")
        with open(p, "wb") as f:
            f.write(tiso.build_iso(tiso.sample_tree()))
        self.patch("RETAIL_ELF_SHA256", sha(tiso.FAKE_ELF))
        rc, out = self.run_bs(p, "--root", root, "--only", "iso")
        self.assertEqual(rc, 0, out)
        self.assertEqual(os.listdir(os.path.join(root, "stamps")), ["iso.done"])


class FullFlowTests(Case):
    """Every step in order with fake inputs: fake disc, file:// toolchain and decomp, local port-libs, fake regen.py,
    simulated cmake / vita tools; then a second run resumes with every step done."""

    def test_all_steps(self):
        self.patch("RETAIL_ELF_SHA256", sha(tiso.FAKE_ELF))
        isodir = self.p("Disc \u00e9 folder")
        os.makedirs(isodir)
        iso = os.path.join(isodir, "Burnout 3.iso")
        with open(iso, "wb") as f:
            f.write(tiso.build_iso(tiso.sample_tree()))
        z = fake_decomp_zip(self)
        pins = self.pins(tools=fake_toolchain(self), decomp=decomp_pins(self, z))
        src = fake_source(self)
        pl, _ = fake_portlibs(self)
        tools = FakeTools(self)
        regen_calls = []
        real_run_tool = bootstrap.run_tool

        def run_tool(ctx, cmd, logname, cwd=None, env=None):
            if cmd[0] == sys.executable:
                regen_calls.append(cmd)
                return real_run_tool(ctx, cmd, logname, cwd, env)
            return tools(ctx, cmd, logname, cwd, env)
        self.patch("run_tool", run_tool)
        args = [iso, "--root", self.p("root"), "--pins", pins, "--source", src, "--portlibs-dir", pl,
                "--allow-foreign-host"]
        rc, out = self.run_bs(*args)
        self.assertEqual(rc, 0, out)
        self.assertEqual(len(regen_calls), 2)
        self.assertEqual(os.listdir(isodir), ["Burnout 3.iso"], "nothing is written beside the disc image")
        self.assertTrue(os.path.isfile(os.path.join(src, "release", "Burnout3-Vita.vpk")))
        with open(os.path.join(src, "release", "build_report.txt"), encoding="utf-8") as f:
            rep = f.read()
        self.assertIn("decomp %s" % COMMIT, rep)
        self.assertIn("NOT PINNED", rep)
        rc, out = self.run_bs(*args)
        self.assertEqual(rc, 0, out)
        for s in bootstrap.STEPS:
            self.assertIn("%s: already done" % s, out)


if __name__ == "__main__":
    unittest.main(verbosity=2)
