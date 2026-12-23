#!/usr/bin/env python3
"""Build a clean public source tree from the repo's tracked files.

    python -I tools/release/export_public.py --out <dir> [--manifest tools/release/public_manifest.txt]
                                             [--commit <rev>] [--force] [--dry-run] [--list <file>]

The denied hand-written game-derived files the build needs go into the separate port-libs tree
(``python -I tools/release/portlibs.py export --out <dir>``; tools/release/portlibs_manifest.txt).

Only files git tracks (``git ls-files``) are considered, so untracked build folders, local
settings and anything in .gitignore never leak. A file is copied when it matches an allow rule
of the manifest and no deny rule (see public_manifest.txt for the syntax). Bytes are copied
as-is (no line-ending changes). Symlinks and submodules are skipped and counted.
With --commit the files and their bytes come from that commit (``git ls-tree`` / ``git cat-file``:
the blobs exactly as committed, as ``git archive`` gives them) instead of the index and work tree.

The output folder must be empty or missing. With --force an existing output folder is
deleted first, but only if it carries the marker file this script writes (``.public_export``),
so a mistyped --out can never wipe an unrelated folder. Drop the marker before ``git init`` /
``git archive`` of the exported tree.

Stdlib only. Run with ``python -I``.
"""

import argparse
import os
import re
import shutil
import subprocess
import sys

MARKER = ".public_export"
HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_MANIFEST = os.path.join(HERE, "public_manifest.txt")
# the port-libs tree's rules (tools/release/portlibs.py): denied files it ships are reported apart from the unshipped
PORTLIBS_MANIFEST = os.path.join(HERE, "portlibs_manifest.txt")


# --------------------------------------------------------------------------- manifest

def glob_to_regex(glob):
    """Translate a manifest glob to a compiled regex over POSIX repo paths."""
    dir_rule = glob.endswith("/")
    g = glob.rstrip("/")
    out = []
    i = 0
    while i < len(g):
        c = g[i]
        if g.startswith("**/", i):
            out.append("(?:.*/)?")
            i += 3
        elif g.startswith("**", i):
            out.append(".*")
            i += 2
        elif c == "*":
            out.append("[^/]*")
            i += 1
        elif c == "?":
            out.append("[^/]")
            i += 1
        else:
            out.append(re.escape(c))
            i += 1
    body = "".join(out)
    if dir_rule:
        return re.compile("^" + body + "/.*$")
    # a plain file rule also matches a directory of that name (everything below it)
    return re.compile("^" + body + "(?:/.*)?$")


class Manifest:
    def __init__(self, path):
        self.path = path
        self.allow = []   # (glob, regex)
        self.deny = []
        self.hash_allow = []
        self.id_allow = []
        self.user_allow = []
        self.size_allow = []
        self.included = []
        self._read(path)

    def _read(self, path, depth=0):
        with open(path, "r", encoding="utf-8") as f:
            for n, raw in enumerate(f, 1):
                line = raw.strip()
                if not line or line.startswith("#"):
                    continue
                if line.startswith("include-optional "):
                    # another rule file beside this one, read in place when it exists (development-only rules)
                    name = line.split(None, 1)[1].strip()
                    if depth or "/" in name or "\\" in name or name.startswith("."):
                        raise SystemExit("%s:%d: include-optional takes a file name beside the manifest" % (path, n))
                    inc = os.path.join(os.path.dirname(os.path.abspath(path)), name)
                    if os.path.isfile(inc):
                        self.included.append(inc)
                        self._read(inc, depth + 1)
                elif line.startswith("+ ") or line.startswith("- "):
                    glob = line[2:].strip()
                    (self.allow if line[0] == "+" else self.deny).append((glob, glob_to_regex(glob)))
                elif line.startswith("hash-allow "):
                    h = line.split(None, 1)[1].strip().lower()
                    if not re.fullmatch(r"[0-9a-f]{8,}", h):
                        raise SystemExit("%s:%d: hash-allow needs >= 8 hex digits" % (path, n))
                    self.hash_allow.append(h)
                elif line.startswith("size-allow "):
                    self.size_allow.append(line.split(None, 1)[1].strip())
                elif line.startswith("user-allow "):
                    self.user_allow.append(line.split(None, 1)[1].strip().lower())
                elif line.startswith("id-allow "):
                    self.id_allow.append(line.split(None, 1)[1].strip())
                else:
                    raise SystemExit("%s:%d: cannot parse rule: %r" % (path, n, line))

    def denied_by(self, rel):
        for glob, rx in self.deny:
            if rx.match(rel):
                return glob
        return None

    def allowed_by(self, rel):
        for glob, rx in self.allow:
            if rx.match(rel):
                return glob
        return None

    def decide(self, rel):
        """('export', rule) | ('deny', rule) | ('unlisted', None)."""
        d = self.denied_by(rel)
        if d is not None:
            return "deny", d
        a = self.allowed_by(rel)
        if a is not None:
            return "export", a
        return "unlisted", None


# --------------------------------------------------------------------------- git

def repo_root(start):
    r = subprocess.run(["git", "-C", start, "rev-parse", "--show-toplevel"],
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if r.returncode != 0:
        raise SystemExit("not inside a git work tree: %s" % start)
    return r.stdout.decode("utf-8").strip()


def tracked_files(repo):
    """[(mode, path)] for every index entry (git ls-files -s -z)."""
    r = subprocess.run(["git", "-C", repo, "ls-files", "-s", "-z"],
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if r.returncode != 0:
        raise SystemExit("git ls-files failed: %s" % r.stderr.decode("utf-8", "replace"))
    out = []
    seen = set()
    for rec in r.stdout.split(b"\0"):
        if not rec:
            continue
        meta, path = rec.split(b"\t", 1)
        mode = meta.split()[0].decode()
        p = path.decode("utf-8")
        if p in seen:          # merge-conflict stages list a path more than once
            continue
        seen.add(p)
        out.append((mode, p))
    return out


class CommitFiles:
    """A commit's files: tracked_files()-style [(mode, path)] and each blob's bytes (no eol / filter conversion)."""

    def __init__(self, repo, rev):
        r = subprocess.run(["git", "-C", repo, "rev-parse", "--verify", "-q", rev + "^{commit}"],
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        if r.returncode != 0:
            raise SystemExit("no commit %s" % rev)
        self.repo, self.commit = repo, r.stdout.decode().strip()
        r = subprocess.run(["git", "-C", repo, "ls-tree", "-r", "-z", "--full-tree", self.commit],
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        if r.returncode != 0:
            raise SystemExit("git ls-tree failed: %s" % r.stderr.decode("utf-8", "replace"))
        self.entries, self.blob = [], {}
        for rec in r.stdout.split(b"\0"):
            if not rec:
                continue
            meta, path = rec.split(b"\t", 1)
            mode, _kind, sha = meta.decode().split()
            p = path.decode("utf-8")
            self.entries.append((mode, p))
            self.blob[p] = sha
        self._cat = None

    def files(self):
        return list(self.entries)

    def read(self, rel):
        if self._cat is None:
            self._cat = subprocess.Popen(["git", "-C", self.repo, "cat-file", "--batch"],
                                         stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        self._cat.stdin.write(self.blob[rel].encode() + b"\n")
        self._cat.stdin.flush()
        head = self._cat.stdout.readline().split()
        if len(head) != 3 or head[1] != b"blob":
            raise SystemExit("git cat-file: unexpected answer for %s: %r" % (rel, head))
        data = self._cat.stdout.read(int(head[2]))
        self._cat.stdout.read(1)        # the LF after the content
        return data

    def close(self):
        if self._cat is not None:
            self._cat.stdin.close()
            self._cat.wait()
            self._cat = None


# --------------------------------------------------------------------------- export

def prepare_out(out, force):
    if os.path.exists(out):
        if not os.path.isdir(out):
            raise SystemExit("--out exists and is not a folder: %s" % out)
        if os.listdir(out):
            if not force:
                raise SystemExit("--out is not empty (use --force to replace an earlier export): %s" % out)
            if not os.path.isfile(os.path.join(out, MARKER)):
                raise SystemExit("refusing to delete %s: it has no %s marker" % (out, MARKER))
            shutil.rmtree(out)
    os.makedirs(out, exist_ok=True)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--repo", default=None, help="repo root (default: the repo this script is in)")
    ap.add_argument("--out", required=True, help="output folder (empty or missing)")
    ap.add_argument("--manifest", default=DEFAULT_MANIFEST)
    ap.add_argument("--force", action="store_true", help="replace an earlier export (marker required)")
    ap.add_argument("--dry-run", action="store_true", help="decide and count, copy nothing")
    ap.add_argument("--list", default=None, help="write 'decision<TAB>rule<TAB>path' for every tracked file")
    ap.add_argument("--commit", default=None, help="export this commit's files (default: the index / work tree)")
    a = ap.parse_args(argv)

    repo = repo_root(a.repo or HERE)
    man = Manifest(a.manifest)
    src_commit = CommitFiles(repo, a.commit) if a.commit else None
    files = src_commit.files() if src_commit else tracked_files(repo)
    out = os.path.abspath(a.out)
    if os.path.commonpath([out, os.path.abspath(repo)]) == os.path.abspath(repo):
        raise SystemExit("--out must be outside the repo")

    counts = {"export": 0, "deny": 0, "unlisted": 0, "skipped-link": 0, "skipped-submodule": 0,
              "missing": 0}
    by_rule = {}
    rows = []
    nbytes = 0
    if not a.dry_run:
        prepare_out(out, a.force)
        with open(os.path.join(out, MARKER), "w", encoding="utf-8", newline="\n") as f:
            f.write("written by tools/release/export_public.py; delete before publishing\n")
    for mode, rel in files:
        if mode == "120000":
            counts["skipped-link"] += 1
            rows.append(("skipped-link", "", rel))
            continue
        if mode == "160000":
            counts["skipped-submodule"] += 1
            rows.append(("skipped-submodule", "", rel))
            continue
        decision, rule = man.decide(rel)
        counts[decision] += 1
        if decision == "deny":
            by_rule[rule] = by_rule.get(rule, 0) + 1
        rows.append((decision, rule or "", rel))
        if decision != "export" or a.dry_run:
            continue
        dst = os.path.join(out, *rel.split("/"))
        if src_commit:
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            with open(dst, "wb") as f:
                f.write(src_commit.read(rel))
        else:
            src = os.path.join(repo, *rel.split("/"))
            if not os.path.isfile(src):          # deleted in the work tree but still in the index
                counts["missing"] += 1
                continue
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            shutil.copyfile(src, dst)
        nbytes += os.path.getsize(dst)
    if src_commit:
        src_commit.close()

    if a.list:
        with open(a.list, "w", encoding="utf-8", newline="\n") as f:
            for row in rows:
                f.write("\t".join(row) + "\n")

    print("tracked files      %d%s" % (len(files), " (commit %s)" % src_commit.commit if src_commit else ""))
    for k in ("export", "deny", "unlisted", "missing", "skipped-link", "skipped-submodule"):
        print("%-18s %d" % (k, counts[k]))
    if not a.dry_run:
        print("exported bytes     %d (%.1f MB) -> %s" % (nbytes, nbytes / 1048576.0, out))
    print("denied by rule:")
    for rule, n in sorted(by_rule.items(), key=lambda kv: -kv[1]):
        print("  %6d  %s" % (n, rule))
    if os.path.isfile(PORTLIBS_MANIFEST):
        pl = Manifest(PORTLIBS_MANIFEST)
        denied = [r[2] for r in rows if r[0] == "deny"]
        in_pl = [p for p in denied if pl.decide(p)[0] == "export"]
        overlap = [r[2] for r in rows if r[0] == "export" and pl.decide(r[2])[0] == "export"]
        n_gen = sum(1 for p in denied if p.startswith("gen/") and p not in in_pl)
        print("of the denied: %d come from port-libs (portlibs_manifest.txt), %d are regenerated (gen/), %d are not shipped"
              % (len(in_pl), n_gen, len(denied) - len(in_pl) - n_gen))
        if overlap:
            print("ERROR: exported files that port-libs also lists (the trees must not overlap):")
            for p in overlap[:50]:
                print("  " + p)
            return 1
    unl = [r[2] for r in rows if r[0] == "unlisted"]
    if unl:
        # no rule names them: not part of the public tree (the PC build, mod kit, tests, development tools)
        by_top = {}
        for p in unl:
            top = "/".join(p.split("/")[:2]) if p.count("/") >= 2 else p
            by_top[top] = by_top.get(top, 0) + 1
        print("unlisted (not exported), by folder:")
        for top, n in sorted(by_top.items()):
            print("  %6d  %s" % (n, top))
    return 0


if __name__ == "__main__":
    sys.exit(main())
