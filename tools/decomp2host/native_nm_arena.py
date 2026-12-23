#!/usr/bin/env python3
"""decomp2host --mode native, N5's ArenaLocal rule (native_nm.py runs it): the host locals that still reach guest
code through a ptr_arg bounce window become arena locals.
"""
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import decomp2host as d2h  # noqa: E402

_KEEP = "b3host::GxestLocal"   # the unit's existing T31 holders (the same length: escape_fix's offsets)
TAG_T31 = "decomp2host T31: escapes into guest memory"
TAG_ARENA = "decomp2host --mode native (N5): an arena local (its address reaches guest code)"


def load_sites(path):
    """{unit: [(line, text, stub line, stub text, opens)]} from bounce_sites.py's TSV"""
    sites = {}
    for ln in open(path, encoding="utf-8", errors="surrogateescape"):
        if ln.startswith("#") or not ln.strip():
            continue
        f = ln.rstrip("\n").split("\t")
        if len(f) < 8:
            continue
        sites.setdefault(f[2], []).append((int(f[3]), f[4], 0 if f[6] == "-" else int(f[6]), f[7], int(f[0])))
    return sites


def merge_sites(paths):
    """load_sites over several files (the kept sites first), one entry per (unit, line text, stub text): the opens
    added, the latest file's line numbers (gen/native's: bounce_sites.py maps gen/native_nm lines back)"""
    merged = {}
    for p in paths:
        for unit, lst in load_sites(p).items():
            for line, text, sl, stext, opens in lst:
                k = (unit, text, stext)
                if k in merged:
                    o = merged[k]
                    merged[k] = (line, text, sl, stext, o[4] + opens)
                else:
                    merged[k] = (line, text, sl, stext, opens)
    out = {}
    for (unit, _t, _s), v in sorted(merged.items()):
        out.setdefault(unit, []).append(v)
    return out


def write_sites(path, sites):
    """the merged sites in bounce_sites.py's format (where: gen/native), most opens first"""
    rows = sorted(((v[4], unit, v) for unit, lst in sites.items() for v in lst), key=lambda r: (-r[0], r[1], r[2][0]))
    with open(path, "w", encoding="utf-8", errors="surrogateescape", newline="\n") as f:
        f.write("# decomp2host --mode native: the arena sites taken so far (bounce_sites.py rows; opens summed over the runs)\n")
        for opens, unit, (line, text, sl, stext, _o) in rows:
            f.write("\t".join([str(opens), "0", unit, str(line), text, "gen/native", str(sl) if sl else "-", stext]) + "\n")


def find_line(text, line, want):
    """the offset of the line whose stripped text is `want`: at `line`, else the nearest such line"""
    lines = text.split("\n")
    offs, o = [], 0
    for x in lines:
        offs.append(o)
        o += len(x) + 1
    cands = [k for k, x in enumerate(lines) if x.strip() == want.strip()]
    if not cands:
        return None
    k = min(cands, key=lambda c: abs(c - (line - 1)))
    return offs[k], offs[k] + len(lines[k])


def by_value_params(head):
    """{name: type} of the function's by-value parameters"""
    out = {}
    pm = re.search(r"\((.*)\)\s*(?:const)?\s*$", re.sub(r"\s+", " ", head))
    for p in d2h.split_top(pm.group(1) if pm else ""):
        if "*" in p or "&" in p or not p.strip():
            continue
        mm = re.match(r"^(?:const\s+)?([\w:<> ]+?)\s+([A-Za-z_]\w*)\s*(\[[^\]]*\])?$", p.strip())
        if mm:
            out[mm.group(2)] = mm.group(1).strip()
    return out


def candidates(line_text, stub_text):
    """{name: how} of the identifiers the statement hands to a call: 'this' (the stub's method called on it), 'addr'
    (`&x`, `&x[i]`, `&x.f`)"""
    names = {}
    if stub_text:
        mm = re.search(r"::(~?\w+)\s*\(", stub_text.split("->")[0])
        if mm:
            for x in re.finditer(r"\b([A-Za-z_]\w*)\s*\.\s*%s\s*\(" % re.escape(mm.group(1)), line_text):
                names[x.group(1)] = "this"
    for x in re.finditer(r"&\s*\(?\s*([A-Za-z_]\w*)\b(?!\s*(?:->|::|\())", line_text):
        names.setdefault(x.group(1), "addr")
    for x in re.finditer(r"(?<=[(,])\s*([A-Za-z_]\w*)\s*(?=[,)])", line_text):
        names.setdefault(x.group(1), "bare")
    for k in list(names):
        if k in d2h.ESCAPE_NOT_TYPES or k in ("this", "nullptr", "true", "false", "NULL"):
            del names[k]
    return names


def scalar(t):
    t = re.sub(r"\b(?:const|volatile|struct|unsigned|signed)\s+", "", t).strip()
    return (t in d2h.ESCAPE_SCALARS or t in d2h.INT_TYPES or t in d2h.UNIT_INT_TYPES or
            bool(re.match(r"^(?:E|UnkEnum_)\w+$", t)) or t.startswith("b3host::gp<") or t.startswith("b3host::ps2_"))


def arena_transform(text, sites, stats):
    """N5 on one unit's text (the gen/native text: before N6's edits)"""
    m = d2h.mask(text)
    funcs = d2h.top_level_functions(text)
    items = []
    for line, ltext, _sl, stext, opens in sites:
        at = find_line(text, line, ltext)
        if at is None:
            stats["arena: line not found"] = stats.get("arena: line not found", 0) + opens
            continue
        f = next((f for f in funcs if f[1] <= at[0] < f[2]), None)
        if f is None:
            stats["arena: not in a function"] = stats.get("arena: not in a function", 0) + opens
            continue
        body = m[f[1]:f[2] + 1]
        use = at[0] - f[1]
        params = by_value_params(f[4])
        found = False
        # the statement from that line on (a call's arguments may continue on the next lines): to its `;` or `{` at
        # bracket depth 0, at most 8 lines
        k, dep, nl = at[0], 0, 0
        while k < len(m) and nl < 8:
            c = m[k]
            if c in "([":
                dep += 1
            elif c in ")]":
                dep -= 1
            elif c in ";{" and dep <= 0:
                break
            elif c == "\n":
                nl += 1
            k += 1
        for nm, how in sorted(candidates(m[at[0]:max(k, at[1])], stext).items()):
            dp = d2h.decl_in_scope(body, nm, use)
            if dp is None and nm not in params:
                continue
            if dp is not None:
                # a value declaration (ESCAPE_DECL has only whitespace between type and name) that T31 has not taken
                decl = body[dp:body.find(";", dp) + 1]
                if "GuestLocal" in decl or "ArenaLocal" in decl:
                    continue
                dm = d2h.ESCAPE_DECL.match(body, dp)
                if how == "bare" and dm and not dm.group(3) and scalar(dm.group(1)):
                    continue   # a scalar passed by value
            elif how == "bare" and scalar(params[nm]):
                continue
            items.append((nm, (f[1], f[2]), "param" if dp is None else f[1] + dp))
            found = True
        stats["arena: sites rewritten" if found else "arena: sites left (temporary / no local)"] = \
            stats.get("arena: sites rewritten" if found else "arena: sites left (temporary / no local)", 0) + opens
    if not items:
        return text
    kept = text.replace("b3host::GuestLocal", _KEEP)
    out = d2h.escape_fix(kept, sorted(set(items), key=lambda x: (x[1], str(x[2]), x[0])))
    if out == kept:
        return text
    out = out.replace("b3host::GuestLocal", "b3host::ArenaLocal").replace(_KEEP, "b3host::GuestLocal")
    n_new = out.count("b3host::ArenaLocal")
    out = out.replace(TAG_T31 + "; a sprintf target", TAG_ARENA + "; a sprintf target")
    # the T31 tags of the new holders only: the line of each ArenaLocal declaration
    out = "\n".join(x.replace(TAG_T31, TAG_ARENA).replace("a parameter escaping into guest memory", "a parameter: " + TAG_ARENA)
                    if "b3host::ArenaLocal" in x else x for x in out.split("\n"))
    stats["arena: locals"] = stats.get("arena: locals", 0) + n_new
    return out
