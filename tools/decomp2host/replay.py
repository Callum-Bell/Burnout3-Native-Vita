"""decomp2host's check compiles, recorded and replayed (source release M3).

  DECOMP2HOST_REPLAY=<file>   every answer comes from <file> (release/replay/check_compiles.jsonl.gz)
  DECOMP2HOST_RECORD=<file>   the answers of this run are written to <file> at exit (the same format).
"""
import gzip
import hashlib
import json
import os
import re
import sys
import threading

REPLAY = os.environ.get("DECOMP2HOST_REPLAY") or ""
RECORD = os.environ.get("DECOMP2HOST_RECORD") or ""
ACTIVE = bool(REPLAY or RECORD)
TRACE = os.environ.get("DECOMP2HOST_REPLAY_TRACE") or ""

_lock = threading.Lock()
_base = {}      # key -> record (from REPLAY)
_used = {}      # key -> record (this run's answers, for RECORD)
_obj_key = {}   # object path -> key of the compile that produced it
_port_root = [""]

# source excerpt lines of GCC's diagnostics (`  12 | x = y;`, ` | ^~~`): code text, never read by decomp2host
_EXCERPT = re.compile(r"^\s*(?:\d+\s*)?\|")


def _load(path):
    out = {}
    opener = gzip.open if path.endswith(".gz") else open
    with opener(path, "rt", encoding="utf-8", newline="\n") as f:
        for line in f:
            line = line.strip()
            if line:
                r = json.loads(line)
                out[r["k"]] = r
    return out


def init(port_root):
    _port_root[0] = port_root
    if REPLAY:
        _base.update(_load(REPLAY))
    if RECORD:
        import atexit
        atexit.register(save)


def save():
    if not RECORD:
        return
    with _lock:
        recs = [_used[k] for k in sorted(_used)]
    data = "".join(json.dumps(r, sort_keys=True, ensure_ascii=False, separators=(",", ":")) + "\n" for r in recs)
    raw = data.encode("utf-8")
    tmp = RECORD + ".tmp"
    if RECORD.endswith(".gz"):
        # deterministic: no name, mtime 0
        with open(tmp, "wb") as f:
            with gzip.GzipFile(filename="", mode="wb", fileobj=f, mtime=0, compresslevel=9) as g:
                g.write(raw)
    else:
        with open(tmp, "wb") as f:
            f.write(raw)
    os.replace(tmp, RECORD)
    sys.stderr.write("decomp2host replay: %d check compiles recorded -> %s\n" % (len(recs), RECORD))


def key_for(path, extra=()):
    h = hashlib.sha256(open(path, "rb").read()).hexdigest()
    return h + ("|" + " ".join(extra) if extra else "")


def _variants(p):
    p = os.path.normpath(p)
    out = {p, p.replace("\\", "/"), p.replace("/", "\\")}
    return sorted(out, key=len, reverse=True)


def normalise_err(err, out_dir):
    """the diagnostics as stored: LF, no excerpt lines, paths as @OUT@ / @PORT@, GCC's UTF-8 quotes"""
    err = err.replace("\r\n", "\n")
    lines = [l for l in err.split("\n") if l.strip() and not _EXCERPT.match(l)]
    err = "\n".join(lines) + ("\n" if lines else "")
    for v in _variants(out_dir):
        err = err.replace(v, "@OUT@")
    for v in _variants(_port_root[0]):
        err = err.replace(v, "@PORT@")
    err = err.replace("@OUT@\\", "@OUT@/").replace("@PORT@\\", "@PORT@/")
    err = re.sub(r"(@(?:OUT|PORT)@/[^:\n]*)", lambda m: m.group(1).replace("\\", "/"), err)
    if "‘" not in err and os.environ.get("DECOMP2HOST_RECORD_QUOTES", "1") == "1":
        # a GCC without a UTF-8 locale (the Windows builds) quotes with ASCII apostrophes; decomp2host's patterns read
        # GCC's UTF-8 quotes
        err = re.sub(r"'([^'\n]*)'", "‘\\1’", err)
    return tidy_err(err)


# the include chain above a diagnostic (`In file included from X:12,` / ` from Y:3:`): no rule reads it
_INCLUDE_CHAIN = re.compile(r"^(?:In file included from |\s+from )")
# a header of the compiler's own (its install path): @SYS@/<path from its include/ folder>
_SYS_PATH = re.compile(r"(?m)^(?:[A-Za-z]:)?[/\\](?:[^:\n]*[/\\])?include[/\\]")


def tidy_err(err):
    lines = [l for l in err.split("\n") if l.strip() and not _INCLUDE_CHAIN.match(l)]
    return _SYS_PATH.sub("@SYS@/", "\n".join(lines) + ("\n" if lines else ""))


def _expand_err(err, out_dir):
    return err.replace("@OUT@", out_dir.replace("\\", "/")).replace("@PORT@", _port_root[0].replace("\\", "/"))


class Result:
    def __init__(self, returncode, stderr):
        self.returncode, self.stderr, self.stdout = returncode, stderr, ""


def _miss(what, path, key):
    sys.stderr.write("decomp2host replay: no recorded %s for %s (key %s): the replay file does not match this "
                     "generation (decomp pin, generator or config changed)\n" % (what, os.path.basename(path), key))
    sys.stderr.flush()
    os._exit(3)


def compile(path, extra, live, live_syms):
    """host_compile's answer: live() -> (obj, CompletedProcess) when compiling for real; live_syms(obj) ->
    (undefined, defined) of a successful live compile"""
    obj = path + ".o"
    key = key_for(path, extra)
    out_dir = os.path.dirname(os.path.dirname(os.path.abspath(path)))
    with _lock:
        rec = _used.get(key) or _base.get(key)
    if rec is None:
        if not RECORD:
            _miss("check compile", path, key)
        obj, r = live()
        rec = {"k": key, "rc": 1 if r.returncode else 0, "err": normalise_err(r.stderr or "", out_dir)}
        if not r.returncode:
            und, dfn = live_syms(obj)
            rec["und"] = [list(x) for x in normalise_undefined(und)]
            rec["dfn"] = sorted(dfn)
    with _lock:
        _used[key] = rec
        _obj_key[os.path.normpath(obj)] = key
        if TRACE:   # DECOMP2HOST_REPLAY_TRACE=<file>: which unit asked for which record (for re-recording)
            with open(TRACE, "a", encoding="utf-8", newline="\n") as f:
                f.write("%s\t%s\n" % (os.path.basename(path), key))
            keep = TRACE + ".texts"   # and the text each record was made from (owner-side analysis only)
            os.makedirs(keep, exist_ok=True)
            kp = os.path.join(keep, key.split("|")[0] + ".cpp")
            if not os.path.exists(kp):
                with open(path, "rb") as s_, open(kp, "wb") as d_:
                    d_.write(s_.read())
    return obj, Result(rec["rc"], _expand_err(rec["err"], out_dir))


def symbols(kind, obj):
    """undefined_symbols ("und") / defined_symbols ("dfn") of the object the last compile of its unit produced"""
    with _lock:
        key = _obj_key.get(os.path.normpath(obj))
        rec = _used.get(key) if key else None
    if rec is None or kind not in rec:
        _miss(kind + " symbols", obj, key)
    v = rec[kind]
    return [tuple(x) for x in v] if kind == "und" else set(v)


# Symbols a non-x86-64 check compiler adds that the reference compile does not have: the ARM EABI runtime and newlib's
# thread-local emulation (VitaSDK's g++ as the recording compiler)
_FOREIGN_RUNTIME = re.compile(r"^(?:__aeabi_\w+|__gnu_\w+|__emutls_\w+|getenv)$")


def normalise_undefined(und):
    if os.environ.get("DECOMP2HOST_RECORD_FOREIGN", "") != "1":
        return und
    return [(s, d) for s, d in und if not _FOREIGN_RUNTIME.match(s)]
