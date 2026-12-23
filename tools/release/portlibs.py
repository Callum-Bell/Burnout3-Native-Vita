#!/usr/bin/env python3
"""Port-libs: the hand-written game-derived files that live beside the decomp, not in the public source tree.

    python -I tools/release/portlibs.py export  --out <dir> [--version V] [--commit REV] [--force] [--dry-run]
                                                [--list <file>]
    python -I tools/release/portlibs.py verify  <portlibs dir> [--expect <tree sha256>] [--tree <source tree>]
    python -I tools/release/portlibs.py overlay <portlibs dir> <source tree> [--expect <tree sha256>] [--dry-run]

export   (maintainer) copies every git-tracked file that tools/release/portlibs_manifest.txt allows into <dir>, at its
         repo path, and writes the two metadata files:
           PORTLIBS.sha256   "<sha256>  <repo path>" per file, sorted by path, LF line ends (sha256sum format)
           PORTLIBS_VERSION  "portlibs <version>", "source <commit>", "files <n>", "tree_sha256 <hash>"
         The tree hash is the sha256 of PORTLIBS.sha256's bytes. Every exported file must be denied by
         public_manifest.txt (the public tree and port-libs never overlap); export stops otherwise.
verify   re-hashes every listed file of a port-libs folder and checks the tree hash (and --expect, the pinned value);
         a file outside the list (other than the metadata, README/LICENSE and .git) fails it. With --tree it checks
         instead that the source tree holds every port-libs file with the listed hash (after an overlay).
overlay  verify, then copy each listed file into <source tree> at its repo path. A path must be allowed by the source
         tree's own tools/release/portlibs_manifest.txt (a port-libs folder can never write anywhere else). A file
         already there with the same bytes is left alone; one with other bytes stops the overlay before anything
         is written (never overwritten).

Exit code 0 on success, 1 on any check failure, 2 on usage errors. Stdlib only; run with python -I.
"""

import argparse
import hashlib
import os
import re
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:          # python -I does not add the script's folder; this folder is ours
    sys.path.insert(0, HERE)

import export_public as ep  # noqa: E402  (Manifest, repo_root, tracked_files)

MANIFEST = os.path.join(HERE, "portlibs_manifest.txt")
PUBLIC_MANIFEST = os.path.join(HERE, "public_manifest.txt")
MANIFEST_REL = "tools/release/portlibs_manifest.txt"
SUMS = "PORTLIBS.sha256"
VERSION = "PORTLIBS_VERSION"
MARKER = ".portlibs_export"
# top-level names a port-libs folder may hold besides the listed files
EXTRA_OK = {SUMS, VERSION, MARKER, "README.md", "README.txt", "LICENSE", "LICENSE.md", "LICENSE.txt",
            ".gitattributes", ".gitignore", ".git"}

_SUM_RE = re.compile(r"^([0-9a-f]{64})  (\S(?:.*\S)?)$")


class Fail(Exception):
    pass


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def safe_rel(rel):
    """A repo-relative POSIX path with no '..', no drive, no backslash, no empty or dot components."""
    if not rel or rel.startswith("/") or "\\" in rel or ":" in rel or "\0" in rel:
        return False
    return all(p not in ("", ".", "..") for p in rel.split("/"))


def native(root, rel):
    return os.path.join(root, *rel.split("/"))


# --------------------------------------------------------------------------- the sums file

def sums_text(rows):
    return "".join("%s  %s\n" % (h, rel) for rel, h in sorted(rows.items()))


def read_sums(folder):
    """{rel: sha256} from <folder>/PORTLIBS.sha256, and the file's own sha256 (the tree hash)."""
    p = os.path.join(folder, SUMS)
    if not os.path.isfile(p):
        raise Fail("no %s in %s (not a port-libs folder)" % (SUMS, folder))
    with open(p, "rb") as f:
        raw = f.read()
    rows = {}
    prev = None
    for n, line in enumerate(raw.split(b"\n"), 1):
        if not line:
            continue
        try:
            s = line.decode("utf-8")
        except UnicodeDecodeError:
            raise Fail("%s:%d: not UTF-8" % (SUMS, n))
        m = _SUM_RE.match(s)
        if not m:
            raise Fail("%s:%d: bad line %r" % (SUMS, n, s))
        h, rel = m.group(1), m.group(2)
        if not safe_rel(rel):
            raise Fail("%s:%d: unsafe path %r" % (SUMS, n, rel))
        if prev is not None and rel <= prev:
            raise Fail("%s:%d: not sorted / duplicate path %r" % (SUMS, n, rel))
        prev = rel
        rows[rel] = h
    if not rows:
        raise Fail("%s lists no files" % SUMS)
    if raw != sums_text(rows).encode("utf-8"):
        raise Fail("%s is not in canonical form (LF line ends, '<sha256>  <path>')" % SUMS)
    return rows, hashlib.sha256(raw).hexdigest()


# --------------------------------------------------------------------------- export

def git_head(repo):
    r = subprocess.run(["git", "-C", repo, "rev-parse", "HEAD"], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    return r.stdout.decode().strip() if r.returncode == 0 else "unknown"


def git_dirty(repo, paths):
    if not paths:
        return False
    r = subprocess.run(["git", "-C", repo, "status", "--porcelain", "--"] + paths,
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    return bool(r.stdout.strip())


def select(repo, man, pub, entries=None):
    """[(rel)] the manifest allows, and a list of problems (overlap with the public tree, links)."""
    chosen, problems = [], []
    for mode, rel in (entries if entries is not None else ep.tracked_files(repo)):
        decision, _ = man.decide(rel)
        if decision != "export":
            continue
        if mode in ("120000", "160000"):
            problems.append("%s: a symlink / submodule cannot be a port-libs file" % rel)
            continue
        if pub.decide(rel)[0] == "export":
            problems.append("%s: allowed by both portlibs_manifest.txt and public_manifest.txt (the trees must not overlap)" % rel)
            continue
        chosen.append(rel)
    return sorted(chosen), problems


def cmd_export(a):
    repo = ep.repo_root(a.repo or HERE)
    man = ep.Manifest(a.manifest)
    pub = ep.Manifest(a.public_manifest)
    src_commit = ep.CommitFiles(repo, a.commit) if a.commit else None
    files, problems = select(repo, man, pub, src_commit.files() if src_commit else None)
    if problems:
        for p in problems:
            print("error: " + p)
        return 1
    if not files:
        print("error: the manifest selects no tracked file")
        return 1
    out = os.path.abspath(a.out)
    if os.path.commonpath([out, os.path.abspath(repo)]) == os.path.abspath(repo):
        print("error: --out must be outside the repo")
        return 2
    commit = src_commit.commit if src_commit else git_head(repo)
    dirty = False if src_commit else git_dirty(repo, files)
    version = a.version or commit[:12] + ("-dirty" if dirty else "")
    rows, missing, nbytes, blobs = {}, [], 0, {}
    for rel in files:
        if src_commit:
            blobs[rel] = src_commit.read(rel)
            rows[rel] = hashlib.sha256(blobs[rel]).hexdigest()
            nbytes += len(blobs[rel])
            continue
        src = native(repo, rel)
        if not os.path.isfile(src):
            missing.append(rel)
            continue
        rows[rel] = sha256_file(src)
        nbytes += os.path.getsize(src)
    if src_commit:
        src_commit.close()
    if missing:
        for rel in missing:
            print("error: tracked but missing in the work tree: " + rel)
        return 1
    text = sums_text(rows)
    tree = hashlib.sha256(text.encode("utf-8")).hexdigest()
    if a.list:
        with open(a.list, "w", encoding="utf-8", newline="\n") as f:
            f.write(text)
    if not a.dry_run:
        if os.path.exists(out) and (not os.path.isdir(out) or os.listdir(out)):
            if not a.force or not os.path.isfile(os.path.join(out, MARKER)):
                print("error: --out is not empty (--force replaces an earlier export that has the %s marker): %s"
                      % (MARKER, out))
                return 2
            shutil.rmtree(out)
        os.makedirs(out, exist_ok=True)
        with open(os.path.join(out, MARKER), "w", encoding="utf-8", newline="\n") as f:
            f.write("written by tools/release/portlibs.py export; delete before publishing\n")
        for rel in files:
            dst = native(out, rel)
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            if src_commit:
                with open(dst, "wb") as f:
                    f.write(blobs[rel])
            else:
                shutil.copyfile(native(repo, rel), dst)
            if sha256_file(dst) != rows[rel]:
                print("error: copy of %s changed while exporting" % rel)
                return 1
        with open(os.path.join(out, SUMS), "w", encoding="utf-8", newline="\n") as f:
            f.write(text)
        with open(os.path.join(out, VERSION), "w", encoding="utf-8", newline="\n") as f:
            f.write("portlibs %s\nsource %s%s\nfiles %d\ntree_sha256 %s\n"
                    % (version, commit, " (dirty)" if dirty else "", len(rows), tree))
    by_dir = {}
    for rel in files:
        top = "/".join(rel.split("/")[:2]) if rel.count("/") >= 2 else rel
        by_dir[top] = by_dir.get(top, 0) + 1
    print("port-libs files    %d (%d bytes)" % (len(rows), nbytes))
    for d, n in sorted(by_dir.items()):
        print("  %5d  %s" % (n, d))
    print("version            %s" % version)
    print("tree_sha256        %s" % tree)
    if dirty:
        print("warning: port-libs files differ from HEAD (uncommitted changes); do not publish this export")
    if not a.dry_run:
        print("-> %s" % out)
    return 0


# --------------------------------------------------------------------------- verify / overlay

def verify_folder(folder, expect=None):
    rows, tree = read_sums(folder)
    bad = []
    for rel, h in rows.items():
        p = native(folder, rel)
        if not os.path.isfile(p) or os.path.islink(p):
            bad.append("missing: " + rel)
        elif sha256_file(p) != h:
            bad.append("hash differs: " + rel)
    listed = set(rows)
    for dirpath, dirnames, filenames in os.walk(folder):
        reldir = os.path.relpath(dirpath, folder).replace(os.sep, "/")
        if reldir == ".":
            dirnames[:] = [d for d in dirnames if d != ".git"]
        for fn in filenames:
            rel = fn if reldir == "." else reldir + "/" + fn
            if rel in listed or (reldir == "." and fn in EXTRA_OK):
                continue
            bad.append("not listed in %s: %s" % (SUMS, rel))
    if expect and tree != expect.lower():
        bad.append("tree sha256 %s, expected %s" % (tree, expect.lower()))
    if bad:
        raise Fail("port-libs folder %s fails its check:\n  " % folder + "\n  ".join(bad[:40])
                   + ("\n  ... %d more" % (len(bad) - 40) if len(bad) > 40 else ""))
    return rows, tree


def verify_tree(folder, tree_dir, expect=None):
    rows, tree = read_sums(folder)
    if expect and tree != expect.lower():
        raise Fail("tree sha256 %s, expected %s" % (tree, expect.lower()))
    bad = []
    for rel, h in rows.items():
        p = native(tree_dir, rel)
        if not os.path.isfile(p):
            bad.append("missing: " + rel)
        elif sha256_file(p) != h:
            bad.append("hash differs: " + rel)
    if bad:
        raise Fail("source tree %s does not hold port-libs %s:\n  " % (tree_dir, tree[:16]) + "\n  ".join(bad[:40]))
    return rows, tree


def cmd_verify(a):
    if a.tree:
        rows, tree = verify_tree(a.portlibs, a.tree, a.expect)
        print("ok: %s holds all %d port-libs files (tree_sha256 %s)" % (a.tree, len(rows), tree))
    else:
        rows, tree = verify_folder(a.portlibs, a.expect)
        print("ok: %d files, tree_sha256 %s" % (len(rows), tree))
    return 0


def cmd_overlay(a):
    rows, tree = verify_folder(a.portlibs, a.expect)
    tree_dir = os.path.abspath(a.tree)
    man_path = os.path.join(tree_dir, *MANIFEST_REL.split("/"))
    if not os.path.isfile(man_path):
        raise Fail("%s has no %s (not a port source tree)" % (tree_dir, MANIFEST_REL))
    man = ep.Manifest(man_path)
    refused = [rel for rel in rows if man.decide(rel)[0] != "export"]
    if refused:
        raise Fail("port-libs lists paths the source tree's %s does not allow:\n  %s"
                   % (MANIFEST_REL, "\n  ".join(refused[:40])))
    todo, same, clash = [], 0, []
    for rel, h in sorted(rows.items()):
        dst = native(tree_dir, rel)
        if os.path.lexists(dst):
            if os.path.islink(dst) or not os.path.isfile(dst):
                clash.append("%s (not a regular file)" % rel)
            elif sha256_file(dst) == h:
                same += 1
            else:
                clash.append("%s (other bytes)" % rel)
        else:
            todo.append(rel)
    if clash:
        raise Fail("overlay refused: files in the source tree differ from port-libs (never overwritten):\n  "
                   + "\n  ".join(clash[:40]))
    if not a.dry_run:
        for rel in todo:
            dst = native(tree_dir, rel)
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            tmp = dst + ".portlibs.part"
            shutil.copyfile(native(a.portlibs, rel), tmp)
            if sha256_file(tmp) != rows[rel]:
                os.remove(tmp)
                raise Fail("copy of %s does not match its hash" % rel)
            os.replace(tmp, dst)
    print("overlay%s: %d files copied, %d already identical, tree_sha256 %s -> %s"
          % (" (dry run)" if a.dry_run else "", len(todo), same, tree, tree_dir))
    return 0


# --------------------------------------------------------------------------- main

def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    e = sub.add_parser("export", help="maintainer: write the port-libs folder from the repo's tracked files")
    e.add_argument("--out", required=True)
    e.add_argument("--repo", default=None, help="repo root (default: the repo this script is in)")
    e.add_argument("--manifest", default=MANIFEST)
    e.add_argument("--public-manifest", default=PUBLIC_MANIFEST)
    e.add_argument("--version", default=None, help="the PORTLIBS_VERSION name (default: the commit's short hash)")
    e.add_argument("--force", action="store_true", help="replace an earlier export (marker required)")
    e.add_argument("--dry-run", action="store_true")
    e.add_argument("--list", default=None, help="also write the sums text to this file")
    e.add_argument("--commit", default=None, help="export this commit's files (default: the work tree)")
    v = sub.add_parser("verify", help="check a port-libs folder (or, with --tree, an overlaid source tree)")
    v.add_argument("portlibs")
    v.add_argument("--expect", default=None, help="the pinned tree sha256")
    v.add_argument("--tree", default=None)
    o = sub.add_parser("overlay", help="verify, then copy the port-libs files into a source tree")
    o.add_argument("portlibs")
    o.add_argument("tree")
    o.add_argument("--expect", default=None, help="the pinned tree sha256")
    o.add_argument("--dry-run", action="store_true")
    a = ap.parse_args(argv)
    try:
        return {"export": cmd_export, "verify": cmd_verify, "overlay": cmd_overlay}[a.cmd](a)
    except Fail as ex:
        print("error: %s" % ex)
        return 1
    except SystemExit:
        raise
    except OSError as ex:
        print("error: %s" % ex)
        return 1


if __name__ == "__main__":
    sys.exit(main())
