#!/usr/bin/env python3
# vu0_spec.py -- specialised VU0 launches: one entry of a retail VU0 image as straight-line C++ per path, working on
# b3asm::State directly.
#   - the pair order of vu0_aot.gen_image (commit, upper compute, lower run, lower / VI writes, upper writes)
#   - flags: each push is a local; the commit 4 pairs later assigns it to the MAC local
#   - Q: an RSQRT / DIV / SQRT result is a local, committed at the pair its latency ends
#   - VI: values tracked as constants where they are (iaddiu from vi0, ...)
#   - registers: s.vf[r].w[l], s.vi[r], s.acc, s.i, s.q, s.r
#   python3 -I tools/native/vu0_spec.py --elf <SLUS_210.50> <out.h> | vu0_spec.py <vu dir> <out.h>
import copy
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import vu0_aot as A  # noqa: E402

# the entries specialised, per image
SPECS = {"004787D0": [0, 5, 113, 114, 123, 170, 323, 330, 338, 347, 437, 442, 447], "004839E0": [0]}
MAX_PAIRS = 6000    # pairs emitted for one entry, all paths together
MAX_LEAVES = 128    # paths (launch ends) for one entry
MAX_PATH = 1024     # pairs on one path


class Refuse(Exception):
    pass


VF0 = ["0u", "0u", "0u", "0x3F800000u"]


def regs(line):
    """the generator's Core accesses -> the State's (VF0 / VI0 reads as regs_in's constants)"""
    line = re.sub(r"c\.vf\[0\]\[(\d)\]", lambda m: VF0[int(m.group(1))], line)
    line = re.sub(r"c\.vf\[(\d+)\]\[(\d)\]", r"s.vf[\1].w[\2]", line)
    line = re.sub(r"c\.vi\[0\]", "std::uint16_t(0)", line)
    line = re.sub(r"c\.vi\[(\d+)\]", r"s.vi[\1]", line)
    line = line.replace("c.acc[", "s.acc.w[").replace("c.I", "s.i").replace("c.Q", "s.q").replace("c.R", "s.r")
    line = line.replace("c.mac", "mac")
    for bad in ("c.status", "c.clip", "c.P", "rt.pp", "rt.pn", "rt.pr", "rt.push_clip", "rt.clear_clip", "c.vf[", "c.vi["):
        if bad in line:
            raise Refuse("not modelled: " + bad)
    return line


def vi_eval(expr, vals):
    """a VI expression of the generator (c.vi[k], integer literals, + - & |) -> its 16-bit value when every c.vi[k]
    in it is a known constant, else None"""
    try:
        e = re.sub(r"c\.vi\[(\d+)\]", lambda m: str(vals[int(m.group(1)) & 15]) if vals.get(int(m.group(1)) & 15) is not None
                   else (_ for _ in ()).throw(KeyError()), expr)
    except KeyError:
        return None
    e = re.sub(r"(0x[0-9A-Fa-f]+|\d+)u\b", r"\1", e)
    if not re.fullmatch(r"[0-9xXa-fA-F\s+\-&|()]*", e) or re.search(r"[a-fA-F]", re.sub(r"0x[0-9A-Fa-f]+", "", e)):
        return None
    return eval(e) & 0xFFFF   # noqa: S307 (digits and operators only)


class St:
    """the static part of Rt along one path"""
    def __init__(self):
        self.t = 0                     # Rt::now
        self.ring = [None] * 4         # push ids by slot
        self.commits = 0               # flag commits so far (Rt::flag_commits)
        self.qp = False                # Q pending, its id and due cycle
        self.qid = None
        self.qr = 0
        self.vals = {0: 0}             # VI constants
        self.hist = []                 # VI writes: (cycle, reg, eligible)
        self.bp = False                # a branch is to be taken after this pair
        self.bt = None                 # its target
        self.ending = False
        self.path = 0


class Gen:
    def __init__(self, name, lower, upper, n):
        self.name, self.lower, self.upper, self.n = name, lower, upper, n
        self.slots = {}
        for p in range(n):
            try:
                uc, uw = A.upper_slot(upper[p])
                lr, lw, br = A.lower_slot(p, lower[p], upper[p])
                self.slots[p] = (uc, uw, lr, lw, br)
            except A.Unsupported as ex:
                self.slots[p] = ex
        self.ebit = [(upper[p] >> 30) & 1 for p in range(n)]
        self.ids = 0
        self.pairs = 0
        self.leaves = 0
        self.lens = []

    def uid(self):
        self.ids += 1
        return self.ids

    # ---- the runtime's pieces, static
    def commit_flag(self, st, slot, out, ind):
        k = st.ring[slot]
        if k is None:
            return
        st.ring[slot] = None
        st.commits += 1
        out.append(ind + "mac = fl%d & 0xFFFFu;" % k)
        out.append(ind + "if constexpr (B3_VU0_STATUS) { const std::uint32_t f = mac_to_status(fl%d); status = (status & ~0xFu) | f | (f << 6); }" % k)

    def commit_q(self, st, out, ind):
        out.append(ind + "s.q = qn%d;" % st.qid)
        out.append(ind + "if constexpr (B3_VU0_STATUS) status = (status & ~0x30u) | qs%d | (qs%d << 6);" % (st.qid, st.qid))
        st.qp = False

    def branch_vi(self, st, r, in_delay):
        """Rt::branch_vi(r, in_delay) at cycle st.t -> (expr, const, backup: whether it may differ from s.vi[r])"""
        r &= 15
        cur = ("s.vi[%d]" % r if r else "std::uint16_t(0)", st.vals.get(r))
        if r == 0 or in_delay or not st.hist:
            return cur + (False,)
        n = st.hist[-1]
        if n[0] + 1 != st.t or n[1] != r or not n[4]:
            return cur + (False,)
        v = cur
        backed = False
        for w in reversed(st.hist[-8:]):
            if st.t - w[0] > 4:
                break
            if w[1] == r:
                if not w[4]:
                    break
                v = (w[2], w[3])
                backed = True
        return v + (backed,)

    # ---- one path from pair p
    def trace(self, p, st, out, depth):
        ind = "    " * depth
        while True:
            if not (0 <= p < self.n):
                raise Refuse("ran past the image")
            sl = self.slots[p]
            if isinstance(sl, A.Unsupported):
                raise Refuse("pair %d: %s" % (p, sl))
            self.pairs += 1
            st.path += 1
            if self.pairs > MAX_PAIRS or st.path > MAX_PATH:
                raise Refuse("limits")
            uc, uw, lr, lw, br = sl
            t = st.t
            out.append(ind + "// pair %d, cycle %d" % (p, t))
            # commit (Rt::commit: the flag slot, then the pending Q)
            self.commit_flag(st, t & 3, out, ind)
            if st.qp and st.qr <= t:
                self.commit_q(st, out, ind)
            pre = []      # declarations outside the pair's block
            body = []
            tk = None     # the branch condition: (local name or None, static value or None)
            lv = {}       # lv / lv2 -> constant or None
            for l in uc:
                if "rt.qread()" in l:
                    if st.qp:
                        body.append("++c.stats.q_read_pending;")
                    l = l.replace("rt.qread()", "s.q")
                body.append(regs(l))
            for l in lr:
                m = re.match(r"const std::uint16_t (lv2?) = static_cast<std::uint16_t>\((.*)\);$", l)
                if m:
                    lv[m.group(1)] = vi_eval(m.group(2), st.vals)
                    body.append(regs(l))
                    continue
                if l.startswith("rt.flag_read(fb);"):
                    if st.commits == 0:
                        body.append("if constexpr (B3_VU0_STATS) ++c.stats.flag_reads_prelaunch;")
                    continue
                if l == "if (rt.qp) rt.commit_q();":   # WAITQ
                    if st.qp:
                        tmp = []
                        self.commit_q(st, tmp, "")
                        body.extend(tmp)
                    continue
                if "rt.qn = " in l or "if (rt.qp) rt.commit_q();" in l or "rt.qs = st;" in l:   # DIV / SQRT / RSQRT
                    if "if (rt.qp) rt.commit_q();" in l:
                        tmp = []
                        if st.qp:
                            self.commit_q(st, tmp, "")
                        l = l.replace("if (rt.qp) rt.commit_q();", " ".join(tmp))
                        st.qid = self.uid()
                        pre.append("std::uint32_t qn%d, qs%d;" % (st.qid, st.qid))
                    l = l.replace("rt.qn = ", "qn%d = " % st.qid)
                    m = re.search(r"rt\.qs = st; rt\.qp = true; rt\.qr = rt\.now \+ (\d+);", l)
                    if m:
                        l = l.replace(m.group(0), "qs%d = st;" % st.qid)
                        st.qp, st.qr = True, t + int(m.group(1))
                    body.append(regs(l))
                    continue
                m = re.match(r"taken = \(rt\.branch_vi\((\d+), bp\) == rt\.branch_vi\((\d+), bp\)\) == (true|false);$", l)
                m2 = re.match(r"taken = static_cast<std::int16_t>\(rt\.branch_vi\((\d+), bp\)\) ([<>]=? 0);$", l)
                if m or m2:
                    ops = [int(m.group(1)), int(m.group(2))] if m else [int(m2.group(1))]
                    res = []
                    for r in ops:
                        e, cst, backed = self.branch_vi(st, r, st.bp)
                        if backed:
                            body.append("if (%s != s.vi[%d]) ++c.stats.branch_vi_backup;" % (e, r & 15))
                        res.append((e, cst))
                    if m:
                        if all(c is not None for _, c in res):
                            tk = (None, (res[0][1] == res[1][1]) == (m.group(3) == "true"))
                        else:
                            name = "tk%d" % self.uid()
                            pre.append("bool %s;" % name)
                            body.append("%s = (%s == %s) == %s;" % (name, res[0][0], res[1][0], m.group(3)))
                            tk = (name, None)
                    else:
                        if res[0][1] is not None:
                            v = res[0][1] - 0x10000 if res[0][1] & 0x8000 else res[0][1]
                            tk = (None, eval("%d %s" % (v, m2.group(2))))   # noqa: S307
                        else:
                            name = "tk%d" % self.uid()
                            pre.append("bool %s;" % name)
                            body.append("%s = static_cast<std::int16_t>(%s) %s;" % (name, res[0][0], m2.group(2)))
                            tk = (name, None)
                    continue
                if "rt." in l and "rt.qw(" not in l:
                    raise Refuse("pair %d: runtime call not modelled: %s" % (p, l))
                body.append(regs(l.replace("rt.qw(", "qw(")))
            for l in lw:
                m = re.match(r"rt\.write_vi\((\d+), (lv2?), (true|false)\);$", l)
                if m:
                    r = int(m.group(1)) & 15
                    if r == 0:
                        continue
                    k = self.uid()
                    pre.append("[[maybe_unused]] std::uint16_t vb%d;" % k)
                    body.append("vb%d = s.vi[%d]; s.vi[%d] = %s;" % (k, r, r, m.group(2)))
                    st.hist.append((t, r, "vb%d" % k, st.vals.get(r), m.group(3) == "true"))
                    st.vals[r] = lv.get(m.group(2))
                    continue
                if "rt." in l:
                    raise Refuse("pair %d: runtime call not modelled: %s" % (p, l))
                body.append(regs(l))
            for l in uw:
                m = re.match(r"rt\.push_flags\((.*)\);$", l)
                if m:
                    k = self.uid()
                    pre.append("std::uint32_t fl%d;" % k)
                    body.append("fl%d = %s;" % (k, m.group(1)))
                    st.ring[t & 3] = k
                    continue
                if "rt." in l:
                    raise Refuse("pair %d: runtime call not modelled: %s" % (p, l))
                body.append(regs(l))
            for l in pre:
                out.append(ind + l)
            if body:
                out.append(ind + "{")
                for l in body:
                    out.append(ind + "    " + l)
                out.append(ind + "}")
            st.t += 1
            # the epilogue (vu0_aot.gen_image's)
            nxt = p + 1
            prev = self.slots[p - 1][4] if p > 0 and not isinstance(self.slots[p - 1], A.Unsupported) else None
            if p > 0 and self.ebit[p - 1] and st.ending:
                tpc = prev[2] if (prev and st.bp) else nxt
                self.finish(st, tpc, out, ind)
                return
            if self.ebit[p]:
                st.ending = True
            if prev and st.bp:
                st.bp = False
                p = prev[2]
                continue
            p = nxt
            if br:
                if br[0] == "always":
                    st.bp = True
                elif tk[0] is None:
                    st.bp = tk[1]
                else:
                    st2 = copy.deepcopy(st)
                    st.bp, st2.bp = True, False
                    out.append(ind + "if (%s) {" % tk[0])
                    self.trace(p, st, out, depth + 1)
                    out.append(ind + "} else {")
                    self.trace(p, st2, out, depth + 1)
                    out.append(ind + "}")
                    return

    def finish(self, st, tpc, out, ind):
        self.leaves += 1
        if self.leaves > MAX_LEAVES:
            raise Refuse("limits (paths)")
        for k in range(4):
            self.commit_flag(st, (st.t + k) & 3, out, ind)
        if st.qp:
            self.commit_q(st, out, ind)
        out.append(ind + "B3_VU0_SPEC_LEAF(%du);" % (self.leaves - 1))
        out.append(ind + "c.mac = mac;")
        out.append(ind + "if constexpr (B3_VU0_STATUS) c.status = status;")
        out.append(ind + "c.tpc = %du;" % tpc)
        out.append(ind + "c.stats.pairs += %du;" % st.t)
        out.append(ind + "c.stats.cycles += %du;" % st.t)
        out.append(ind + "return %du;" % st.t)
        self.lens.append(st.t)

    def entry(self, e):
        out = []
        self.pairs = self.leaves = 0
        self.lens = []
        st = St()
        self.trace(e, st, out, 1)
        head = ["// image %s entry %d: %d paths (launch lengths %s pairs), %d pairs emitted" % (
                    self.name, e, self.leaves, ", ".join(str(x) for x in sorted(set(self.lens))), self.pairs),
                "[[gnu::noinline]] inline unsigned spec_%s_%d(b3asm::State& __restrict s, Core& __restrict c, std::uint32_t* __restrict data) {" % (self.name, e),
                "    [[maybe_unused]] const auto qw = [data](std::uint32_t a) { return data + (a & 255u) * 4u; };",
                "    std::uint32_t mac = c.mac;",
                "    [[maybe_unused]] std::uint32_t status = c.status;"]
        return head + out + ["}"], sorted(set(self.lens))


# ---------------------------------------------------------------------------------------------------------------------
# --audit (native mode S1b): the VU0 register lanes and data memory each launched entry reads from the state before the
# launch and writes for later code
#   - traced entries (Gen above: every path straight-line, the runtime resolved)
#   - entries the tracer refuses (data-dependent loops)
AUDIT_IMAGES = ["004787D0", "00479610", "0047F6D0", "004839E0"]
B_VI, B_ACC, B_Q, B_I, B_R, B_P, B_MAC, B_STATUS, B_CLIP, B_N = 128, 144, 148, 149, 150, 151, 152, 153, 154, 160
STATE_RE = re.compile(r"s\.vf\[(\d+)\]\.w\[(\d)\]|s\.vi\[(\d+)\]|s\.acc\.w\[(\d)\]|s\.(i|q|r)\b")


def state_bit(m):
    if m.group(1) is not None:
        return int(m.group(1)) * 4 + int(m.group(2))
    if m.group(3) is not None:
        return B_VI + (int(m.group(3)) & 15)
    if m.group(4) is not None:
        return B_ACC + int(m.group(4))
    return {"i": B_I, "q": B_Q, "r": B_R}[m.group(5)]


def const_eval(expr, consts, vi_name):
    """an address / VI expression with the VI registers known on this path substituted -> int or None"""
    e = re.sub(r"static_cast<std::u?int(16|32)_t>", "", expr)
    e = e.replace("std::uint16_t(0)", "0")

    def sub(m):
        v = consts.get(int(m.group(1)) & 15)
        if v is None:
            raise KeyError
        return str(v)
    try:
        e = re.sub(vi_name, sub, e)
    except KeyError:
        return None
    e = re.sub(r"(0x[0-9A-Fa-f]+|\d+)u\b", r"\1", e)
    if not re.fullmatch(r"[0-9xXa-fA-F\s+\-&|()]*", e) or re.search(r"[a-fA-F]", re.sub(r"0x[0-9A-Fa-f]+", "", e)):
        return None
    try:
        return eval(e)   # noqa: S307 (digits and operators only)
    except SyntaxError:
        return None


class PathWalk:
    """the emitted lines of one traced entry -> per path (rd, wr, data_rd, data_wr, any_rd, any_wr)"""
    def __init__(self, lines):
        self.lines = lines
        self.leaves = []

    def walk(self, i, p):
        """lines from i on one path; a fork"""
        L = self.lines
        blk = 0
        while i < len(L):
            raw = L[i].strip()
            i += 1
            if raw.startswith("if (tk") and raw.endswith("{"):
                i = self.walk(i, copy.deepcopy(p))   # then: up to its "} else {"
                i = self.walk(i, copy.deepcopy(p))   # else: up to its "}"
                continue
            if raw == "{":
                blk += 1
                continue
            if raw == "}":
                if blk:
                    blk -= 1
                    continue
                return i
            if raw == "} else {":
                return i
            if raw.startswith("return "):
                self.leaves.append(p)
                continue
            self.line(raw, p)
        return i

    def read(self, p, b):
        if not (p["wr"] >> b) & 1:
            p["rd"] |= 1 << b

    def line(self, raw, p):
        if (not raw or raw.startswith("//") or raw in ("{", "}") or "c.stats" in raw or "B3_VU0_SPEC_LEAF" in raw
                or raw.startswith("if constexpr (B3_VU0_STATUS)") or raw.startswith("c.tpc") or raw == "c.mac = mac;"
                or raw.startswith("if constexpr (B3_VU0_STATUS) c.status") or re.match(r"^(\[\[maybe_unused\]\] )?(std::uint\d+_t|bool) [\w, ]+;$", raw)):
            return
        for st in [x for x in raw.strip("{} ").split(";") if x.strip()]:
            self.stmt(st.strip(), p)

    def stmt(self, st, p):
        if st.startswith("if (rt.") or st.startswith("(void)"):
            return
        m = re.match(r"^(?:const\s+)?(?:std::uint(?:16|32)_t\*?\s+)?([\w\.\[\]]+)\s*=(?!=)\s*(.*)$", st)
        lhs, rhs = (m.group(1), m.group(2)) if m else (None, st)
        # data memory pointer: qw(addr)
        mq = re.search(r"qw\((.*)\)$", rhs) if lhs == "m" else None
        if mq:
            self.reads(mq.group(1), p)
            a = const_eval(mq.group(1), p["vi"], r"s\.vi\[(\d+)\]")
            p["m"] = None if a is None else a & 255
            p["m_const"] = st.startswith("const")
            if p["m_const"]:
                if p["m"] is None:
                    p["any_rd"] = True
                elif not (p["dwr"] >> p["m"]) & 1:
                    p["drd"] |= 1 << p["m"]
            return
        if lhs is not None and re.fullmatch(r"m\[\d\]", lhs):
            self.reads(rhs, p)
            if p["m"] is None:
                p["any_wr"] = True
            else:
                p["dwr"] |= 1 << p["m"]
            return
        if lhs is not None and re.fullmatch(r"vb\d+", lhs):   # branch_vi's saved value: read where it is used
            mv = re.fullmatch(r"s\.vi\[(\d+)\]", rhs.strip())
            r = int(mv.group(1)) & 15
            p["vb"][lhs] = None if (p["wr"] >> (B_VI + r)) & 1 else B_VI + r
            return
        self.reads(rhs, p)
        if lhs is None:
            return
        ms = STATE_RE.fullmatch(lhs)
        if ms:
            b = state_bit(ms)
            p["wr"] |= 1 << b
            if b >= B_VI and b < B_VI + 16:
                r = b - B_VI
                p["vi"][r] = p["lv"].get(rhs.strip()) if rhs.strip() in p["lv"] else None
            return
        if lhs == "mac":
            p["wr"] |= 1 << B_MAC
            return
        if lhs in ("lv", "lv2"):
            p["lv"][lhs] = const_eval(rhs, p["vi"], r"s\.vi\[(\d+)\]")
            return

    def reads(self, text, p):
        for ms in STATE_RE.finditer(text):
            self.read(p, state_bit(ms))
        for mv in re.finditer(r"\bvb\d+\b", text):
            b = p["vb"].get(mv.group(0))
            if b is not None:
                self.read(p, b)
        if re.search(r"(?<![\w\.])mac\b", text):
            self.read(p, B_MAC)
        if re.search(r"(?<![\w\.])status\b", text):
            self.read(p, B_STATUS)


def new_path():
    return {"rd": 0, "wr": 0, "drd": 0, "dwr": 0, "any_rd": False, "any_wr": False, "vi": {0: 0}, "lv": {}, "vb": {},
            "m": None, "m_const": False}


def pair_sets(sl):
    """vu0_aot's per-pair C++ (Core names) -> (reads, writes, data read, data write) for the pair-graph fallback"""
    uc, uw, lr, lw, br = sl
    rd = wr = 0
    drd = dwr = False
    RE = re.compile(r"c\.vf\[(\d+)\]\[(\d)\]|c\.vi\[(\d+)\]|rt\.branch_vi\((\d+)|c\.acc\[(\d)\]|c\.(I|Q|R|P|mac|status|clip)\b|rt\.qread\(\)|rt\.flag_read")

    def bits(text):
        out = 0
        for m in RE.finditer(text):
            if m.group(1) is not None:
                out |= 1 << (int(m.group(1)) * 4 + int(m.group(2)))
            elif m.group(3) is not None or m.group(4) is not None:
                out |= 1 << (B_VI + (int(m.group(3) or m.group(4)) & 15))
            elif m.group(5) is not None:
                out |= 1 << (B_ACC + int(m.group(5)))
            elif m.group(6) is not None:
                out |= 1 << {"I": B_I, "Q": B_Q, "R": B_R, "P": B_P, "mac": B_MAC, "status": B_STATUS, "clip": B_CLIP}[m.group(6)]
            elif m.group(0) == "rt.qread()":
                out |= 1 << B_Q
            else:
                out |= (1 << B_MAC) | (1 << B_STATUS)
        return out
    for l in uc + lr + lw + uw:
        for st in [x.strip() for x in l.strip("{} ").split(";") if x.strip()]:
            m = re.match(r"^(?:const\s+)?(?:std::uint(?:16|32)_t\*?\s+)?([\w\.\[\]]+)\s*=(?!=)\s*(.*)$", st)
            if "rt.qw(" in st:
                if st.startswith("const"):
                    drd = True
                else:
                    dwr = True
            if m:
                lhs = m.group(1)
                rd |= bits(m.group(2))
                if re.fullmatch(r"c\.vf\[\d+\]\[\d\]|c\.acc\[\d\]|c\.I|c\.R|c\.P|c\.clip|c\.status", lhs):
                    wr |= bits(lhs)
                elif re.fullmatch(r"m\[\d\]", lhs):
                    dwr = True
                elif lhs == "rt.qn":
                    pass   # Q lands later: never killed here
            else:
                mw = re.match(r"rt\.write_vi\((\d+),", st)
                if mw:
                    if int(mw.group(1)) & 15:
                        wr |= 1 << (B_VI + (int(mw.group(1)) & 15))
                    continue
                if st.startswith("rt.push_flags("):
                    rd |= bits(st[len("rt.push_flags("):])
                    continue   # MAC lands 4 pairs later: may-write only (pair_graph adds it)
                rd |= bits(st)
    # a pair's reads are of the pre-pair state (upper compute, lower run), its writes come after
    return rd, wr, drd, dwr


def pair_graph(g, e):
    """the reachable (pair, branch pending, ending) states from entry e and their successors (the tracer's epilogue)"""
    start = (e, False, False, None)
    seen, todo, succ, ends = {start}, [start], {}, set()
    while todo:
        s = todo.pop()
        p, bp, ending, tgt = s
        sl = g.slots[p]
        if isinstance(sl, A.Unsupported):
            raise Refuse("pair %d: %s" % (p, sl))
        br = sl[4]
        nxt = p + 1
        prev = g.slots[p - 1][4] if p > 0 and not isinstance(g.slots[p - 1], A.Unsupported) else None
        outs = []
        if p > 0 and g.ebit[p - 1] and ending:
            ends.add(s)
            succ[s] = []
            continue
        end2 = ending or bool(g.ebit[p])
        if prev and bp:
            np_ = prev[2]
            outs.append((np_, False, end2, None))
        else:
            if br:
                if br[0] == "always":
                    outs.append((nxt, True, end2, None))
                else:
                    outs += [(nxt, True, end2, None), (nxt, False, end2, None)]
            else:
                outs.append((nxt, False, end2, None))
        outs = [o for o in outs if 0 <= o[0] < g.n]
        succ[s] = outs
        for o in outs:
            if o not in seen:
                seen.add(o)
                todo.append(o)
    return start, succ, ends


def cfg_sets(g, e):
    start, succ, ends = pair_graph(g, e)
    ps = {}
    for s in succ:
        ps[s] = pair_sets(g.slots[s[0]])
    mayw = 0
    dw = dr = False
    for s, (rd, wr, drd, dwr) in ps.items():
        mayw |= wr
        if "rt.push_flags(" in " ".join(g.slots[s[0]][1]):
            mayw |= 1 << B_MAC
        if any("rt.qn = " in l for l in g.slots[s[0]][2]):
            mayw |= 1 << B_Q
        dw |= dwr
        dr |= drd
    # may-read (upward exposed): backward fixpoint
    ue = {s: 0 for s in succ}
    changed = True
    while changed:
        changed = False
        for s in succ:
            rd, wr, _, _ = ps[s]
            out = 0
            for o in succ[s]:
                out |= ue[o]
            v = rd | (out & ~wr)
            if v != ue[s]:
                ue[s], changed = v, True
    # must-write: forward fixpoint (intersection over predecessors)
    ALL = (1 << B_N) - 1
    preds = {s: [] for s in succ}
    for s, outs in succ.items():
        for o in outs:
            preds[o].append(s)
    inn = {s: (0 if s == start else ALL) for s in succ}
    changed = True
    while changed:
        changed = False
        for s in succ:
            if s == start:
                continue
            v = ALL
            for q in preds[s]:
                v &= inn[q] | ps[q][1]
            if v != inn[s]:
                inn[s], changed = v, True
    must = ALL
    for s in ends:
        must &= inn[s] | ps[s][1]
    if not ends:
        must = 0
    return {"rd": ue[start], "wr": mayw, "must": must & mayw, "drd": 0, "dwr": 0, "any_rd": dr, "any_wr": dw,
            "paths": 0, "traced": False}


CONST_BITS = 0xF | (1 << B_VI)   # VF0 (0, 0, 0, 1) and VI0 (0): constants, never residue


def audit_sets(g, e):
    r = audit_sets_raw(g, e)
    for k in ("rd", "wr", "must"):
        r[k] &= ~CONST_BITS
    return r


def audit_sets_raw(g, e):
    try:
        lines, _ = g.entry(e)
    except Refuse:
        return cfg_sets(g, e)
    w = PathWalk(lines[5:-1])   # the body (the head: signature, qw lambda, mac / status locals)
    w.walk(0, new_path())
    if not w.leaves:
        raise Refuse("no path ends")
    r = {"rd": 0, "wr": 0, "must": (1 << B_N) - 1, "drd": 0, "dwr": 0, "any_rd": False, "any_wr": False,
         "paths": len(w.leaves), "traced": True}
    for p in w.leaves:
        r["rd"] |= p["rd"]
        r["wr"] |= p["wr"]
        r["must"] &= p["wr"]
        r["drd"] |= p["drd"]
        r["dwr"] |= p["dwr"]
        r["any_rd"] |= p["any_rd"]
        r["any_wr"] |= p["any_wr"]
    return r


def bit_names(v):
    out = []
    for r in range(32):
        ls = "".join("xyzw"[l] for l in range(4) if (v >> (4 * r + l)) & 1)
        if ls:
            out.append("vf%d.%s" % (r, ls))
    for r in range(16):
        if (v >> (B_VI + r)) & 1:
            out.append("vi%d" % r)
    ls = "".join("xyzw"[l] for l in range(4) if (v >> (B_ACC + l)) & 1)
    if ls:
        out.append("acc.%s" % ls)
    for b, n in ((B_Q, "Q"), (B_I, "I"), (B_R, "R"), (B_P, "P"), (B_MAC, "MAC"), (B_STATUS, "STATUS"), (B_CLIP, "CLIP")):
        if (v >> b) & 1:
            out.append(n)
    return " ".join(out) or "-"


def words(v, n):
    return "{%s}" % ", ".join("0x%08Xu" % ((v >> (32 * k)) & 0xFFFFFFFF) for k in range(n))


def audit_main(src, out_path, elf):
    rows, text = [], []
    for img in AUDIT_IMAGES:
        if elf is not None:
            lower, upper, n = A.load_textbin(None, A.elf_bytes_at(elf, int(img, 16), 0x10000))
        else:
            lower, upper, n = A.load_textbin(os.path.join(src, "game_%s.textbin.bin" % img))
        A.check_hash(img, lower, upper, n)
        g = Gen(img, lower, upper, n)
        for e in sorted(A.ENTRIES):
            if e >= n:
                continue
            r = audit_sets(g, e)
            rows.append('{"%s", %du, %s, %s, %s, %s, %s, %s, %s, %du, %s}' % (
                img, e, words(r["rd"], 5), words(r["wr"], 5), words(r["must"], 5), words(r["drd"], 8), words(r["dwr"], 8),
                "true" if r["any_rd"] else "false", "true" if r["any_wr"] else "false", r["paths"], "true" if r["traced"] else "false"))
            dq = lambda v: ",".join(str(k) for k in range(256) if (v >> k) & 1) or "-"
            text.append("// %s %3d %s\n//   reads  %s%s\n//   writes %s\n//   always %s%s" % (
                img, e, "traced, %d paths" % r["paths"] if r["traced"] else "pair graph",
                bit_names(r["rd"]), ("; data qwords %s%s" % (dq(r["drd"]), " + any" if r["any_rd"] else "")) if (r["drd"] or r["any_rd"]) else "",
                bit_names(r["wr"]), bit_names(r["must"]),
                ("; data writes %s%s" % (dq(r["dwr"]), " + any" if r["any_wr"] else "")) if (r["dwr"] or r["any_wr"]) else ""))
            print("vu0_spec --audit: %s entry %d: %s" % (img, e, "traced" if r["traced"] else "pair graph"))
    parts = ["// GENERATED by tools/native/vu0_spec.py --audit from retail's VU0 images (tools/native/vu0_aot_images.sha256);",
             "// do not edit. What each launched entry reads from the state before the launch and writes (the script's --audit",
             "// header); src/native/vu0_audit.h (the residue audit, PC dev builds only) uses the table.",
             "#ifndef B3NATIVE_VU0_RESIDUE_GEN_H", "#define B3NATIVE_VU0_RESIDUE_GEN_H", "", "#include <cstdint>", "",
             "namespace b3native::vu0audit {", "",
             "struct EntrySets {",
             "    const char* image;",
             "    unsigned entry;",
             "    std::uint32_t may_read[5], may_write[5], must_write[5];   // bits: VF 4r+l, VI 128+r, ACC 144+l, Q 148, I 149, R 150, P 151, MAC 152, STATUS 153, CLIP 154",
             "    std::uint32_t data_read[8], data_write[8];               // VU0 data memory qwords at constant addresses",
             "    bool data_read_any, data_write_any;                      // and at addresses no constant gives",
             "    unsigned paths;                                          // traced paths (0: the pair-graph sets)",
             "    bool traced;",
             "};", ""] + text + ["",
             "inline constexpr EntrySets kEntrySets[] = {", "    " + ",\n    ".join(rows), "};", "",
             "}  // namespace b3native::vu0audit", "", "#endif"]
    tmp = out_path + ".tmp"
    with open(tmp, "w", newline="\n") as f:
        f.write("\n".join(parts) + "\n")
    os.replace(tmp, out_path)


# ---------------------------------------------------------------------------------------------------------------------
# --native (native mode N4a / N4b): the same traced paths as host-float kernels -> gen/native/vu0/vu0_native_gen.h, for
# the opt-in native eboot only (Vu0Unit takes them with B3NM_VU0A / B3NM_VU0B; src/native/vu0_native.h).
NATIVE = {"004787D0": [(323, "VU0A"), (330, "VU0A"), (0, "VU0B"), (5, "VU0B"), (12, "VU0B"), (113, "VU0B"), (114, "VU0B"),
                       (170, "VU0B"), (123, "VU0B"), (124, "VU0B"), (179, "VU0B")]}
# What each kernel stores back (from the race audit, tools/native/vu0_audit.h): None = every bit the path writes (MAC
# included); else a list of bit names ("vf8.xyzw", "vi1", "acc.x", "Q", "MAC").
#   0 / 5 (func_00273070): cfc2 vi1, sqc2 of vf8 / vf4 / vf5 / vf6 into lResult (vf4 / vf5 back into the next entry 0)
#   113 / 114 / 170 (IntersectLineNearest16, func_00273400): cfc2 vi1 / vi2, qmfc2 vf24 / vf8 (read only on a hit)
#   123 (274C90, the float soups' IntersectLineNearest): cfc2 vi1, qmfc2 vf24
#   323 / 330 (IntersectFrustum, RenderMesh 26AF50): cfc2 vi1 only.
#   The audit's other readers of these entries' bits are two "opaque" lines, B3Im3d::RenderTristrip 0x365040 / 0x364E10
#   (whole asm functions behind one state() call): each loads every VF register it uses (lqc2) before reading it, writes
#   ACC (vmulax) before reading it, and touches no VI -- not readers.
#   12 / 124 / 179: not launched in K2: every bit kept (None).
NATIVE_KEEP = {
    ("004787D0", 0): ["vf6.xyz", "vf8.xyzw", "vf24.xyz", "vi1", "Q"],
    ("004787D0", 5): ["vf4.xyz", "vf5.xyz", "vf6.xyz", "vf8.xyzw", "vi1", "Q"],
    ("004787D0", 113): ["vf4.xyz", "vf24.xyz", "vi1"],
    ("004787D0", 114): ["vf24.xyz", "vi1"],
    ("004787D0", 123): ["vf4.xyz", "vf24.xyz", "vi1"],
    ("004787D0", 170): ["vf8.xyz", "vi2"],
    ("004787D0", 323): ["vi1"],
    ("004787D0", 330): ["vi1"],
}


def parse_bits(names):
    v = 0
    for n in names:
        m = re.fullmatch(r"vf(\d+)\.([xyzw]+)", n)
        if m:
            for c in m.group(2):
                v |= 1 << (int(m.group(1)) * 4 + "xyzw".index(c))
            continue
        m = re.fullmatch(r"vi(\d+)", n)
        if m:
            v |= 1 << (B_VI + int(m.group(1)))
            continue
        m = re.fullmatch(r"acc\.([xyzw]+)", n)
        if m:
            for c in m.group(1):
                v |= 1 << (B_ACC + "xyzw".index(c))
            continue
        v |= 1 << {"Q": B_Q, "I": B_I, "R": B_R, "MAC": B_MAC}[n]
    return v


def local_name(b):
    if b < 128:
        return "vf%d_%d" % (b // 4, b % 4)
    if b < B_ACC:
        return "vi%d" % (b - B_VI)
    if b < B_Q:
        return "acc%d" % (b - B_ACC)
    return {B_Q: "q_", B_I: "i_", B_R: "r_"}[b]


def state_ref(b):
    if b < 128:
        return "s.vf[%d].w[%d]" % (b // 4, b % 4)
    if b < B_ACC:
        return "s.vi[%d]" % (b - B_VI)
    if b < B_Q:
        return "s.acc.w[%d]" % (b - B_ACC)
    return {B_Q: "s.q", B_I: "s.i", B_R: "s.r"}[b]


def native_entry(g, img, e, keep):
    lines, lens = g.entry(e)
    body = lines[5:-1]
    w = PathWalk(body)
    w.walk(0, new_path())
    sets = audit_sets(g, e)
    if sets["drd"] or sets["dwr"] or sets["any_rd"] or sets["any_wr"]:
        raise Refuse("data memory")
    used = 0
    for p in w.leaves:
        used |= p["wr"] | p["rd"]
    used &= ~(CONST_BITS | (1 << B_MAC) | (1 << B_STATUS) | (1 << B_P) | (1 << B_CLIP))
    reads = sets["rd"] & ~CONST_BITS
    keep_mac = (keep >> B_MAC) & 1

    def sub_regs(l):
        l = STATE_RE.sub(lambda m: local_name(state_bit(m)), l)
        l = l.replace("fr::", "nf::")
        l = re.sub(r"(?<![\w:])(fold_addz|fold_negz|itof|ftoi)\(", r"nf::\1(", l)
        return l
    out = ["// image %s entry %d: %d paths (launch lengths %s pairs); host floats (native mode)" % (img, e, len(w.leaves), ", ".join(str(x) for x in lens)),
           "[[gnu::noinline]] inline unsigned native_%s_%d(b3asm::State& __restrict s, Core& __restrict c, std::uint32_t* __restrict data) {" % (img, e),
           "    (void)c; (void)data;"]
    if keep_mac:
        out.append("    std::uint32_t mac = c.mac;")
    else:
        out.append("    [[maybe_unused]] std::uint32_t mac = 0;")
    if (sets["rd"] >> B_MAC) & 1 or (sets["rd"] >> B_STATUS) & 1:
        raise Refuse("reads the flags left by an earlier launch")
    for b in range(B_N):
        if (used >> b) & 1:
            ty = "std::uint16_t" if B_VI <= b < B_ACC else "std::uint32_t"
            out.append("    %s %s = %s;" % (ty, local_name(b), state_ref(b) if (reads >> b) & 1 else "0u"))
    leaf = 0
    for raw in body:
        t = raw.strip()
        ind = raw[:len(raw) - len(raw.lstrip())]
        if (t.startswith("if constexpr (B3_VU0_STATUS)") or t.startswith("if constexpr (B3_VU0_STATS)") or "c.stats" in t
                or "B3_VU0_SPEC_LEAF" in t or t.startswith("c.tpc") or t == "c.mac = mac;"):
            continue
        if t.startswith("return "):
            p = w.leaves[leaf]
            leaf += 1
            st = p["wr"] & keep & ~(CONST_BITS | (1 << B_MAC) | (1 << B_STATUS))
            for b in range(B_N):
                if (st >> b) & 1:
                    out.append(ind + "%s = %s;" % (state_ref(b), local_name(b)))
            if keep_mac and (p["wr"] >> B_MAC) & 1:
                out.append(ind + "c.mac = mac;")
            out.append(ind + t)
            continue
        if re.fullmatch(r"std::uint32_t qn\d+, qs\d+;", t):   # the Q status: not computed in native mode
            out.append(ind + "[[maybe_unused]] " + t)
            continue
        out.append(sub_regs(raw))
    out.append("}")
    if leaf != len(w.leaves):
        raise Refuse("leaves %d vs returns %d" % (len(w.leaves), leaf))
    return out, lens


def native_main(src, out_path, elf):
    parts = ["// GENERATED by tools/native/vu0_spec.py --native from retail's VU0 images (tools/native/vu0_aot_images.sha256);",
             "// do not edit. Native mode (N4a / N4b): traced entries as host-float kernels (the script's --native header).",
             "#ifndef B3NATIVE_VU0_NATIVE_GEN_H", "#define B3NATIVE_VU0_NATIVE_GEN_H", "",
             '#include "../../../src/native/vu0_native.h"', "", "namespace b3native::vu0native {", ""]
    table = []
    for img, entries in NATIVE.items():
        if elf is not None:
            lower, upper, n = A.load_textbin(None, A.elf_bytes_at(elf, int(img, 16), 0x10000))
        else:
            lower, upper, n = A.load_textbin(os.path.join(src, "game_%s.textbin.bin" % img))
        A.check_hash(img, lower, upper, n)
        g = Gen(img, lower, upper, n)
        for e, stage in entries:
            k = NATIVE_KEEP.get((img, e))
            keep = ((1 << B_N) - 1) if k is None else parse_bits(k)
            lines, lens = native_entry(g, img, e, keep)
            parts += ["#if defined(B3NM_%s) && B3NM_%s" % (stage, stage)] + lines + ["#endif", ""]
            kw = keep & ~(CONST_BITS | (1 << B_STATUS))
            table.append((stage, '{"%s", %du, native_%s_%d, %s}' % (img, e, img, e, words(kw, 5))))
            print("vu0_spec --native: %s entry %d (%s): lengths %s, keep %s" % (img, e, stage, lens, "all" if k is None else " ".join(k)))
    parts += ["// keep: the bits a kernel stores back (src/native/vu0_audit.h's numbering: VF 4r+l, VI 128+r, ACC 144+l, Q 148, I 149, MAC 152)",
              "struct Kernel { const char* image; unsigned entry; unsigned (*fn)(b3asm::State&, Core&, std::uint32_t*); std::uint32_t keep[5]; };",
              "inline constexpr Kernel kKernels[] = {"]
    for stage, row in table:
        parts += ["#if defined(B3NM_%s) && B3NM_%s" % (stage, stage), "    " + row + ",", "#endif"]
    parts += ["    {nullptr, 0u, nullptr, {}}};", "", "}  // namespace b3native::vu0native", "", "#endif"]
    tmp = out_path + ".tmp"
    with open(tmp, "w", newline="\n") as f:
        f.write("\n".join(parts) + "\n")
    os.replace(tmp, out_path)


def main():
    args = sys.argv[1:]
    if args and args[0] == "--native":
        args = args[1:]
        elf = None
        if len(args) == 3 and args[0] == "--elf":
            elf = open(args[1], "rb").read()
            args = args[1:]
        if len(args) != 2:
            sys.exit("usage: vu0_spec.py --native <vu dir> <out.h>   |   vu0_spec.py --native --elf <SLUS_210.50> <out.h>")
        native_main(args[0], args[1], elf)
        return
    if args and args[0] == "--audit":
        args = args[1:]
        elf = None
        if len(args) == 3 and args[0] == "--elf":
            elf = open(args[1], "rb").read()
            args = args[1:]
        if len(args) != 2:
            sys.exit("usage: vu0_spec.py --audit <vu dir> <out.h>   |   vu0_spec.py --audit --elf <SLUS_210.50> <out.h>")
        audit_main(args[0], args[1], elf)
        return
    elf = None
    if len(args) == 3 and args[0] == "--elf":
        elf = open(args[1], "rb").read()
        args = args[1:]
    if len(args) != 2:
        sys.exit("usage: vu0_spec.py <vu dir> <out.h>   |   vu0_spec.py --elf <SLUS_210.50> <out.h>")
    vu_dir, out_path = args
    parts = ["// GENERATED by tools/native/vu0_spec.py from retail's VU0 images (tools/native/vu0_aot_images.sha256); do not edit.",
             "// Specialised launches: one entry as straight-line code per path on b3asm::State (see the script's header).",
             "#ifndef B3NATIVE_VU0_SPEC_GEN_H", "#define B3NATIVE_VU0_SPEC_GEN_H", "",
             '#include "../../../src/native/vu0_aot_rt.h"', '#include "b3host/eeasm.h"', "", "#include <cstdint>", "",
             "namespace b3native::vu0spec {", "using namespace b3native::vu0aot;", "",
             "// tests (-DB3_VU0_SPEC_LEAVES=1): the path a launch ended on, 0 .. paths - 1",
             "#if defined(B3_VU0_SPEC_LEAVES) && B3_VU0_SPEC_LEAVES",
             "inline unsigned g_spec_leaf = 0;",
             "#define B3_VU0_SPEC_LEAF(k) (g_spec_leaf = (k))",
             "#else",
             "#define B3_VU0_SPEC_LEAF(k) ((void)0)",
             "#endif", ""]
    table = []
    for img, entries in SPECS.items():
        if elf is not None:
            lower, upper, n = A.load_textbin(None, A.elf_bytes_at(elf, int(img, 16), 0x10000))
        else:
            lower, upper, n = A.load_textbin(os.path.join(vu_dir, "game_%s.textbin.bin" % img))
        A.check_hash(img, lower, upper, n)
        g = Gen(img, lower, upper, n)
        for e in entries:
            try:
                lines, lens = g.entry(e)
            except Refuse as ex:
                print("vu0_spec: %s entry %d refused: %s" % (img, e, ex))
                continue
            parts += lines + [""]
            table.append('{"%s", %du, spec_%s_%d, %du}' % (img, e, img, e, g.leaves))
            print("vu0_spec: %s entry %d: %d paths, lengths %s, %d pairs emitted" % (img, e, g.leaves, lens, g.pairs))
    parts += ["using SpecFn = unsigned (*)(b3asm::State&, Core&, std::uint32_t*);",
              "struct SpecEntry { const char* image; unsigned entry; SpecFn fn; unsigned paths; };",
              "inline constexpr SpecEntry kGenSpecs[] = {%s};" % ", ".join(table), "",
              "}  // namespace b3native::vu0spec", "", "#endif"]
    tmp = out_path + ".tmp"
    with open(tmp, "w", newline="\n") as f:
        f.write("\n".join(parts) + "\n")
    os.replace(tmp, out_path)


if __name__ == "__main__":
    main()
