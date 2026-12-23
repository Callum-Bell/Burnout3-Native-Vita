#!/usr/bin/env python3
# vu0_lazy.py -- L60 WP-7(b) / GT-1 C5 ("lazy IntersectSphere program, plane -> corners -> region -> edges")
#   - the kernel body is read as a tree of items and forks (`if (c) { ... } else { ... }`)
#   - path specialisation: walking down the tree, items not yet emitted wait in their order (pending).
#   python3 -I tools/native/vu0_lazy.py gen/native/vu0/vu0_native_gen.h gen/native/vu0/vu0_lazy_gen.h [entries]
import os
import re
import sys

STATE_RE = re.compile(r"\b(?:s|c)\.|\bdata\b")
DECL_RE = re.compile(r"^\s*(?:\[\[maybe_unused\]\]\s*)?(?:const\s+)?(?:std::uint(?:16|32|64)_t|bool|unsigned|int)\s+(.*?);\s*$")
ID_RE = re.compile(r"\b[A-Za-z_]\w*\b")
ASSIGN_RE = re.compile(r"(?<![\w.:>\]])([A-Za-z_]\w*)\s*(?:[-+*/&|^]|<<|>>)?=(?!=)")
FLAT_LINE = re.compile(r"^\s*(const std::uint(?:16|32)_t \w+ = [^;]*;|(?:\w+ = [^;]*;\s*)+)$")
TEMP_RE = re.compile(r"^\s*const (?:std::uint(?:16|32)_t|bool) (\w+) = ")

_serial = [0]
_flat_n = [0]
TEMPS = set()   # the split blocks' temporaries (renamed apart): locals like the declared ones


class Item:
    def __init__(self, lines, kind):
        _serial[0] += 1
        self.n = _serial[0]     # the native kernel's order (monotonic along every path)
        self.lines = lines      # the source lines (blocks: with their braces)
        self.kind = kind        # "stmt", "block", "decl", "comment", "fork", "barrier"
        self.cond = None        # fork: the condition
        self.then = None        # fork: [Item]
        self.els = None         # fork: [Item] or None


def block_end(lines, i):
    depth = 0
    for j in range(i, len(lines)):
        depth += lines[j].count("{") - lines[j].count("}")
        if depth == 0:
            return j
    raise SystemExit("vu0_lazy: unbalanced braces from line %d" % i)


def flatten(block):
    """a pair block of `const T u = e;` and `x = e;` lines only -> its statements one by one, in order, the block's
    own names renamed apart (u0 -> u0_b17): the same C++ in the same order; else None"""
    inner = block[1:-1]
    if not inner or not all(FLAT_LINE.match(l) for l in inner):
        return None
    _flat_n[0] += 1
    tag = "_b%d" % _flat_n[0]
    own = [TEMP_RE.match(l).group(1) for l in inner if TEMP_RE.match(l)]
    ind = block[0][:len(block[0]) - len(block[0].lstrip())]
    out = []
    for l in inner:
        for n in own:
            l = re.sub(r"\b%s\b" % re.escape(n), n + tag, l)
        t = l.strip()
        if t.startswith("const "):
            TEMPS.add(TEMP_RE.match(l).group(1))
            out.append(Item([ind + t], "stmt"))
        else:
            for part in [x.strip() for x in t.split(";") if x.strip()]:
                out.append(Item([ind + part + ";"], "stmt"))
    return out


def parse(lines):
    """lines of one sequence (no enclosing braces) -> [Item]"""
    out = []
    i = 0
    while i < len(lines):
        raw = lines[i]
        t = raw.strip()
        if not t:
            i += 1
            continue
        if t.startswith("//"):
            out.append(Item([raw], "comment"))
            i += 1
            continue
        m = re.fullmatch(r"if \((.*)\) \{", t)
        if m:
            depth = 1   # the then-part's closing line at this depth: "}" or "} else {"
            k = i + 1
            while True:
                if k >= len(lines):
                    raise SystemExit("vu0_lazy: an if without its end")
                if depth == 1 and lines[k].strip() in ("}", "} else {"):
                    break
                depth += lines[k].count("{") - lines[k].count("}")
                k += 1
            f = Item([], "fork")
            f.cond = m.group(1)
            f.then = parse(lines[i + 1:k])
            if lines[k].strip() == "} else {":
                depth = 1
                e = k + 1
                while True:
                    if depth == 1 and lines[e].strip() == "}":
                        break
                    if depth == 1 and lines[e].strip().startswith("} else"):
                        raise SystemExit("vu0_lazy: an else-if chain (not modelled)")
                    depth += lines[e].count("{") - lines[e].count("}")
                    e += 1
                f.els = parse(lines[k + 1:e])
                i = e + 1
            else:
                f.els = []
                i = k + 1
            out.append(f)
            continue
        if t == "{" or (t.startswith("{") and t.count("{") > t.count("}")):
            j = block_end(lines, i)
            flat = flatten(lines[i:j + 1]) if t == "{" else None
            if flat is not None:
                out += flat
            else:
                out.append(Item(lines[i:j + 1], "block"))
            i = j + 1
            continue
        if t.startswith("return ") or STATE_RE.search(t) or t.startswith("(void)"):
            out.append(Item([raw], "barrier"))
            i += 1
            continue
        if DECL_RE.match(raw):
            out.append(Item([raw], "decl"))
            i += 1
            continue
        if t.count("{") != t.count("}"):
            raise SystemExit("vu0_lazy: not modelled: " + t)
        out.append(Item([raw], "stmt"))
        i += 1
    return out


def declared_names(items, acc):
    for it in items:
        if it.kind in ("decl", "barrier") and DECL_RE.match(it.lines[0]):   # (the loads at the top are barriers)
            for part in DECL_RE.match(it.lines[0]).group(1).split(","):
                n = part.split("=")[0].strip()
                if re.fullmatch(r"[A-Za-z_]\w*", n):
                    acc.add(n)
        elif it.kind == "fork":
            declared_names(it.then, acc)
            declared_names(it.els, acc)
    return acc


def ids_of(it, L):
    if it.kind == "fork":
        return set(ID_RE.findall(it.cond)) & L
    return set(ID_RE.findall("\n".join(it.lines))) & L


def defs_of(it, L):
    if it.kind == "decl":   # `T x = e;` assigns x (a declaration without one assigns nothing)
        body = DECL_RE.match(it.lines[0]).group(1)
        return {p.split("=")[0].strip() for p in body.split(",") if "=" in p} & L
    d = set(ASSIGN_RE.findall("\n".join(it.lines)))
    m = TEMP_RE.match(it.lines[0]) if it.kind == "stmt" else None
    if m:
        d.add(m.group(1))
    return d & L


def simple_def(it, L):
    """a one-line `x = e;` (or `const T x = e;`) with x a local e does not name: x (its only effect), else None"""
    if it.kind != "stmt":
        return None
    m = re.fullmatch(r"\s*(?:const (?:std::uint(?:16|32)_t|bool)\s+)?([A-Za-z_]\w*)\s*=(?!=)\s*(.*);\s*", it.lines[0])
    if not m or m.group(1) not in L or ";" in m.group(2) or m.group(1) in set(ID_RE.findall(m.group(2))):
        return None
    return m.group(1)


def uses_kills(it, L):
    x = simple_def(it, L)
    ids = ids_of(it, L)
    return (ids - {x}, {x}) if x is not None else (ids, set())


def dce(items, live, L, stats):
    """dead items first (backward liveness over the tree; a path's stores are its reads): a statement or a split
    block's line whose defs no later item on any path reads is dropped (it would only force the closure below)."""
    keep = []
    for it in reversed(items):
        if it.kind == "fork":
            lt = dce(it.then, set(live), L, stats)
            le = dce(it.els, set(live), L, stats)
            live = lt | le | ids_of(it, L)
            keep.append(it)
            continue
        if it.kind == "comment":
            keep.append(it)
            continue
        if it.kind == "barrier" and it.lines[0].strip().startswith("return "):
            live = set()
            keep.append(it)
            continue
        if it.kind in ("stmt", "block"):
            d = defs_of(it, L)
            if d and not (d & live) and not STATE_RE.search("\n".join(it.lines)):
                stats["dead"] += 1
                continue
            u, k = uses_kills(it, L)
            live = (live - k) | u
            keep.append(it)
            continue
        live |= ids_of(it, L)
        keep.append(it)
    items[:] = list(reversed(keep))
    return live


SIMPLE_RE = re.compile(r"^(\s*)(?:const (std::uint(?:16|32)_t|bool)\s+)?([A-Za-z_]\w*)\s*=(?!=)\s*(.*);\s*$")
_ver = [0]


def rename_uses(text, cur, skip=()):
    return ID_RE.sub(lambda m: m.group(0) if m.group(0) in skip else cur.get(m.group(0), m.group(0)), text)


def ssa(items, cur, L, types):
    """every simple definition `x = e;` becomes `const T x_vN = e;` (a fresh name), every read the reaching
    definition's name: the tree has no joins (each path returns), so each read has one."""
    out = []
    for it in items:
        out.append(it)
        if it.kind == "fork":
            it.cond = rename_uses(it.cond, cur)
            it.then = ssa(it.then, dict(cur), L, types)
            it.els = ssa(it.els, dict(cur), L, types)
            continue
        if it.kind == "comment":
            continue
        x = simple_def(it, L) if it.kind == "stmt" else None
        if x is not None:
            m = SIMPLE_RE.match(it.lines[0])
            expr = rename_uses(m.group(4), cur)
            _ver[0] += 1
            nm = "%s_v%d" % (x, _ver[0])
            ty = m.group(2) or types.get(x, "std::uint32_t")
            types[nm] = ty
            L.add(nm)
            cur[x] = nm
            it.lines = ["%sconst %s %s = %s;" % (m.group(1), ty, nm, expr)]
            continue
        d = defs_of(it, L)
        for v in sorted(d):
            if cur.get(v, v) != v:   # a whole item writing a renamed local: the local's own name takes its value first
                cp = Item(["    %s = %s;" % (v, cur[v])], "stmt")
                cp.n = it.n
                out.insert(len(out) - 1, cp)
                cur[v] = v
        it.lines = [rename_uses(l, cur, skip=d) for l in it.lines]
        for v in d:
            cur[v] = v
    # (the copies share their item's order number: they always go with it, and before it)
    return out


def local_types(items, types):
    for it in items:
        if it.kind in ("decl", "barrier") and DECL_RE.match(it.lines[0]):
            m = re.match(r"^\s*(?:\[\[maybe_unused\]\]\s*)?(?:const\s+)?(std::uint(?:16|32|64)_t|bool|unsigned|int)\s+(.*?);\s*$", it.lines[0])
            for part in m.group(2).split(","):
                types[part.split("=")[0].strip()] = m.group(1)
        elif it.kind == "stmt":
            m = SIMPLE_RE.match(it.lines[0])
            if m and m.group(2):
                types[m.group(3)] = m.group(2)
        elif it.kind == "fork":
            local_types(it.then, types)
            local_types(it.els, types)
    return types


def slice_of(pending, need, forced, L):
    """the pending items the locals `need` (read after them all) depend on, `forced` and their own needs included"""
    live = set(need)
    take = set()
    for it in reversed(pending):
        if it.n in forced or (defs_of(it, L) & live):
            take.add(it.n)
            u, k = uses_kills(it, L)
            live = (live - k) | u
    return take


def closed_slice(pending, need, L):
    """slice_of, closed: no item left waiting shares a local with an emitted item that came after it"""
    forced = set()
    while True:
        take = slice_of(pending, need, forced, L)
        emitted = [it for it in pending if it.n in take]
        add = set()
        for d in pending:
            if d.n in take:
                continue
            di, dd = ids_of(d, L), defs_of(d, L)
            for t in emitted:
                if t.n > d.n and ((di & defs_of(t, L)) or (dd & ids_of(t, L))):
                    add.add(d.n)
                    break
        if not add:
            return take
        forced |= add


def reindent(lines, new):
    old = lines[0][:len(lines[0]) - len(lines[0].lstrip())]
    return [new + l[len(old):] if l.startswith(old) else new + l.lstrip() for l in lines]


def specialise(items, pending, L, ind, stats):
    """emits the sequence `items` with `pending` (items waiting, in order) -> lines"""
    out = []
    pending = list(pending)

    def flush(need):
        nonlocal pending
        take = closed_slice(pending, need, L)
        for it in pending:
            if it.n in take:
                out.extend(reindent(it.lines, ind))
        pending = [it for it in pending if it.n not in take]

    for k, it in enumerate(items):
        if it.kind == "comment":
            continue
        if it.kind == "decl":
            d = defs_of(it, L)
            if d:   # an initialised declaration: what waits and shares its locals first
                flush(ids_of(it, L))
                if any((ids_of(p, L) & d) for p in pending):
                    raise SystemExit("vu0_lazy: an initialised declaration of a local a waiting item names")
            line = it.lines[0].strip()
            if not line.startswith("[[maybe_unused]]") and not d:
                line = "[[maybe_unused]] " + line
            out.append(ind + line)
            continue
        if it.kind == "barrier":
            flush(ids_of(it, L))
            d = defs_of(it, L)
            if d and any((ids_of(p, L) & d) for p in pending):
                flush(d)
            out.append(ind + it.lines[0].strip())
            if it.lines[0].strip().startswith("return "):
                stats["dropped"] += len(pending)
                return out
            continue
        if it.kind == "fork":
            flush(ids_of(it, L))
            rest = items[k + 1:]
            out.append(ind + "if (%s) {" % it.cond)
            out += specialise(it.then + rest, pending, L, ind + "    ", stats)
            out.append(ind + "} else {")
            out += specialise(it.els + rest, pending, L, ind + "    ", stats)
            out.append(ind + "}")
            stats["forks"] += 1
            return out
        pending.append(it)
    raise SystemExit("vu0_lazy: a path ends without a return")


def path_ops(items, pre=0):
    """the nf:: operations on each path of the native tree"""
    here = pre
    for k, it in enumerate(items):
        if it.kind == "fork":
            rest = items[k + 1:]
            return path_ops(it.then + rest, here) + path_ops(it.els + rest, here)
        here += sum(l.count("nf::") for l in it.lines)
    return [here]


def leaf_ops(lines):
    """the nf:: operations on each path of emitted lines"""
    stack = [0]
    saved = []
    res = []
    for l in lines:
        t = l.strip()
        if (t.startswith("if (") and t.endswith("{")) or t == "{":
            saved.append(stack[-1])
            stack.append(stack[-1])
        elif t == "} else {":
            stack[-1] = saved[-1]
        elif t == "}":   # (a block's count carries on; after a fork every path has returned)
            v = stack.pop()
            saved.pop()
            stack[-1] = v
        elif t.startswith("return "):
            res.append(stack[-1])
        else:
            stack[-1] += t.count("nf::")
    return res


def lazy_function(lines, img, e):
    """lines: the native kernel from its comment line to its closing brace -> the lazy one"""
    items = parse(lines[2:-1])
    L = declared_names(items, set()) | TEMPS
    stats = {"dropped": 0, "forks": 0, "dead": 0}
    before = path_ops(items)
    dce(items, set(), L, stats)
    types = local_types(items, {})
    items = ssa(items, {}, L, types)
    dce(items, set(), L, stats)
    body = specialise(items, [], L, "    ", stats)
    after = leaf_ops(body)
    if len(after) != len(before):
        raise SystemExit("vu0_lazy: entry %d: %d paths emitted for %d" % (e, len(after), len(before)))
    out = ["// image %s entry %d: vu0_lazy.py over native_%s_%d (path specialised: %d forks); nf:: operations per path %s "
           "(native: %s)" % (img, e, img, e, stats["forks"], " ".join(map(str, after)), " ".join(map(str, before))),
           lines[1].replace("native_%s_%d(" % (img, e), "lazy_%s_%d(" % (img, e))]
    return out + body + ["}"], before, after


def main():
    a = sys.argv[1:]
    if len(a) not in (2, 3):
        sys.exit("usage: vu0_lazy.py <vu0_native_gen.h> <vu0_lazy_gen.h> [entries]")
    src, dst = a[0], a[1]
    want = [int(x) for x in (a[2] if len(a) == 3 else "0,5").split(",")]
    text = open(src, encoding="utf-8").read().split("\n")
    parts = ["// GENERATED by tools/native/vu0_lazy.py from gen/native/vu0/vu0_native_gen.h; do not edit.",
             "// L60 WP-7(b) / GT-1 C5: the native kernels path specialised (each path computes only what it reads; the",
             "// script's header). The same operations on the same operands: the native kernels' bits. B3NM_VU0_LAZY",
             "// (src/native/vu0_unit.cpp).",
             "#ifndef B3NATIVE_VU0_LAZY_GEN_H", "#define B3NATIVE_VU0_LAZY_GEN_H", "",
             '#include "vu0_native_gen.h"', "", "namespace b3native::vu0native {", ""]
    table = []
    for e in want:
        name = "native_004787D0_%d(" % e
        start = next((i for i, l in enumerate(text) if name in l and l.startswith("[[gnu::noinline]]")), None)
        if start is None:
            sys.exit("vu0_lazy: no %s" % name)
        guard = text[start - 2]
        if not guard.startswith("#if "):
            sys.exit("vu0_lazy: %s has no #if guard" % name)
        end = start
        while text[end] != "}":
            end += 1
        fn, before, after = lazy_function(text[start - 1:end + 1], "004787D0", e)
        parts += [guard] + fn + ["#endif", ""]
        table.append((guard, '{"004787D0", %du, lazy_004787D0_%d, native_004787D0_%d}' % (e, e, e)))
        print("vu0_lazy: entry %d: nf ops per path %s -> %s" % (e, before, after))
    parts += ["struct LazyKernel {",
              "    const char* image;",
              "    unsigned entry;",
              "    unsigned (*fn)(b3asm::State&, Core&, std::uint32_t*);       // the path-specialised kernel",
              "    unsigned (*native)(b3asm::State&, Core&, std::uint32_t*);   // the one it was made from",
              "};",
              "inline constexpr LazyKernel kLazyKernels[] = {"]
    for guard, row in table:
        parts += [guard, "    " + row + ",", "#endif"]
    parts += ["    {nullptr, 0u, nullptr, nullptr}};", "", "}  // namespace b3native::vu0native", "", "#endif"]
    tmp = dst + ".tmp"
    with open(tmp, "w", newline="\n", encoding="utf-8") as f:
        f.write("\n".join(parts) + "\n")
    os.replace(tmp, dst)


if __name__ == "__main__":
    main()
