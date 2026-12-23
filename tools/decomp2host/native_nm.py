#!/usr/bin/env python3
"""decomp2host --mode native (native mode N5 + N6): the native build's generated tree, gen/native_nm, made from the
exact build's generation (gen/native) by two transforms.

  decomp2host.py --mode native [--bundle gen/native] [--out gen/native_nm] [--no-transforms] [--arena-sites FILE ...]
  (or tools/decomp2host/native_nm.py with the same arguments)

  callee has a generated guest-ABI wrapper `b3gen_ADDR` (the B3_NATIVE_ROW of some unit) runs that row's entry inline
  (native_entry<b3gen_ADDR>, with dispatch's register image, IncomingScope and frame) when, at run time, dispatch would
  run exactly that row unobserved Sites:
  - C names: `#define NAME (b3host::guest_fn<decltype(NAME), 0xADDRu>::call)` -> guest_fn_direct<..
  - generated call stubs: `b3host::call_guest<R>(0xADDRu, ...)` ->
  Callees left out (always dispatched): a mod hook's function (config/mod_hooks.txt: its rows stay routed through
  dispatch), a wrapper whose signature names a unit-local type (it cannot be declared in another unit). Sites passing
  fewer arguments than the callee reads (port8) are direct too: the callee reads the same pass-through image.
  b3host/plain_row.h.

  -- the bounce windows' remaining sources (--arena-sites: B3HOST_BOUNCE_TRACE's chains resolved to unit:line, see
  tools/decomp2host/bounce_sites.py; cumulative: gen/native_nm/arena_sites.tsv keeps every site taken so far and is
  read again by the next regeneration; when the output folder has none, config/arena_sites.tsv
  *b3_esc_x;`, decomp2host's T31 rewrite with the arena holder): with B3NM_MEM it lives in the host-local arena (a
  guest address, no window) The T31 guest-stack locals already in the
  units become arena locals through the header alone (call.h GuestLocal under B3NM_MEM).
"""
import argparse
import os
import re
import shutil
import sys

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "../.."))

# the wrapper signature types a unit can name without the callee's unit-local declarations
GLOBAL_TYPES = {
    "void", "int", "unsigned int", "unsigned", "signed int", "float", "bool", "char", "signed char", "unsigned char",
    "short", "unsigned short", "signed short", "long long", "unsigned long long", "b3host::gp<void>", "b3host::ps2_ulong",
    "b3host::ps2_long", "std::uint64_t", "std::int64_t", "std::uint32_t", "std::int32_t", "std::uint16_t",
    "std::int16_t", "std::uint8_t", "std::int8_t", "b3host::ps2f", "b3host::gaddr",
}

WRAPPER_DEF = re.compile(r"^([A-Za-z_][\w:<> ]*?)\s*\bb3gen_([0-9A-F]{8})\s*\(([^()]*)\)\s*\{", re.M)
ROW = re.compile(r"B3_NATIVE_ROW\(\s*\"[^\"]*\"\s*,\s*0x([0-9A-Fa-f]{8})u\s*,\s*\w+\s*,\s*(b3gen_[0-9A-F]{8})\s*,")
GUEST_FN_MACRO = re.compile(r"#define\s+([A-Za-z_]\w*)\s+\(b3host::guest_fn<decltype\(\1\),\s*0x([0-9A-Fa-f]{8})u>::call\)")
CALL_GUEST = re.compile(r"\bb3host::call_guest<")


def split_top(s):
    """the comma-separated items of s at bracket depth 0 (() <> [] {})"""
    out, d, cur = [], 0, []
    for k, ch in enumerate(s):
        if ch in "(<[{":
            d += 1
        elif ch in ")>]}" and not (ch == ">" and k > 0 and s[k - 1] == "-"):   # `->` is no bracket
            d -= 1
        if ch == "," and d == 0:
            out.append("".join(cur))
            cur = []
        else:
            cur.append(ch)
    if "".join(cur).strip():
        out.append("".join(cur))
    return [x.strip() for x in out]


def param_type(p):
    """a parameter declaration's type (its name dropped), or None when it cannot be read"""
    p = re.sub(r"\s+", " ", p.strip())
    m = re.match(r"^(.*?[\w>])\s+([A-Za-z_]\w*)$", p)
    t = m.group(1) if m else p
    return t.replace("const ", "").strip()


def norm_type(t):
    return re.sub(r"\s+", " ", t.replace("const ", "")).strip()


class Wrapper:
    def __init__(self, addr, ret, params, unit):
        self.addr, self.ret, self.params, self.unit = addr, ret, params, unit

    def decl(self):
        return "%s b3gen_%08X(%s);" % (self.ret, self.addr, ", ".join(self.params))

    def portable(self):
        if norm_type(self.ret) not in GLOBAL_TYPES:
            return False
        return all(norm_type(param_type(p)) in GLOBAL_TYPES for p in self.params)

    def arity(self):
        return len(self.params)


def matching(s, i, open_ch, close_ch):
    """the index after the bracket closing the one at s[i] (open_ch), with () nested inside <> and vice versa"""
    d = 0
    j = i
    while j < len(s):
        ch = s[j]
        if ch in "(<[{":
            d += 1
        elif ch in ")>]}" and not (ch == ">" and s[j - 1] == "-"):   # `->` is no bracket
            d -= 1
            if d == 0:
                return j + 1
        j += 1
    return -1


def scan_bundle(units_dir):
    """the wrappers, the rows and each unit's call sites"""
    wrappers, rows, texts = {}, {}, {}
    for fn in sorted(os.listdir(units_dir)):
        if not fn.endswith(".cpp"):
            continue
        text = open(os.path.join(units_dir, fn), encoding="utf-8", errors="surrogateescape", newline="").read()
        texts[fn] = text
        for m in WRAPPER_DEF.finditer(text):
            ret = norm_type(m.group(1))
            if ret.startswith(("static ", "inline ")):
                continue
            params = [p for p in split_top(m.group(3)) if p and p != "void"]
            wrappers[int(m.group(2), 16)] = Wrapper(int(m.group(2), 16), m.group(1).strip(), params, fn)
        for m in ROW.finditer(text):
            rows[int(m.group(1), 16)] = (m.group(2), fn)
    return wrappers, rows, texts


def guest_fn_sites(text):
    """[(name, addr, declared parameter count or None (variadic / unreadable), match)] of the unit's C-name macros"""
    out = []
    for m in GUEST_FN_MACRO.finditer(text):
        name, addr = m.group(1), int(m.group(2), 16)
        n = None
        decls = list(re.finditer(r"(?<![\w.>:])%s\s*\(([^;{}]*)\)\s*;" % re.escape(name), text[:m.start()]))
        if decls:
            ps = decls[-1].group(1).strip()
            if "..." not in ps:
                items = [p for p in split_top(ps) if p and p != "void"]
                n = len(items)
        out.append((name, addr, n, m))
    return out


def call_guest_sites(text):
    """[(start, end of `b3host::call_guest<R>(`, R, addr, argument count, end of the call)] of the unit's calls with
    a constant address"""
    out = []
    for m in CALL_GUEST.finditer(text):
        lt = m.end() - 1
        gt = matching(text, lt, "<", ">")
        if gt < 0 or gt >= len(text) or text[gt] != "(":
            continue
        r = text[lt + 1:gt - 1]
        close = matching(text, gt, "(", ")")
        if close < 0:
            continue
        args = split_top(text[gt + 1:close - 1])
        if not args:
            continue
        ma = re.fullmatch(r"0x([0-9A-Fa-f]{8})u", args[0])
        if not ma:
            continue
        out.append((m.start(), gt + 1, r, int(ma.group(1), 16), len(args) - 1, close))
    return out


def mod_hook_addrs(path):
    s = set()
    if os.path.exists(path):
        for line in open(path):
            line = line.split("#")[0].strip()
            if line:
                s.add(int(line.split()[0], 16))
    return s


def direct_targets(wrappers, rows, texts, report):
    """the callee addresses whose calls may go direct, and why the others may not"""
    hooks = mod_hook_addrs(os.path.join(ROOT, "config/mod_hooks.txt"))
    port8_units = {}
    for fn, text in texts.items():
        why = []
        if re.search(r"\bincoming\b", re.sub(r"//[^\n]*|/\*.*?\*/", "", text, flags=re.S)):
            why.append("reads the incoming image")
        for name, addr, n, _m in guest_fn_sites(text):
            w = wrappers.get(addr)
            if w is not None and n is not None and n < w.arity():
                why.append("port8 %s 0x%08X (%d < %d)" % (name, addr, n, w.arity()))
        for _s, _e, _r, addr, n, _c in call_guest_sites(text):
            w = wrappers.get(addr)
            if w is not None and n < w.arity():
                why.append("port8 call_guest 0x%08X (%d < %d)" % (addr, n, w.arity()))
        if why:
            port8_units[fn] = why
    ok, skipped = set(), {}
    for addr, (wname, unit) in rows.items():
        w = wrappers.get(addr)
        if w is None or wname != "b3gen_%08X" % addr:
            skipped[addr] = "no wrapper b3gen_%08X" % addr
        elif addr in hooks:
            skipped[addr] = "mod hook (config/mod_hooks.txt)"
        elif not w.portable():
            skipped[addr] = "unit-local type in %s" % w.decl()
        else:
            ok.add(addr)
    report.append("direct callees: %d of %d rows (%d units have port8 sites: direct too, the same image)" % (len(ok), len(rows), len(port8_units)))
    kinds = {}
    for why in skipped.values():
        k = why.split(" ")[0] if not why.startswith("unit ") else "port8/incoming unit"
        kinds[k] = kinds.get(k, 0) + 1
    report.append("left out: %s" % ", ".join("%s %d" % kv for kv in sorted(kinds.items())))
    return ok, skipped, port8_units


def direct_transform(text, ok, wrappers, stats):
    """N6 on one unit's text"""
    used = set()
    edits = []
    for name, addr, n, m in guest_fn_sites(text):
        if addr not in ok or n is None:
            continue
        edits.append((m.start(), m.end(), "#define %s (b3host::guest_fn_direct<decltype(%s), 0x%08Xu, &::b3gen_%08X>::call)"
                      % (name, name, addr, addr)))
        used.add(addr)
        stats["guest_fn"] = stats.get("guest_fn", 0) + 1
    for s, e, r, addr, n, _c in call_guest_sites(text):
        if addr not in ok:
            continue
        # `b3host::call_guest<R>(0xADDRu, ...)` -> `b3host::call_direct<R, 0xADDRu, &::b3gen_ADDR>(...)`
        call = text[e:_c - 1]
        rest = split_top(call)[1:]
        edits.append((s, _c, "b3host::call_direct<%s, 0x%08Xu, &::b3gen_%08X>(%s)" % (r, addr, addr, ", ".join(rest))))
        used.add(addr)
        stats["call_guest"] = stats.get("call_guest", 0) + 1
    if not edits:
        return text, used
    edits.sort()
    out, at = [], 0
    for a, b, t in edits:
        if a < at:
            continue   # nested in an earlier edit (never expected)
        out.append(text[at:a])
        out.append(t)
        at = b
    out.append(text[at:])
    text = "".join(out)
    # the wrappers' declarations (global scope) and the direct-call header, after the prelude
    inc = re.search(r'^#include "b3gen/prelude.h"[^\n]*\n', text, re.M)
    if not inc:
        raise SystemExit("native_nm: a unit without b3gen/prelude.h")
    head = ('#include "b3host/plain_row.h"   // decomp2host --mode native (N6): call_direct / guest_fn_direct\n'
            "// decomp2host --mode native (N6): the direct callees' guest-ABI wrappers (defined in their own units)\n" +
            "".join(wrappers[a].decl() + "\n" for a in sorted(used)))
    return text[:inc.end()] + head + text[inc.end():], used


def main(argv):
    ap = argparse.ArgumentParser(prog="decomp2host.py --mode native")
    ap.add_argument("--mode", choices=["native"], required=True)
    ap.add_argument("--bundle", default=os.path.join(ROOT, "gen/native"))
    ap.add_argument("--out", default=os.path.join(ROOT, "gen/native_nm"))
    ap.add_argument("--no-transforms", action="store_true")
    ap.add_argument("--no-direct", action="store_true")
    ap.add_argument("--arena-sites", nargs="*", default=[], help="bounce_sites.py TSVs (added to the kept sites)")
    ap.add_argument("--fresh-sites", action="store_true", help="forget the kept gen/native_nm/arena_sites.tsv")
    ap.add_argument("--report", default="")
    ap.add_argument("--bundle-label", default="", help="the bundle's name in NATIVE_NM.txt (default: its path from the "
                    "repo root; release M3: regen.py generates outside the repo and passes gen/native)")
    a = ap.parse_args(argv)
    units_in = os.path.join(a.bundle, "units")
    # the sites of earlier regenerations (cumulative), read before the output folder is replaced
    kept_sites = None
    kp = os.path.join(a.out, "arena_sites.tsv")
    if not os.path.exists(kp):
        kp = os.path.join(ROOT, "config", "arena_sites.tsv")   # the committed sites (release: regen.py copies them in)
    if os.path.exists(kp) and not a.fresh_sites and not a.no_transforms:
        kept_sites = os.path.normpath(a.out) + ".arena_sites.kept"   # beside the folder (it is replaced)
        shutil.copyfile(kp, kept_sites)
    new = a.out   # written in place (a staged folder could not be renamed over on Windows while a scanner held it)
    shutil.rmtree(new + ".new", ignore_errors=True)
    shutil.rmtree(new, ignore_errors=True)
    os.makedirs(os.path.join(new, "units"))
    shutil.copytree(os.path.join(a.bundle, "include"), os.path.join(new, "include"))
    for f in ("manifest.tsv", "failed.tsv", "units.txt", "SNAPSHOT"):
        if os.path.exists(os.path.join(a.bundle, f)):
            shutil.copyfile(os.path.join(a.bundle, f), os.path.join(new, f))
    wrappers, rows, texts = scan_bundle(units_in)
    report = ["decomp2host --mode native from %s: %d units, %d wrappers, %d rows" % (a.bundle_label or os.path.relpath(a.bundle, ROOT).replace(os.sep, "/"), len(texts), len(wrappers), len(rows))]
    ok = set()
    if not a.no_transforms and not a.no_direct:
        ok, skipped, _p8 = direct_targets(wrappers, rows, texts, report)
    arena = {}
    if not a.no_transforms:
        import native_nm_arena   # noqa: E402 (the N5 rule)
        arena = native_nm_arena.merge_sites(([kept_sites] if kept_sites else []) + list(a.arena_sites))
    stats = {}
    changed = 0
    for fn, text in texts.items():
        out = text
        if not a.no_transforms:
            if fn in arena:
                import native_nm_arena   # noqa: E402
                out = native_nm_arena.arena_transform(out, arena[fn], stats)
            if ok:
                out, _used = direct_transform(out, ok, wrappers, stats)
        if out != text:
            changed += 1
        open(os.path.join(new, "units", fn), "w", encoding="utf-8", errors="surrogateescape", newline="").write(out)
    report.append("units changed: %d; sites: %s" % (changed, ", ".join("%s %d" % kv for kv in sorted(stats.items()))))
    if not a.no_transforms:
        native_nm_arena.write_sites(os.path.join(a.out, "arena_sites.tsv"), arena)
        if kept_sites:
            os.remove(kept_sites)
        open(os.path.join(a.out, "NATIVE_NM.txt"), "w", newline="\n").write(
            "# decomp2host --mode native (tools/decomp2host/native_nm.py): gen/native_nm from gen/native\n" +
            "\n".join(report) + "\n")
    for line in report:
        print(line)
    if a.report:
        with open(a.report, "w", newline="\n") as f:
            for addr in sorted(skipped if ok else {}):
                f.write("0x%08X %s\n" % (addr, skipped[addr]))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
