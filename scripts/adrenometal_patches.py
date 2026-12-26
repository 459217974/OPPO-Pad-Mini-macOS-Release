#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""board/opd2515/adrenometal-patches: changes to the AdrenoMetal checkout of the pinned UniXNU commit.

scripts/setup_build.sh applies the patches, in name order, to the working tree of work/UniXNU/drivers/AdrenoMetal without
committing them, so the submodule's HEAD stays the UniXNU gitlink and UniXNU's plugin build records that commit as its
`component`. The component alone does not tell a patched build from one of the bare commit; the build's
`metal_source_sha256` (UniXNU scripts/build-adreno-metal-plugin.py: every .h, .mm, .cpp, .rs and .patch file outside tools/
and .git, by path and content) does, and source_digest() computes it here the same way.

check_tree() accepts a checkout whose working tree is exactly its HEAD with every patch applied: a patch that is missing or
applied only in part, and any other change (a modified, deleted or untracked file), are refused. A patch whose change HEAD
already contains (in_head: committed upstream while the board still lists it) needs nothing from the working tree.

apply_patch() and revert_patch() put one patch into and take it out of a working tree the way setup_build.sh does;
split_by_path() and revert_part() handle a patch that is in a working tree only in part, and unexpected_paths() compares
a working tree with HEAD plus a list of patches. scripts/ota_local_build.py uses them for unixnu-patches and
adrenometal-patches of the source it builds. The OTA builder
ships this file next to prepare_runtime_inputs.py, outside a repository, so callers there pass the patch directory.

Usage:
  python3 scripts/adrenometal_patches.py check [--unixnu work/UniXNU]
"""
from __future__ import annotations

import argparse
import hashlib
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PATCH_DIR = ROOT / "board/opd2515/adrenometal-patches"
SUBMODULE = Path("drivers/AdrenoMetal")


class PatchStateError(RuntimeError):
    pass


def patches(patch_dir: Path = PATCH_DIR) -> list[Path]:
    return sorted(patch_dir.glob("*.patch"))


def touched_paths(patch: Path) -> set[str]:
    """Every path a patch names, before and after."""
    paths: set[str] = set()
    for line in patch.read_text(encoding="utf-8", errors="replace").splitlines():
        match = re.match(r"^diff --git a/(\S+) b/(\S+)$", line)
        if match:
            paths.update(match.groups())
    return paths


def _git(checkout: Path, *args: str) -> bytes:
    result = subprocess.run(["git", "-C", str(checkout), *args], capture_output=True, check=False)
    if result.returncode:
        raise PatchStateError(f"git {' '.join(args)} in {checkout}: {result.stderr.decode(errors='replace').strip()}")
    return result.stdout


def changed_paths(checkout: Path, *, ignore_submodules: bool = False) -> set[str]:
    """Paths whose working tree differs from HEAD: modified, deleted, renamed (both names) and untracked files; with
    `ignore_submodules`, a submodule whose checkout moved or changed is left out."""
    args = ["status", "--porcelain=v1", "-z", "--untracked-files=all"]
    if ignore_submodules:
        args.append("--ignore-submodules=all")
    return {path for path, _tracked in status_entries(checkout, args)}


def status_entries(checkout: Path, args: list[str]) -> list[tuple[str, bool]]:
    """(path, tracked) for every entry of `git status --porcelain=v1 -z` run with `args`."""
    fields = _git(checkout, *args).split(b"\0")
    entries: list[tuple[str, bool]] = []
    index = 0
    while index < len(fields):
        entry = fields[index]
        index += 1
        if len(entry) < 4:
            continue
        entries.append((entry[3:].decode(), entry[:2] != b"??"))
        if entry[:1] in (b"R", b"C"):
            entries.append((fields[index].decode(), True))
            index += 1
    return entries


def is_applied(checkout: Path, patch: Path) -> bool:
    """The patch is in the working tree of `checkout`: its reverse applies."""
    return subprocess.run(["git", "-C", str(checkout), "apply", "--reverse", "--check", str(patch)],
                          capture_output=True, check=False).returncode == 0


def in_head(checkout: Path, patch: Path) -> bool:
    """HEAD of `checkout` already contains the patch: its reverse applies to the committed tree."""
    with tempfile.TemporaryDirectory(prefix="adrenometal-patches-index-") as td:
        env = dict(os.environ, GIT_INDEX_FILE=str(Path(td) / "index"))
        if subprocess.run(["git", "-C", str(checkout), "read-tree", "HEAD"], env=env, capture_output=True,
                          check=False).returncode:
            return False
        return subprocess.run(["git", "-C", str(checkout), "apply", "--cached", "--reverse", "--check", str(patch)],
                              env=env, capture_output=True, check=False).returncode == 0


def in_working_tree(checkout: Path, patch: Path) -> bool:
    """The working tree of `checkout` carries the patch on top of HEAD: it is applied, HEAD does not contain it, and a
    path it touches differs from HEAD."""
    return (bool(touched_paths(patch) & changed_paths(checkout)) and is_applied(checkout, patch)
            and not in_head(checkout, patch))


def apply_patch(checkout: Path, patch: Path, label: str, log=print) -> str:
    """Apply one patch to the working tree of `checkout`, as setup_build.sh's apply_patches does, and say what happened:
    "committed" (HEAD contains it), "present" (already in the working tree) or "applied". A patch that neither applies
    nor is present raises PatchStateError. Nothing is committed."""
    if is_applied(checkout, patch):
        if in_head(checkout, patch):
            log(f"  {label} patch {patch.name}: already in HEAD")
            return "committed"
        log(f"  {label} patch {patch.name}: already applied")
        return "present"
    check = subprocess.run(["git", "-C", str(checkout), "apply", "--check", str(patch)],
                           capture_output=True, check=False)
    if check.returncode:
        raise PatchStateError(f"{label} patch {patch.name} does not apply to {checkout}: "
                              f"{check.stderr.decode(errors='replace').strip()}")
    _git(checkout, "apply", str(patch))
    log(f"  {label} patch {patch.name}: applied")
    return "applied"


def revert_patch(checkout: Path, patch: Path, label: str, log=print, name: str = "") -> None:
    """Take one patch out of the working tree of `checkout`, removing the files it created. PatchStateError if the
    working tree is not the tree it made. `name` is the patch's name in messages (default: the file's name)."""
    name = name or patch.name
    if not is_applied(checkout, patch):
        raise PatchStateError(f"{label} patch {name} cannot be taken out of {checkout}: the working tree is not "
                              "the tree it made")
    _git(checkout, "apply", "--reverse", str(patch))
    log(f"  {label} patch {name}: taken out")


def _include(path: str) -> str:
    """A `git apply --include` option that matches `path` only (the option takes a glob)."""
    return "--include=" + re.sub(r"([][*?])", r"[\1]", path)


def split_by_path(checkout: Path, patch: Path) -> tuple[set[str], set[str]] | None:
    """(paths whose part of the patch is in the working tree of `checkout`, paths whose part is not), when each path the
    patch touches is one or the other: its part reverses, or else applies, on its own. None when a path is neither, so
    the working tree has a change there that the patch does not explain."""
    present: set[str] = set()
    absent: set[str] = set()
    for path in sorted(touched_paths(patch)):
        for reverse, bucket in ((True, present), (False, absent)):
            args = ["git", "-C", str(checkout), "apply", "--check", _include(path), str(patch)]
            if reverse:
                args.insert(4, "--reverse")
            if subprocess.run(args, capture_output=True, check=False).returncode == 0:
                bucket.add(path)
                break
        else:
            return None
    return present, absent


def revert_part(checkout: Path, patch: Path, paths: set[str]) -> None:
    """Take the part of `patch` that touches `paths` out of the working tree of `checkout`."""
    if paths:
        _git(checkout, "apply", "--reverse", *(_include(p) for p in sorted(paths)), str(patch))


def unexpected_paths(checkout: Path, patch_list: list[Path]) -> set[str]:
    """Paths of `checkout` whose working tree is not what HEAD with `patch_list` applied in order makes: tracked files
    that differ, and the files the patches touch. Submodules, and untracked files no patch touches (build products), are
    not looked at. When the patches do not apply to HEAD in order, every such path counts."""
    touched = set().union(*(touched_paths(p) for p in patch_list)) if patch_list else set()
    tracked = {path for path, _ in status_entries(
        checkout, ["status", "--porcelain=v1", "-z", "--untracked-files=no", "--ignore-submodules=all"])}
    candidates = tracked | touched
    if not candidates:
        return set()
    with tempfile.TemporaryDirectory(prefix="adrenometal-patches-expected-") as td:
        env = dict(os.environ, GIT_INDEX_FILE=str(Path(td) / "index"))

        def git(*args: str) -> subprocess.CompletedProcess:
            return subprocess.run(["git", "-C", str(checkout), *args], env=env, capture_output=True, check=False)

        if git("read-tree", "HEAD").returncode:
            return candidates
        for patch in patch_list:
            if git("apply", "--cached", str(patch)).returncode:
                return candidates
        wrong = set()
        for path in sorted(candidates):
            entry = git("ls-files", "-s", "--", path).stdout.split()
            expected = entry[1].decode() if len(entry) >= 2 else None
            file = checkout / path
            actual = None
            if file.is_symlink():
                actual = subprocess.run(["git", "-C", str(checkout), "hash-object", "--stdin"],
                                        input=os.fsencode(os.readlink(file)), capture_output=True,
                                        check=True).stdout.decode().strip()
            elif file.is_file():
                actual = _git(checkout, "hash-object", "--", path).decode().strip()
            if actual != expected:
                wrong.add(path)
        return wrong


def check_tree(checkout: Path, patch_dir: Path = PATCH_DIR) -> None:
    """Raise PatchStateError unless the working tree of `checkout` is its HEAD with every patch of `patch_dir` that HEAD
    does not already contain applied."""
    listed = [p for p in patches(patch_dir) if not in_head(checkout, p)]
    touched = set().union(*(touched_paths(p) for p in listed)) if listed else set()
    extra = sorted(changed_paths(checkout) - touched)
    if extra:
        raise PatchStateError(
            f"{checkout} has changes that {patch_dir.relative_to(ROOT) if patch_dir.is_relative_to(ROOT) else patch_dir} "
            f"does not make: {', '.join(extra[:8])}{' ...' if len(extra) > 8 else ''}")
    if not listed:
        return
    with tempfile.TemporaryDirectory(prefix="adrenometal-patches-") as td:
        copy = Path(td) / "tree"
        copy.mkdir()
        for path in touched:
            source = checkout / path
            if source.is_file():
                (copy / path).parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(source, copy / path)
        # Outside any repository, git apply works on the files themselves.
        for patch in reversed(listed):
            result = subprocess.run(["git", "apply", "--reverse", str(patch)], cwd=copy, capture_output=True, check=False)
            if result.returncode:
                raise PatchStateError(
                    f"{patch.name} is not applied to {checkout} (run scripts/setup_build.sh): "
                    f"{result.stderr.decode(errors='replace').strip()}")
        for path in sorted(touched):
            present = subprocess.run(["git", "-C", str(checkout), "cat-file", "-e", f"HEAD:{path}"],
                                     capture_output=True, check=False).returncode == 0
            original = _git(checkout, "show", f"HEAD:{path}") if present else None
            restored = (copy / path).read_bytes() if (copy / path).is_file() else None
            if original != restored:
                raise PatchStateError(f"{checkout}/{path} is not HEAD with {patch_dir.name} applied")


def source_digest(checkout: Path) -> str:
    """The plugin build's metal_source_sha256 for the sources in `checkout`."""
    digest = hashlib.sha256()
    for path in sorted(checkout.rglob("*")):
        relative = path.relative_to(checkout)
        if (path.is_file() and ".git" not in path.parts and relative.parts[0] != "tools"
                and path.suffix in (".h", ".mm", ".cpp", ".rs", ".patch")):
            digest.update(str(relative).encode())
            digest.update(path.read_bytes())
    return digest.hexdigest()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("cmd", choices=("check",))
    parser.add_argument("--unixnu", type=Path, default=ROOT / "work/UniXNU")
    args = parser.parse_args()
    checkout = args.unixnu.resolve() / SUBMODULE
    try:
        check_tree(checkout)
    except PatchStateError as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 1
    print(f"{checkout}: HEAD {_git(checkout, 'rev-parse', '--short', 'HEAD').decode().strip()} "
          f"with {len(patches())} patch(es) of {PATCH_DIR.relative_to(ROOT)}, metal_source_sha256 {source_digest(checkout)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
