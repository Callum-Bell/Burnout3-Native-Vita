#!/usr/bin/env python3
"""Native mode's post-link check (include/b3host/b3mode.h, guard 1): every unit of a native link carries its mode.

Every unit of a native build is compiled with b3host/b3mode.h force-included, which leaves one ELF note in section
.note.b3mode: name "B3M", description "native <stage mask> <the unit's path as compiled>". This reads the linked binary's
notes and checks that every source the link was built from has a record with the build's mask:
  - an exact-mode object (compiled without the header) has no record: the check fails;
  - a stale native object of another stage set has the wrong mask: the check fails.
(The other direction, a native object in an exact link, is guard 2: the undefined reference to b3_mode_native.)

    python3 -I tools/native/b3mode_check.py --elf <binary> --mask <0x..> --sources <file> [--root <dir>]

  --sources  a file of the link's source paths: one a line (vita/CMakeLists.txt; paths may hold spaces), or
             whitespace-separated on one line (the Makefile's)
  --root     the folder relative paths (in the file and in the records) are taken from; default: the current one
Exit status 0 when every source has a record with the mask, 1 otherwise, 2 on a bad binary.
"""
import argparse
import os
import struct
import sys


def norm(path, root):
    p = path.replace('\\', '/')
    if not os.path.isabs(p):
        p = os.path.join(root, p)
    return os.path.normcase(os.path.normpath(os.path.abspath(p)))


def notes(elf):
    """The descriptions of every B3M note in sections named .note.b3mode."""
    if elf[:4] != b'\x7fELF':
        raise ValueError('not an ELF file')
    is64 = elf[4] == 2
    end = '<' if elf[5] == 1 else '>'
    if is64:
        shoff, = struct.unpack_from(end + 'Q', elf, 0x28)
        shentsize, shnum, shstrndx = struct.unpack_from(end + 'HHH', elf, 0x3A)
    else:
        shoff, = struct.unpack_from(end + 'I', elf, 0x20)
        shentsize, shnum, shstrndx = struct.unpack_from(end + 'HHH', elf, 0x2E)

    def section(i):
        o = shoff + i * shentsize
        if is64:
            name, typ, _flags, _addr, off, size = struct.unpack_from(end + 'IIQQQQ', elf, o)
        else:
            name, typ, _flags, _addr, off, size = struct.unpack_from(end + 'IIIIII', elf, o)
        return name, typ, off, size

    _, _, stroff, strsize = section(shstrndx)
    out = []
    for i in range(shnum):
        name, _typ, off, size = section(i)
        n = elf[stroff + name:elf.index(b'\0', stroff + name)].decode('latin-1')
        if n != '.note.b3mode':
            continue
        p, stop = off, off + size
        while p + 12 <= stop:
            namesz, descsz, _ntype = struct.unpack_from(end + 'III', elf, p)
            p += 12
            nname = elf[p:p + namesz].rstrip(b'\0')
            p += (namesz + 3) & ~3
            desc = elf[p:p + descsz].rstrip(b'\0').decode('utf-8', 'replace')
            p += (descsz + 3) & ~3
            if nname == b'B3M':
                out.append(desc)
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--elf', required=True)
    ap.add_argument('--mask', required=True)
    ap.add_argument('--sources', required=True)
    ap.add_argument('--root', default='.')
    a = ap.parse_args()
    root = os.path.abspath(a.root)
    try:
        with open(a.elf, 'rb') as f:
            recs = notes(f.read())
    except (OSError, ValueError, struct.error) as e:
        print(f'b3mode_check: {a.elf}: {e}', file=sys.stderr)
        return 2
    want_mask = int(a.mask, 0)
    have, bad_mask = {}, []
    for r in recs:
        parts = r.split(' ', 2)
        if len(parts) != 3 or parts[0] != 'native':
            bad_mask.append(r)
            continue
        if int(parts[1], 0) != want_mask:
            bad_mask.append(r)
            continue
        have[norm(parts[2], root)] = r
    with open(a.sources) as f:
        text = f.read()
    lines = [l.strip() for l in text.splitlines() if l.strip()]
    items = lines if len(lines) > 1 else text.split()
    sources = sorted(set(norm(s, root) for s in items))
    missing = [s for s in sources if s not in have]
    for r in bad_mask[:20]:
        print(f'b3mode_check: a record of another mode or stage mask (want native {a.mask}): {r}', file=sys.stderr)
    for s in missing[:20]:
        print(f'b3mode_check: no native-mode record for {s} (an exact or stale object in the link?)', file=sys.stderr)
    if bad_mask or missing:
        print(f'b3mode_check: FAILED: {len(missing)} of {len(sources)} sources without a record, {len(bad_mask)} '
              f'records of another mask, in {a.elf}', file=sys.stderr)
        return 1
    print(f'b3mode_check: {a.elf}: all {len(sources)} sources native {a.mask} ({len(recs)} records)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
