#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""board/opd2515/adrenometal-patches and scripts/adrenometal_patches.py (host only, no device I/O).

1. Every patch is a git format-patch of drivers/AdrenoMetal with its base commit, wired into setup_build.sh.
2. check_tree() on a scratch repository: a missing, partly applied or reverted patch and any other change are refused,
   the tree with every patch applied is accepted; source_digest() hashes what UniXNU's plugin build hashes;
   split_by_path() and unexpected_paths() tell a patch that is partly in the tree and changes no patch makes.
3. With work/UniXNU checked out: the patches apply to its drivers/AdrenoMetal, or are already applied there.
4. 0002: TextureUsage.h and tools/test-texture-usage.mm, as the patch adds them, compile on a macOS host and the texture usage the
   frontend reports matches Apple's Metal driver for the same descriptors (MTLTextureUsageUnknown reports 0x17).
"""
from __future__ import annotations

import hashlib
import importlib.util
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SCRIPT = ROOT / "scripts/adrenometal_patches.py"
SETUP_SH = ROOT / "scripts/setup_build.sh"
ADRENOMETAL = ROOT / "work/UniXNU/drivers/AdrenoMetal"


def load_mod():
    spec = importlib.util.spec_from_file_location("adrenometal_patches", SCRIPT)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = mod
    spec.loader.exec_module(mod)
    return mod


def git(repo: Path, *args: str) -> str:
    return subprocess.run(["git", "-C", str(repo), *args], check=True, capture_output=True, text=True).stdout


class TestPatchFiles(unittest.TestCase):
    def setUp(self) -> None:
        self.mod = load_mod()

    def test_patches_are_format_patches_of_adrenometal_with_a_base(self) -> None:
        listed = self.mod.patches()
        self.assertTrue(listed, "board/opd2515/adrenometal-patches has no patch")
        for patch in listed:
            text = patch.read_text(encoding="utf-8")
            self.assertRegex(patch.name, r"^\d{4}-[a-z0-9-]+\.patch$")
            self.assertRegex(text, r"^From [0-9a-f]{40} ", f"{patch.name}: not a git format-patch")
            self.assertRegex(text, r"\nbase-commit: [0-9a-f]{40}\n", f"{patch.name}: no base-commit")
            paths = self.mod.touched_paths(patch)
            self.assertTrue(paths)
            for path in paths:
                self.assertFalse(path.startswith("/") or ".." in Path(path).parts, path)

    def test_wired_into_setup_build(self) -> None:
        text = SETUP_SH.read_text(encoding="utf-8")
        self.assertIn('ADRENOMETAL_PATCH_DIR="$ROOT/board/opd2515/adrenometal-patches"', text)
        self.assertIn('apply_patches "$UNIXNU_DIR/drivers/AdrenoMetal" AdrenoMetal "$ADRENOMETAL_PATCH_DIR"', text)
        self.assertNotIn("git -C \"$checkout\" commit", text)
        res = subprocess.run(["bash", "-n", str(SETUP_SH)], capture_output=True, text=True)
        self.assertEqual(res.returncode, 0, res.stderr)

    @unittest.skipUnless((ADRENOMETAL / ".git").exists() and shutil.which("git"), "work/UniXNU not checked out")
    def test_patches_apply_to_the_local_checkout(self) -> None:
        # The series is taken as a whole, in order: a later patch may change lines an earlier one added.
        # A patched checkout must be HEAD plus the series; a clean one must take the series in order.
        if self.mod.changed_paths(ADRENOMETAL):
            self.mod.check_tree(ADRENOMETAL)
            return
        with tempfile.TemporaryDirectory(prefix="adrenometal-series-") as td:
            tree = Path(td) / "tree"
            subprocess.run(["git", "-C", str(ADRENOMETAL), "worktree", "add", "--detach", str(tree), "HEAD"],
                           capture_output=True, check=True)
            try:
                for patch in self.mod.patches():
                    res = subprocess.run(["git", "-C", str(tree), "apply", str(patch)], capture_output=True, text=True)
                    self.assertEqual(res.returncode, 0, f"{patch.name}: {res.stderr}")
            finally:
                subprocess.run(["git", "-C", str(ADRENOMETAL), "worktree", "remove", "--force", str(tree)],
                               capture_output=True, check=False)

@unittest.skipUnless(shutil.which("git"), "git missing")
class TestCheckTree(unittest.TestCase):
    def setUp(self) -> None:
        self.mod = load_mod()
        self.tmp = tempfile.TemporaryDirectory()
        base = Path(self.tmp.name)
        self.repo, self.patch_dir = base / "AdrenoMetal", base / "patches"
        self.repo.mkdir()
        self.patch_dir.mkdir()
        git(self.repo, "init", "-q")
        git(self.repo, "config", "user.email", "test@example.invalid")
        git(self.repo, "config", "user.name", "test")
        (self.repo / "Frontend.mm").write_text("one\ntwo\nthree\n")
        (self.repo / "Other.h").write_text("other\n")
        (self.repo / "tools").mkdir()
        (self.repo / "tools/test.mm").write_text("tool\n")
        git(self.repo, "add", "-A")
        git(self.repo, "commit", "-q", "-m", "base")
        (self.repo / "Frontend.mm").write_text("one\nTWO\nthree\n")
        (self.repo / "Reflection.h").write_text("new\n")
        git(self.repo, "add", "-A")
        git(self.repo, "commit", "-q", "-m", "first")
        (self.repo / "Frontend.mm").write_text("one\nTWO\nthree\nfour\n")
        git(self.repo, "commit", "-q", "-am", "second")
        (self.patch_dir / "0001-first.patch").write_text(git(self.repo, "diff", "HEAD~2", "HEAD~1"))
        (self.patch_dir / "0002-second.patch").write_text(git(self.repo, "diff", "HEAD~1", "HEAD"))
        git(self.repo, "reset", "-q", "--hard", "HEAD~2")

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def apply_all(self) -> None:
        for patch in self.mod.patches(self.patch_dir):
            git(self.repo, "apply", str(patch))

    def assertRefused(self, pattern: str) -> None:
        with self.assertRaisesRegex(self.mod.PatchStateError, pattern):
            self.mod.check_tree(self.repo, self.patch_dir)

    def test_bare_commit_is_refused(self) -> None:
        self.assertRefused("0002-second.patch is not applied")

    def test_every_patch_applied_is_accepted(self) -> None:
        self.apply_all()
        self.mod.check_tree(self.repo, self.patch_dir)
        self.assertEqual(self.mod.changed_paths(self.repo), {"Frontend.mm", "Reflection.h"})

    def test_first_patch_only_is_refused(self) -> None:
        git(self.repo, "apply", str(self.patch_dir / "0001-first.patch"))
        self.assertRefused("0002-second.patch is not applied")

    def test_other_changes_are_refused(self) -> None:
        self.apply_all()
        (self.repo / "Other.h").write_text("changed\n")
        self.assertRefused("does not make: Other.h")
        (self.repo / "Other.h").write_text("other\n")
        (self.repo / "Stray.h").write_text("stray\n")
        self.assertRefused("does not make: Stray.h")
        (self.repo / "Stray.h").unlink()
        (self.repo / "Reflection.h").write_text("new\nmore\n")
        self.assertRefused("is not applied|is not HEAD")

    def test_patches_head_contains_need_nothing(self) -> None:
        git(self.repo, "reset", "-q", "--hard", "ORIG_HEAD")
        self.assertTrue(all(self.mod.in_head(self.repo, p) for p in self.mod.patches(self.patch_dir)))
        self.mod.check_tree(self.repo, self.patch_dir)
        git(self.repo, "reset", "-q", "--hard", "HEAD~1")
        git(self.repo, "apply", str(self.patch_dir / "0002-second.patch"))
        self.assertTrue(self.mod.in_head(self.repo, self.patch_dir / "0001-first.patch"))
        self.assertFalse(self.mod.in_head(self.repo, self.patch_dir / "0002-second.patch"))
        self.mod.check_tree(self.repo, self.patch_dir)
        (self.repo / "Reflection.h").write_text("changed\n")
        self.assertRefused("does not make: Reflection.h")

    def test_without_patches_a_clean_tree_is_accepted(self) -> None:
        empty = Path(self.tmp.name) / "none"
        empty.mkdir()
        self.mod.check_tree(self.repo, empty)
        (self.repo / "Other.h").write_text("changed\n")
        with self.assertRaises(self.mod.PatchStateError):
            self.mod.check_tree(self.repo, empty)

    def test_split_by_path_finds_the_part_of_a_patch_in_the_tree(self) -> None:
        first = self.patch_dir / "0001-first.patch"
        self.assertEqual(self.mod.split_by_path(self.repo, first), (set(), {"Frontend.mm", "Reflection.h"}))
        (self.repo / "Frontend.mm").write_text("one\nTWO\nthree\n")
        self.assertEqual(self.mod.split_by_path(self.repo, first), ({"Frontend.mm"}, {"Reflection.h"}))
        self.mod.revert_part(self.repo, first, {"Frontend.mm"})
        self.assertEqual(self.mod.changed_paths(self.repo), set())
        (self.repo / "Frontend.mm").write_text("one\nmine\nthree\n")
        self.assertIsNone(self.mod.split_by_path(self.repo, first))

    def test_unexpected_paths_compares_with_head_and_the_patches(self) -> None:
        listed = self.mod.patches(self.patch_dir)
        self.apply_all()
        (self.repo / "build.log").write_text("a build product\n")
        self.assertEqual(self.mod.unexpected_paths(self.repo, listed), set())
        self.assertEqual(self.mod.unexpected_paths(self.repo, listed[:1]), {"Frontend.mm"})
        self.assertEqual(self.mod.unexpected_paths(self.repo, []), {"Frontend.mm"})
        (self.repo / "Reflection.h").write_text("new\nmore\n")
        (self.repo / "Other.h").write_text("changed\n")
        self.assertEqual(self.mod.unexpected_paths(self.repo, listed), {"Reflection.h", "Other.h"})

    def test_source_digest_is_the_plugin_builds(self) -> None:
        self.apply_all()
        (self.repo / "notes.txt").write_text("not a source\n")
        expected = hashlib.sha256()
        for name in ("Frontend.mm", "Other.h", "Reflection.h"):
            expected.update(name.encode())
            expected.update((self.repo / name).read_bytes())
        self.assertEqual(self.mod.source_digest(self.repo), expected.hexdigest())
        before = self.mod.source_digest(self.repo)
        (self.repo / "tools/test.mm").write_text("changed tool\n")
        self.assertEqual(self.mod.source_digest(self.repo), before)
        git(self.repo, "apply", "--reverse", str(self.patch_dir / "0002-second.patch"))
        self.assertNotEqual(self.mod.source_digest(self.repo), before)


TEXTURE_USAGE_PATCH = ROOT / "board/opd2515/adrenometal-patches/0002-frontend-unknown-texture-usage.patch"


def added_files(patch: Path) -> dict[str, str]:
    """The content of every file a patch creates, from its `new file mode` diffs (a created file's hunk is all `+` lines)."""
    files: dict[str, str] = {}
    current: list[str] | None = None
    for line in patch.read_text(encoding="utf-8").splitlines():
        match = re.match(r"^diff --git a/(\S+) b/(\S+)$", line)
        if match:
            current = None
            name = match.group(2)
            continue
        if line.startswith("new file mode"):
            current = files.setdefault(name, [])  # type: ignore[assignment]
            continue
        if current is None:
            continue
        if line.startswith("-- ") and line.strip() == "--":
            current = None
        elif line.startswith("+") and not line.startswith("+++"):
            current.append(line[1:])
        elif line.startswith("@@") or line.startswith("---") or line.startswith("+++") or line.startswith("index "):
            continue
        else:
            current = None
    return {name: "\n".join(lines) + "\n" for name, lines in files.items()}


class TestTextureUsagePatch(unittest.TestCase):
    def test_getter_reports_through_texture_usage(self) -> None:
        text = TEXTURE_USAGE_PATCH.read_text(encoding="utf-8")
        self.assertIn("-- (MTLTextureUsage)usage {return (MTLTextureUsage)_descriptor.usage;}", text)
        self.assertIn("+- (MTLTextureUsage)usage {return textureusage::reported(_descriptor.usage);}", text)
        self.assertIn("+- (MTLTextureUsage)requestedUsage {return (MTLTextureUsage)_descriptor.usage;}", text)
        self.assertEqual(set(added_files(TEXTURE_USAGE_PATCH)), {"TextureUsage.h", "tools/test-texture-usage.mm"})

    @unittest.skipUnless(sys.platform == "darwin" and shutil.which("clang++"), "needs a macOS host with clang++")
    def test_reported_usage_matches_apple_metal(self) -> None:
        with tempfile.TemporaryDirectory(prefix="texture-usage-") as td:
            tree = Path(td)
            for name, content in added_files(TEXTURE_USAGE_PATCH).items():
                (tree / name).parent.mkdir(parents=True, exist_ok=True)
                (tree / name).write_text(content, encoding="utf-8")
            sysroot: list[str] = []
            if shutil.which("xcrun"):
                sdk = subprocess.run(["xcrun", "--show-sdk-path"], capture_output=True, text=True, check=False)
                if sdk.returncode == 0 and sdk.stdout.strip():
                    sysroot = ["-isysroot", sdk.stdout.strip()]
            exe = tree / "texture_usage_test"
            build = subprocess.run([shutil.which("clang++") or "clang++", *sysroot, "-std=c++17", "-fobjc-arc", "-Wall", "-Wextra",
                                    "-Werror", "-framework", "Foundation", "-framework", "Metal",
                                    str(tree / "tools/test-texture-usage.mm"), "-o", str(exe)],
                                   capture_output=True, text=True, check=False)
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60, check=False)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("PASS texture usage", run.stdout)


if __name__ == "__main__":
    unittest.main()
