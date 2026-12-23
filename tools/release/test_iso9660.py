"""Tests for iso9660.py and bootstrap.py's disc step, on tiny ISO9660 images written here.

    python -I tools/release/test_iso9660.py        (B3_TEST_TMP=<dir> to choose where temp files go)
"""

import hashlib
import io
import os
import struct
import sys
import tempfile
import unittest
from contextlib import redirect_stdout

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)

import bootstrap  # noqa: E402
import iso9660  # noqa: E402

S = 2048


# --------------------------------------------------------------------------
# a minimal ISO9660 writer (test use only)

def both16(v):
    return struct.pack("<H", v) + struct.pack(">H", v)


def both32(v):
    return struct.pack("<I", v) + struct.pack(">I", v)


def dir_record(name, lba, size, flags):
    ident = name if isinstance(name, bytes) else name.encode("ascii")
    n = 33 + len(ident)
    n += n & 1
    rec = bytearray(n)
    rec[0] = n
    rec[2:10] = both32(lba)
    rec[10:18] = both32(size)
    rec[18:25] = bytes([125, 12, 17, 0, 0, 0, 0])
    rec[25] = flags
    rec[28:32] = both16(1)
    rec[32] = len(ident)
    rec[33:33 + len(ident)] = ident
    return bytes(rec)


def build_iso(tree, volume_id="TESTDISC", multi_extent=None):
    """tree: {name: bytes | dict}. Returns the image bytes (2048-byte sectors)."""
    sectors = {}
    next_lba = [20]  # 16 = PVD, 17 = terminator, 18/19 = path tables

    def alloc(nbytes):
        lba = next_lba[0]
        next_lba[0] += max(1, (nbytes + S - 1) // S)
        return lba

    def put(lba, data):
        for i in range(0, max(len(data), 1), S):
            sectors[lba + i // S] = data[i:i + S].ljust(S, b"\0")

    def layout_dir(node, self_lba, parent_lba, parent_size):
        # children first get their own extents; then this directory's records are packed
        entries = []
        for name in sorted(node):
            val = node[name]
            if isinstance(val, dict):
                entries.append((name, "dir", val))
            else:
                entries.append((name, "file", val))
        recs = []
        child_dirs = []
        for name, kind, val in entries:
            if kind == "file":
                if multi_extent and node is tree and name == multi_extent[0]:
                    split = multi_extent[1]
                    a, b = val[:split], val[split:]
                    la = alloc(len(a))
                    put(la, a)
                    lb = alloc(len(b))
                    put(lb, b)
                    recs.append(dir_record(name + ";1", la, len(a), 0x80))
                    recs.append(dir_record(name + ";1", lb, len(b), 0))
                else:
                    lba = alloc(len(val))
                    put(lba, val)
                    recs.append(dir_record(name + ";1", lba, len(val), 0))
            else:
                child_dirs.append((name, val))
                recs.append(None)
        return entries, recs, child_dirs

    def write_dir(node, parent):
        # sizes of directories depend only on record lengths, so compute them before allocating
        def dir_size(n):
            recs = [34, 34]
            for name in n:
                ident = name if isinstance(n[name], dict) else name + ";1"
                ln = 33 + len(ident)
                ln += ln & 1
                recs.append(ln)
                if multi_extent and n is tree and name == multi_extent[0]:
                    recs.append(ln)
            used, total = 0, 0
            for r in recs:
                if used + r > S:
                    total += S
                    used = 0
                used += r
            return total + S if used else total

        size = dir_size(node)
        lba = alloc(size)
        plba, psize = parent if parent else (lba, size)
        entries, recs, child_dirs = layout_dir(node, lba, plba, psize)
        child_info = {}
        for name, sub in child_dirs:
            child_info[name] = write_dir(sub, (lba, size))
        all_recs = [dir_record(b"\x00", lba, size, 2), dir_record(b"\x01", plba, psize, 2)]
        it = iter(recs)
        for name, kind, val in entries:
            if kind == "dir":
                next(it)
                clba, csize = child_info[name]
                all_recs.append(dir_record(name, clba, csize, 2))
            else:
                r = next(it)
                all_recs.append(r)
                if multi_extent and node is tree and name == multi_extent[0]:
                    all_recs.append(next(it))
        buf = bytearray()
        for r in all_recs:
            room = S - (len(buf) % S)
            if len(r) > room:
                buf += b"\0" * room
            buf += r
        assert len(buf) <= size, (len(buf), size)
        put(lba, bytes(buf).ljust(size, b"\0"))
        return lba, size

    root_lba, root_size = write_dir(tree, None)
    total = next_lba[0]

    pvd = bytearray(S)
    pvd[0] = 1
    pvd[1:6] = b"CD001"
    pvd[6] = 1
    pvd[8:40] = b"PLAYSTATION".ljust(32)
    pvd[40:72] = volume_id.encode("ascii").ljust(32)
    pvd[80:88] = both32(total)
    pvd[120:124] = both16(1)
    pvd[124:128] = both16(1)
    pvd[128:132] = both16(S)
    pt = struct.pack("<BBIH", 1, 0, root_lba, 1) + b"\0\0"
    pvd[132:140] = both32(len(pt))
    pvd[140:144] = struct.pack("<I", 18)
    pvd[148:152] = struct.pack(">I", 19)
    pvd[156:190] = dir_record(b"\x00", root_lba, root_size, 2)
    pvd[881] = 1
    sectors[16] = bytes(pvd)
    term = bytearray(S)
    term[0] = 255
    term[1:6] = b"CD001"
    term[6] = 1
    sectors[17] = bytes(term)
    sectors[18] = pt.ljust(S, b"\0")
    sectors[19] = struct.pack(">BBIH", 1, 0, root_lba, 1).ljust(S, b"\0")

    out = bytearray(total * S)
    for lba, data in sectors.items():
        out[lba * S:(lba + 1) * S] = data
    return bytes(out)


def to_raw_2352(img, data_offset=24):
    """Wrap 2048-byte sectors in MODE2/2352 (form 1, data at 24) or MODE1/2352 (data at 16) sectors."""
    out = bytearray()
    sync = b"\x00" + b"\xff" * 10 + b"\x00"
    for i in range(0, len(img), S):
        sec = bytearray(2352)
        sec[0:12] = sync
        sec[15] = 2 if data_offset == 24 else 1
        sec[data_offset:data_offset + S] = img[i:i + S]
        out += sec
    return bytes(out)


def dummy(n, seed):
    return bytes((i * 31 + seed) & 0xFF for i in range(n))


FAKE_ELF = dummy(5000, 7)  # spans three sectors, last one partial


def sample_tree(elf_name="SLUS_210.50", elf=FAKE_ELF):
    many = {"F%03d.BIN" % i: dummy(10 + i, i) for i in range(90)}  # a directory longer than one sector
    return {
        "SYSTEM.CNF": b"BOOT2 = cdrom0:\\DUMMY;1\r\n",
        elf_name: elf,
        "DATA": {"README.TXT": b"dummy\n", "EMPTY.DAT": b"", "SUB": {"DEEP.BIN": dummy(4096, 3)}},
        "MANY": many,
        "NOEXT": b"no extension",
    }


# --------------------------------------------------------------------------

class TmpCase(unittest.TestCase):
    def setUp(self):
        base = os.environ.get("B3_TEST_TMP") or None
        if base:
            os.makedirs(base, exist_ok=True)
        self._td = tempfile.TemporaryDirectory(dir=base)
        self.tmp = self._td.name

    def tearDown(self):
        self._td.cleanup()

    def write(self, name, data):
        p = os.path.join(self.tmp, name)
        with open(p, "wb") as f:
            f.write(data)
        return p


class IsoReaderTests(TmpCase):
    def test_list_and_read(self):
        p = self.write("t.iso", build_iso(sample_tree()))
        with iso9660.IsoImage(p) as iso:
            self.assertEqual(iso.volume_id, "TESTDISC")
            names = sorted(e.name for e in iso.list_dir())
            self.assertEqual(names, ["DATA", "MANY", "NOEXT", "SLUS_210.50", "SYSTEM.CNF"])
            self.assertEqual(iso.read_file("SLUS_210.50"), FAKE_ELF)
            self.assertEqual(iso.read_file("slus_210.50;1"), FAKE_ELF)  # case and version suffix
            self.assertEqual(iso.read_file("DATA/SUB/DEEP.BIN"), dummy(4096, 3))
            self.assertEqual(iso.read_file("\\data\\readme.txt"), b"dummy\n")
            self.assertEqual(iso.read_file("DATA/EMPTY.DAT"), b"")
            self.assertEqual(iso.read_file("NOEXT"), b"no extension")
            self.assertTrue(iso.find("DATA/SUB").is_dir)

    def test_directory_spanning_sectors(self):
        p = self.write("t.iso", build_iso(sample_tree()))
        with iso9660.IsoImage(p) as iso:
            many = iso.list_dir(iso.find("MANY"))
            self.assertGreater(iso.find("MANY").size, S)
            self.assertEqual(len(many), 90)
            self.assertEqual(iso.read_file("MANY/F089.BIN"), dummy(99, 89))

    def test_extract_with_hash(self):
        p = self.write("t.iso", build_iso(sample_tree()))
        out = os.path.join(self.tmp, "elf")
        h = hashlib.sha256()
        with iso9660.IsoImage(p) as iso:
            n = iso.extract("SLUS_210.50", out, hasher=h)
        self.assertEqual(n, len(FAKE_ELF))
        with open(out, "rb") as f:
            self.assertEqual(f.read(), FAKE_ELF)
        self.assertEqual(h.hexdigest(), hashlib.sha256(FAKE_ELF).hexdigest())
        self.assertFalse(os.path.exists(out + ".part"))

    def test_multi_extent(self):
        p = self.write("t.iso", build_iso(sample_tree(), multi_extent=("SLUS_210.50", 2048)))
        with iso9660.IsoImage(p) as iso:
            e = iso.find("SLUS_210.50")
            self.assertEqual(len(e.extents), 2)
            self.assertEqual(iso.read_file("SLUS_210.50"), FAKE_ELF)
            self.assertEqual(sum(1 for x in iso.list_dir() if x.name == "SLUS_210.50"), 1)

    def test_raw_2352_layouts(self):
        img = build_iso(sample_tree())
        for off in (24, 16):
            p = self.write("t%d.bin" % off, to_raw_2352(img, off))
            with iso9660.IsoImage(p) as iso:
                self.assertEqual(iso.raw_sector, 2352)
                self.assertEqual(iso.read_file("SLUS_210.50"), FAKE_ELF)
                self.assertEqual(iso.read_file("DATA/SUB/DEEP.BIN"), dummy(4096, 3))

    def test_missing_path(self):
        p = self.write("t.iso", build_iso(sample_tree()))
        with iso9660.IsoImage(p) as iso:
            with self.assertRaises(iso9660.IsoError):
                iso.find("DATA/NOPE.BIN")
            with self.assertRaises(iso9660.IsoError):
                iso.read_file("DATA")

    def test_not_an_iso(self):
        p = self.write("junk.iso", dummy(40 * S, 1))
        with self.assertRaises(iso9660.IsoError):
            iso9660.IsoImage(p)
        p = self.write("small.iso", b"tiny")
        with self.assertRaises(iso9660.IsoError):
            iso9660.IsoImage(p)

    def test_truncated(self):
        img = build_iso(sample_tree())
        p = self.write("cut.iso", img[:len(img) - 3 * S])
        with iso9660.IsoImage(p) as iso:
            self.assertEqual(iso.read_file("SLUS_210.50"), FAKE_ELF)  # early sectors still readable
            with self.assertRaises(iso9660.IsoError):  # the last files written lie past the cut
                for e in iso.list_dir(iso.find("MANY")):
                    iso.read_file("MANY/" + e.name)


class BootstrapIsoStepTests(TmpCase):
    def setUp(self):
        super().setUp()
        # the temp folder may be longer than a real root may be; the root length rule is tested in test_bootstrap
        self._max = bootstrap.ROOT_MAX_LEN
        bootstrap.ROOT_MAX_LEN = 1000

    def tearDown(self):
        bootstrap.ROOT_MAX_LEN = self._max
        super().tearDown()

    def run_iso(self, iso_path):
        work = os.path.join(self.tmp, "work")
        buf = io.StringIO()
        with redirect_stdout(buf):
            rc = bootstrap.run([iso_path, "--work", work, "--only", "iso"])
        return rc, buf.getvalue(), work

    def test_wrong_hash_rejected(self):
        p = self.write("t.iso", build_iso(sample_tree()))
        rc, out, work = self.run_iso(p)
        self.assertEqual(rc, 1)
        self.assertIn("NTSC-U SLUS-21050 required", out)
        self.assertIn(bootstrap.RETAIL_ELF_SHA256, out)
        self.assertFalse(os.path.exists(os.path.join(work, "stamps", "iso.done")))
        self.assertFalse(os.path.exists(os.path.join(work, "elf", "SLUS_210.50")))

    def test_pal_rejected(self):
        tree = sample_tree(elf_name="SLES_528.68")
        p = self.write("pal.iso", build_iso(tree))
        rc, out, _ = self.run_iso(p)
        self.assertEqual(rc, 1)
        self.assertIn("PAL", out)
        self.assertIn("SLUS-21050", out)

    def test_jp_rejected(self):
        p = self.write("jp.iso", build_iso(sample_tree(elf_name="SLPM_655.99")))
        rc, out, _ = self.run_iso(p)
        self.assertEqual(rc, 1)
        self.assertIn("Japanese", out)

    def test_not_iso_message(self):
        p = self.write("x.iso", dummy(40 * S, 2))
        rc, out, _ = self.run_iso(p)
        self.assertEqual(rc, 1)
        self.assertIn("cannot read the disc image", out)

    def test_accept_and_resume(self):
        # pretend the dummy ELF is the retail one, to exercise the success path and the stamp
        p = self.write("t.iso", build_iso(sample_tree()))
        saved = bootstrap.RETAIL_ELF_SHA256
        bootstrap.RETAIL_ELF_SHA256 = hashlib.sha256(FAKE_ELF).hexdigest()
        try:
            rc, out, work = self.run_iso(p)
            self.assertEqual(rc, 0, out)
            self.assertTrue(os.path.isfile(os.path.join(work, "stamps", "iso.done")))
            with open(os.path.join(work, "elf", "SLUS_210.50"), "rb") as f:
                self.assertEqual(f.read(), FAKE_ELF)
            rc, out, _ = self.run_iso(p)
            self.assertEqual(rc, 0)
            self.assertIn("already done", out)
            with open(os.path.join(work, "bootstrap.log"), encoding="utf-8") as f:
                self.assertIn("iso: ok", f.read())
        finally:
            bootstrap.RETAIL_ELF_SHA256 = saved

    def test_later_steps_fail_with_explanation(self):
        # without the earlier steps' results each later step stops with a message (no download: the decomp step needs
        # the ELF first; test_bootstrap.py covers the steps themselves with fake inputs)
        work = os.path.join(self.tmp, "work")
        for step, text in (("decomp", "SLUS_210.50"), ("regen", "has not finished"),
                           ("build", "toolchain step has not finished"), ("package", "build step has not finished")):
            buf = io.StringIO()
            with redirect_stdout(buf):
                rc = bootstrap.run(["--work", work, "--only", step, "--decomp-dir", os.path.join(self.tmp, "none")])
            self.assertEqual(rc, 1, step)
            self.assertIn(text, buf.getvalue(), step)

if __name__ == "__main__":
    unittest.main(verbosity=2)
