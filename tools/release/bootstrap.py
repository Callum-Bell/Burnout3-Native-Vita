"""Build the PS Vita VPK from your own Burnout 3 disc image (Python 3.10+, stdlib only).

    python -I tools/release/bootstrap.py <your NTSC-U disc .iso> [options]
    python -I tools/release/bootstrap.py --list

  1. iso        read the disc image (pure-Python ISO9660, no mounting)
  2. toolchain  fetch VitaSDK, CMake, Ninja and zlib as pinned in tools/release/toolchain.json
  3. decomp     fetch the decomp at the pinned commit (codeload zip), check the zip's sha256 or, failing that,
                the tree hash of its files
  4. portlibs   copy the public source tree into <root>/src, fetch the companion repo Burnout3-Vita-Portlibs (the
                tag in toolchain.json, from the account in its "github_user"), check its tree hash and overlay it
  5. regen      regenerate gen/native and gen/native_nm with tools/release/regen.py
  6. build      configure with the CMake preset vita-release and build the eboot
  7. package    param.sfo and the VPK (vita-mksfoex, vita-pack-vpk; title ID and APP_VER from toolchain.json)
"""

import argparse
import datetime
import hashlib
import http.client
import json
import os
import re
import shutil
import stat
import struct
import subprocess
import sys
import tarfile
import time
import urllib.error
import urllib.request
import zipfile

if sys.version_info < (3, 10):
    sys.exit("bootstrap.py needs Python 3.10 or newer (this is %d.%d)" % sys.version_info[:2])

HERE = os.path.dirname(os.path.abspath(__file__))
# nothing is written into the source folder: no __pycache__ beside the modules imported from it (python -I ignores
# PYTHONDONTWRITEBYTECODE)
sys.dont_write_bytecode = True
# python -I does not put the script's folder on sys.path; this folder is ours.
if HERE not in sys.path:
    sys.path.insert(0, HERE)

import iso9660  # noqa: E402

REPO = os.path.normpath(os.path.join(HERE, "..", ".."))
MANIFEST = os.path.join(HERE, "toolchain.json")
STEPS = ("iso", "toolchain", "decomp", "portlibs", "regen", "build", "package")

ELF_NAME = "SLUS_210.50"
# sha256 of the retail NTSC-U SLUS_210.50 (the full value; docs elsewhere abbreviate it as e118dba9...)
RETAIL_ELF_SHA256 = "e118dba952bf9fde6a04ee284bb1f06fa0bb49c9e04bbe762af1039dcc443c66"
FREE_SPACE_GB = 3   # a finished root holds about 1.7 GB (toolchain 0.7, src + build 0.8, decomp 0.14); peaks add ~0.3
# what each step still needs on the root's drive (GB, its peak incl. archives / old copies being replaced); preflight()
# stops when the steps about to run need more than is free (plus FREE_SPACE_MARGIN_GB), unless --force
STEP_SPACE_GB = {"iso": 0.05, "toolchain": 0.9, "decomp": 0.35, "portlibs": 0.25, "regen": 0.35, "build": 0.75,
                 "package": 0.1}
FREE_SPACE_MARGIN_GB = 0.5
# downloads: a pinned size is a hard cap (a longer body is refused as it arrives); unpinned ones get these caps
DOWNLOAD_CAP_BYTES = 1 << 30            # 1 GiB: no pinned archive is bigger than 0.12 GB
DOWNLOAD_DEADLINE_S = 3 * 3600          # one download (all attempts) never runs longer
UNCHECKED_CAP_MIN_BYTES = 128 << 20     # the decomp fallback zip: 4 x its pinned size, at least this
UNCHECKED_DEADLINE_S = 30 * 60
PRESET = "vita-release"
# the version stamp used when toolchain.json does not pin the official one (such an eboot is never "official")
UNOFFICIAL_VERSION = "0.0.0-unofficial"
UNOFFICIAL_DATE = "2000-01-01"
# names a local decomp checkout may hold that the published tree does not (never part of the tree hash)
DECOMP_LOCAL_EXTRA = {".git", "orig", "SNAPSHOT", "SNAPSHOT_REV", ".complete"}
# what the source copy never takes from the source folder (besides what public_manifest.txt denies)
SKIP_DIRS = {".git", "__pycache__"}
BELOW_NORMAL_PRIORITY_CLASS = 0x00004000

_SERIAL_RE = re.compile(r"^(S[CL][A-Z]{2})_(\d{3})\.(\d{2})$")
_REGIONS = {
    "SLUS": "NTSC-U", "SCUS": "NTSC-U",
    "SLES": "PAL", "SCES": "PAL", "SCED": "PAL",
    "SLPM": "NTSC-J", "SLPS": "NTSC-J", "SCPS": "NTSC-J", "SCAJ": "NTSC-J",
    "SLKA": "NTSC-K", "SCKA": "NTSC-K",
}


class StepFailed(Exception):
    """A step cannot continue; the message is shown to the user as-is."""


class HashMismatch(StepFailed):
    """A download arrived whole but its sha256 is not the pinned one."""


# --------------------------------------------------------------------------
# small helpers

def sha256_file(path):
    h = hashlib.sha256()
    with open(_lp(path), "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def sha256_bytes(b):
    return hashlib.sha256(b).hexdigest()


def _is_sha256(v):
    return isinstance(v, str) and re.fullmatch(r"[0-9a-f]{64}", v) is not None


def _lp(path):
    """The path as Windows' long-path form (\\\\?\\C:\\...), so deep archive members never hit MAX_PATH."""
    if os.name != "nt":
        return path
    p = os.path.abspath(path)
    if p.startswith("\\\\"):
        return p
    return "\\\\?\\" + p


def fwd(path):
    return os.path.abspath(path).replace("\\", "/")


def _retry_locked(fn, *args):
    """fn(*args), retried for about 15 s while Windows refuses it with 'access denied' / 'in use': Windows Defender
    and the search indexer open freshly written files (thousands of them after an unpack) for a moment."""
    for attempt in range(30):
        try:
            return fn(*args)
        except PermissionError:
            if os.name != "nt" or attempt == 29:
                raise
            time.sleep(0.5)


def rmtree(path):
    if os.path.lexists(path):
        _retry_locked(shutil.rmtree, _lp(path))


def replace_dir(src, dst):
    """os.replace for a freshly written folder (retried while an antivirus scan holds a file in it)."""
    _retry_locked(os.replace, src, dst)


def tree_hash_lines(items):
    """b3vb-tree-v1 over [(relpath, sha256hex)]: sha256 of '<sha>  <rel>\\n' lines sorted by the path's UTF-8 bytes."""
    h = hashlib.sha256()
    n = 0
    for rel, digest in sorted(items, key=lambda x: x[0].encode("utf-8")):
        h.update(("%s  %s\n" % (digest, rel)).encode("utf-8"))
        n += 1
    return h.hexdigest(), n


def tree_hash_dir(root, skip_top=()):
    """b3vb-tree-v1 of a folder (symlinks refused); top-level names in skip_top are left out."""
    items = []
    for dirpath, dirnames, filenames in os.walk(root):
        rel_dir = os.path.relpath(dirpath, root).replace(os.sep, "/")
        if rel_dir == ".":
            dirnames[:] = [d for d in dirnames if d not in skip_top]
            filenames = [f for f in filenames if f not in skip_top]
        dirnames.sort()
        for d in dirnames:
            if os.path.islink(os.path.join(dirpath, d)):
                raise StepFailed("%s: link %s refused" % (root, d))
        for fn in filenames:
            p = os.path.join(dirpath, fn)
            rel = fn if rel_dir == "." else rel_dir + "/" + fn
            if os.path.islink(p) or not os.path.isfile(p):
                raise StepFailed("%s: %s is not a regular file (links are refused)" % (root, rel))
            items.append((rel, sha256_file(p)))
    return tree_hash_lines(items)


# --------------------------------------------------------------------------
# safe archive extraction

def safe_member(name):
    """The member's path as a list of parts, or None when it is unsafe (absolute, drive, '..', empty)."""
    n = name.replace("\\", "/")
    if not n or n.startswith("/") or "\0" in n or re.match(r"^[A-Za-z]:", n):
        return None
    parts = [p for p in n.split("/") if p not in ("", ".")]
    if not parts or any(p == ".." for p in parts):
        return None
    if any(":" in p for p in parts):   # NTFS alternate streams / drive-relative names
        return None
    return parts


def _tar_stream(archive):
    """(tarfile, member) in archive order, read as a stream: a compressed tar is decompressed once per pass."""
    try:
        tf = tarfile.open(archive, "r|*")
    except tarfile.TarError as e:
        raise StepFailed("%s: not a zip or tar archive (%s)" % (os.path.basename(archive), e))
    try:
        for m in tf:
            yield tf, m
    except tarfile.TarError as e:
        raise StepFailed("%s: damaged archive (%s)" % (os.path.basename(archive), e))
    finally:
        tf.close()


def _tar_kind(m):
    if m.issym() or m.islnk():
        return "link"
    if m.isdir():
        return "dir"
    if m.isfile():
        return "file"
    return "special"


def _zip_kind(info):
    if stat.S_ISLNK((info.external_attr >> 16) & 0xFFFF):
        return "link"
    return "dir" if info.is_dir() else "file"


def plan_members(entries, label, strip_top=False):
    """[(name, kind)] -> [parts | None (skipped)], refusing links, special files, unsafe names and case-blind
    clashes. strip_top: one top folder, dropped."""
    plan = []
    for name, kind in entries:
        if kind == "link":
            raise StepFailed("%s: link member %s refused" % (label, name))
        if kind == "special":
            raise StepFailed("%s: special member %s refused" % (label, name))
        parts = safe_member(name)
        if parts is None:
            raise StepFailed("%s: unsafe member name %r refused" % (label, name))
        plan.append((parts, kind))
    if strip_top:
        tops = {p[0] for p, _ in plan}
        if len(tops) != 1 or any(len(p) == 1 and k == "file" for p, k in plan):
            raise StepFailed("%s: expected one top folder, found %s" % (label, sorted(tops)[:5]))
        plan = [(p[1:] or None, k) for p, k in plan]
    seen = set()
    for p, k in plan:
        if p and k == "file":
            key = "/".join(p).lower()
            if key in seen:
                raise StepFailed("%s: two members map to %s" % (label, "/".join(p)))
            seen.add(key)
    return plan


def extract_archive(archive, dest, strip_top=False):
    """Unpack a .zip / .tar.* into dest (must not exist). Every member is checked before anything is written (links,
    devices, absolute paths, '..', drive letters are refused)."""
    label = os.path.basename(archive)
    if os.path.lexists(dest):
        raise StepFailed("internal: %s exists" % dest)
    is_zip = zipfile.is_zipfile(archive)
    if is_zip:
        zf = zipfile.ZipFile(archive)
        infos = zf.infolist()
        plan = plan_members([(i.filename, _zip_kind(i)) for i in infos], label, strip_top)
        members = zip(((None, i) for i in infos), plan)
    else:
        plan = plan_members([(m.name, _tar_kind(m)) for _, m in _tar_stream(archive)], label, strip_top)
        members = zip(_tar_stream(archive), plan)
    os.makedirs(_lp(dest))
    written = []
    try:
        for (tf, handle), (parts, kind) in members:
            if not parts:
                continue
            target = os.path.join(dest, *parts)
            if kind == "dir":
                os.makedirs(_lp(target), exist_ok=True)
                continue
            os.makedirs(_lp(os.path.dirname(target)), exist_ok=True)
            h = hashlib.sha256()
            src = zf.open(handle) if is_zip else tf.extractfile(handle)
            with src, open(_lp(target), "wb") as out:
                for chunk in iter(lambda: src.read(1 << 20), b""):
                    h.update(chunk)
                    out.write(chunk)
            if not is_zip and os.name != "nt" and handle.mode & 0o111:
                os.chmod(target, 0o755)
            written.append(("/".join(parts), h.hexdigest()))
    finally:
        if is_zip:
            zf.close()
    return written


# --------------------------------------------------------------------------
# context: paths, logging, stamps

class Ctx:
    def __init__(self, root, iso_path, opts=None, pins_path=MANIFEST, source=REPO):
        self.root = os.path.abspath(root)
        self.work = self.root   # older name
        self.iso = os.path.abspath(iso_path) if iso_path else None
        self.opts = opts or argparse.Namespace()
        self.source = os.path.abspath(source)
        os.makedirs(os.path.join(self.root, "stamps"), exist_ok=True)
        os.makedirs(os.path.join(self.root, "logs"), exist_ok=True)
        self.log_path = os.path.join(self.root, "bootstrap.log")
        self._log = open(self.log_path, "a", encoding="utf-8", newline="")
        with open(pins_path, encoding="utf-8") as f:
            self.pins = json.load(f)
        self.warnings = []

    def opt(self, name, default=None):
        return getattr(self.opts, name, default) or default

    def log(self, msg):
        line = "%s %s" % (datetime.datetime.now().strftime("%Y-%m-%d %H:%M:%S"), msg)
        print(msg, flush=True)
        self._log.write(line + "\n")
        self._log.flush()

    def warn(self, msg):
        self.warnings.append(msg)
        self.log("WARNING: " + msg)

    def close(self):
        self._log.close()

    def path(self, *parts):
        return os.path.join(self.root, *parts)

    @property
    def src(self):
        return self.path("src")

    @property
    def build_dir(self):
        return os.path.join(self.src, "build", PRESET)

    def stamp_path(self, step):
        return self.path("stamps", step + ".done")

    def stamp(self, step):
        p = self.stamp_path(step)
        if not os.path.isfile(p):
            return None
        try:
            with open(p, encoding="utf-8") as f:
                return json.load(f)
        except (OSError, ValueError):
            return None

    def write_stamp(self, step, data):
        data = dict(data, step=step, finished=datetime.datetime.now().isoformat(timespec="seconds"))
        tmp = self.stamp_path(step) + ".part"
        with open(tmp, "w", encoding="utf-8", newline="") as f:
            json.dump(data, f, indent=1, sort_keys=True)
        os.replace(tmp, self.stamp_path(step))

    def clear_stamp(self, step):
        try:
            os.remove(self.stamp_path(step))
        except FileNotFoundError:
            pass


def run_tool(ctx, cmd, logname, cwd=None, env=None):
    """Run a tool at below-normal priority, stdin closed, its output shown and appended to <root>/logs/<logname>.
    Returns the exit code."""
    kw = {}
    if os.name == "nt":
        kw["creationflags"] = BELOW_NORMAL_PRIORITY_CLASS
    else:
        kw["preexec_fn"] = lambda: os.nice(10)
    ctx.log("  run: " + " ".join('"%s"' % c if " " in c else c for c in cmd))
    with open(ctx.path("logs", logname), "ab") as lf:
        lf.write(("\n=== %s %s\n" % (datetime.datetime.now().isoformat(timespec="seconds"), cmd)).encode("utf-8"))
        try:
            p = subprocess.Popen(cmd, cwd=cwd, env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                 stderr=subprocess.STDOUT, **kw)
        except OSError as e:
            raise StepFailed("cannot start %s: %s" % (cmd[0], e))
        try:
            for line in iter(p.stdout.readline, b""):
                lf.write(line)
                lf.flush()
                sys.stdout.write(line.decode("utf-8", "replace"))
                sys.stdout.flush()
        finally:
            p.stdout.close()
            rc = p.wait()
    return rc


# --------------------------------------------------------------------------
# step 1: disc image -> SLUS_210.50

def detect_serials(iso):
    """Serial-named executables in the disc's root, e.g. [('SLES', 'SLES_528.68')]."""
    found = []
    for e in iso.list_dir():
        m = _SERIAL_RE.match(e.name.upper())
        if m and not e.is_dir:
            found.append((m.group(1), e.name))
    return found


def elf_path(ctx):
    return ctx.path("elf", ELF_NAME)


def cue_data_file(cue):
    """The image file a .cue sheet names (FILE "x.bin" BINARY), which must sit beside it."""
    try:
        with open(cue, encoding="utf-8", errors="replace") as f:
            text = f.read(1 << 16)
    except OSError as e:
        raise StepFailed("cannot read %s: %s" % (cue, e))
    m = re.search(r'^\s*FILE\s+(?:"([^"]+)"|(\S+))', text, re.M | re.I)
    if not m:
        raise StepFailed("%s is not a .cue sheet that names its image file; drag the .iso or .bin itself" % cue)
    data = os.path.join(os.path.dirname(cue), os.path.basename((m.group(1) or m.group(2)).replace("\\", "/")))
    if not os.path.isfile(data):
        raise StepFailed("%s names %s, which is not beside it; drag the .iso or .bin itself" % (cue, data))
    return data


def step_iso(ctx):
    out_dir = ctx.path("elf")
    out = os.path.join(out_dir, ELF_NAME)
    given = ctx.opt("elf")
    if not given and ctx.iso and os.path.isdir(ctx.iso):   # a folder of the disc's files: its SLUS_210.50
        hit = [n for n in os.listdir(ctx.iso) if n.upper() == ELF_NAME]
        if not hit:
            raise StepFailed("the folder %s holds no %s. Drag your disc image (.iso), or a folder holding all the "
                             "files of your NTSC-U disc." % (ctx.iso, ELF_NAME))
        given = os.path.join(ctx.iso, hit[0])
    if given:   # an already extracted SLUS_210.50 (same sha256 gate as from the disc)
        got = sha256_file(given)
        if got != RETAIL_ELF_SHA256:
            raise StepFailed("%s is not the retail NTSC-U %s (sha256 %s, expected %s)"
                             % (given, ELF_NAME, got, RETAIL_ELF_SHA256))
        os.makedirs(out_dir, exist_ok=True)
        shutil.copyfile(given, out + ".part")
        os.replace(out + ".part", out)
        ctx.write_stamp("iso", {"key": step_key(ctx, "iso"), "elf": out, "sha256": got, "size": os.path.getsize(out),
                                "iso_dir": os.path.dirname(ctx.iso) if ctx.iso else None, "from_elf": True})
        ctx.log("iso: ok (--elf, sha256 %s) -> %s" % (got, out))
        return
    if not ctx.iso:
        raise StepFailed("no disc image given: drag your Burnout 3 .iso onto build_from_iso.bat "
                         "(or pass its path to bootstrap.py)")
    image = ctx.iso
    if image.lower().endswith(".cue") and os.path.isfile(image):
        image = cue_data_file(image)
    if not os.path.isfile(image):
        raise StepFailed("disc image not found: %s\n(Windows cuts a dragged file name at & or ^ when it has no "
                         "spaces: rename the .iso without those characters and drag it again.)" % ctx.iso)
    ctx.log("iso: reading %s" % image)
    try:
        iso = iso9660.IsoImage(image)
    except iso9660.IsoError as e:
        raise StepFailed("cannot read the disc image: %s.\n"
                         "Use a plain .iso dump of your own NTSC-U disc (SLUS-21050)." % e)
    with iso:
        ctx.log("iso: volume '%s', %s sectors (layout %d bytes/sector)"
                % (iso.volume_id, iso.volume_blocks, iso.raw_sector))
        serials = detect_serials(iso)
        names = [n.upper() for _, n in serials]
        if ELF_NAME not in names:
            if serials:
                prefix, name = serials[0]
                region = _REGIONS.get(prefix, "unknown region")
                if region == "PAL":
                    hint = "This is a PAL (European) disc (%s). " % name
                elif region == "NTSC-J":
                    hint = "This is a Japanese disc (%s). " % name
                else:
                    hint = "This disc's executable is %s (%s), not %s. " % (name, region, ELF_NAME)
            else:
                hint = "No PS2 executable (SLUS_/SLES_/SLPM_...) was found in the image's root. "
            raise StepFailed(hint + "The Vita port is built from the NTSC-U release only: "
                             "Burnout 3: Takedown, SLUS-21050. Other regions differ in code and "
                             "cannot produce the same build.")
        os.makedirs(out_dir, exist_ok=True)
        h = hashlib.sha256()
        n = iso.extract(ELF_NAME, out, hasher=h)
    got = h.hexdigest()
    ctx.log("iso: %s %d bytes, sha256 %s" % (ELF_NAME, n, got))
    if got != RETAIL_ELF_SHA256:
        os.remove(out)
        raise StepFailed(
            "%s in this image does not match the retail NTSC-U executable.\n"
            "  expected sha256 %s\n  got      sha256 %s\n"
            "NTSC-U SLUS-21050 required: this is a different revision, a modified/patched disc, "
            "or a bad dump. Re-dump your own disc and try again." % (ELF_NAME, RETAIL_ELF_SHA256, got))
    ctx.write_stamp("iso", {"key": step_key(ctx, "iso"), "elf": out, "sha256": got, "size": n,
                            "iso_dir": os.path.dirname(ctx.iso), "iso_name": os.path.basename(ctx.iso)})
    ctx.log("iso: ok -> %s" % out)


# --------------------------------------------------------------------------
# downloads

def find_cached(ctx, sha256, size=None, name=None):
    """A file with this sha256 in one of the --cache folders (matched by size, else by name), or None."""
    for d in ctx.opt("cache", []) or []:
        if not os.path.isdir(d):
            continue
        for dirpath, _, filenames in os.walk(d):
            for fn in filenames:
                p = os.path.join(dirpath, fn)
                try:
                    sz = os.path.getsize(p)
                except OSError:
                    continue
                if (size and sz == size) or (not size and name and fn == name):
                    if sha256_file(p) == sha256:
                        return p
    return None


def download(ctx, url, sha256, dest, size=None):
    """Fetch url to dest (resumable via .part) and check sha256. Refuses unpinned hashes. A matching file in a
    --cache folder is copied instead."""
    if not _is_sha256(sha256):
        raise StepFailed("refusing to download %s: its sha256 in toolchain.json is '%s', not a pinned hash"
                         % (url, sha256))
    if os.path.isfile(dest) and sha256_file(dest) == sha256:
        ctx.log("  have %s" % os.path.basename(dest))
        return dest
    os.makedirs(os.path.dirname(dest), exist_ok=True)
    part = dest + ".part"
    cached = find_cached(ctx, sha256, size, os.path.basename(dest))
    if cached:
        ctx.log("  using %s (sha256 ok)" % cached)
        shutil.copyfile(cached, part)
        os.replace(part, dest)
        return dest
    ctx.log("  fetching %s%s" % (url, " (%.1f MB)" % (size / 1e6) if size else ""))
    last = None
    deadline = time.time() + DOWNLOAD_DEADLINE_S
    for attempt in range(1, DOWNLOAD_ATTEMPTS + 1):
        have = os.path.getsize(part) if os.path.isfile(part) else 0
        if size and have >= size:
            os.remove(part)
            have = 0
        req = urllib.request.Request(url, headers={"User-Agent": "b3vita-bootstrap"})
        if have and url.startswith("http"):
            req.add_header("Range", "bytes=%d-" % have)
            ctx.log("  resuming at %.1f MB" % (have / 1e6))
        try:
            _fetch_to(req, part, have, size, deadline=deadline)
            last = None
            break
        except DownloadTooBig as e:      # never retried: the server sends something else than the pinned file
            if os.path.isfile(part):
                os.remove(part)
            raise StepFailed("download of %s refused: %s" % (url, e))
        except urllib.error.HTTPError as e:
            last = e
            if e.code == 416 and have:   # a stale .part the server cannot continue: start over
                os.remove(part)
            elif 400 <= e.code < 500:    # 404 and the like: retrying does not help
                break
        except (OSError, ValueError, http.client.HTTPException) as e:
            last = e                     # cut off / timed out: keep the .part, the next attempt resumes it
        if time.time() >= deadline:
            break
        if attempt < DOWNLOAD_ATTEMPTS:
            ctx.log("  download interrupted (%s); retrying in %d s" % (last, 5 * attempt))
            time.sleep(5 * attempt)
    if last is not None:
        raise StepFailed("download of %s failed: %s\nCheck the internet connection and run again; the download "
                         "continues where it stopped." % (url, last))
    got = sha256_file(part)
    if got != sha256:
        os.remove(part)
        raise HashMismatch("download of %s has sha256 %s, expected %s (deleted; run again to retry)"
                           % (url, got, sha256))
    os.replace(part, dest)
    return dest


DOWNLOAD_ATTEMPTS = 4


class DownloadTooBig(ValueError):
    """The body is longer than the pinned size / the cap: never retried."""


def _fetch_to(req, part, have, size, cap=None, deadline=None):
    """One attempt: the response body appended to part (when the server resumed at `have`) or written fresh, with a
    progress line every 15 s so a slow download does not look stuck."""
    limit = size or cap or DOWNLOAD_CAP_BYTES
    with urllib.request.urlopen(req, timeout=60) as r:
        resumed = bool(have) and getattr(r, "status", None) == 206
        done = have if resumed else 0
        try:
            announced = int(r.headers.get("Content-Length") or 0)
        except (TypeError, ValueError):
            announced = 0
        if done + announced > limit:
            raise DownloadTooBig("the server announces %d bytes, more than the %d expected" % (done + announced, limit))
        try:
            total = size or (done + int(r.headers.get("Content-Length") or 0)) or None
        except (TypeError, ValueError):
            total = size
        t0 = time.time()
        next_report = t0 + 15
        with open(part, "ab" if resumed else "wb") as f:
            for chunk in iter(lambda: r.read(1 << 20), b""):
                if done + len(chunk) > limit:
                    raise DownloadTooBig("more than the %d bytes expected arrived" % limit)
                f.write(chunk)
                done += len(chunk)
                now = time.time()
                if deadline and now > deadline:
                    raise TimeoutError("the download took too long (over %d minutes)" % ((now - deadline) // 60 + 1))
                if now >= next_report:
                    next_report = now + 15
                    pct = " (%d%%)" % (100 * done // total) if total else ""
                    print("    %.1f MB%s" % (done / 1e6, pct), flush=True)
        if total and done < total:
            raise http.client.IncompleteRead(b"", total - done)


# --------------------------------------------------------------------------
# step 2: toolchain

def read_version_info(path):
    """VitaSDK version_info.txt -> {'built_at': ..., '<component>': <commit>}."""
    out = {}
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.strip()
            if line.startswith("Built at "):
                out["built_at"] = line[len("Built at "):].strip()
            elif line:
                parts = line.split()
                if len(parts) == 2:
                    out[parts[0]] = parts[1]
    return out


def check_vitasdk(sdk_root, want):
    """Problems (list of strings) of a VitaSDK folder against the pinned version_info."""
    vi = os.path.join(sdk_root, "version_info.txt")
    if not os.path.isfile(vi):
        return ["no version_info.txt in %s" % sdk_root]
    have = read_version_info(vi)
    bad = ["%s: %s, pinned %s" % (k, have.get(k, "missing"), v) for k, v in sorted(want.items())
           if not k.startswith("_") and have.get(k) != v]
    if not os.path.isfile(os.path.join(sdk_root, "share", "vita.toolchain.cmake")):
        bad.append("no share/vita.toolchain.cmake")
    return bad


def toolchain_pins(ctx):
    tools = ctx.pins.get("tools", {})
    unpinned = [k for k, v in sorted(tools.items())
                if not _is_sha256(v.get("sha256")) or not re.match(r"^(https|file)://", str(v.get("url", "")))]
    if unpinned:
        raise StepFailed(
            "toolchain: these entries in tools/release/toolchain.json have no verified URL + sha256 pin: %s.\n"
            "The bootstrap never downloads or runs anything it cannot verify." % ", ".join(unpinned))
    return tools


def step_toolchain(ctx):
    tools = toolchain_pins(ctx)
    if os.name != "nt" and not ctx.opt("allow_foreign_host"):
        raise StepFailed("toolchain: the pinned toolchain is the Windows build of VitaSDK, CMake and Ninja; "
                         "this bootstrap runs on Windows only")
    own_sdk = ctx.opt("vitasdk")
    done = {}
    for name, t in sorted(tools.items()):
        if name == "vitasdk" and own_sdk:
            sdk = os.path.abspath(own_sdk)
            bad = check_vitasdk(sdk, t.get("version_info", {}))
            if bad:
                raise StepFailed("toolchain: the VitaSDK at %s is not the pinned one:\n  %s\n"
                                 "Leave out --vitasdk to download the pinned VitaSDK." % (sdk, "\n  ".join(bad)))
            ctx.log("toolchain: vitasdk: using %s (version_info matches the pin)" % sdk)
            done[name] = {"version": t.get("version"), "home": sdk, "bin": os.path.join(sdk, "bin"), "own": True}
            continue
        ctx.log("toolchain: %s %s" % (name, t.get("version", "")))
        url = t["url"]
        dest = os.path.join(ctx.path("downloads"), name + "-" + os.path.basename(url.split("?")[0]))
        target = ctx.path("ext", name)
        marker = os.path.join(target, ".b3vb-" + t["sha256"][:16])
        if not os.path.isfile(marker):
            download(ctx, url, t["sha256"], dest, t.get("size"))
            rmtree(target)
            tmp = target + ".unpack"
            rmtree(tmp)
            ctx.log("  unpacking %s" % os.path.basename(dest))
            extract_archive(dest, tmp)
            top = t.get("dir", ".")
            if top != "." and not os.path.isdir(os.path.join(tmp, top)):
                rmtree(tmp)
                raise StepFailed("toolchain: %s has no top folder %s" % (os.path.basename(dest), top))
            open(os.path.join(tmp, os.path.basename(marker)), "w").close()
            replace_dir(tmp, target)
            if not ctx.opt("keep_downloads"):
                os.remove(dest)
        home = os.path.normpath(os.path.join(target, t.get("dir", ".")))
        entry = {"version": t.get("version"), "home": home, "sha256": t["sha256"]}
        if "bin" in t:
            entry["bin"] = os.path.normpath(os.path.join(target, t["bin"]))
            if not os.path.isdir(entry["bin"]):
                raise StepFailed("toolchain: %s has no folder %s" % (name, t["bin"]))
        if name == "vitasdk":
            bad = check_vitasdk(home, t.get("version_info", {}))
            if bad:
                raise StepFailed("toolchain: the unpacked VitaSDK does not match its pin:\n  " + "\n  ".join(bad))
        done[name] = entry
    for need in ("vitasdk", "cmake", "ninja", "zlib"):
        if need not in done:
            raise StepFailed("toolchain: toolchain.json has no '%s' entry" % need)
    ctx.write_stamp("toolchain", {"key": step_key(ctx, "toolchain"), "tools": done})
    ctx.log("toolchain: ok")


# --------------------------------------------------------------------------
# step 3: decomp

def decomp_pins(ctx):
    d = ctx.pins.get("decomp", {})
    commit = str(d.get("commit", ""))
    if not re.fullmatch(r"[0-9a-f]{40}", commit):
        raise StepFailed("decomp: toolchain.json pins no decomp commit ('%s')" % commit)
    if not _is_sha256(d.get("tree_sha256")) and not _is_sha256(d.get("sha256")):
        raise StepFailed("decomp: commit %s is pinned but neither its archive sha256 nor its tree hash is" % commit)
    return d, commit


def step_decomp(ctx):
    d, commit = decomp_pins(ctx)
    if not os.path.isfile(elf_path(ctx)):
        raise StepFailed("decomp: the iso step has not finished (no %s yet)" % ELF_NAME)
    target = ctx.path("decomp")
    unpack = ctx.path("decomp.unpack")
    rmtree(unpack)
    local = ctx.opt("decomp_dir")
    want_tree = d.get("tree_sha256")
    how = None
    if local and os.path.isdir(local):
        ctx.log("decomp: local folder %s" % local)
        tree, n = tree_hash_dir(local, DECOMP_LOCAL_EXTRA)
        if tree != want_tree:
            raise StepFailed("decomp: the folder %s is not the pinned decomp %s:\n  tree sha256 %s (%d files)\n"
                             "  pinned      %s (%s files)" % (local, commit[:12], tree, n, want_tree, d.get("tree_files")))
        ctx.log("decomp: copying %d files" % n)
        os.makedirs(_lp(unpack))
        for dirpath, dirnames, filenames in os.walk(local):
            rel_dir = os.path.relpath(dirpath, local)
            if rel_dir == ".":
                dirnames[:] = [x for x in dirnames if x not in DECOMP_LOCAL_EXTRA]
                filenames = [x for x in filenames if x not in DECOMP_LOCAL_EXTRA]
            os.makedirs(_lp(os.path.join(unpack, rel_dir)), exist_ok=True)
            for fn in filenames:
                shutil.copyfile(_lp(os.path.join(dirpath, fn)), _lp(os.path.join(unpack, rel_dir, fn)))
        how = "local folder (tree hash)"
    else:
        if local:
            if not os.path.isfile(local):
                raise StepFailed("decomp: --decomp-dir %s is neither a folder nor a file" % local)
            archive = local
            ctx.log("decomp: local archive %s" % local)
        else:
            url = d["archive_url"].format(commit=commit)
            archive = os.path.join(ctx.path("downloads"), "decomp-%s.zip" % commit[:12])
            if _is_sha256(d.get("sha256")):
                try:
                    download(ctx, url, d["sha256"], archive, d.get("size"))
                except HashMismatch:
                    if not _is_sha256(want_tree):
                        raise
                    # GitHub archive zips are not guaranteed byte-stable: take any zip, the tree hash decides
                    ctx.log("decomp: the archive differs from the pinned zip; checking its files instead")
                    archive = _fetch_unchecked(ctx, url, archive + ".alt", d.get("size"))
            else:
                archive = _fetch_unchecked(ctx, url, archive + ".alt", d.get("size"))
        zip_ok = _is_sha256(d.get("sha256")) and sha256_file(archive) == d["sha256"]
        files = extract_archive(archive, unpack, strip_top=True)
        tree, n = tree_hash_lines(files)
        if _is_sha256(want_tree) and tree != want_tree or not _is_sha256(want_tree) and not zip_ok:
            rmtree(unpack)
            raise StepFailed("decomp: %s is not the pinned decomp %s:\n  tree sha256 %s (%d files)\n"
                             "  pinned      %s (%s files)"
                             % (os.path.basename(archive), commit[:12], tree, n, want_tree, d.get("tree_files")))
        how = "zip sha256" if zip_ok else "tree hash"
        if archive.endswith(".alt"):
            os.remove(archive)
    for need in ("assembly", "src", "include", "config"):
        if not os.path.isdir(os.path.join(unpack, need)):
            rmtree(unpack)
            raise StepFailed("decomp: the archive has no %s/ folder" % need)
    rmtree(target)
    replace_dir(unpack, target)
    with open(os.path.join(target, "SNAPSHOT"), "w", encoding="ascii", newline="\n") as f:
        f.write("%s %s\n" % (d.get("snapshot_name") or "burnout3-retail-decomp", commit))
    os.makedirs(os.path.join(target, "orig"), exist_ok=True)
    shutil.copyfile(elf_path(ctx), os.path.join(target, "orig", ELF_NAME))
    ctx.write_stamp("decomp", {"key": step_key(ctx, "decomp"), "commit": commit, "dir": target,
                               "tree_sha256": tree, "files": n, "checked_by": how})
    ctx.log("decomp: ok (%s, %d files, tree sha256 %s, checked by %s)" % (commit[:12], n, tree[:16], how))


def _fetch_unchecked(ctx, url, dest, size=None):
    """A download whose bytes are checked later (by the tree hash of its files): capped at 4 x the pinned size (at
    least UNCHECKED_CAP_MIN_BYTES) and UNCHECKED_DEADLINE_S, removed when it fails."""
    cap = max(4 * int(size or 0), UNCHECKED_CAP_MIN_BYTES)
    ctx.log("  fetching %s (at most %d MB, %d min)" % (url, cap >> 20, UNCHECKED_DEADLINE_S // 60))
    req = urllib.request.Request(url, headers={"User-Agent": "b3vita-bootstrap"})
    try:
        _fetch_to(req, dest, 0, None, cap=cap, deadline=time.time() + UNCHECKED_DEADLINE_S)
    except (OSError, ValueError, http.client.HTTPException) as e:
        if os.path.isfile(dest):
            os.remove(dest)
        raise StepFailed("download of %s failed: %s (check the internet connection and run again)" % (url, e))
    return dest


# --------------------------------------------------------------------------
# step 4: source tree + port-libs

def _public_manifest(source):
    import export_public
    path = os.path.join(source, "tools", "release", "public_manifest.txt")
    if not os.path.isfile(path):
        raise StepFailed("portlibs: %s has no tools/release/public_manifest.txt (not the port's source tree)" % source)
    return export_public.Manifest(path)


def public_files(source):
    """[relpath] of the source folder's files that public_manifest.txt allows (what the public tree holds)."""
    man = _public_manifest(source)
    out = []
    for dirpath, dirnames, filenames in os.walk(source):
        rel_dir = os.path.relpath(dirpath, source).replace(os.sep, "/")
        rel_dir = "" if rel_dir == "." else rel_dir + "/"
        keep = []
        for d in sorted(dirnames):
            if d in SKIP_DIRS or os.path.islink(os.path.join(dirpath, d)):
                continue
            if man.denied_by(rel_dir + d + "/") is not None:   # everything below a denied folder is denied
                continue
            keep.append(d)
        dirnames[:] = keep
        for fn in filenames:
            rel = rel_dir + fn
            p = os.path.join(dirpath, fn)
            if fn.endswith(".pyc") or os.path.islink(p) or not os.path.isfile(p):
                continue
            if man.decide(rel)[0] == "export":
                out.append(rel)
    return sorted(out)


def source_tree_hash(source):
    files = public_files(source)
    return tree_hash_lines([(rel, sha256_file(os.path.join(source, *rel.split("/")))) for rel in files])[0], files


def sync_source(ctx, source, files, dest):
    """dest := the listed files of source; dest/build (the build folder) is kept, everything else removed."""
    want = set(files)
    copied = removed = 0
    os.makedirs(dest, exist_ok=True)
    for dirpath, dirnames, filenames in os.walk(dest, topdown=True):
        rel_dir = os.path.relpath(dirpath, dest).replace(os.sep, "/")
        rel_dir = "" if rel_dir == "." else rel_dir + "/"
        if rel_dir == "":
            dirnames[:] = [d for d in dirnames if d != "build"]
        for fn in filenames:
            if rel_dir + fn not in want:
                os.remove(_lp(os.path.join(dirpath, fn)))
                removed += 1
    for dirpath, dirnames, filenames in os.walk(dest, topdown=False):   # empty folders left behind
        if dirpath != dest and not os.listdir(_lp(dirpath)) and \
                os.path.relpath(dirpath, dest).replace(os.sep, "/").split("/")[0] != "build":
            os.rmdir(_lp(dirpath))
    for rel in files:
        s = os.path.join(source, *rel.split("/"))
        t = os.path.join(dest, *rel.split("/"))
        if os.path.isfile(t) and os.path.getsize(t) == os.path.getsize(s) and sha256_file(t) == sha256_file(s):
            continue
        os.makedirs(_lp(os.path.dirname(t)), exist_ok=True)
        shutil.copyfile(_lp(s), _lp(t))
        copied += 1
    return copied, removed


def find_portlibs_root(folder):
    """The folder holding PORTLIBS.sha256: folder itself or its single top folder (a codeload zip)."""
    if os.path.isfile(os.path.join(folder, "PORTLIBS.sha256")):
        return folder
    inner = [x for x in os.listdir(folder) if os.path.isdir(os.path.join(folder, x))]
    if len(inner) == 1 and os.path.isfile(os.path.join(folder, inner[0], "PORTLIBS.sha256")):
        return os.path.join(folder, inner[0])
    raise StepFailed("portlibs: %s holds no PORTLIBS.sha256 (not a port-libs folder)" % folder)


# toolchain.json's "github_user" until the maintainer puts the GitHub account the repos are published under there
GITHUB_USER_PLACEHOLDER = "GITHUB_USER"
_GITHUB_USER_RE = re.compile(r"^[A-Za-z0-9](?:[A-Za-z0-9-]{0,37}[A-Za-z0-9])?$")


def github_user(pins):
    """The GitHub account named by toolchain.json's "github_user", or None while it is unset / the placeholder."""
    u = str(pins.get("github_user", "")).strip()
    if not u or u == GITHUB_USER_PLACEHOLDER:
        return None
    if not _GITHUB_USER_RE.match(u) or "--" in u:
        raise StepFailed("portlibs: toolchain.json github_user %r is not a GitHub user or organisation name" % u)
    return u


def portlibs_download(ctx):
    """(url, label, tree_sha256) of the pinned port-libs release, or StepFailed saying why there is none.

    The port-libs are pinned by their content, not by a commit or the archive's bytes: the archive_url names a tag of
    the repo (github_user's Burnout3-Vita-Portlibs), and the files it unpacks to must have the pinned tree_sha256
    (portlibs.py's tree hash, the sha256 of their PORTLIBS.sha256 list, every listed file re-hashed). Whatever the
    tag points at, nothing else is accepted."""
    p = ctx.pins.get("portlibs", {})
    user = github_user(ctx.pins)
    if user is None:
        raise StepFailed(
            "portlibs: tools/release/toolchain.json still has the placeholder github_user \"%s\": this source tree does\n"
            "not name the GitHub account its companion repo Burnout3-Vita-Portlibs (the game-derived port code) is\n"
            "downloaded from. Use the source of a published release, or pass --portlibs-dir <folder or zip> with a\n"
            "copy of Burnout3-Vita-Portlibs (it is still checked against the pinned tree hash)." % GITHUB_USER_PLACEHOLDER)
    tree = p.get("tree_sha256")
    if not _is_sha256(tree):
        raise StepFailed("portlibs: toolchain.json pins no port-libs tree_sha256, so a download could not be checked.\n"
                         "Pass --portlibs-dir <folder or zip> with a copy of Burnout3-Vita-Portlibs.")
    tag = str(p.get("tag", ""))
    if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._-]*", tag):
        raise StepFailed("portlibs: toolchain.json portlibs.tag %r is not a tag name" % tag)
    url = str(p.get("archive_url", "")).replace("{github_user}", user).replace("{tag}", tag)
    if not re.match(r"^(https|file)://", url) or "{" in url:
        raise StepFailed("portlibs: toolchain.json portlibs.archive_url %r is not an https URL" % url)
    return url, "%s %s" % (user, tag), tree


def step_portlibs(ctx):
    import portlibs
    p = ctx.pins.get("portlibs", {})
    want_tree = p.get("tree_sha256") if _is_sha256(p.get("tree_sha256")) else None
    local = ctx.opt("portlibs_dir")
    fetched = ctx.path("portlibs")
    if local and os.path.isdir(local):
        pl = find_portlibs_root(os.path.abspath(local))
        origin = "local folder"
    else:
        rmtree(fetched)
        if local:
            if not os.path.isfile(local):
                raise StepFailed("portlibs: --portlibs-dir %s is neither a folder nor a file" % local)
            archive = local
            origin = "local archive"
        else:
            url, label, want_tree = portlibs_download(ctx)
            ctx.log("portlibs: downloading Burnout3-Vita-Portlibs (%s)" % label)
            os.makedirs(ctx.path("downloads"), exist_ok=True)
            # GitHub archive zips are not byte-stable: the files' tree hash (checked below) is the pin
            archive = _fetch_unchecked(ctx, url, os.path.join(ctx.path("downloads"), "portlibs.zip"), p.get("size"))
            origin = "download %s" % label
        try:
            extract_archive(archive, fetched)
        finally:
            if not local and os.path.isfile(archive):
                os.remove(archive)
        pl = find_portlibs_root(fetched)
    if not want_tree:
        ctx.warn("portlibs: toolchain.json pins no port-libs tree hash; the %s is checked against its own "
                 "PORTLIBS.sha256 only (this build is not an official-equivalent one)" % origin)
    try:
        rows, tree = portlibs.verify_folder(pl, want_tree)
    except portlibs.Fail as e:
        raise StepFailed("portlibs: %s" % e)
    ctx.log("portlibs: %s, %d files, tree sha256 %s" % (origin, len(rows), tree))
    src_hash, files = source_tree_hash(ctx.source)
    ctx.log("portlibs: source tree %s: %d public files, tree sha256 %s" % (ctx.source, len(files), src_hash[:16]))
    copied, removed = sync_source(ctx, ctx.source, files, ctx.src)
    ctx.log("portlibs: <root>/src: %d files copied, %d removed" % (copied, removed))
    rc = portlibs.main(["overlay", pl, ctx.src] + (["--expect", want_tree] if want_tree else []))
    if rc != 0:
        raise StepFailed("portlibs: the overlay onto <root>/src failed (see above)")
    ctx.write_stamp("portlibs", {"key": step_key(ctx, "portlibs"), "tree_sha256": tree, "pinned": bool(want_tree),
                                 "files": len(rows), "origin": origin, "source_tree_sha256": src_hash,
                                 "source_files": len(files)})


# --------------------------------------------------------------------------
# step 5: regen

def _gen_manifest(ctx):
    return os.path.join(ctx.src, "release", "manifest", "gen.sha256")


def step_regen(ctx):
    if not os.path.isdir(ctx.path("decomp")):
        raise StepFailed("regen: the decomp step has not finished")
    if not os.path.isfile(os.path.join(ctx.src, "tools", "release", "portlibs_manifest.txt")):
        raise StepFailed("regen: the portlibs step has not finished (no <root>/src)")
    regen = os.path.join(ctx.src, "tools", "release", "regen.py")
    man = _gen_manifest(ctx)
    missing = [x for x in (regen, man, os.path.join(ctx.src, "release", "replay", "check_compiles.jsonl.gz"))
               if not os.path.isfile(x)]
    if missing:
        raise StepFailed("regen: the source tree has no %s"
                         % ", ".join(os.path.relpath(x, ctx.src).replace(os.sep, "/") for x in missing))
    dst = ctx.stamp("decomp") or {}
    out = ctx.path("gen.new")
    rmtree(out)
    rmtree(out + ".work")
    jobs = ctx.opt("jobs") or default_jobs()
    cmd = [sys.executable, "-X", "utf8", "-I", regen, "--decomp", ctx.path("decomp"), "--elf", elf_path(ctx),
           "--out", out, "--jobs", str(jobs)]
    commit = dst.get("commit") or ctx.pins.get("decomp", {}).get("commit")
    if commit:
        cmd += ["--decomp-commit", commit]
    ctx.log("regen: regenerating gen/ (about 5-15 minutes)")
    env = dict(os.environ, PYTHONUTF8="1")
    rc = run_tool(ctx, cmd, "regen.log", cwd=ctx.src, env=env)
    if rc != 0:
        raise StepFailed("regen: regen.py stopped (exit %d; see above and <root>/logs/regen.log).\n"
                         "A gen/ that does not match release/manifest/gen.sha256 is never built." % rc)
    gen = os.path.join(ctx.src, "gen")
    os.makedirs(gen, exist_ok=True)
    for d in ("native", "native_nm"):
        rmtree(os.path.join(gen, d))
        replace_dir(os.path.join(out, d), os.path.join(gen, d))
    rmtree(out)
    rmtree(out + ".work")
    rc = run_tool(ctx, [sys.executable, "-X", "utf8", "-I", regen, "--verify", gen], "regen.log", cwd=ctx.src, env=env)
    if rc != 0:
        raise StepFailed("regen: the installed gen/ no longer matches the manifest")
    ctx.write_stamp("regen", {"key": step_key(ctx, "regen"), "manifest_sha256": sha256_file(man),
                              "files": _count_manifest(man)})


def _count_manifest(path):
    with open(path, encoding="utf-8") as f:
        return sum(1 for line in f if line.strip() and not line.startswith("#"))


# --------------------------------------------------------------------------
# step 6: build

def default_jobs():
    n = os.cpu_count() or 2
    gb = total_ram_gb()
    if gb:
        n = min(n, max(1, int(gb // 1.5)))   # a big generated unit takes about a GB in cc1plus
    return max(1, n)


def total_ram_gb():
    if os.name != "nt":
        try:
            return os.sysconf("SC_PAGE_SIZE") * os.sysconf("SC_PHYS_PAGES") / (1 << 30)
        except (ValueError, OSError, AttributeError):
            return None
    try:
        import ctypes

        class MS(ctypes.Structure):
            _fields_ = [("dwLength", ctypes.c_ulong), ("dwMemoryLoad", ctypes.c_ulong),
                        ("ullTotalPhys", ctypes.c_ulonglong), ("ullAvailPhys", ctypes.c_ulonglong),
                        ("ullTotalPageFile", ctypes.c_ulonglong), ("ullAvailPageFile", ctypes.c_ulonglong),
                        ("ullTotalVirtual", ctypes.c_ulonglong), ("ullAvailVirtual", ctypes.c_ulonglong),
                        ("ullAvailExtendedVirtual", ctypes.c_ulonglong)]
        m = MS()
        m.dwLength = ctypes.sizeof(MS)
        if ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(m)):
            return m.ullTotalPhys / (1 << 30)
    except Exception:  # noqa: BLE001 - only a hint for the job count
        pass
    return None


def release_version(ctx):
    """(B3VITA_VERSION, B3VITA_BUILD_DATE, official?) from the command line, else toolchain.json's package pins."""
    pk = ctx.pins.get("package", {})
    v = ctx.opt("version") or pk.get("version", "")
    dt = ctx.opt("build_date") or pk.get("build_date", "")
    official = bool(re.fullmatch(r"[A-Za-z0-9._+-]+", str(pk.get("version", ""))) and
                    re.fullmatch(r"\d{4}-\d{2}-\d{2}", str(pk.get("build_date", ""))) and
                    not ctx.opt("version") and not ctx.opt("build_date"))
    if not re.fullmatch(r"[A-Za-z0-9._+-]+", str(v)):
        v = UNOFFICIAL_VERSION
    if not re.fullmatch(r"\d{4}-\d{2}-\d{2}", str(dt)):
        dt = UNOFFICIAL_DATE
    return v, dt, official


NINJA_DEPS_HEADER = b"# ninjadeps\n"
NINJA_MAX_RECORD = (1 << 19) - 1


def check_ninja_deps(path):
    """Walk ninja's .ninja_deps (format v4). Returns (state, good_end): 'ok', 'truncated' or 'corrupt' with the end
    of the last whole record, or ('badheader', 0)."""
    with open(path, "rb") as f:
        data = f.read()
    if len(data) < 16 or not data.startswith(NINJA_DEPS_HEADER):
        return "badheader", 0
    if struct.unpack_from("<i", data, 12)[0] != 4:
        return "badheader", 0
    pos = 16
    npaths = 0
    while pos < len(data):
        if len(data) - pos < 4:
            return "truncated", pos
        word = struct.unpack_from("<I", data, pos)[0]
        is_deps, size = word >> 31, word & 0x7FFFFFFF
        if size % 4 or size > NINJA_MAX_RECORD or size < (12 if is_deps else 8):
            return "corrupt", pos
        if pos + 4 + size > len(data):
            return "truncated", pos
        body = data[pos + 4:pos + 4 + size]
        if is_deps:
            ids = struct.unpack_from("<%di" % (size // 4), body)
            out_id, inputs = ids[0], ids[3:]
            if not 0 <= out_id < npaths or any(not 0 <= i < npaths for i in inputs):
                return "corrupt", pos
        else:
            checksum = struct.unpack_from("<I", body, size - 4)[0]
            if checksum != (~npaths) & 0xFFFFFFFF:
                return "corrupt", pos
            npaths += 1
        pos += 4 + size
    return "ok", pos


def object_complete(path):
    """False when an ELF object or ar archive is cut short (written by a compile or archive step that was killed)."""
    try:
        with open(path, "rb") as f:
            head = f.read(64)
            size = os.fstat(f.fileno()).st_size
            if head[:4] == b"\x7fELF":
                if head[4] == 1:   # ELFCLASS32
                    end = "<" if head[5] == 1 else ">"
                    shoff, = struct.unpack_from(end + "I", head, 32)
                    shentsize, shnum = struct.unpack_from(end + "HH", head, 46)
                else:
                    end = "<" if head[5] == 1 else ">"
                    shoff, = struct.unpack_from(end + "Q", head, 40)
                    shentsize, shnum = struct.unpack_from(end + "HH", head, 58)
                return shoff > 0 and shoff + shentsize * shnum <= size
            if head[:8] == b"!<arch>\n":
                pos = 8
                while pos < size:
                    f.seek(pos)
                    hdr = f.read(60)
                    if len(hdr) < 60 or hdr[58:60] != b"`\n":
                        return False
                    try:
                        n = int(hdr[48:58].decode("ascii").strip())
                    except ValueError:
                        return False
                    pos += 60 + n + (n & 1)
                return pos <= size + 1
            return size > 0
    except (OSError, struct.error):
        return False


_KEEP_ON_RECOVER = {"build.ninja", "rules.ninja", "CMakeCache.txt", "cmake_install.cmake"}


def recover_interrupted_build(ctx, build, marker):
    """A build that was stopped (window closed, power cut): remove the outputs written since it started that are cut
    short, every link product written since then, and repair .ninja_deps / .ninja_log."""
    try:
        with open(marker, encoding="utf-8") as f:
            started = json.load(f).get("started", 0) - 2
    except (OSError, ValueError):
        started = 0
    ctx.log("build: the last build was interrupted; checking what it wrote")
    removed = []
    for dirpath, _, filenames in os.walk(build):
        for fn in filenames:
            p = os.path.join(dirpath, fn)
            rel = os.path.relpath(p, build).replace(os.sep, "/")
            if fn.startswith(".ninja") or fn in _KEEP_ON_RECOVER or fn.endswith((".cmake", ".txt", ".d", ".ninja")):
                continue
            try:
                if os.path.getmtime(p) < started:
                    continue
            except OSError:
                continue
            if fn.endswith((".obj", ".o")) and object_complete(p):
                continue
            os.remove(p)   # a cut-short object, or an archive / link product of the interrupted run: made again
            removed.append(rel)
    deps = os.path.join(build, ".ninja_deps")
    if os.path.isfile(deps):
        state, end = check_ninja_deps(deps)
        if state == "badheader":
            ctx.log("build: .ninja_deps is damaged beyond repair; removing it and .ninja_log (a full rebuild)")
            os.remove(deps)
            try:
                os.remove(os.path.join(build, ".ninja_log"))
            except FileNotFoundError:
                pass
        elif state != "ok":
            ctx.log("build: .ninja_deps %s at byte %d; cut back to the last whole record" % (state, end))
            with open(deps, "r+b") as f:
                f.truncate(end)
    nlog = os.path.join(build, ".ninja_log")
    if os.path.isfile(nlog):
        with open(nlog, "rb") as f:
            data = f.read()
        if data and not data.endswith(b"\n"):
            with open(nlog, "r+b") as f:
                f.truncate(data.rfind(b"\n") + 1)
    ctx.log("build: removed %d unfinished outputs%s" % (len(removed), (": " + ", ".join(removed[:5]) +
                                                                       (" ..." if len(removed) > 5 else "")) if removed else ""))
    return removed


def _exe(folder, name):
    for cand in (name + ".exe", name):
        p = os.path.join(folder, cand)
        if os.path.isfile(p):
            return p
    raise StepFailed("build: %s not found in %s" % (name, folder))


def build_env(ctx, tools):
    sdk = tools["vitasdk"]["home"]
    env = dict(os.environ)
    env["VITASDK"] = fwd(sdk)
    v, dt, _ = release_version(ctx)
    env["B3VITA_VERSION"] = v
    env["B3VITA_BUILD_DATE"] = dt
    env["B3VITA_ZLIB_DIR"] = fwd(tools["zlib"]["home"])
    env.pop("SOURCE_DATE_EPOCH", None)
    path = [tools["vitasdk"]["bin"], tools["cmake"]["bin"], tools["ninja"]["bin"]]
    env["PATH"] = os.pathsep.join(path + [env.get("PATH", "")])
    return env


def step_build(ctx):
    tc = ctx.stamp("toolchain") or {}
    tools = tc.get("tools", {})
    if not tools:
        raise StepFailed("build: the toolchain step has not finished")
    if not os.path.isfile(os.path.join(ctx.src, "gen", "native", "SNAPSHOT")):
        raise StepFailed("build: the regen step has not finished (no <root>/src/gen)")
    presets = os.path.join(ctx.src, "vita", "CMakePresets.json")
    try:
        with open(presets, encoding="utf-8") as f:
            names = [x.get("name") for x in json.load(f).get("configurePresets", [])]
    except (OSError, ValueError):
        names = []
    if PRESET not in names:
        raise StepFailed("build: vita/CMakePresets.json has no '%s' preset" % PRESET)
    env = build_env(ctx, tools)
    v, dt, official = release_version(ctx)
    if not official:
        ctx.warn("build: version stamp %s (%s): toolchain.json pins no official version, or it was overridden; "
                 "the eboot cannot equal the official one" % (v, dt))
    cmake = _exe(tools["cmake"]["bin"], "cmake")
    ninja = _exe(tools["ninja"]["bin"], "ninja")
    build = ctx.build_dir
    cache = os.path.join(build, "CMakeCache.txt")
    if os.path.isfile(cache):   # a build folder configured for another source folder: start it over
        with open(cache, encoding="utf-8", errors="replace") as f:
            m = re.search(r"^CMAKE_HOME_DIRECTORY:INTERNAL=(.*)$", f.read(), re.M)
        if m and os.path.normcase(os.path.normpath(m.group(1))) != os.path.normcase(os.path.join(ctx.src, "vita")):
            ctx.log("build: the build folder belongs to another source folder; starting it over")
            rmtree(build)
    marker = os.path.join(ctx.path("stamps"), "build.running")
    if os.path.isfile(marker) and os.path.isdir(build):
        recover_interrupted_build(ctx, build, marker)
    os.makedirs(build, exist_ok=True)
    configure = [cmake, "--preset", PRESET, "-S", fwd(os.path.join(ctx.src, "vita")), "-B", fwd(build),
                 "-DCMAKE_MAKE_PROGRAM=" + fwd(ninja), "-DPython3_EXECUTABLE=" + fwd(sys.executable)]
    ctx.log("build: configuring (preset %s, version %s)" % (PRESET, v))
    rc = run_tool(ctx, configure, "build.log", cwd=os.path.join(ctx.src, "vita"), env=env)
    if rc != 0:
        raise StepFailed("build: configure failed (exit %d; see above and <root>/logs/build.log)" % rc)
    too_long = long_build_paths(build)
    if too_long:
        raise StepFailed("build: %d object files would have paths over %d characters (the longest %d: %s).\n"
                         "Windows' 260-character limit would stop the compiler. Use a shorter work folder (--root "
                         "C:\\b3vb; build_from_iso.bat: set B3VB_WORK=C:\\b3vb)."
                         % (len(too_long), BUILD_PATH_MAX, too_long[0][0], too_long[0][1]))
    jobs = ctx.opt("jobs") or default_jobs()
    with open(marker, "w", encoding="utf-8") as f:
        json.dump({"started": time.time(), "pid": os.getpid()}, f)
    ctx.log("build: compiling with %d jobs; this takes 1-3 hours. You can stop it (close the window or Ctrl+C) and "
            "run again later: it continues where it stopped." % jobs)
    rc = run_tool(ctx, [cmake, "--build", fwd(build), "--parallel", str(jobs)], "build.log",
                  cwd=os.path.join(ctx.src, "vita"), env=env)
    if rc != 0:
        # seen on a busy PC: a compiler process that could not start (0xC0000142) or exited 1 without a message, and
        # passed when run again; a real compile error fails the retry the same way
        ctx.log("build: a compile failed (exit %d); trying once more, continuing where it stopped" % rc)
        rc = run_tool(ctx, [cmake, "--build", fwd(build), "--parallel", str(jobs)], "build.log",
                      cwd=os.path.join(ctx.src, "vita"), env=env)
    if rc != 0:
        raise StepFailed("build: the build failed (exit %d; see above and <root>/logs/build.log).\n"
                         "Run again to continue; report the log if it fails the same way." % rc)
    os.remove(marker)
    eboot = os.path.join(build, "eboot.bin")
    if not os.path.isfile(eboot):
        raise StepFailed("build: finished but %s is missing" % eboot)
    elf = os.path.join(build, "b3native")
    ctx.write_stamp("build", {"key": step_key(ctx, "build"), "eboot": eboot, "eboot_sha256": sha256_file(eboot),
                              "eboot_size": os.path.getsize(eboot), "version": v, "build_date": dt,
                              "official_version": official,
                              "elf_sha256": sha256_file(elf) if os.path.isfile(elf) else None})
    ctx.log("build: ok, eboot.bin sha256 %s" % sha256_file(eboot))


# --------------------------------------------------------------------------
# step 7: package

def app_ver_for(version, pinned=None):
    """param.sfo APP_VER 'XX.YY': the pinned one, else from an x.y.z version as release_vpk.sh (XX = major, YY =
    minor * 10 + patch), else 00.01."""
    if pinned and re.fullmatch(r"\d{2}\.\d{2}", str(pinned)):
        return pinned
    m = re.match(r"^(\d{1,2})\.(\d)\.(\d)(?:$|[+-])", str(version))
    if m:
        return "%02d.%s%s" % (int(m.group(1)), m.group(2), m.group(3))
    return "00.01"


SCE_SYS_PICTURES = ("icon0.png", "livearea/contents/bg.png", "livearea/contents/startup.png",
                    "livearea/contents/template.xml")


def picture_dir(ctx):
    """The LiveArea pictures' folder: --sce-sys, else the source tree's own vita/livearea."""
    return os.path.abspath(ctx.opt("sce_sys") or os.path.join(ctx.source, "vita", "livearea"))


def picture_files(ctx):
    """[(file, name in the VPK)] of the LiveArea pictures that exist."""
    found = []
    for f in SCE_SYS_PICTURES:
        p = os.path.join(picture_dir(ctx), *f.split("/"))
        if os.path.isfile(p):
            found.append((p, "sce_sys/" + f))
    return found


def out_dir(ctx):
    if ctx.opt("out"):
        return os.path.abspath(ctx.opt("out"))
    return os.path.join(ctx.source, "release")


def normalize_zip_times(path, date):
    """Set every member's DOS date / time (local headers and central directory) to date YYYY-MM-DD 00:00:00 in
    place; the compressed bytes are untouched, so the result does not depend on the local zlib or time zone."""
    y, m, d = (int(x) for x in date.split("-"))
    dos_date = ((y - 1980) << 9) | (m << 5) | d
    with open(path, "r+b") as f:
        data = bytearray(f.read())
        eocd = data.rfind(b"PK\x05\x06", max(0, len(data) - 65557))
        if eocd < 0:
            raise StepFailed("package: %s is not a zip file" % path)
        count, _, cd_off = struct.unpack_from("<HII", data, eocd + 10)
        p = cd_off
        for _ in range(count):
            if data[p:p + 4] != b"PK\x01\x02":
                raise StepFailed("package: %s has a damaged central directory" % path)
            n, e, c = struct.unpack_from("<HHH", data, p + 28)
            local = struct.unpack_from("<I", data, p + 42)[0]
            if data[local:local + 4] != b"PK\x03\x04":
                raise StepFailed("package: %s has a damaged local header" % path)
            struct.pack_into("<HH", data, p + 12, 0, dos_date)
            struct.pack_into("<HH", data, local + 10, 0, dos_date)
            p += 46 + n + e + c
        f.seek(0)
        f.write(data)


def step_package(ctx):
    b = ctx.stamp("build")
    tc = (ctx.stamp("toolchain") or {}).get("tools", {})
    if not b or not tc:
        raise StepFailed("package: the build step has not finished")
    eboot = b["eboot"]
    if not os.path.isfile(eboot) or sha256_file(eboot) != b["eboot_sha256"]:
        raise StepFailed("package: %s changed since the build step; run with --redo --from build" % eboot)
    pk = ctx.pins.get("package", {})
    title = pk.get("title_id", "BTRC00001")
    app_ver = app_ver_for(b.get("version", ""), pk.get("app_ver"))
    vpk_name = pk.get("vpk_name", "Burnout3-Vita.vpk")
    pkg = ctx.path("package")
    rmtree(pkg)
    os.makedirs(pkg)
    sdk_bin = tc["vitasdk"]["bin"]
    sfo = os.path.join(pkg, "param.sfo")
    rc = run_tool(ctx, [_exe(sdk_bin, "vita-mksfoex"), "-s", "TITLE_ID=" + title, "-s", "APP_VER=" + app_ver,
                        "-s", "STITLE=Burnout 3", "-d", "ATTRIBUTE2=12", "-d", "PARENTAL_LEVEL=1", "Burnout 3", sfo],
                  "package.log", cwd=pkg)
    if rc != 0 or not os.path.isfile(sfo):
        raise StepFailed("package: vita-mksfoex failed (exit %d)" % rc)
    pics = []
    for p, name in picture_files(ctx):
        pics += ["-a", "%s=%s" % (p, name)]
    if len(pics) // 2 != len(SCE_SYS_PICTURES):
        ctx.warn("package: %d of the %d bubble pictures found in %s" % (len(pics) // 2, len(SCE_SYS_PICTURES), picture_dir(ctx)))
    vpk_tmp = os.path.join(pkg, vpk_name)
    rc = run_tool(ctx, [_exe(sdk_bin, "vita-pack-vpk"), "-s", sfo, "-b", eboot] + pics + [vpk_tmp],
                  "package.log", cwd=pkg)
    if rc != 0 or not os.path.isfile(vpk_tmp):
        raise StepFailed("package: vita-pack-vpk failed (exit %d)" % rc)
    with zipfile.ZipFile(vpk_tmp) as z:
        names = sorted(i.filename for i in z.infolist())
        want = sorted(["eboot.bin", "sce_sys/param.sfo"] + [x.split("=", 1)[1] for x in pics[1::2]])
        if names != want:
            raise StepFailed("package: unexpected VPK contents %s" % names)
        if sha256_bytes(z.read("eboot.bin")) != b["eboot_sha256"]:
            raise StepFailed("package: the VPK's eboot.bin is not the built one")
    # vita-pack-vpk stamps each member with its file's local mtime: the same eboot gave a different VPK every run
    normalize_zip_times(vpk_tmp, b.get("build_date") or UNOFFICIAL_DATE)
    with zipfile.ZipFile(vpk_tmp) as z:
        if z.testzip() is not None:
            raise StepFailed("package: the VPK is damaged after setting its member dates")
    vpk_sha = sha256_file(vpk_tmp)
    dest_dir = out_dir(ctx)
    try:
        os.makedirs(dest_dir, exist_ok=True)
        dest = os.path.join(dest_dir, vpk_name)
        shutil.copyfile(vpk_tmp, dest + ".part")
        os.replace(dest + ".part", dest)
    except OSError as e:
        fallback = ctx.path("out")
        ctx.warn("package: cannot write to %s (%s); writing to %s instead" % (dest_dir, e, fallback))
        dest_dir = fallback
        os.makedirs(dest_dir, exist_ok=True)
        dest = os.path.join(dest_dir, vpk_name)
        shutil.copyfile(vpk_tmp, dest)
    report = os.path.join(dest_dir, "build_report.txt")
    text = build_report(ctx, b, {"title_id": title, "app_ver": app_ver, "vpk": vpk_name, "vpk_sha256": vpk_sha,
                                 "vpk_size": os.path.getsize(vpk_tmp), "pictures": len(pics) // 2})
    with open(report, "w", encoding="utf-8", newline="\r\n" if os.name == "nt" else "\n") as f:
        f.write(text)
    ctx.write_stamp("package", {"key": step_key(ctx, "package"), "vpk": dest, "vpk_sha256": vpk_sha, "report": report})
    ctx.log("package: ok\n  VPK:    %s\n  report: %s" % (dest, report))


def _no_local_paths(ctx, text):
    """text with the root, the disc image's folder, the source tree and the home folder replaced by placeholders."""
    subs = [(ctx.root, "<root>"), (ctx.source, "<source>"), (os.path.expanduser("~"), "<home>")]
    if ctx.iso:
        subs.append((os.path.dirname(ctx.iso), "<disc folder>"))
    subs = [(os.path.abspath(p), name) for p, name in subs if p and len(os.path.abspath(p)) > 3]
    for p, name in sorted(subs, key=lambda x: -len(x[0])):
        for form in {p, p.replace("\\", "/"), p.replace("/", "\\")}:
            text = re.sub(re.escape(form), lambda _m, n=name: n, text, flags=re.I)
    return text


def build_report(ctx, b, pkg):
    pins = ctx.pins
    st = {s: ctx.stamp(s) or {} for s in STEPS}
    official = pins.get("package", {}).get("official_eboot_sha256", "")
    lines = ["Burnout 3 for PS Vita - build report",
             "=====================================",
             "made %s by tools/release/bootstrap.py" % datetime.datetime.now().strftime("%Y-%m-%d %H:%M"),
             "",
             "RESULT",
             "  %s  %s (%d bytes)" % (pkg["vpk_sha256"], pkg["vpk"], pkg["vpk_size"]),
             "  %s  eboot.bin (%d bytes)" % (b["eboot_sha256"], b["eboot_size"]),
             "  title ID %s, APP_VER %s, version stamp %s (%s)" % (pkg["title_id"], pkg["app_ver"], b["version"],
                                                                  b["build_date"]),
             ]
    if b.get("elf_sha256"):
        lines.append("  %s  ELF (before vita-elf-create)" % b["elf_sha256"])
    if _is_sha256(official):
        same = official == b["eboot_sha256"]
        lines.append("  official eboot.bin sha256 %s: %s" % (official, "SAME (this build equals the official one)"
                                                                       if same else "DIFFERENT"))
    else:
        lines.append("  official eboot.bin sha256: not published in toolchain.json")
    lines += ["", "INPUTS",
              "  %s  %s from your disc" % (st["iso"].get("sha256", "?"), ELF_NAME)]
    for name, t in sorted((st["toolchain"].get("tools") or {}).items()):
        lines.append("  %s  %s %s%s" % (t.get("sha256", "(installed copy, version_info checked)"), name,
                                        t.get("version", ""), "" if t.get("sha256") else ""))
    d = st["decomp"]
    lines.append("  %s  decomp %s tree (b3vb-tree-v1, %s files, checked by %s)"
                 % (d.get("tree_sha256", "?"), d.get("commit", "?"), d.get("files", "?"), d.get("checked_by", "?")))
    p = st["portlibs"]
    lines.append("  %s  port-libs tree (%s files, %s, %s)" % (p.get("tree_sha256", "?"), p.get("files", "?"),
                                                             p.get("origin", "?"),
                                                             "pinned" if p.get("pinned") else "NOT PINNED"))
    lines.append("  %s  public source tree (b3vb-tree-v1, %s files)" % (p.get("source_tree_sha256", "?"),
                                                                       p.get("source_files", "?")))
    r = st["regen"]
    lines.append("  %s  release/manifest/gen.sha256 (all %s generated files matched)" % (r.get("manifest_sha256", "?"),
                                                                                          r.get("files", "?")))
    if ctx.warnings:   # warnings name local folders; the report may be shared, so they are written without them
        lines += ["", "WARNINGS"] + ["  " + _no_local_paths(ctx, w) for w in ctx.warnings]
    lines += ["", "INSTALL",
              "  Install the VPK with VitaShell, then copy all files of your disc to ux0:data/burnout3/disc/",
              "  (see the release README). The VPK holds eboot.bin and param.sfo only: no game file.", ""]
    return "\n".join(lines)


# --------------------------------------------------------------------------
# step keys: a stamp counts only while the inputs it was made from are unchanged

def step_key(ctx, step):
    if step == "iso":
        k = {"elf": RETAIL_ELF_SHA256}
    elif step == "toolchain":
        k = {"tools": ctx.pins.get("tools"), "vitasdk": os.path.abspath(ctx.opt("vitasdk")) if ctx.opt("vitasdk") else None}
    elif step == "decomp":
        k = {"decomp": ctx.pins.get("decomp"), "local": ctx.opt("decomp_dir")}
    elif step == "portlibs":
        k = {"portlibs": ctx.pins.get("portlibs"), "local": ctx.opt("portlibs_dir"),
             "source": source_tree_hash(ctx.source)[0]}
    elif step == "regen":
        man = _gen_manifest(ctx)
        k = {"manifest": sha256_file(man) if os.path.isfile(man) else None}
    elif step == "build":
        k = {"version": release_version(ctx)[:2]}
    elif step == "package":
        b = ctx.stamp("build") or {}
        k = {"eboot": b.get("eboot_sha256"), "package": ctx.pins.get("package"), "out": out_dir(ctx),
             "sce_sys": [[name, sha256_file(p)] for p, name in picture_files(ctx)]}
    else:
        k = {}
    return sha256_bytes(json.dumps(k, sort_keys=True).encode("utf-8"))


def outputs_present(ctx, step, st):
    if step == "iso":
        return os.path.isfile(elf_path(ctx)) and sha256_file(elf_path(ctx)) == RETAIL_ELF_SHA256
    if step == "toolchain":
        return all(os.path.isdir(t.get("home", "")) for t in (st.get("tools") or {}).values())
    if step == "decomp":
        return os.path.isfile(ctx.path("decomp", "orig", ELF_NAME)) and os.path.isfile(ctx.path("decomp", "SNAPSHOT"))
    if step == "portlibs":
        return os.path.isfile(os.path.join(ctx.src, "tools", "release", "portlibs_manifest.txt"))
    if step == "regen":
        return all(os.path.isdir(os.path.join(ctx.src, "gen", d)) for d in ("native", "native_nm"))
    if step == "build":
        e = st.get("eboot", "")
        return os.path.isfile(e) and sha256_file(e) == st.get("eboot_sha256")
    if step == "package":
        v = st.get("vpk", "")
        return os.path.isfile(v) and sha256_file(v) == st.get("vpk_sha256")
    return False


def step_done(ctx, step):
    st = ctx.stamp(step)
    try:
        if not st or st.get("key") != step_key(ctx, step):
            return False
        return outputs_present(ctx, step, st)
    except (StepFailed, OSError):
        return False


STEP_FUNCS = {
    "iso": step_iso,
    "toolchain": step_toolchain,
    "decomp": step_decomp,
    "portlibs": step_portlibs,
    "regen": step_regen,
    "build": step_build,
    "package": step_package,
}


# --------------------------------------------------------------------------

_UNSAFE_PATH = re.compile(r"[^A-Za-z0-9_.:\\/-]")


# The longest root the build works from. The mingw-built tools (gcc, ninja) and Python cannot open paths of 260 or more
# characters unless Windows' long paths are switched on, so every path the build opens must stay at 259 or less.
# The deepest one is a generated unit's .obj.d after CMake's hash shortening: root + 173 characters. Measured
# 2026-12-21: a full build from a 79-character root gave the reference eboot byte for byte; gcc still compiles that unit
# from 86 (.d 259) and fails from 87 ("opening dependency file"); CMake warns over CMAKE_OBJECT_PATH_MAX (250) from 80,
# so 79 is the longest root without that warning, with 7 characters spare.
ROOT_MAX_LEN = 79
BUILD_PATH_MAX = 259


def path_is_safe(path, max_len=None):
    """A root the cross tools handle: ASCII letters/digits/_.-, no spaces, at most ROOT_MAX_LEN characters."""
    return not _UNSAFE_PATH.search(path) and len(path) <= (max_len or ROOT_MAX_LEN)


def root_problem(path):
    """Why a root cannot be used (None when it can)."""
    if _UNSAFE_PATH.search(path):
        bad = sorted(set(_UNSAFE_PATH.findall(path)))
        return "it has characters the Vita compilers cannot handle (%s: only A-Z a-z 0-9 _ . - and \\ are allowed)" % (
            " ".join("space" if c == " " else c for c in bad))
    if len(path) > ROOT_MAX_LEN:
        return ("it is %d characters long; at most %d work (the build's deepest files would pass Windows' 260-character "
                "path limit)" % (len(path), ROOT_MAX_LEN))
    return None


def long_build_paths(build):
    """The object paths in a configured build.ninja (CMake's real names, after its own shortening) that would pass
    BUILD_PATH_MAX with their .d file: [(length, path)], longest first."""
    try:
        with open(os.path.join(build, "build.ninja"), encoding="utf-8", errors="replace") as f:
            text = f.read()
    except OSError:
        return []
    bad = []
    for rel in set(re.findall(r"^build ([^:\n]+?\.obj):", text, re.M)):
        full = os.path.join(build, rel.replace("$ ", " ").replace("$:", ":"))
        if len(full) + 2 > BUILD_PATH_MAX:
            bad.append((len(full) + 2, full))
    return sorted(bad, reverse=True)


ROOT_MARKER = ".b3vb-root"
# what the bootstrap (and build_from_iso.bat's embeddable Python) put directly into a root
_ROOT_NAMES = {ROOT_MARKER, "bootstrap.log", "stamps", "logs", "elf", "downloads", "ext", "decomp", "decomp.unpack",
               "portlibs", "src", "gen.new", "gen.new.work", "package", "out"}
_ROOT_PYTHON = re.compile(r"^python-[0-9.]+(-embed-amd64\.zip)?$")


def root_is_ours(root):
    """True when root may be used: it does not exist yet, is empty, or holds only what an earlier run made (and that
    run's marker, log or stamps). The steps delete and replace folders below the root (src/, decomp/, ext/...), so a
    folder that holds anything else (a mistyped --root such as D:\\ or a project folder) is never used."""
    if not os.path.lexists(root):
        return True
    if not os.path.isdir(root) or os.path.islink(root):
        return False
    names = {n for n in os.listdir(root) if not _ROOT_PYTHON.match(n)}
    if not names:
        return True
    return names <= _ROOT_NAMES and bool(names & {ROOT_MARKER, "bootstrap.log", "stamps"})


def default_root():
    """<this folder>/build; when the compilers cannot work there (root_problem), a short plain folder elsewhere."""
    here = os.path.join(REPO, "build")
    if path_is_safe(here):
        return here
    base = os.environ.get("LOCALAPPDATA") or os.path.expanduser("~")
    first = os.path.join(base, "b3vb")
    if path_is_safe(first):
        return first
    drive = os.environ.get("SystemDrive", "C:") if os.name == "nt" else os.path.expanduser("~")
    return os.path.join(drive + os.sep if os.name == "nt" else drive, "b3vb")


def space_needed_gb(ctx, steps, redo=False):
    """GB the steps about to run still need on the root's drive (steps already done count nothing), plus the margin;
    0 when nothing is left to do."""
    todo = [s for s in steps if redo or not step_done(ctx, s)]
    return sum(STEP_SPACE_GB.get(s, 0) for s in todo) + (FREE_SPACE_MARGIN_GB if todo else 0)


def preflight(ctx, steps=STEPS, redo=False):
    """False (and a message) when the root's drive has less free space than the steps about to run need; --force
    continues anyway with a warning."""
    try:
        free = shutil.disk_usage(ctx.root).free / (1 << 30)
    except OSError:
        return True
    need = space_needed_gb(ctx, steps, redo)
    if free >= need:
        return True
    msg = ("only %.1f GB is free on the drive of %s; the steps still to run need about %.1f GB (a full run about "
           "%d GB). A full disk would stop a step part way." % (free, ctx.root, need, FREE_SPACE_GB))
    if ctx.opt("force"):
        ctx.warn(msg + " Continuing because of --force.")
        return True
    ctx.log("STOPPED before starting: " + msg + "\nFree some space, or choose a work folder on another drive (--root "
            "D:\\b3vb; build_from_iso.bat: set B3VB_WORK=D:\\b3vb), then run again. --force skips this check.")
    return False


def parse_args(argv):
    ap = argparse.ArgumentParser(description="Build the PS Vita VPK from your own disc image.")
    ap.add_argument("iso", nargs="?", help="your NTSC-U Burnout 3 disc image (.iso)")
    ap.add_argument("--root", "--work", dest="root", default=None,
                    help="work folder (default: build in this source folder; short, ASCII, no spaces)")
    ap.add_argument("--from", dest="start", choices=STEPS, help="start at this step")
    ap.add_argument("--only", choices=STEPS, help="run only this step")
    ap.add_argument("--redo", action="store_true", help="ignore the stamps of the steps that run")
    ap.add_argument("--list", action="store_true", help="show the steps and their state")
    ap.add_argument("--out", default=None, help="folder for the VPK and build_report.txt (default: release in this folder)")
    ap.add_argument("--jobs", type=int, default=None, help="parallel compile jobs (default: cores, limited by RAM)")
    ap.add_argument("--cache", action="append", default=[],
                    help="a folder of already downloaded archives (used when their sha256 matches); repeatable")
    ap.add_argument("--keep-downloads", action="store_true", help="keep the toolchain archives after unpacking")
    ap.add_argument("--vitasdk", default=None, help="use this installed VitaSDK (its version_info.txt must match)")
    ap.add_argument("--elf", default=None, help="an already extracted SLUS_210.50 instead of the disc image")
    ap.add_argument("--decomp-dir", default=None, help="a local copy of the pinned decomp (folder or zip)")
    ap.add_argument("--portlibs-dir", default=None, help="a local port-libs export (folder or zip)")
    ap.add_argument("--source", default=None, help="the port's source tree to build (default: this tree)")
    ap.add_argument("--version", default=None, help="override the version stamp (the eboot is then unofficial)")
    ap.add_argument("--build-date", default=None, help="override the stamp's date YYYY-MM-DD")
    ap.add_argument("--sce-sys", default=None, help="LiveArea pictures of your own (icon0.png, livearea/) instead of vita/livearea")
    ap.add_argument("--force", action="store_true", help="continue even when the free disk space check fails")
    ap.add_argument("--stop-after", choices=STEPS, default=None,
                    help="stop after this step (the next run continues from the step after it)")
    ap.add_argument("--pins", default=MANIFEST, help=argparse.SUPPRESS)
    ap.add_argument("--allow-foreign-host", action="store_true", help=argparse.SUPPRESS)
    return ap.parse_args(argv)


def run(argv=None):
    a = parse_args(argv)
    for s in (sys.stdout, sys.stderr):
        try:
            s.reconfigure(errors="backslashreplace")
        except (AttributeError, ValueError):
            pass
    root = a.root or default_root()
    here = os.path.join(REPO, "build")
    if not a.root and root != here:
        print("This folder cannot be used for the build itself: %s.\nWorking in %s instead. The finished VPK still goes "
              "to %s." % (root_problem(here), root, os.path.abspath(a.out or os.path.join(a.source or REPO, "release"))))
    if not path_is_safe(os.path.abspath(root)):
        why = root_problem(os.path.abspath(root)) or "it cannot be used"
        print("The work folder %s cannot be used: %s.\nThe Vita compilers need a plain path of at most %d characters. "
              "Choose one with --root, e.g. --root C:\\b3vb\n(build_from_iso.bat: set B3VB_WORK=C:\\b3vb before "
              "running it)." % (os.path.abspath(root), why, ROOT_MAX_LEN))
        return 2
    if not root_is_ours(os.path.abspath(root)):
        print("The work folder %s already holds other files. The bootstrap deletes and replaces folders inside its\n"
              "work folder, so it only uses a new or empty folder (or one an earlier run made). Choose another with\n"
              "--root, e.g. --root C:\\b3vb" % os.path.abspath(root))
        return 2
    try:
        os.makedirs(root, exist_ok=True)
        marker = os.path.join(root, ROOT_MARKER)
        if not os.path.isfile(marker):
            with open(marker, "w", encoding="utf-8", newline="\n") as f:
                f.write("work folder of tools/release/bootstrap.py; everything here may be deleted and remade\n")
        ctx = Ctx(root, a.iso, a, pins_path=a.pins, source=a.source or REPO)
    except OSError as e:
        print("cannot use the work folder %s: %s\nChoose another short plain folder with --root (build_from_iso.bat: "
              "set B3VB_WORK=D:\\b3vb)." % (root, e))
        return 1
    try:
        if a.list:
            for s in STEPS:
                print("%-10s %s" % (s, "done" if step_done(ctx, s) else "-"))
            return 0
        steps = [a.only] if a.only else list(STEPS[STEPS.index(a.start):] if a.start else STEPS)
        if a.stop_after and not a.only:
            steps = [s for s in steps if STEPS.index(s) <= STEPS.index(a.stop_after)]
        ctx.log("bootstrap: root %s, steps %s (log %s)" % (ctx.root, ", ".join(steps), ctx.log_path))
        if not preflight(ctx, steps, a.redo):
            return 1
        # a source tree that cannot fetch its port-libs says so before anything is downloaded
        if "portlibs" in steps and not a.portlibs_dir and (a.redo or not step_done(ctx, "portlibs")):
            try:
                portlibs_download(ctx)
            except StepFailed as e:
                ctx.log("STOPPED before starting: %s" % e)
                return 2

        for s in steps:
            if a.redo:
                ctx.clear_stamp(s)
            if step_done(ctx, s):
                ctx.log("%s: already done" % s)
                continue
            for later in STEPS[STEPS.index(s) + 1:]:   # a step that runs again invalidates what was made from it
                ctx.clear_stamp(later)
            try:
                STEP_FUNCS[s](ctx)
            except StepFailed as e:
                ctx.log("FAILED at step '%s':\n%s" % (s, e))
                return 1
            except OSError as e:  # disk full, permission denied, file in use: say so, no traceback
                ctx.log("FAILED at step '%s': %s" % (s, e))
                if os.name == "nt" and isinstance(e, PermissionError):
                    ctx.log("A file was in use or access was denied. If an antivirus (e.g. Windows Defender) is "
                            "scanning the work folder, wait a minute and run again.")
                return 1
            except Exception as e:  # noqa: BLE001 - an unexpected error: short message, traceback in the log only
                import traceback
                ctx._log.write(traceback.format_exc())
                ctx.log("FAILED at step '%s': unexpected %s: %s\nRun again; if it fails the same way, report it with "
                        "bootstrap.log (it holds the details)." % (s, type(e).__name__, e))
                return 1
        if a.stop_after and not a.only and a.stop_after != STEPS[-1]:
            ctx.log("bootstrap: stopped after step '%s' (--stop-after); run again without it to continue" % a.stop_after)
        ctx.log("bootstrap: all requested steps finished")
        return 0
    except KeyboardInterrupt:
        ctx.log("bootstrap: stopped. Run it again to continue where it stopped.")
        return 130
    finally:
        ctx.close()


if __name__ == "__main__":
    sys.exit(run())
