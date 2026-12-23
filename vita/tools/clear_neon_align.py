"""vita1: clear the alignment hints of the NEON element loads / stores (vld1-4 / vst1-4 "[rN :64]" etc.) in a linked
Vita ELF, in place.

Why: GCC emits `:128` hints for objects of 16-byte-aligned types (CGtV4d, u_long128) and the Cortex-A9 faults on a
hint the address does not meet, whatever SCTLR.A says. The ARM EABI aligns the stack to 8 only, and GCC does not
realign every temporary: the hidden return slot of a function returning a CGtV4d by pointer was 8-aligned on the stack
and the callee's `vst1.64 {d16-d17}, [r3 :128]` faulted (S4, func_00381AB0's lerp; S3 the same with malloc'ed guest
RAM). Without the hint the instruction does the same thing at any alignment (the A9 handles unaligned NEON element
accesses in hardware); the cost of a missing hint is at most a cycle on an access that crosses a cache line.

How: the instructions are found by the toolchain's disassembler (so literal pools and data are never touched), each
encoding is checked (Thumb-2 0xF9xx / ARM 0xF4xx, Advanced SIMD element load / store), the align field is zeroed:
  - multiple elements (A = 0): bits 5:4 of the low half (Thumb) / of the word (ARM);
  - all lanes (A = 1, type 11xx): bit 4 ('a');
  - one lane (A = 1): the index_align bits that are alignment (size 01: bit 4; size 10: bits 5:4; size 00: none).
Then the file is disassembled again and must show no hint.

usage: python -I clear_neon_align.py <elf> [--objdump PATH]
"""
import argparse
import re
import struct
import subprocess
import sys

LINE = re.compile(r"^\s*([0-9a-f]+):\s+([0-9a-f]{4}(?: [0-9a-f]{4})?|[0-9a-f]{8})\s+(v(?:ld|st)[1-4])\.\d+\s+(.*)$")
HINT = re.compile(r":\d+\]")


def hinted(objdump, elf):
    out = subprocess.run([objdump, "-d", elf], capture_output=True, text=True, check=True).stdout
    found = []
    for line in out.splitlines():
        m = LINE.match(line)
        if m and HINT.search(m[4]):
            found.append((int(m[1], 16), m[2], m[3], m[4].strip()))
    return found


def segments(data):
    # program headers: (vaddr, file offset, file size)
    if data[:4] != b"\x7fELF" or data[4] != 1 or data[5] != 1:
        raise SystemExit("not a 32-bit little-endian ELF")
    e_phoff, = struct.unpack_from("<I", data, 28)
    e_phentsize, e_phnum = struct.unpack_from("<HH", data, 42)
    segs = []
    for i in range(e_phnum):
        p_type, p_offset, p_vaddr, _, p_filesz = struct.unpack_from("<IIIII", data, e_phoff + i * e_phentsize)
        if p_type == 1:
            segs.append((p_vaddr, p_offset, p_filesz))
    return segs


def file_offset(segs, va):
    for v, o, n in segs:
        if v <= va < v + n:
            return o + (va - v)
    raise SystemExit(f"address {va:08X} in no loaded segment")


def clear_bits(a_bit, low, is_lane_form):
    """the new low half / word: the align field cleared (see the module comment)"""
    if not a_bit:
        return low & ~0x30
    typ = (low >> 8) & 0xF
    if typ & 0xC == 0xC:   # all lanes
        return low & ~0x10
    size = (low >> 10) & 3
    if size == 1:
        return low & ~0x10
    if size == 2:
        return low & ~0x30
    return low


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("elf")
    ap.add_argument("--objdump", default="arm-vita-eabi-objdump")
    a = ap.parse_args()
    found = hinted(a.objdump, a.elf)
    data = bytearray(open(a.elf, "rb").read())
    segs = segments(data)
    n = 0
    for va, raw, op, args in found:
        off = file_offset(segs, va)
        if " " in raw:   # Thumb-2: two halfwords, the first at the lower address
            hw1, hw2 = (int(x, 16) for x in raw.split())
            got = struct.unpack_from("<HH", data, off)
            if got != (hw1, hw2) or hw1 & 0xFF10 != 0xF900:   # 1111 1001 A D L 0 Rn
                raise SystemExit(f"{va:08X}: unexpected Thumb encoding {raw} (file {got[0]:04x} {got[1]:04x}) for {op} {args}")
            a_bit = (hw1 >> 7) & 1
            new = clear_bits(a_bit, hw2, a_bit)
            struct.pack_into("<H", data, off + 2, new)
        else:            # ARM: one word
            w = int(raw, 16)
            got, = struct.unpack_from("<I", data, off)
            if got != w or w & 0xFF100000 != 0xF4000000:   # 1111 0100 A D L 0 Rn
                raise SystemExit(f"{va:08X}: unexpected ARM encoding {raw} for {op} {args}")
            a_bit = (w >> 23) & 1
            new = (w & ~0xFFFF) | clear_bits(a_bit, w & 0xFFFF, a_bit)
            struct.pack_into("<I", data, off, new)
        n += 1
    open(a.elf, "wb").write(data)
    left = hinted(a.objdump, a.elf)
    print(f"clear_neon_align: {n} hinted NEON loads / stores cleared in {a.elf}; {len(left)} left")
    for va, raw, op, args in left[:10]:
        print(f"  left: {va:08X} {raw} {op} {args}")
    return 1 if left else 0


if __name__ == "__main__":
    sys.exit(main())
