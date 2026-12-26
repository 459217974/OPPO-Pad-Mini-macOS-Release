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
applied only in part, and any other change (a modified, deleted or untracked file), are refused.

apply_patches() and revert_patches() put patches into and take them out of a working tree the way setup_build.sh does;
scripts/ota_local_build.py uses them for unixnu-patches and adrenometal-patches of the source it builds. The OTA builder
ships this file next to prepare_runtime_inputs.py, outside a repository, so callers there pass the patch directory.

Usage:
  python3 scripts/adrenometal_patches.py check [--unixnu work/UniXNU]
"""
from __future__ import annotations

import argparse
import hashlib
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


def changed_paths(checkout: Path) -> set[str]:
    """Paths whose working tree differs from HEAD: modified, deleted, renamed (both names) and untracked files."""
    fields = _git(checkout, "status", "--porcelain=v1", "-z", "--untracked-files=all").split(b"\0")
    paths: set[str] = set()
    index = 0
    while index < len(fields):
        entry = fields[index]
        index += 1
        if len(entry) < 4:
            continue
        paths.add(entry[3:].decode())
        if entry[:1] in (b"R", b"C"):
            paths.add(fields[index].decode())
            index += 1
    return paths


def is_applied(checkout: Path, patch: Path) -> bool:
    """The patch is in the working tree of `checkout`: its reverse applies."""
    return subprocess.run(["git", "-C", str(checkout), "apply", "--reverse", "--check", str(patch)],
                          capture_output=True, check=False).returncode == 0


def apply_patches(checkout: Path, listed: list[Path], label: str, log=print) -> None:
    """Apply `listed` in order to the working tree of `checkout`, as setup_build.sh's apply_patches does: a patch already
    present is left as it is, one that neither applies nor is present raises PatchStateError. Nothing is committed."""
    for patch in listed:
        if is_applied(checkout, patch):
            log(f"  {label} patch {patch.name}: already applied")
            continue
        check = subprocess.run(["git", "-C", str(checkout), "apply", "--check", str(patch)],
                               capture_output=True, check=False)
        if check.returncode:
            raise PatchStateError(f"{label} patch {patch.name} does not apply to {checkout}: "
                                  f"{check.stderr.decode(errors='replace').strip()}")
        _git(checkout, "apply", str(patch))
        log(f"  {label} patch {patch.name}: applied")


def revert_patches(checkout: Path, listed: list[Path], label: str, log=print, *, strict: bool = True) -> None:
    """Take `listed` out of the working tree of `checkout`, last first, removing the files they created. With `strict`, a
    patch that is not in the tree raises PatchStateError; otherwise it is skipped."""
    for patch in reversed(listed):
        if not is_applied(checkout, patch):
            if strict:
                raise PatchStateError(f"{label} patch {patch.name} cannot be taken out of {checkout}: the working tree "
                                      "is not the tree it made")
            continue
        _git(checkout, "apply", "--reverse", str(patch))
        log(f"  {label} patch {patch.name}: taken out")


def check_tree(checkout: Path, patch_dir: Path = PATCH_DIR) -> None:
    """Raise PatchStateError unless the working tree of `checkout` is its HEAD with every patch of `patch_dir` applied."""
    listed = patches(patch_dir)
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
