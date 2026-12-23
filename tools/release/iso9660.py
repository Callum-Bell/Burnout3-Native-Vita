"""Minimal read-only ISO9660 reader (Python stdlib only).

Enough to list a disc image's directories and copy one file out of it, without
mounting the image, without admin rights and without 7-Zip:

  * finds the primary volume descriptor (sector 16) in a plain 2048-byte-sector
    image (.iso) or in a raw 2352-byte-sector image (MODE1/2352 or MODE2/2352,
    as found inside .bin files);
  * walks directory records (records never cross a logical-sector boundary; a
    zero length byte means "skip to the next sector");
  * names are matched case-insensitively and the ";1" version suffix (and the
    trailing "." of extension-less names) is ignored;
  * multi-extent files (flag bit 7) are joined.

Rock Ridge / Joliet / UDF are not needed for a PS2 game disc and are ignored.

Command line (for manual checks):
  python -I iso9660.py <image> ls [dir]
  python -I iso9660.py <image> get <path-in-image> <out-file>
"""

import os
import struct
import sys

SECTOR = 2048
PVD_SECTOR = 16
STD_ID = b"CD001"
SYNC = b"\x00" + b"\xff" * 10 + b"\x00"

# raw sector layouts: (bytes per sector, offset of the 2048 user-data bytes)
_LAYOUTS = (
    (2048, 0),    # cooked .iso
    (2352, 16),   # MODE1/2352
    (2352, 24),   # MODE2/2352 form 1 (PS2 CD discs)
)

FLAG_DIRECTORY = 0x02
FLAG_MULTI_EXTENT = 0x80


class IsoError(Exception):
    """The file is not a readable ISO9660 image, or a path is missing."""


def normalize_name(raw):
    """Directory-record identifier -> comparable name ("SLUS_210.50;1" -> "SLUS_210.50")."""
    name = raw.decode("ascii", "replace")
    if ";" in name:
        name = name.split(";", 1)[0]
    if name.endswith(".") and len(name) > 1:
        name = name[:-1]
    return name


class Entry:
    __slots__ = ("name", "raw_name", "extents", "size", "flags")

    def __init__(self, name, raw_name, extent, size, flags):
        self.name = name
        self.raw_name = raw_name
        self.extents = [(extent, size)]
        self.size = size
        self.flags = flags

    @property
    def is_dir(self):
        return bool(self.flags & FLAG_DIRECTORY)

    def __repr__(self):
        kind = "dir" if self.is_dir else "file"
        return "<%s %s lba=%d size=%d>" % (kind, self.name, self.extents[0][0], self.size)


def _parse_record(buf, pos):
    """One directory record at buf[pos:]; returns (Entry or None for '.'/'..', record length)."""
    length = buf[pos]
    if length == 0:
        return None, 0
    if length < 34 or pos + length > len(buf):
        raise IsoError("corrupt directory record at offset %d" % pos)
    # file data starts after the extended attribute record, if any (byte 1, in logical blocks)
    extent = struct.unpack_from("<I", buf, pos + 2)[0] + buf[pos + 1]
    size = struct.unpack_from("<I", buf, pos + 10)[0]
    flags = buf[pos + 25]
    name_len = buf[pos + 32]
    if 33 + name_len > length:
        raise IsoError("corrupt directory record name at offset %d" % pos)
    raw = bytes(buf[pos + 33:pos + 33 + name_len])
    if raw in (b"\x00", b"\x01"):
        return None, length
    return Entry(normalize_name(raw), raw, extent, size, flags), length


class IsoImage:
    """Open with IsoImage(path); use as a context manager or call close()."""

    def __init__(self, path):
        self.path = path
        self._f = open(path, "rb")
        try:
            self._f.seek(0, os.SEEK_END)
            self.file_size = self._f.tell()
            self._detect_layout()
            self._read_pvd()
        except Exception:
            self._f.close()
            raise

    # -- low level -------------------------------------------------------
    def close(self):
        self._f.close()

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def _detect_layout(self):
        for raw, off in _LAYOUTS:
            pos = PVD_SECTOR * raw + off
            if pos + 6 > self.file_size:
                continue
            self._f.seek(pos)
            head = self._f.read(6)
            if head[1:6] == STD_ID:
                self.raw_sector, self.data_offset = raw, off
                return
        self._f.seek(0)
        if self._f.read(12) == SYNC:
            raise IsoError("raw CD image with an unsupported sector layout (expected MODE1/2352 or MODE2/2352)")
        raise IsoError("not an ISO9660 image (no CD001 volume descriptor at sector 16); "
                       "compressed images (.chd/.cso/.zso/.7z) must be converted to a plain .iso first")

    def read_sectors(self, lba, count):
        """count logical 2048-byte sectors starting at lba (user data only)."""
        if count <= 0:
            return b""
        if self.raw_sector == SECTOR:
            pos = lba * SECTOR
            if pos + count * SECTOR > self.file_size:
                raise IsoError("sector %d+%d lies past the end of the image (truncated file?)" % (lba, count))
            self._f.seek(pos)
            return self._f.read(count * SECTOR)
        out = bytearray()
        for i in range(count):
            pos = (lba + i) * self.raw_sector + self.data_offset
            if pos + SECTOR > self.file_size:
                raise IsoError("sector %d lies past the end of the image (truncated file?)" % (lba + i))
            self._f.seek(pos)
            out += self._f.read(SECTOR)
        return bytes(out)

    def _read_pvd(self):
        # walk descriptors from sector 16 until the primary one (type 1) or the terminator (255)
        for lba in range(PVD_SECTOR, PVD_SECTOR + 32):
            d = self.read_sectors(lba, 1)
            if d[1:6] != STD_ID:
                break
            if d[0] == 1:
                self.block_size = struct.unpack_from("<H", d, 128)[0]
                if self.block_size != SECTOR:
                    raise IsoError("unsupported logical block size %d" % self.block_size)
                self.volume_id = d[40:72].decode("ascii", "replace").rstrip()
                self.volume_blocks = struct.unpack_from("<I", d, 80)[0]
                if d[156] < 34:
                    raise IsoError("corrupt root directory record")
                # the root record's identifier is 0x00 ('.'), so build its entry directly
                self.root = Entry("", b"\x00", struct.unpack_from("<I", d, 158)[0],
                                  struct.unpack_from("<I", d, 166)[0], FLAG_DIRECTORY)
                return
            if d[0] == 255:
                break
        raise IsoError("no primary volume descriptor")

    # -- directories -------------------------------------------------------
    def list_dir(self, entry=None):
        """Entries of a directory (default: root), '.' and '..' omitted, multi-extent files joined."""
        entry = entry or self.root
        if not entry.is_dir:
            raise IsoError("%s is not a directory" % entry.name)
        lba, size = entry.extents[0]
        nsec = (size + SECTOR - 1) // SECTOR
        if nsec > 4096:
            raise IsoError("implausible directory size %d" % size)
        buf = self.read_sectors(lba, nsec)
        out = []
        pending = None  # multi-extent file being joined
        for s in range(nsec):
            pos = s * SECTOR
            end = min(pos + SECTOR, size)
            while pos < end:
                rec, length = _parse_record(buf, pos)
                if length == 0:
                    break  # rest of this sector is padding
                pos += length
                if rec is None:
                    continue
                if pending is not None and rec.name == pending.name:
                    pending.extents += rec.extents
                    pending.size += rec.size
                    if not rec.flags & FLAG_MULTI_EXTENT:
                        pending = None
                    continue
                pending = None
                if rec.flags & FLAG_MULTI_EXTENT:
                    pending = rec
                out.append(rec)
        return out

    def find(self, path):
        """Entry for 'DIR/SUB/FILE.EXT' (case-insensitive, ';1' optional); raises IsoError if missing."""
        parts = [p for p in path.replace("\\", "/").split("/") if p]
        cur = self.root
        for i, part in enumerate(parts):
            want = normalize_name(part.encode("ascii", "replace")).upper()
            for e in self.list_dir(cur):
                if e.name.upper() == want:
                    cur = e
                    break
            else:
                raise IsoError("'%s' not found in the image" % "/".join(parts[:i + 1]))
        return cur

    def iter_file(self, entry, chunk=1 << 20):
        """Yield the file's bytes in chunks."""
        if entry.is_dir:
            raise IsoError("%s is a directory" % entry.name)
        per = max(1, chunk // SECTOR)
        for lba, size in entry.extents:
            left = size
            cur = lba
            while left > 0:
                n = min(per, (left + SECTOR - 1) // SECTOR)
                data = self.read_sectors(cur, n)
                take = min(left, len(data))
                yield data[:take]
                left -= take
                cur += n

    def read_file(self, path):
        return b"".join(self.iter_file(self.find(path)))

    def extract(self, path, out_path, hasher=None):
        """Copy one file out of the image (written to out_path + '.part', then renamed). Returns bytes written."""
        entry = self.find(path)
        tmp = out_path + ".part"
        n = 0
        try:
            with open(tmp, "wb") as out:
                for data in self.iter_file(entry):
                    out.write(data)
                    if hasher is not None:
                        hasher.update(data)
                    n += len(data)
            os.replace(tmp, out_path)
        except BaseException:
            try:
                os.remove(tmp)
            except OSError:
                pass
            raise
        return n


def _main(argv):
    if len(argv) < 3 or argv[2] not in ("ls", "get"):
        print(__doc__)
        return 2
    with IsoImage(argv[1]) as iso:
        if argv[2] == "ls":
            ent = iso.find(argv[3]) if len(argv) > 3 else iso.root
            for e in iso.list_dir(ent):
                print("%s %10d  %s" % ("d" if e.is_dir else "-", e.size, e.name))
        else:
            if len(argv) != 5:
                print(__doc__)
                return 2
            n = iso.extract(argv[3], argv[4])
            print("%d bytes -> %s" % (n, argv[4]))
    return 0


if __name__ == "__main__":
    sys.exit(_main(sys.argv))
