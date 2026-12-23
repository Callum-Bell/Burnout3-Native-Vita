#!/usr/bin/env python3
# vu1_aot_particles.py -- the particle program (VU1 0x46D750, CB3ParticleRenderer) as C++. b3asset::Vu1::run
# (src/b3asset/vu1.cpp, the stall model: pair_timing off) is the reference.
#   python3 -I tools/render/vu1_aot_particles.py --elf SLUS_210.50 gen/native/vu1/particle_aot_gen.h
import struct
import sys

VA, SIZE = 0x46D750, 0x1980
LANES = "xyzw"


def elf_bytes_at(elf, va, length):
    phoff, = struct.unpack_from("<I", elf, 0x1C)
    phentsize, phnum = struct.unpack_from("<HH", elf, 0x2A)
    for k in range(phnum):
        p_type, p_offset, p_vaddr, _, p_filesz = struct.unpack_from("<5I", elf, phoff + k * phentsize)
        if p_type == 1 and p_vaddr <= va < p_vaddr + p_filesz:
            return elf[p_offset + va - p_vaddr:p_offset + va - p_vaddr + length]
    sys.exit("address not in the ELF")


def load_textbin(d):
    """VuMicroprogram::load_textbin (VU1: 2048 pairs)"""
    lower, upper, loaded = [0] * 2048, [0] * 2048, set()
    o = 0
    while o + 16 <= len(d):
        tag = struct.unpack_from("<I", d, o)[0]
        end = min(len(d), o + 16 + (tag & 0xFFFF) * 16)
        idd = (tag >> 28) & 7
        v = o + 8
        while v + 4 <= end:
            code = struct.unpack_from("<I", d, v)[0]
            v += 4
            cmd = (code >> 24) & 0x7F
            if cmd == 0x4A:
                num = ((code >> 16) & 0xFF) or 256
                addr = code & 0xFFFF
                v = (v + 7) & ~7
                for k in range(num):
                    a = (addr + k) & 2047
                    lower[a], upper[a] = struct.unpack_from("<II", d, v + 8 * k)
                    loaded.add(a)
                v += 8 * num
            elif cmd in (0, 0x10, 0x11, 0x13) or 1 <= cmd <= 7:
                pass
            else:
                sys.exit("unexpected VIF code")
        o = o + 16 + (tag & 0xFFFF) * 16
        if idd in (6, 7):
            break
    return lower, upper, len(loaded)


def fnv64(lower, upper, n):
    h = 0xCBF29CE484222325
    for p in range(n):
        for w in (lower[p], upper[p]):
            for b in range(4):
                h ^= (w >> (8 * b)) & 0xFF
                h = (h * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def s11(w):
    v = w & 0x7FF
    return v - 0x800 if v & 0x400 else v


def has(dest, lane):
    return (dest >> (3 - lane)) & 1


class Pair:
    pass


def decode(pc, up, lo):
    """the fields vu1.cpp's run reads, and what each slot reads / writes"""
    p = Pair()
    p.pc, p.up, p.lo = pc, up, lo
    p.ibit, p.ebit = (up >> 31) & 1, (up >> 30) & 1
    p.udest = (up >> 21) & 0xF
    p.uft, p.ufs, p.ufd = (up >> 16) & 31, (up >> 11) & 31, (up >> 6) & 31
    p.uop = up & 0x3F
    p.uop2 = (((up >> 6) & 0x1F) << 2) | (up & 3)
    p.ltype1 = (not p.ibit) and (lo >> 25) == 0x40
    p.lop = (lo & 0x3F) if p.ltype1 else (lo >> 25)
    p.lop2 = (((lo >> 6) & 0x1F) << 2) | (lo & 3)
    p.ldest = (lo >> 21) & 0xF
    p.lit, p.lis, p.lid = (lo >> 16) & 31, (lo >> 11) & 31, (lo >> 6) & 31
    p.lfsf, p.lftf = (lo >> 21) & 3, (lo >> 23) & 3
    # ---- stall reads (vu1.cpp, exactly)
    reads = []

    def rl(reg, mask):
        if reg == 0:
            return
        for l in range(4):
            if (mask >> (3 - l)) & 1:
                reads.append((reg, l))
    uop, uop2 = p.uop, p.uop2
    if uop < 0x3C:
        if uop < 0x1C:
            rl(p.ufs, p.udest); rl(p.uft, 8 >> (uop & 3))
        elif uop == 0x2E:
            rl(p.ufs, 0xE); rl(p.uft, 0xE)
        else:
            rl(p.ufs, p.udest)
            if uop >= 0x28:
                rl(p.uft, p.udest)
    elif uop2 != 0x2F:
        if uop2 < 0x10 or 0x18 <= uop2 <= 0x1B:
            rl(p.ufs, p.udest); rl(p.uft, 8 >> (uop2 & 3))
        elif uop2 == 0x1F:
            rl(p.ufs, 0xE); rl(p.uft, 0x1)
        elif uop2 == 0x2E:
            rl(p.ufs, 0xE); rl(p.uft, 0xE)
        else:
            rl(p.ufs, p.udest)
            if uop2 >= 0x28:
                rl(p.uft, p.udest)
    p.wait_fdiv = p.wait_efu = p.waitq = p.waitp = False
    if not p.ibit:
        if p.ltype1 and p.lop >= 0x3C:
            l2 = p.lop2
            if l2 in (0x30, 0x31):
                rl(p.lis, 0xF)
            elif l2 in (0x35, 0x37):
                rl(p.lis, p.ldest)
            elif l2 == 0x38:
                rl(p.lis, 8 >> p.lfsf); rl(p.lit, 8 >> p.lftf); p.wait_fdiv = True
            elif l2 == 0x39:
                rl(p.lit, 8 >> p.lftf); p.wait_fdiv = True
            elif l2 == 0x3A:
                rl(p.lis, 8 >> p.lfsf); rl(p.lit, 8 >> p.lftf); p.wait_fdiv = True
            elif l2 == 0x3B:
                p.waitq = True
            elif l2 == 0x3C:
                rl(p.lis, 8 >> p.lfsf)
            elif l2 == 0x7B:
                p.waitp = True
            elif 0x70 <= l2 <= 0x7E:
                rl(p.lis, 0xF); p.wait_efu = True
        elif not p.ltype1 and p.lop == 0x01:
            rl(p.lis, p.ldest)
    p.reads = reads
    # ---- the upper op's class
    p.ukind = None   # ('fmac', kind, src, to_acc) / ('itof', frac) / ('ftoi', frac) / ('abs',) / ('clip',) /
    if uop < 0x3C:
        if uop < 0x1C:
            p.ukind = ("fmac", uop >> 2, ("bc", uop & 3), False)
        else:
            t = {0x1C: (6, "Q"), 0x1D: (4, "I"), 0x1E: (6, "I"), 0x1F: (5, "I"), 0x20: (0, "Q"), 0x21: (2, "Q"),
                 0x22: (0, "I"), 0x23: (2, "I"), 0x24: (1, "Q"), 0x25: (3, "Q"), 0x26: (1, "I"), 0x27: (3, "I"),
                 0x28: (0, "v"), 0x29: (2, "v"), 0x2A: (6, "v"), 0x2B: (4, "v"), 0x2C: (1, "v"), 0x2D: (3, "v"),
                 0x2F: (5, "v")}
            if uop == 0x2E:
                p.ukind = ("opmsub",)
            elif uop in t:
                k, s = t[uop]
                p.ukind = ("fmac", k, (s,), False)
            else:
                raise SystemExit("pc %03x: unknown upper op %02x" % (pc, uop))
    elif uop2 != 0x2F:
        if uop2 < 0x10:
            p.ukind = ("fmac", uop2 >> 2, ("bc", uop2 & 3), True)
        elif 0x18 <= uop2 <= 0x1B:
            p.ukind = ("fmac", 6, ("bc", uop2 & 3), True)
        elif 0x10 <= uop2 <= 0x13:
            p.ukind = ("itof", [0, 4, 12, 15][uop2 & 3])
        elif 0x14 <= uop2 <= 0x17:
            p.ukind = ("ftoi", [0, 4, 12, 15][uop2 & 3])
        elif uop2 == 0x1D:
            p.ukind = ("abs",)
        elif uop2 == 0x1F:
            p.ukind = ("clip",)
        elif uop2 == 0x2E:
            p.ukind = ("opmula",)
        else:
            t = {0x1C: (6, "Q"), 0x1E: (6, "I"), 0x20: (0, "Q"), 0x21: (2, "Q"), 0x22: (0, "I"), 0x23: (2, "I"),
                 0x24: (1, "Q"), 0x25: (3, "Q"), 0x26: (1, "I"), 0x27: (3, "I"), 0x28: (0, "v"), 0x29: (2, "v"),
                 0x2A: (6, "v"), 0x2C: (1, "v"), 0x2D: (3, "v")}
            if uop2 not in t:
                raise SystemExit("pc %03x: unknown upper op2 %02x" % (pc, uop2))
            k, s = t[uop2]
            p.ukind = ("fmac", k, (s,), True)
    k = p.ukind
    p.reads_q = bool(k and k[0] == "fmac" and k[2][0] == "Q")
    p.uflags = bool(k and ((k[0] == "fmac" and (k[3] or k[1] not in (4, 5))) or k[0] in ("opmula", "opmsub")))
    p.uclip = bool(k and k[0] == "clip")
    # the VF lanes the upper op writes (vf0 never)
    p.uwrites = []
    if k:
        if k[0] == "fmac" and not k[3] or k[0] == "opmsub":
            tgt = p.ufd
        elif k[0] in ("itof", "ftoi", "abs"):
            tgt = p.uft
        else:
            tgt = None   # ACC / CLIP
        if tgt:
            p.uwrites = [(tgt, l) for l in range(4) if has(p.udest, l)]
        p.utarget = tgt
    # ---- the lower op's class
    p.lkind = None
    p.lwrites = []
    p.vi_writes = []    # (slot, reg) in vu1.cpp's order: lvi2 first, then lvi
    p.branch = None     # ('cond', ...) / ('b',) / ('bal', link) / ('jr', reg) / ('jalr', reg, link)
    if p.ibit:
        p.lkind = ("loi",)
        return p
    lo_ = lo
    if p.ltype1:
        if p.lop < 0x3C:
            n = {0x30: "iadd", 0x31: "isub", 0x32: "iaddi", 0x34: "iand", 0x35: "ior"}.get(p.lop)
            if not n:
                raise SystemExit("pc %03x: lower op1 %02x" % (pc, p.lop))
            p.lkind = (n,)
            p.vi_writes = [("lvi", p.lit if n == "iaddi" else p.lid)]
        else:
            l2 = p.lop2
            if l2 == 0x30 or l2 == 0x31:
                p.lkind = ("move" if l2 == 0x30 else "mr32",)
                if p.lit:
                    p.lwrites = [(p.lit, l) for l in range(4) if has(p.ldest, l)]
            elif l2 in (0x34, 0x36):
                p.lkind = ("lqi" if l2 == 0x34 else "lqd",)
                if p.lit:
                    p.lwrites = [(p.lit, l) for l in range(4) if has(p.ldest, l)]
                p.vi_writes = [("lvi2", p.lis)]
            elif l2 in (0x35, 0x37):
                p.lkind = ("sqi" if l2 == 0x35 else "sqd",)
                p.vi_writes = [("lvi2", p.lit)]
            elif l2 in (0x38, 0x39, 0x3A):
                p.lkind = ({0x38: "div", 0x39: "sqrt", 0x3A: "rsqrt"}[l2],)
            elif l2 == 0x3C:
                p.lkind = ("mtir",)
                p.vi_writes = [("lvi", p.lit)]
            elif l2 == 0x3D:
                p.lkind = ("mfir",)
                if p.lit:
                    p.lwrites = [(p.lit, l) for l in range(4) if has(p.ldest, l)]
            elif l2 == 0x64:
                p.lkind = ("mfp",)
                if p.lit:
                    p.lwrites = [(p.lit, l) for l in range(4) if has(p.ldest, l)]
            elif l2 == 0x68:
                p.lkind = ("xtop",)
                p.vi_writes = [("lvi", p.lit)]
            elif l2 == 0x69:
                p.lkind = ("xitop",)
                p.vi_writes = [("lvi", p.lit)]
            elif l2 == 0x6C:
                p.lkind = ("xgkick",)
            elif l2 in (0x78, 0x79, 0x7A):
                p.lkind = ({0x78: "esqrt", 0x79: "ersqrt", 0x7A: "ercpr"}[l2],)
            else:
                raise SystemExit("pc %03x: lower op2 %02x not supported" % (pc, l2))
    else:
        op = p.lop
        if op == 0x00:
            p.lkind = ("lq",)
            if p.lit:
                p.lwrites = [(p.lit, l) for l in range(4) if has(p.ldest, l)]
        elif op == 0x01:
            p.lkind = ("sq",)
        elif op == 0x04:
            p.lkind = ("ilw",)
            if p.ldest:
                p.vi_writes = [("lvi", p.lit)]
        elif op == 0x05:
            p.lkind = ("isw",)
        elif op in (0x08, 0x09):
            p.lkind = ("iaddiu" if op == 8 else "isubiu",)
            p.vi_writes = [("lvi", p.lit)]
        elif op == 0x1A:
            p.lkind = ("fmand",)
            p.vi_writes = [("lvi", p.lit)]
        elif op == 0x1C:
            p.lkind = ("fcget",)
            p.vi_writes = [("lvi", p.lit)]
        elif op == 0x20:
            p.lkind = ("b",)
            p.branch = ("b", (pc + 1 + s11(lo_)) & 2047)
        elif op == 0x21:
            p.lkind = ("bal",)
            p.branch = ("b", (pc + 1 + s11(lo_)) & 2047)
            p.vi_writes = [("lvi", p.lit)]
        elif op == 0x24:
            p.lkind = ("jr",)
            p.branch = ("jr", p.lis & 15)
        elif op == 0x25:
            p.lkind = ("jalr",)
            p.branch = ("jr", p.lis & 15)
            p.vi_writes = [("lvi", p.lit)]
        elif op in (0x28, 0x29, 0x2C, 0x2D, 0x2E, 0x2F):
            p.lkind = ({0x28: "ibeq", 0x29: "ibne", 0x2C: "ibltz", 0x2D: "ibgtz", 0x2E: "iblez", 0x2F: "ibgez"}[op],)
            p.branch = ("cond", (pc + 1 + s11(lo_)) & 2047)
        else:
            raise SystemExit("pc %03x: lower op0 %02x not supported" % (pc, op))
    p.vi_writes = [(s, r & 15) for (s, r) in p.vi_writes if (r & 15) != 0]
    p.vi_elig = {"lvi2": True, "lvi": p.lkind[0] not in ("fmand", "fcget")}
    return p


# ---------------------------------------------------------------- the abstract timing state
# st = dict: ready {(reg, lane): rel}, pflags [(rel, tag)], mac tag, pclip [(rel, tag)], clip (tag_older, tag_newer),
#            qp (rel, tag) | None, q tag, fdiv rel, pp (rel, tag) | None, p tag, efu rel, hist [(age, reg, elig, tag)]
ZERO = ("zero",)


def st_init():
    return {"ready": {}, "pflags": [], "mac": ZERO, "pclip": [], "clip": (ZERO, ZERO), "qp": None, "q": ZERO, "fdiv": 0,
            "pp": None, "p": ZERO, "efu": 0, "hist": []}


def st_copy(s):
    return {"ready": dict(s["ready"]), "pflags": list(s["pflags"]), "mac": s["mac"], "pclip": list(s["pclip"]),
            "clip": s["clip"], "qp": s["qp"], "q": s["q"], "fdiv": s["fdiv"], "pp": s["pp"], "p": s["p"],
            "efu": s["efu"], "hist": list(s["hist"])}


def kt(t):
    """a tag as the state key sees it: an untracked producer's value is never read, so which one it is does not
    matter"""
    return ("x",) if t[0] == "x" else t


def st_key(s):
    return (tuple(sorted(s["ready"].items())), tuple((r, kt(t)) for r, t in s["pflags"]), kt(s["mac"]),
            tuple((r, kt(t)) for r, t in s["pclip"]), (kt(s["clip"][0]), kt(s["clip"][1])),
            (s["qp"][0], kt(s["qp"][1])) if s["qp"] else None, kt(s["q"]), s["fdiv"],
            (s["pp"][0], kt(s["pp"][1])) if s["pp"] else None, kt(s["p"]), s["efu"],
            tuple((a, r, e, kt(t)) for a, r, e, t in s["hist"]))


def st_refs(s):
    r = set()
    for _, t in s["pflags"]:
        r.add(t)
    r.add(s["mac"])
    for _, t in s["pclip"]:
        r.add(t)
    r.update(s["clip"])
    if s["qp"]:
        r.add(s["qp"][1])
    r.add(s["q"])
    if s["pp"]:
        r.add(s["pp"][1])
    r.add(s["p"])
    for h in s["hist"]:
        r.add(h[3])
    return r


def advance(s, n):
    """n cycles pass (relative times down, ages up)"""
    if n <= 0:
        return
    s["ready"] = {k: v - n for k, v in s["ready"].items() if v - n > 0}
    s["pflags"] = [(r - n, t) for r, t in s["pflags"]]
    s["pclip"] = [(r - n, t) for r, t in s["pclip"]]
    if s["qp"]:
        s["qp"] = (s["qp"][0] - n, s["qp"][1])
    if s["pp"]:
        s["pp"] = (s["pp"][0] - n, s["pp"][1])
    s["fdiv"] = max(0, s["fdiv"] - n)
    s["efu"] = max(0, s["efu"] - n)
    s["hist"] = [(a + n, r, e, t) for a, r, e, t in s["hist"] if a + n <= 4]


RT = ("R",)   # runtime mode: the visible register holds its value at run time (an untracked one: ("x", ...))


def commit(s, rt):
    """Vu1::commit(now). Runtime mode: the visible Q / P / MAC / CLIP are run-time registers and the commits events
    here (returned: what the node does first); identity mode: the visible value is its producer's tag"""
    ev = []
    k = 0
    while k < len(s["pflags"]) and s["pflags"][k][0] <= 0:
        t = s["pflags"][k][1]
        if rt and t[0] == "M":
            ev.append(("mac", t[1]))
            t = RT
        s["mac"] = t
        k += 1
    s["pflags"] = s["pflags"][k:]
    k = 0
    while k < len(s["pclip"]) and s["pclip"][k][0] <= 0:
        t = s["pclip"][k][1]
        if rt:
            ev.append(("clip", t[1]))
            t = RT
        s["clip"] = (s["clip"][1], t)
        k += 1
    s["pclip"] = s["pclip"][k:]
    if s["qp"] and s["qp"][0] <= 0:
        t = s["qp"][1]
        if rt and t == ("Q",):
            ev.append(("q",))
            t = RT
        s["q"] = t
        s["qp"] = None
    if s["pp"] and s["pp"][0] <= 0:
        t = s["pp"][1]
        if rt and t == ("P",):
            ev.append(("p",))
            t = RT
        s["p"] = t
        s["pp"] = None
    return ev


class Gen:
    def __init__(self, prog, jr_targets, read_set=None, rt=False):
        self.rt = rt                   # runtime registers (the emitted pass) or producer identities
        self.prog = prog               # pc -> Pair
        self.jr_targets = jr_targets   # pc of a JR / JALR -> sorted target list
        self.read_set = read_set or set()   # the (kind, pc, slot) producers whose values are tracked
        self.reads = set()             # the tracked producers read
        self.missed = set()            # untracked producers read: the next pass tracks them
        self.nodes = {}                # key -> id
        self.info = []                 # id -> dict
        self.work = []

    def new_tag(self, s, kind, pc, slot=""):
        if self.rt and kind == "clip":   # every CLIP result is kept (cheap): a slot of the run-time ring
            used = {t[1] for _, t in s["pclip"]}
            return ("C", min(k for k in range(8) if k not in used))
        if (kind, pc, slot) not in self.read_set:
            return ("x", kind, pc, slot)
        if self.rt and kind == "mac":
            used = {t[1] for _, t in s["pflags"] if t[0] == "M"}
            return ("M", min(k for k in range(8) if k not in used))
        if self.rt and kind in ("q", "p"):
            return (kind.upper(),)
        refs = st_refs(s)
        k = 0
        while (kind, pc, slot, k) in refs:
            k += 1
        return (kind, pc, slot, k)

    def mark_read(self, tag):
        if tag[0] == "x":
            self.missed.add(tag[1:])
        elif tag != ZERO and tag != RT:
            self.reads.add(tag[:3])

    def node(self, pc, pend, ending, s):
        key = (pc, pend, ending, st_key(s))
        if key in self.nodes:
            return self.nodes[key]
        i = len(self.info)
        self.nodes[key] = i
        self.info.append({"pc": pc, "pend": pend, "ending": ending, "st": st_copy(s)})
        self.work.append(i)
        if len(self.info) > 60000:
            raise SystemExit("too many nodes")
        return i

    def run(self, entries):
        for pc, s in entries:
            self.node(pc, None, False, s)
        while self.work:
            self.step(self.work.pop())

    def step(self, i):
        n = self.info[i]
        p = self.prog.get(n["pc"])
        if p is None:
            raise SystemExit("pc %03x reached, not loaded" % n["pc"])
        s = st_copy(n["st"])
        in_delay = n["pend"] is not None
        need = 0
        for r in p.reads:
            need = max(need, s["ready"].get(r, 0))
        if p.wait_fdiv:
            need = max(need, s["fdiv"])
        if p.wait_efu:
            need = max(need, s["efu"])
        if p.waitq and s["qp"]:
            need = max(need, s["qp"][0])
        if p.waitp and s["pp"]:
            need = max(need, s["pp"][0])
        stalled = need > 0
        advance(s, need)
        f = {"stall": need, "ev": commit(s, self.rt)}
        # ---- reads
        if p.reads_q:
            f["q"] = s["q"]
            self.mark_read(s["q"])
        lk = p.lkind[0]
        if lk == "mfp":
            f["p"] = s["p"]
            self.mark_read(s["p"])
        if lk == "fmand":
            f["mac"] = s["mac"]
            self.mark_read(s["mac"])
        if lk == "fcget":
            f["clip"] = s["clip"]
            self.mark_read(s["clip"][0])
            self.mark_read(s["clip"][1])
        if p.branch and p.branch[0] == "cond":
            regs = [p.lit & 15, p.lis & 15] if lk in ("ibeq", "ibne") else [p.lis & 15]
            bv = []
            for r in regs:
                src = None   # None: the register as it is
                if not (r == 0 or stalled or in_delay or not s["hist"]):
                    nn = s["hist"][-1]
                    if nn[0] == 1 and nn[1] == r and nn[2]:
                        for h in reversed(s["hist"]):
                            if h[0] > 4:
                                break
                            if h[1] == r:
                                if not h[2]:
                                    break
                                src = h[3]
                if src is not None:
                    self.mark_read(src)
                bv.append((r, src))
            f["bv"] = bv
        # ---- writes
        for reg_lane in p.lwrites:
            s["ready"][reg_lane] = 4
        hist_tags = []
        for slot, r in p.vi_writes:
            t = self.new_tag(s, "vib", p.pc, slot)
            hist_tags.append(t)
            s["hist"].append((0, r, p.vi_elig[slot], t))
            if len(s["hist"]) > 8:
                s["hist"] = s["hist"][-8:]
        f["vib"] = hist_tags
        for reg_lane in p.uwrites:
            s["ready"][reg_lane] = 4
        if p.uflags:
            t = self.new_tag(s, "mac", p.pc)
            s["pflags"].append((4, t))
            f["mact"] = t
        if p.uclip:
            t = self.new_tag(s, "clip", p.pc)
            s["pclip"].append((4, t))
            f["clipt"] = t
        if lk in ("div", "sqrt", "rsqrt"):
            t = self.new_tag(s, "q", p.pc)
            lat = 13 if lk == "rsqrt" else 7
            s["qp"] = (lat, t)
            s["fdiv"] = lat
            f["qt"] = t
        if lk in ("esqrt", "ersqrt", "ercpr"):
            t = self.new_tag(s, "p", p.pc)
            lat = 18 if lk == "ersqrt" else 12
            s["pp"] = (lat, t)
            s["efu"] = lat
            f["pt"] = t
        advance(s, 1)
        # ---- control (vu1.cpp: ending, then E, then a pending branch, then this pair's branch)
        nxt = (p.pc + 1) & 2047
        succ = []
        if n["ending"]:
            pend = n["pend"]
            if pend is not None and pend[0] != "s":
                raise SystemExit("a dynamic jump in the delay slot after E")
            tpc = pend[1] if pend is not None else nxt
            f["end"] = self.node(tpc, None, False, s)
        else:
            ending = bool(p.ebit)
            if n["pend"] is not None:
                if n["pend"][0] == "s":
                    succ.append(("go", self.node(n["pend"][1], None, ending, s)))
                else:
                    tl = []
                    for t in self.jr_targets[n["pend"][1]]:
                        tl.append((t, self.node(t, None, ending, s)))
                    succ.append(("switch", tl))
            elif p.branch:
                b = p.branch
                if b[0] == "b":
                    succ.append(("go", self.node(nxt, ("s", b[1]), ending, s)))
                elif b[0] == "jr":
                    if p.pc not in self.jr_targets:
                        raise SystemExit("pc %03x: JR / JALR without a target list" % p.pc)
                    succ.append(("go", self.node(nxt, ("d", p.pc), ending, s)))
                else:
                    succ.append(("cond", self.node(nxt, ("s", b[1]), ending, s), self.node(nxt, None, ending, s)))
            else:
                succ.append(("go", self.node(nxt, None, ending, s)))
        f["succ"] = succ
        n["f"] = f


# ---------------------------------------------------------------- dead lanes
def vb(reg, lane):
    return 1 << (reg * 4 + lane) if reg else 0


def ab(lane):
    return 1 << (128 + lane)


def uses_defs(p, f):
    """(uses, uses after the writes, upper defs, lower defs) as lane bit sets (VF reg * 4 + lane, ACC 128 + lane):
    the values each slot reads and writes (not the stall model's reads)"""
    use, after, udef, ldef = 0, 0, 0, 0
    k = p.ukind
    if k:
        dl = [l for l in range(4) if has(p.udest, l)]
        if k[0] == "fmac":
            kind, src, to_acc = k[1], k[2], k[3]
            for l in dl:
                use |= vb(p.ufs, l)
                if src[0] == "bc":
                    use |= vb(p.uft, src[1])
                elif src[0] == "v":
                    use |= vb(p.uft, l)
                if kind in (2, 3):
                    use |= ab(l)
                udef |= ab(l) if to_acc else vb(p.ufd, l)
        elif k[0] in ("opmula", "opmsub"):
            a1, a2 = [1, 2, 0], [2, 0, 1]
            for l in dl:
                if l < 3:
                    use |= vb(p.ufs, a1[l]) | vb(p.uft, a2[l])
                    if k[0] == "opmsub":
                        use |= ab(l)
                else:
                    use |= ab(3) if k[0] == "opmula" else vb(p.ufd, 3)
                udef |= ab(l) if k[0] == "opmula" else vb(p.ufd, l)
        elif k[0] in ("itof", "ftoi", "abs"):
            for l in dl:
                use |= vb(p.ufs, l)
                udef |= vb(p.uft, l)
        elif k[0] == "clip":
            use |= vb(p.ufs, 0) | vb(p.ufs, 1) | vb(p.ufs, 2) | vb(p.uft, 3)
    lk = p.lkind[0]
    dl = [l for l in range(4) if has(p.ldest, l)]
    if lk == "move":
        for l in dl:
            use |= vb(p.lis, l)
    elif lk == "mr32":
        for l in dl:
            use |= vb(p.lis, (l + 1) & 3)
    elif lk in ("sq", "sqi", "sqd"):
        for l in dl:
            use |= vb(p.lis, l)
    elif lk == "div" and f["qt"][0] == "Q":
        use |= vb(p.lis, p.lfsf) | vb(p.lit, p.lftf)
    elif lk == "sqrt" and f["qt"][0] == "Q":
        use |= vb(p.lit, p.lftf)
    elif lk == "rsqrt" and f["qt"][0] == "Q":
        use |= vb(p.lis, p.lfsf) | vb(p.lit, p.lftf)
    elif lk in ("esqrt", "ersqrt", "ercpr") and f["pt"][0] == "P":
        use |= vb(p.lis, p.lfsf)
    elif lk == "mtir":
        use |= vb(p.lis, p.lfsf)
    elif lk == "xgkick":
        after |= vb(5, 0) | vb(5, 1) | vb(5, 2)
    for reg, l in p.lwrites:
        ldef |= vb(reg, l)
    return use, after, udef, ldef


def liveness(gen):
    """live_out per node (what a later node may read before it is written again; a run's end flows into its
    continuation)"""
    n = len(gen.info)
    succ = [[] for _ in range(n)]
    for i, nd in enumerate(gen.info):
        f = nd["f"]
        if "end" in f:
            succ[i].append(f["end"])
        for sc in f.get("succ", []):
            if sc[0] == "go":
                succ[i].append(sc[1])
            elif sc[0] == "cond":
                succ[i] += [sc[1], sc[2]]
            else:
                succ[i] += [t for _, t in sc[1]]
    pred = [[] for _ in range(n)]
    for i in range(n):
        for j in succ[i]:
            pred[j].append(i)
    ud = [uses_defs(gen.prog[nd["pc"]], nd["f"]) for nd in gen.info]
    live_in = [0] * n
    live_out = [0] * n
    work = list(range(n))
    inq = [True] * n
    while work:
        i = work.pop()
        inq[i] = False
        out = 0
        for j in succ[i]:
            out |= live_in[j]
        use, after, udef, ldef = ud[i]
        li = use | ((out | after) & ~(udef | ldef))
        live_out[i] = out
        if li != live_in[i]:
            live_in[i] = li
            for j in pred[i]:
                if not inq[j]:
                    inq[j] = True
                    work.append(j)
    return live_out, ud


ONE, ZERO_C = "0x3F800000u", "0u"


def fold_op(kind, acc, a, b, a0, b0):
    """vu0_aot.py's fold_op (an FMAC lane with a VF0 operand as ref's closed form), on O's operations"""
    if a0 is None and b0 is None:
        return None
    if kind == 6:
        if b0 == ONE:
            return "O::clamp(%s)" % a
        if a0 == ONE:
            return "O::clamp(%s)" % b
        if b0 == ZERO_C:
            return "(%s & 0x80000000u)" % a
        if a0 == ZERO_C:
            return "(%s & 0x80000000u)" % b
    if kind == 2:
        if b0 == ONE:
            return "O::add(%s, %s)" % (acc, a)
        if a0 == ONE:
            return "O::add(%s, %s)" % (acc, b)
    if kind == 3:
        if b0 == ONE:
            return "O::sub(%s, %s)" % (acc, a)
        if a0 == ONE:
            return "O::sub(%s, %s)" % (acc, b)
    if kind == 0:
        if a0 == ZERO_C and b0 == ZERO_C:
            return "0u"
        if a0 == ZERO_C:
            return "O::fold_addz(%s)" % b
        if b0 == ZERO_C:
            return "O::fold_addz(%s)" % a
    if kind == 1:
        if a0 is not None and a0 == b0:
            return "0u"
        if a0 == ZERO_C:
            return "O::fold_negz(%s)" % b
        if b0 == ZERO_C:
            return "O::clamp(%s)" % a
    return None


# ---------------------------------------------------------------- pass 1 as one loop per particle
# Pairs 0x0E4..0x129 (entered at 0x0E4, left at 0x12A only): the chunk's particles, three per software-pipelined
# iteration
P1_LO, P1_HI, P1_KEEP, P1_EXIT, P1_OUT = 0x0E4, 0x129, (0x104, 0x113, 0x122), (0x10A, 0x119, 0x128), 0x12A


def node_succs(nd):
    f = nd["f"]
    r = []
    if "end" in f:
        r.append(f["end"])
    for sc in f.get("succ", []):
        if sc[0] == "go":
            r.append(sc[1])
        elif sc[0] == "cond":
            r += [sc[1], sc[2]]
        else:
            r += [t for _, t in sc[1]]
    return r


def pass1_region(gen):
    """-> (entry node -> first keep-branch state, the states, table[state][kept][last] -> state or ('out', node))"""
    info = gen.info

    def walk(i):   # single successors until a data branch (or the way out)
        seen = 0
        while True:
            nd = info[i]
            if nd["pc"] == P1_OUT:
                return ("out", i)
            if not (P1_LO <= nd["pc"] <= P1_HI):
                raise SystemExit("pass 1 left at %03x" % nd["pc"])
            sc = nd["f"]["succ"]
            if len(sc) == 1 and sc[0][0] == "cond" and not nd["pend"]:
                return ("br", i)
            if len(sc) != 1 or sc[0][0] != "go":
                raise SystemExit("pass 1: node %d (%03x) is not straight" % (i, nd["pc"]))
            i = sc[0][1]
            seen += 1
            if seen > 200:
                raise SystemExit("pass 1: no branch")

    entries = [i for i, nd in enumerate(info) if nd["pc"] == P1_LO]
    states, table, start = [], {}, {}
    todo = []

    def state_of(i):
        if i not in table:
            table[i] = None
            states.append(i)
            todo.append(i)
        return i

    for e in entries:
        k, i = walk(e)
        if k != "br" or info[i]["pc"] not in P1_KEEP:
            raise SystemExit("pass 1: the first branch is not the keep test")
        start[e] = state_of(i)
    while todo:
        kn = todo.pop()
        row = {}
        taken, nottaken = info[kn]["f"]["succ"][0][1:]
        for kept in (0, 1):
            k, x = walk(taken if kept else nottaken)   # ibeq vi01, vi11: taken = kept
            if k != "br" or info[x]["pc"] not in P1_EXIT:
                raise SystemExit("pass 1: the keep test is not followed by the exit test")
            xt, xn = info[x]["f"]["succ"][0][1:]
            ibne = info[x]["pc"] == 0x128   # ibne vi15, vi13, 00fd: taken = go on; the others ibeq: taken = out
            for last in (0, 1):
                nxt = (xn if last else xt) if ibne else (xt if last else xn)
                k2, y = walk(nxt)
                if last and k2 != "out":
                    raise SystemExit("pass 1: the last particle does not leave")
                if not last and k2 != "br":
                    raise SystemExit("pass 1: a particle that is not the last leaves")
                if not last and info[y]["pc"] not in P1_KEEP:
                    raise SystemExit("pass 1: the next branch is not the keep test")
                row[(kept, last)] = ("out", y) if last else state_of(y)
        table[kn] = row
    return start, states, table


PASS1_CPP = r"""
// Pass 1 (pairs 0x0E4..0x129) as one loop per particle (tools/render/vu1_aot_particles.py, P1_*): the same operations
// on the same operands as the pipelined loop, in the same order per particle; `keep` gets each particle's (FCGET & 0x7F)
// == 0x40. Returns the output pointer (vi14); fc: the last particle's FCGET & 0x7F (vi01); w29: VF29 w at the way out.
template <class O>
inline std::uint32_t pass1(std::uint32_t* M, std::uint32_t cnt, const std::uint32_t v8[4], std::uint32_t& fc, std::uint32_t& w29,
                           std::uint8_t* keep) {
    const std::uint32_t kI = 0x3B000000u;   // vf16 = max(min(vf00, vf00x), I = 0.001953125): I in every lane
    const std::uint32_t v15[3] = {M[1006 * 4 + 0], M[1006 * 4 + 1], M[1006 * 4 + 2]};
    const std::uint32_t* r1 = M + 1011 * 4;
    const std::uint32_t* r2 = M + 1012 * 4;
    const std::uint32_t* r3 = M + 1013 * 4;
    const std::uint32_t* r4 = M + 1014 * 4;
    const float a8x = O::flt(O::clamp(v8[0]));
    const std::uint32_t phase = (cnt - 1u) % 3u;   // the iteration the last particle is finished in: A, B, C
    const std::uint32_t i29 = phase == 0 ? cnt + 1u : phase == 1 ? cnt : cnt - 1u;   // the particle iteration A scaled last
    std::uint32_t w29_last = 0;
    std::uint32_t p = 0;
    for (std::uint32_t j = 0; j < cnt; ++j) {
        const std::uint32_t* q = M + 3u * j * 4u;
        const std::uint32_t pos[4] = {q[0], q[1], q[2], q[3]};
        const std::uint32_t v16[4] = {q[4], q[5], q[6], q[7]};
        const std::uint32_t v8r[4] = {q[8], q[9], q[10], q[11]};
        const bool last = j + 1u == cnt;
        const std::uint32_t a23w = O::sub(v8[3], pos[3]);   // subw.zw vf23, vf08, vf20w
        // clipw.xyz vf08, vf23w: only its x+ bit is kept (FCGET & 0x7F = frustum bits 0..5 | this test's bit 0 << 6)
        const float aw = O::flt(O::clamp(a23w) & 0x7FFFFFFFu);
        const bool alive = a8x > aw;
        if (j == i29) w29_last = O::mul(O::itof(v16[3], 0), kI);
        if (!alive && !last) { keep[j] = 0; continue; }   // not kept; its vf22 store is overwritten by the next particle's
        std::uint32_t clipA = 0;
        for (int l = 0; l < 3; ++l) {
            const float x = O::flt(O::clamp(v8[l]));
            if (x > aw) clipA |= 1u << (2 * l);
            if (x < -aw) clipA |= 2u << (2 * l);
        }
        const std::uint32_t a23z = O::sub(v8[2], pos[3]);
        std::uint32_t s[4];
        for (int l = 0; l < 4; ++l) s[l] = O::mul(O::itof(v16[l], 0), kI);   // itof0 vf21, vf18; mul vf21, vf21, vf16
        const std::uint32_t a22z = O::mul(a23z, a23z);                           // mulz.z vf22, vf23, vf23z
        std::uint32_t P[3];
        for (int l = 0; l < 3; ++l) {
            std::uint32_t acc = O::fold_addz(pos[l]);                            // addax.xyz ACC, vf20, vf00x
            acc = O::madd(acc, s[l], a23z);                                      // maddaz.xyz ACC, vf21, vf23z
            P[l] = O::madd(acc, v15[l], a22z);                                   // maddz.xyz vf20, vf15, vf22z
        }
        std::uint32_t t[4];
        for (int l = 0; l < 4; ++l) {
            std::uint32_t acc = O::clamp(r4[l]);                                 // mulaw.xyzw ACC, vf04, vf00w
            acc = O::madd(acc, r1[l], P[0]);                                     // maddax.xyzw ACC, vf01, vf20x
            acc = O::madd(acc, r2[l], P[1]);                                     // madday.xyzw ACC, vf02, vf20y
            t[l] = O::madd(acc, r3[l], P[2]);                                    // maddz.xyzw vf22, vf03, vf20z
        }
        std::uint32_t clipB = 0;
        {
            const float tw = O::flt(O::clamp(t[3]) & 0x7FFFFFFFu);               // clipw.xyz vf22, vf22w
            for (int l = 0; l < 3; ++l) {
                const float x = O::flt(O::clamp(t[l]));
                if (x > tw) clipB |= 1u << (2 * l);
                if (x < -tw) clipB |= 2u << (2 * l);
            }
        }
        const std::uint32_t f = ((clipA << 6) | clipB) & 0x7Fu;                  // fcget vi01; iand vi01, vi01, vi12
        const bool kept = f == 0x40u;
        keep[j] = kept ? 1 : 0;
        if (last) fc = f;
        std::uint32_t* o = M + p * 4u;                                           // sqi.xyzw vf22, (vi14++) (z: move.z vf22, vf23)
        o[0] = t[0]; o[1] = t[1]; o[2] = a23z; o[3] = t[3];
        if (kept) {
            o[7] = s[3];                                                          // sqi.w vf21, (vi14++)
            o[8] = v8r[0]; o[9] = v8r[1]; o[10] = v8r[2]; o[11] = v8r[3];         // sqi.xyzw vf19, (vi14++)
            p += 3u;
        }
    }
    if (i29 >= cnt) {   // a particle past the chunk (its V4-16 qword as memory holds it: never written by this loop)
        const std::uint32_t* q = M + (3u * i29 + 1u) * 4u;
        w29_last = O::mul(O::itof(q[3], 0), kI);
    }
    w29 = w29_last;
    return p;
}
"""


# ---------------------------------------------------------------- C++
def tagname(t):
    if t == ZERO:
        return "0u"
    return "T_%s_%03x%s_%d" % (t[0], t[1], t[2], t[3])


def emit(gen, entries_ids, img_hash, n_pairs):
    prog = gen.prog
    out = []
    w = out.append
    tags = set()
    for n in gen.info:
        f = n["f"]
        for r, src in f.get("bv", []):
            if src is not None:
                tags.add(src)
    tag_list = sorted(tags, key=lambda t: (t[0], t[1], t[2], t[3]))
    tag_index = {t: k for k, t in enumerate(tag_list)}
    continuations = sorted({n["f"]["end"] for n in gen.info if "end" in n["f"]})
    cont_index = {nid: k + 1 for k, nid in enumerate(continuations)}   # 0 = MSCAL 0 from the reset state
    w("// GENERATED by tools/render/vu1_aot_particles.py from the retail particle program (VU1 0x46D750, %d pairs):" % n_pairs)
    w("// do not edit. b3asset::Vu1::run's semantics (the stall model) with the timing settled per node (see the script).")
    w("// %d nodes (pairs x timing states), %d VI values a branch reads back, %d entries." % (len(gen.info), len(tag_list), len(continuations) + 1))
    w("#pragma once")
    w("#include <cstdint>")
    w("#include <cstring>")
    w("namespace b3asset {")
    w("namespace particle_aot {")
    w("constexpr std::uint64_t kImageHash = 0x%016XULL;   // FNV-1a 64 of the loaded pairs (lower, upper words)" % img_hash)
    w("constexpr std::uint32_t kImagePairs = %du;" % n_pairs)
    w("constexpr int kTags = %d;" % max(1, len(tag_list)))
    w("// the VU state that lives on between runs (MSCNT continues where E stopped)")
    w("struct Ctx {")
    w("    std::uint32_t vf[32][4];")
    w("    std::uint32_t acc[4];")
    w("    std::uint32_t I;")
    w("    std::uint16_t vi[16];")
    w("    std::uint32_t tg[kTags];   // VI values from before a write that a branch right after it reads (vu1.cpp branch_vi)")
    w("    std::uint32_t Q, P, qn, pn, mac, clip, ms[8], cs[8];   // Q / P, their pending results, MAC / CLIP and their pending results")
    w("    int entry;   // 0: MSCAL 0 from the reset state; else the continuation the last run stopped at")
    w("    void reset() { std::memset(this, 0, sizeof *this); vf[0][3] = 0x3F800000u; }")
    w("};")
    w("using Kick = void (*)(void* user, std::uint32_t qw, const std::uint32_t vf05[4]);")
    w("// O: the float operations (add sub mul madd msub vu_div vu_sqrt vu_rsqrt ftoi itof). Returns 0, or -1 for a jump")
    w("// to an address the program never sets (none: the interpreter is the fallback).")
    p1_start, p1_states, p1_table = pass1_region(gen)
    p1_sidx = {st: k for k, st in enumerate(p1_states)}
    p1_outs = sorted({v[1] for row in p1_table.values() for v in row.values() if isinstance(v, tuple)})
    p1_oidx = {nd: len(p1_states) + k for k, nd in enumerate(p1_outs)}
    out.extend(PASS1_CPP.strip("\n").split("\n"))
    w("// pass 1's walk: state -> [kept][last] -> next state (< %d) or a way out (the 0x12A node, >= %d)" % (len(p1_states), len(p1_states)))
    w("constexpr std::uint8_t kPass1Walk[%d][2][2] = {" % len(p1_states))
    for st in p1_states:
        row = p1_table[st]
        cell = lambda v: p1_oidx[v[1]] if isinstance(v, tuple) else p1_sidx[v]
        w("    {{%d, %d}, {%d, %d}},   // node %d (%03x)" % (cell(row[(0, 0)]), cell(row[(0, 1)]), cell(row[(1, 0)]), cell(row[(1, 1)]),
                                                     st, gen.info[st]["pc"]))
    w("};")
    sys.stderr.write("pass 1: %d entries, %d walk states, %d ways out\n" % (len(p1_start), len(p1_states), len(p1_outs)))
    # nodes the emitted code still reaches (pass 1's are replaced)
    reach, stack = set(), [entries_ids[0]] + continuations
    while stack:
        i = stack.pop()
        if i in reach:
            continue
        reach.add(i)
        stack += [p1_outs[k] for k in range(len(p1_outs))] if i in p1_start else node_succs(gen.info[i])
    w("template <class O>")
    w("int run(Ctx& c, std::uint32_t* M, std::uint32_t itop, Kick kick, void* user) {")
    # the registers as scalars (v<reg>_<lane>, a<lane> the ACC, i<reg> the VI): no array for the compiler to keep in
    # memory
    w("    std::uint32_t tg[kTags], ms[8], cs[8], I = c.I, Q = c.Q, P = c.P, qn = c.qn, pn = c.pn, mac = c.mac, clip = c.clip;")
    w("    std::memcpy(tg, c.tg, sizeof tg); std::memcpy(ms, c.ms, sizeof ms); std::memcpy(cs, c.cs, sizeof cs);")
    for r in range(1, 32):
        w("    std::uint32_t %s;" % ", ".join("v%d_%d = c.vf[%d][%d]" % (r, l, r, l) for l in range(4)))
    w("    std::uint32_t %s;" % ", ".join("a%d = c.acc[%d]" % (l, l) for l in range(4)))
    w("    std::uint16_t %s;" % ", ".join("i%d = c.vi[%d]" % (r, r) for r in range(1, 16)))
    body_start = len(out)
    w("    std::uint32_t jt = 0;")
    w("    (void)jt; (void)itop; (void)I; (void)Q; (void)P; (void)qn; (void)pn; (void)mac; (void)clip;")
    w("    int ret = 0;")
    w("    switch (c.entry) {")
    w("    case 0: goto N%d;" % entries_ids[0])
    for nid in continuations:
        w("    case %d: goto N%d;" % (cont_index[nid], nid))
    w("    default: return -1;")
    w("    }")
    LN = ["0u", "0u", "0u", "0x3F800000u"]
    live_out, uds = liveness(gen)
    stats = {"lanes": 0, "dead": 0, "folded": 0}

    def V(reg, lane):
        return LN[lane] if reg == 0 else "vf[%d][%d]" % (reg, lane)

    def VI(r):
        r &= 15
        return "std::uint32_t(0)" if r == 0 else "std::uint32_t(vi[%d])" % r

    def T(t):
        return "0u" if t == ZERO else "tg[%d]" % tag_index[t]

    def RTV(t, name):
        if t != RT:
            raise SystemExit("a read of %s that is not the run-time register: %r" % (name, t))
        return name

    for i, n in enumerate(gen.info):
        if i not in reach:
            continue
        if i in p1_start:
            b = ["N%d:  // %03x: pass 1, one loop per particle (pass1)" % (i, P1_LO), "{"]
            b.append("    std::uint8_t kp[256];")
            b.append("    std::uint32_t fc = 0, w29 = 0;")
            b.append("    const std::uint32_t cnt = itop & 0xFFu;   // xitop; iand 0xFF (>= 1: a chunk is never empty)")
            b.append("    const std::uint32_t v8[4] = {vf[8][0], vf[8][1], vf[8][2], vf[8][3]};")
            b.append("    const std::uint32_t p = pass1<O>(M, cnt, v8, fc, w29, kp);")
            for r in range(1, 5):
                for l in range(4):
                    b.append("    vf[%d][%d] = M[%d * 4 + %d];" % (r, l, 1010 + r, l))
            b.append("    vf[29][3] = w29;")
            b.append("    I = 0x3B000000u;")
            b.append("    vi[1] = std::uint16_t(fc); vi[11] = 0x40; vi[12] = 0x7F; vi[13] = std::uint16_t(3u * cnt); vi[14] = std::uint16_t(p); vi[15] = std::uint16_t(3u * cnt);")
            b.append("    unsigned st = %du;" % p1_sidx[p1_start[i]])
            b.append("    for (std::uint32_t j = 0; j < cnt; ++j) st = kPass1Walk[st][kp[j]][j + 1u == cnt ? 1 : 0];")
            b.append("    switch (st) {")
            for nd in p1_outs:
                b.append("    case %du: goto N%d;" % (p1_oidx[nd], nd))
            b.append("    default: ret = -1; goto done;")
            b.append("    }")
            b.append("}")
            out.extend(b)
            continue
        p = prog[n["pc"]]
        f = n["f"]
        b = []
        b.append("N%d:  // %03x%s%s%s" % (i, p.pc, " delay" if n["pend"] else "", " ending" if n["ending"] else "",
                                         (" stall %d" % f["stall"]) if f["stall"] else ""))
        b.append("{")
        for e in f["ev"]:   # what became visible at this pair (Vu1::commit after the stall)
            if e[0] == "mac":
                b.append("    mac = ms[%d];" % e[1])
            elif e[0] == "clip":
                b.append("    clip = ((clip << 6) | cs[%d]) & 0xFFFFFFu;" % e[1])
            elif e[0] == "q":
                b.append("    Q = qn;")
            else:
                b.append("    P = pn;")
        k = p.ukind
        uw = []   # upper's results to write: (expr target, value name)
        need = live_out[i] | uds[i][1]   # lanes read after this pair
        mt = f.get("mact")
        flags_kept = bool(mt and mt[0] == "M")
        if k:
            dl = [l for l in range(4) if has(p.udest, l)]
            if k[0] == "fmac":
                kind, src, to_acc = k[1], k[2], k[3]
                for l in dl:
                    tbit = ab(l) if to_acc else vb(p.ufd, l)
                    stats["lanes"] += 1
                    if not (flags_kept or (tbit & need)):
                        stats["dead"] += 1
                        uw.append(None)
                        continue
                    b0 = None
                    if src[0] == "bc":
                        bb = V(p.uft, src[1])
                        b0 = LN[src[1]] if p.uft == 0 else None
                    elif src[0] == "Q":
                        bb = RTV(f["q"], "Q")
                    elif src[0] == "I":
                        bb = "I"
                    else:
                        bb = V(p.uft, l)
                        b0 = LN[l] if p.uft == 0 else None
                    a = V(p.ufs, l)
                    a0 = LN[l] if p.ufs == 0 else None
                    e = fold_op(kind, "acc[%d]" % l, a, bb, a0, b0) if kind not in (4, 5) else None
                    if e is not None:
                        stats["folded"] += 1
                    else:
                        e = {0: "O::add(%s, %s)" % (a, bb), 1: "O::sub(%s, %s)" % (a, bb),
                             2: "O::madd(acc[%d], %s, %s)" % (l, a, bb), 3: "O::msub(acc[%d], %s, %s)" % (l, a, bb),
                             4: "O::max(%s, %s)" % (a, bb), 5: "O::min(%s, %s)" % (a, bb), 6: "O::mul(%s, %s)" % (a, bb)}[kind]
                    b.append("    const std::uint32_t u%d = %s;" % (l, e))
                    uw.append(None if not (tbit & need) else (("acc[%d]" % l) if to_acc else "vf[%d][%d]" % (p.ufd, l)))
            elif k[0] in ("opmula", "opmsub"):
                a1, a2 = [1, 2, 0], [2, 0, 1]
                for l in dl:
                    if l < 3:
                        if k[0] == "opmula":
                            e = "O::mul(%s, %s)" % (V(p.ufs, a1[l]), V(p.uft, a2[l]))
                        else:
                            e = "O::msub(acc[%d], %s, %s)" % (l, V(p.ufs, a1[l]), V(p.uft, a2[l]))
                    else:
                        e = "acc[3]" if k[0] == "opmula" else V(p.ufd, 3)
                    b.append("    const std::uint32_t u%d = %s;" % (l, e))
                    uw.append(("acc[%d]" % l) if k[0] == "opmula" else (None if p.ufd == 0 else "vf[%d][%d]" % (p.ufd, l)))
            elif k[0] in ("itof", "ftoi", "abs"):
                for l in dl:
                    stats["lanes"] += 1
                    if not (vb(p.uft, l) & need):
                        stats["dead"] += 1
                        uw.append(None)
                        continue
                    a = V(p.ufs, l)
                    e = {"itof": "O::itof(%s, %d)" % (a, k[1]) if k[0] == "itof" else "",
                         "ftoi": "std::uint32_t(O::ftoi(%s, %d))" % (a, k[1]) if k[0] == "ftoi" else "",
                         "abs": "(O::clamp(%s) & 0x7FFFFFFFu)" % a}[k[0]]
                    b.append("    const std::uint32_t u%d = %s;" % (l, e))
                    uw.append(None if p.uft == 0 else "vf[%d][%d]" % (p.uft, l))
            elif k[0] == "clip":
                ct = f.get("clipt")
                if ct and ct[0] == "C":
                    b.append("    std::uint32_t ucl = 0;")
                    b.append("    { const float aw = O::flt(O::clamp(%s) & 0x7FFFFFFFu);" % V(p.uft, 3))
                    for l in range(3):
                        b.append("      { const float x = O::flt(O::clamp(%s)); if (x > aw) ucl |= %du; if (x < -aw) ucl |= %du; }"
                                 % (V(p.ufs, l), 1 << (2 * l), 2 << (2 * l)))
                    b.append("    }")
            if flags_kept:
                # the MAC flags of the written lanes (vu1.cpp lane_mac): Z bit 3 - lane, S bit 7 - lane
                parts = []
                for idx, l in enumerate(dl):
                    parts.append("O::lane_mac(u%d, %d)" % (l, l))
                b.append("    const std::uint32_t umac = %s;" % (" | ".join(parts) if parts else "0u"))
        # ---- lower
        lk = p.lkind[0]
        lw = []    # (target, value)
        viw = []   # (reg, value expr, slot)
        mem = []
        dl = [l for l in range(4) if has(p.ldest, l)]
        if lk == "loi":
            pass
        elif lk in ("iadd", "isub", "iand", "ior"):
            op = {"iadd": "+", "isub": "-", "iand": "&", "ior": "|"}[lk]
            viw.append((p.lid, "std::uint16_t(%s %s %s)" % (VI(p.lis), op, VI(p.lit)), "lvi"))
        elif lk == "iaddi":
            imm = (p.lo >> 6) & 31
            if imm & 16:
                imm -= 32
            viw.append((p.lit, "std::uint16_t(%s + %d)" % (VI(p.lis), imm), "lvi"))
        elif lk in ("iaddiu", "isubiu"):
            imm = ((p.lo >> 10) & 0x7800) | (p.lo & 0x7FF)
            viw.append((p.lit, "std::uint16_t(%s %s %du)" % (VI(p.lis), "+" if lk == "iaddiu" else "-", imm), "lvi"))
        elif lk == "move":
            for l in dl:
                lw.append(((p.lit, l), V(p.lis, l)))
        elif lk == "mr32":
            for l in dl:
                lw.append(((p.lit, l), V(p.lis, (l + 1) & 3)))
        elif lk in ("lq", "lqi", "lqd"):
            if lk == "lq":
                addr = "((%s + %du) & 1023u)" % (VI(p.lis), s11(p.lo) & 0xFFFFFFFF)
            elif lk == "lqi":
                addr = "(%s & 1023u)" % VI(p.lis)
            else:
                addr = "(std::uint32_t(std::uint16_t(%s - 1u)) & 1023u)" % VI(p.lis)
            if dl:
                b.append("    const std::uint32_t la = %s;" % addr)
            for l in dl:
                lw.append(((p.lit, l), "M[la * 4 + %d]" % l))
            if lk == "lqi":
                viw.append((p.lis, "std::uint16_t(%s + 1u)" % VI(p.lis), "lvi2"))
            elif lk == "lqd":
                viw.append((p.lis, "std::uint16_t(%s - 1u)" % VI(p.lis), "lvi2"))
        elif lk in ("sq", "sqi", "sqd"):
            if lk == "sq":
                addr = "((%s + %du) & 1023u)" % (VI(p.lit), s11(p.lo) & 0xFFFFFFFF)
            elif lk == "sqi":
                addr = "(%s & 1023u)" % VI(p.lit)
            else:
                addr = "(std::uint32_t(std::uint16_t(%s - 1u)) & 1023u)" % VI(p.lit)
            b.append("    const std::uint32_t sa = %s;" % addr)
            for l in dl:
                mem.append("M[sa * 4 + %d] = %s;" % (l, V(p.lis, l)))
            if lk == "sqi":
                viw.append((p.lit, "std::uint16_t(%s + 1u)" % VI(p.lit), "lvi2"))
            elif lk == "sqd":
                viw.append((p.lit, "std::uint16_t(%s - 1u)" % VI(p.lit), "lvi2"))
        elif lk in ("div", "sqrt", "rsqrt"):
            t = f["qt"]
            if t[0] == "Q":
                nn, dd = V(p.lis, p.lfsf), V(p.lit, p.lftf)
                e = {"div": "O::vu_div(%s, %s)" % (nn, dd), "sqrt": "O::vu_sqrt(%s)" % dd,
                     "rsqrt": "O::vu_rsqrt(%s, %s)" % (nn, dd)}[lk]
                mem.append("qn = %s;" % e)
        elif lk in ("esqrt", "ersqrt", "ercpr"):
            t = f["pt"]
            if t[0] == "P":
                x = V(p.lis, p.lfsf)
                e = {"esqrt": "O::vu_sqrt(%s)" % x, "ersqrt": "O::vu_rsqrt(0x3F800000u, %s)" % x,
                     "ercpr": "O::vu_div(0x3F800000u, %s)" % x}[lk]
                mem.append("pn = %s;" % e)
        elif lk == "mtir":
            viw.append((p.lit, "std::uint16_t(%s)" % V(p.lis, p.lfsf), "lvi"))
        elif lk == "mfir":
            for l in dl:
                lw.append(((p.lit, l), "std::uint32_t(std::int32_t(std::int16_t(%s)))" % VI(p.lis)))
        elif lk == "mfp":
            for l in dl:
                lw.append(((p.lit, l), RTV(f["p"], "P")))
        elif lk == "xtop":
            viw.append((p.lit, "std::uint16_t(0)", "lvi"))   # top: ParticleVu passes 0
        elif lk == "xitop":
            viw.append((p.lit, "std::uint16_t(itop & 0x3FFu)", "lvi"))
        elif lk == "xgkick":
            b.append("    const std::uint32_t xga = %s & 1023u;" % VI(p.lis))   # the pre-pair VI; the kick comes last
        elif lk == "ilw":
            addr = "((%s + %du) & 1023u)" % (VI(p.lis), s11(p.lo) & 0xFFFFFFFF)
            viw.append((p.lit, "std::uint16_t(M[%s * 4 + %d])" % (addr, dl[-1]), "lvi"))
        elif lk == "isw":
            addr = "((%s + %du) & 1023u)" % (VI(p.lis), s11(p.lo) & 0xFFFFFFFF)
            b.append("    const std::uint32_t sa = %s;" % addr)
            for l in dl:
                mem.append("M[sa * 4 + %d] = %s;" % (l, VI(p.lit)))
        elif lk == "fmand":
            viw.append((p.lit, "std::uint16_t(%s & %s)" % (RTV(f["mac"], "mac"), VI(p.lis)), "lvi"))
        elif lk == "fcget":
            RTV(f["clip"][0], "clip"); RTV(f["clip"][1], "clip")
            viw.append((p.lit, "std::uint16_t(clip & 0xFFFu)", "lvi"))
        elif lk in ("bal", "jalr"):
            viw.append((p.lit, "std::uint16_t(%du)" % ((p.pc + 2) & 0xFFFF), "lvi"))
        # branch condition (pre-pair values)
        cond = None
        if p.branch and p.branch[0] == "cond" and not n["pend"]:
            vals = []
            for r, src in f["bv"]:
                vals.append("std::uint32_t(0)" if r == 0 else (T(src) if src is not None else VI(r)))
            if lk in ("ibeq", "ibne"):
                cond = "(std::uint16_t(%s) %s std::uint16_t(%s))" % (vals[0], "==" if lk == "ibeq" else "!=", vals[1])
            else:
                op = {"ibltz": "<", "ibgtz": ">", "iblez": "<=", "ibgez": ">="}[lk]
                cond = "(std::int16_t(%s) %s 0)" % (vals[0], op)
            b.append("    const bool br = %s;" % cond)
        elif p.branch and p.branch[0] == "jr" and not n["pend"]:
            b.append("    jt = %s & 2047u;" % VI(p.branch[1]))
        # memory writes (SQ / ISW happen in the lower op), Q / P issue
        for m in mem:
            b.append("    " + m)
        # write back: lower VF, VI (saving what a branch may read back), upper
        udefs = uds[i][2]
        lw = [((reg, l), v) for (reg, l), v in lw if (vb(reg, l) & need) and not (vb(reg, l) & udefs)]
        for (reg, l), v in lw:
            b.append("    const std::uint32_t l%d = %s;" % (l, v))
        vib = f["vib"]
        vi_vals = []
        for idx, (r, v, slot) in enumerate(viw):
            vi_vals.append(("vv%d" % idx, r, v, slot))
            b.append("    const std::uint16_t vv%d = %s;" % (idx, v))
        for (reg, l), v in lw:
            b.append("    vf[%d][%d] = l%d;" % (reg, l, l))
        # the history tags: p.vi_writes order is lvi2 then lvi, as the values here
        order = sorted(vi_vals, key=lambda x: 0 if x[3] == "lvi2" else 1)
        for j, (name, r, v, slot) in enumerate(order):
            r &= 15
            if r == 0:
                continue
            t = vib[j] if j < len(vib) else None
            if t is not None and t in tag_index:
                b.append("    tg[%d] = vi[%d];" % (tag_index[t], r))
            b.append("    vi[%d] = %s;" % (r, name))
        if k:
            dl2 = [l for l in range(4) if has(p.udest, l)]
            for l, tgt in zip(dl2, uw):
                if tgt:
                    b.append("    %s = u%d;" % (tgt, l))
            mt = f.get("mact")
            if mt and mt[0] == "M":
                b.append("    ms[%d] = umac;" % mt[1])
            ct = f.get("clipt")
            if ct and ct[0] == "C":
                b.append("    cs[%d] = ucl;" % ct[1])
        if p.ibit:
            b.append("    I = 0x%08Xu;" % p.lo)
        if lk == "xgkick":
            b.append("    { const std::uint32_t k5[4] = {vf[5][0], vf[5][1], vf[5][2], vf[5][3]}; kick(user, xga, k5); }")
        # control
        if "end" in f:
            b.append("    c.entry = %d; goto done;" % cont_index[f["end"]])
        else:
            for sc in f["succ"]:
                if sc[0] == "go":
                    b.append("    goto N%d;" % sc[1])
                elif sc[0] == "cond":
                    b.append("    if (br) goto N%d; goto N%d;" % (sc[1], sc[2]))
                else:
                    b.append("    switch (jt) {")
                    for t, nid in sc[1]:
                        b.append("    case 0x%03xu: goto N%d;" % (t, nid))
                    b.append("    default: ret = -1; goto done;")
                    b.append("    }")
        b.append("}")
        out.extend(b)
    sys.stderr.write("upper lanes %d: %d dead (not computed), %d folded (a VF0 operand)\n" % (stats["lanes"], stats["dead"], stats["folded"]))
    import re
    for k in range(body_start, len(out)):
        x = re.sub(r"vf\[(\d+)\]\[(\d)\]", r"v\1_\2", out[k])
        x = re.sub(r"\bacc\[(\d)\]", r"a\1", x)
        out[k] = re.sub(r"\bvi\[(\d+)\]", r"i\1", x)
    w("done:")
    for r in range(1, 32):
        w("    %s" % " ".join("c.vf[%d][%d] = v%d_%d;" % (r, l, r, l) for l in range(4)))
    w("    %s" % " ".join("c.acc[%d] = a%d;" % (l, l) for l in range(4)))
    w("    %s" % " ".join("c.vi[%d] = i%d;" % (r, r) for r in range(1, 16)))
    w("    std::memcpy(c.tg, tg, sizeof tg); std::memcpy(c.ms, ms, sizeof ms); std::memcpy(c.cs, cs, sizeof cs);")
    w("    c.I = I; c.Q = Q; c.P = P; c.qn = qn; c.pn = pn; c.mac = mac; c.clip = clip;")
    w("    return ret;")
    w("}")
    w("}  // namespace particle_aot")
    w("}  // namespace b3asset")
    return "\n".join(out) + "\n"


def main():
    a = sys.argv[1:]
    if len(a) != 3 or a[0] != "--elf":
        sys.exit("usage: vu1_aot_particles.py --elf SLUS_210.50 <out.h>")
    elf = open(a[1], "rb").read()
    img = elf_bytes_at(elf, VA, SIZE)
    lower, upper, n = load_textbin(img)
    prog = {pc: decode(pc, upper[pc], lower[pc]) for pc in range(n)}
    # JR / JALR targets: the class routines (vi05 from the set-up's class switch) and the return addresses (vi11 from
    # the two JALRs, vi14 from the four BALs to the shared sub-routine 0x2F0)
    classes = [0x1CB, 0x1E3, 0x20E, 0x231, 0x265, 0x2B8]
    jr = {}
    for pc, p in prog.items():
        if p.branch and p.branch[0] == "jr":
            r = p.branch[1]
            if r == 5:
                jr[pc] = classes
            elif r == 11:
                jr[pc] = [0x199, 0x1AF]
            elif r == 14:
                jr[pc] = [0x210, 0x233, 0x267, 0x2BA]
            else:
                sys.exit("pc %03x: JR on vi%02d" % (pc, r))
    # passes until no node reads an untracked producer: the state key tells untracked producers apart only as "some
    # value nobody reads", so states that differ there are one node; a read of one makes the next pass track it
    reads, k = set(), 0
    while True:
        k += 1
        g2 = Gen(prog, jr, read_set=reads)
        g2.run([(0, st_init())])
        sys.stderr.write("pass %d: %d nodes, %d producers tracked, %d untracked read\n" % (k, len(g2.info), len(reads), len(g2.missed)))
        if not g2.missed:
            break
        reads = reads | g2.missed
    # the emitted pass: Q / P / MAC / CLIP as run-time registers, the read producers computed
    g2 = Gen(prog, jr, read_set=reads, rt=True)
    s0 = st_init()
    s0.update({"mac": RT, "clip": (RT, RT), "q": RT, "p": RT})
    g2.run([(0, s0)])
    sys.stderr.write("emitted pass: %d nodes, %d untracked read\n" % (len(g2.info), len(g2.missed)))
    if g2.missed:
        sys.exit("untracked reads in the emitted pass: %r" % sorted(g2.missed))
    src = emit(g2, [0], fnv64(lower, upper, n), n)
    open(a[2], "w", newline="\n").write(src)


if __name__ == "__main__":
    main()
