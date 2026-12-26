#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host-side regression tests for on-device OTA defconfig, source patches and kernelcache download."""
from __future__ import annotations

import hashlib
import io
import os
import plistlib
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import unittest
import uuid
import zipfile
import zlib
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import ota_local_build as olb
import adrenometal_patches

REAL_RUN = subprocess.run


class RangeResponse(io.BytesIO):
    def __init__(self, body: bytes, status: int, headers: dict[str, str]):
        super().__init__(body)
        self.status = status
        self.headers = headers
        self.read_sizes = []

    def read(self, size: int = -1) -> bytes:
        self.read_sizes.append(size)
        return super().read(size)


class KernelcacheRangeTests(unittest.TestCase):
    url = "https://example.invalid/synthetic.ipsw"

    def test_server_ignoring_range_is_rejected_before_body_read(self) -> None:
        response = RangeResponse(b"whole file", 200, {"Content-Length": "10"})
        with patch.object(olb.urllib.request, "urlopen", return_value=response):
            with self.assertRaisesRegex(RuntimeError, "206"):
                olb._http_range(self.url, 4, 7)
        self.assertEqual(response.read_sizes, [])

    def test_inconsistent_range_headers_are_rejected_before_body_read(self) -> None:
        cases = (
            {},
            {"Content-Range": "bytes 3-6/20"},
            {"Content-Range": "bytes 4-8/20"},
            {"Content-Range": "bytes 4-7/7"},
            {"Content-Range": "bytes 4-7/20", "Content-Length": "5"},
            {"Content-Range": "bytes 4-7/20", "Content-Encoding": "gzip"},
        )
        for headers in cases:
            with self.subTest(headers=headers):
                response = RangeResponse(b"test", 206, headers)
                with patch.object(olb.urllib.request, "urlopen", return_value=response):
                    with self.assertRaises(RuntimeError):
                        olb._http_range(self.url, 4, 7)
                self.assertEqual(response.read_sizes, [])

    def test_short_and_overlong_bodies_are_rejected_with_bounded_read(self) -> None:
        for body in (b"abc", b"abcde" * 100):
            with self.subTest(length=len(body)):
                response = RangeResponse(body, 206, {"Content-Range": "bytes 4-7/20"})
                with patch.object(olb.urllib.request, "urlopen", return_value=response):
                    with self.assertRaisesRegex(RuntimeError, "length"):
                        olb._http_range(self.url, 4, 7)
                self.assertEqual(response.read_sizes, [5])

    def test_range_bounds_and_representation_length_match_head(self) -> None:
        with patch.object(olb.urllib.request, "urlopen") as open_url:
            for start, end in ((-1, 3), (8, 7), (4, 20)):
                with self.subTest(start=start, end=end):
                    with self.assertRaisesRegex(RuntimeError, "Invalid IPSW byte range"):
                        olb._http_range(self.url, start, end, total_length=20)
            open_url.assert_not_called()

        response = RangeResponse(b"test", 206, {"Content-Range": "bytes 4-7/25"})
        with patch.object(olb.urllib.request, "urlopen", return_value=response):
            with self.assertRaisesRegex(RuntimeError, "Content-Range size"):
                olb._http_range(self.url, 4, 7, total_length=20)
        self.assertEqual(response.read_sizes, [])

    def test_head_requires_a_positive_size(self) -> None:
        for length in ("", "0", "not-a-number"):
            with self.subTest(length=length):
                response = RangeResponse(b"", 200, {"Content-Length": length})
                with patch.object(olb.urllib.request, "urlopen", return_value=response):
                    with self.assertRaisesRegex(RuntimeError, "HEAD"):
                        olb._http_content_length(self.url)

    def test_exact_partial_content_is_accepted(self) -> None:
        for content_range in ("bytes 4-7/20", "bytes 4-7/*"):
            with self.subTest(content_range=content_range):
                response = RangeResponse(b"test", 206, {
                    "Content-Range": content_range, "Content-Length": "4",
                })
                with patch.object(olb.urllib.request, "urlopen", return_value=response) as open_url:
                    self.assertEqual(olb._http_range(self.url, 4, 7, total_length=20), b"test")
                request = open_url.call_args.args[0]
                self.assertEqual(request.get_header("Range"), "bytes=4-7")
                self.assertEqual(request.get_header("Accept-encoding"), "identity")
                self.assertEqual(response.read_sizes, [5])

    def test_kernelcache_fetch_uses_ranges_and_publishes_verified_data(self) -> None:
        # A real synthetic ZIP with an independent BuildManifest and IM4P envelope.
        kc_name = "kernelcache.release.synthetic"
        def der(tag: int, content: bytes) -> bytes:
            return bytes((tag, len(content))) + content
        packed = b"synthetic lzfse payload"
        im4p = der(0x30, der(0x16, b"IM4P") + der(0x16, b"krnl")
                   + der(0x16, b"test") + der(4, packed))
        manifest = plistlib.dumps({"BuildIdentities": [
            {"Manifest": {"KernelCache": {"Info": {"Path": kc_name}}}},
        ]})
        archive = io.BytesIO()
        with zipfile.ZipFile(archive, "w", compression=zipfile.ZIP_DEFLATED) as tf:
            tf.writestr("BuildManifest.plist", manifest)
            tf.writestr(kc_name, im4p)
        ipsw = archive.getvalue()
        decoded = b"\xcf\xfa\xed\xfe" + b"synthetic arm64 kernelcache"
        digest = hashlib.sha256(decoded).hexdigest()

        responses = []
        def open_url(request, timeout):
            if request.get_method() == "HEAD":
                self.assertEqual(request.get_header("Accept-encoding"), "identity")
                return RangeResponse(b"", 200, {"Content-Length": str(len(ipsw))})
            start, end = map(int, request.get_header("Range").removeprefix("bytes=").split("-"))
            data = ipsw[start:end + 1]
            response = RangeResponse(data, 206, {
                "Content-Range": f"bytes {start}-{end}/{len(ipsw)}",
                "Content-Length": str(len(data)),
            })
            responses.append((request, response, len(data)))
            return response

        def decompress(args, *, check):
            self.assertEqual(Path(args[args.index("-i") + 1]).read_bytes(), packed)
            Path(args[args.index("-o") + 1]).write_bytes(decoded)

        with tempfile.TemporaryDirectory() as td:
            out = Path(td) / "kernelcache.decompressed"
            with (patch.object(olb.urllib.request, "urlopen", side_effect=open_url),
                  patch.object(olb.subprocess, "run", side_effect=decompress)):
                result = olb.fetch_apple_kernelcache(
                    out_path=out, ipsw_url=self.url, expected_sha256=digest,
                )
            self.assertEqual(out.read_bytes(), decoded)
            self.assertEqual(result["sha256"], digest)
            self.assertFalse(result["cached"])
        self.assertGreaterEqual(len(responses), 3)
        for request, response, expected in responses:
            self.assertEqual(request.get_header("Accept-encoding"), "identity")
            self.assertEqual(response.read_sizes, [expected + 1])


class OtaDefconfigCacheTests(unittest.TestCase):
    def setUp(self) -> None:
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.workspace = self.root / "workspace"
        self.unixnu = self.workspace / "work/UniXNU"
        self.unixnu.mkdir(parents=True)
        (self.unixnu / ".git").mkdir()
        self.upstream_sha = "a" * 40
        self.upstream_dirty = False
        self.config = self.unixnu / olb.RUNTIME_REL.parent / ".config"
        self.stamp = self.config.parent / "tree/.ota_defconfig_sha"
        self.tar = self.root / "source.tar.gz"
        self.write_source(b"CONFIG_TEST=y\n")
        self.llvm_bin = self.root / "llvm/bin"
        self.defconfig_calls = 0
        self.fail_defconfig = False
        self.create_config = True
        self.submodule_revision = None
        self.interrupt_submodules = False

    def write_source(self, config: bytes) -> None:
        entries = {
            "README.md": b"synthetic source\n",
            "board/opd2515/board.toml": b"[board]\nname = \"opd2515\"\n",
            "board/opd2515/configs/opd2515_macos_defconfig": config,
        }
        with tarfile.open(self.tar, "w:gz") as tf:
            for name, data in entries.items():
                item = tarfile.TarInfo(name)
                item.size = len(data)
                tf.addfile(item, io.BytesIO(data))

    def fake_run(self, cmd, *args, **kwargs):
        if "ota-gpu" in cmd:
            self.gpu_stage = Path(cmd[cmd.index("--stage") + 1])
            return subprocess.CompletedProcess(cmd, 0)
        if isinstance(cmd, list) and cmd[:1] == ["./unixnu"]:
            if cmd[1] == "defconfig":
                self.defconfig_calls += 1
                if self.create_config:
                    self.config.parent.mkdir(parents=True, exist_ok=True)
                    self.config.write_text(f"CONFIG_MOCK={self.defconfig_calls}\n", encoding="utf-8")
                if self.fail_defconfig:
                    raise subprocess.CalledProcessError(1, cmd)
            elif cmd[1] == "payload":
                self.assertEqual(cmd[cmd.index("--gpu-addon") + 1], str(self.gpu_stage / "gpu.bin"))
                self.assertEqual(cmd[cmd.index("--owner-trust-cache") + 1], str(self.gpu_stage / "trust.bundle"))
                image = self.unixnu / olb.PAYLOAD_IMG_REL
                image.parent.mkdir(parents=True, exist_ok=True)
                image.write_bytes(b"synthetic")
            return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")
        if isinstance(cmd, list) and cmd[0] == "git" and cmd[-2:] == ["rev-parse", "HEAD"]:
            return subprocess.CompletedProcess(cmd, 0, stdout=self.upstream_sha + "\n", stderr="")
        if isinstance(cmd, list) and cmd[0] == "git" and "status" in cmd:
            return subprocess.CompletedProcess(cmd, 0, stdout=" M profiles/test.config\n" if self.upstream_dirty else "", stderr="")
        if isinstance(cmd, list) and cmd[0] == "git" and "--verify" in cmd:
            return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")
        if isinstance(cmd, list) and cmd[0] == "git" and "checkout" in cmd:
            self.upstream_sha = cmd[-1]
            return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")
        if isinstance(cmd, list) and cmd[0] == "git" and cmd[3:] == ["submodule", "update", "--init", "--recursive"]:
            if self.interrupt_submodules:
                raise KeyboardInterrupt
            self.submodule_revision = self.upstream_sha
            return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")
        self.fail(f"Unexpected host command: {cmd}")

    def build(self, unixnu_commit: str = "") -> None:
        with (patch.object(olb.os, "environ", dict(os.environ, OPD_OTA_BUILDER_MOCK_CMD="")),
              patch.object(olb.os, "symlink"),
              patch.object(olb, "discover_llvm_bin", return_value=self.llvm_bin),
              patch.object(olb, "discover_dtc", return_value=self.root / "dtc"),
              patch.object(olb, "ensure_kernelcache_link", return_value=self.root / "kc"),
              patch.object(olb, "extract_payloads_from_fat32", return_value=("args", [])),
              patch.object(olb.subprocess, "run", side_effect=self.fake_run)):
            result = olb.build_from_source_tarball(source_tarball=self.tar, workspace=self.workspace,
                                                   out_dir=self.root / "out", unixnu_commit=unixnu_commit)
            self.assertTrue(result["ok"])

    def test_interrupted_submodule_sync_is_finished_by_the_next_build(self) -> None:
        target = "c" * 40
        self.interrupt_submodules = True
        with self.assertRaises(KeyboardInterrupt):
            self.build(target)
        self.assertEqual(self.upstream_sha, target)
        self.assertIsNone(self.submodule_revision)
        self.interrupt_submodules = False
        self.build(target)
        self.assertEqual(self.submodule_revision, target)

    def test_reuses_only_when_source_defconfig_unchanged(self) -> None:
        self.build()
        self.build()
        self.assertEqual(self.defconfig_calls, 1)
        self.write_source(b"CONFIG_TEST=n\n")
        self.build()
        self.assertEqual(self.defconfig_calls, 2)

    def test_missing_or_changed_generated_config_invalidates_cache(self) -> None:
        self.build()
        self.config.unlink()
        self.build()
        self.assertEqual(self.defconfig_calls, 2)
        self.config.write_text("CONFIG_MANUAL=y\n", encoding="utf-8")
        self.build()
        self.assertEqual(self.defconfig_calls, 3)

    def test_upstream_commit_and_machine_config_invalidate_cache(self) -> None:
        self.build()
        self.upstream_sha = "b" * 40
        self.build()
        self.assertEqual(self.defconfig_calls, 2)
        self.llvm_bin = self.root / "other-llvm/bin"
        self.build()
        self.assertEqual(self.defconfig_calls, 3)

    def test_legacy_stamp_and_dirty_checkout_are_not_reused(self) -> None:
        self.build()
        self.stamp.write_text("old-board-only-hash\n", encoding="utf-8")
        self.build()
        self.assertEqual(self.defconfig_calls, 2)
        self.upstream_dirty = True
        self.build()
        self.assertEqual(self.defconfig_calls, 3)
        self.assertFalse(self.stamp.exists())
        self.build()
        self.assertEqual(self.defconfig_calls, 4)

    def test_failed_defconfig_cannot_leave_a_reusable_stamp(self) -> None:
        self.build()
        self.config.unlink()
        self.fail_defconfig = True
        with self.assertRaises(subprocess.CalledProcessError):
            self.build()
        self.assertFalse(self.stamp.exists())
        self.fail_defconfig = False
        self.build()
        self.assertEqual(self.defconfig_calls, 3)

    def test_success_without_generated_config_is_rejected(self) -> None:
        self.create_config = False
        with self.assertRaisesRegex(RuntimeError, r"\.config"):
            self.build()
        self.assertFalse(self.stamp.exists())

    def test_ensure_workspace_root_policies_preserves_existing_owner_key(self) -> None:
        first = olb.ensure_workspace_root_policies(self.unixnu, [ROOT / "scripts"])
        self.assertIsNotNone(first)
        assert first is not None
        self.assertEqual(
            first["root_content_sha256"],
            "01a067531ff2fc3c200718373aabdefb1c64642859e50afa8cb9661c74a3dfd1",
        )
        second = olb.ensure_workspace_root_policies(self.unixnu, [ROOT / "scripts"])
        self.assertIsNotNone(second)
        assert second is not None
        self.assertEqual(first["trusted_key_sha256"], second["trusted_key_sha256"])

    def test_kernel_build_uses_c_locale_and_drops_localized_stamp(self) -> None:
        objs = self.unixnu / olb.RUNTIME_REL.parent / "tree/build/xnu/ios-obj"
        localized_zh = objs / "A/version.c"
        localized_gb = objs / "B/version.c"
        posix = objs / "C/version.c"
        for path, date in (
            (localized_zh, "2026年12月25日 星期五 21时23分50秒 CST"),
            (localized_gb, "Sat 26 Dec 2026 00:15:00 GMT"),
            (posix, "Fri Dec 25 21:23:50 CST 2026"),
        ):
            path.parent.mkdir(parents=True)
            path.write_text(
                f'const char version[] = OSTYPE " Kernel Version 25.5.0: {date}; user:obj";\n',
                encoding="utf-8",
            )
        locales = {}
        original = self.fake_run

        def spy(cmd, *args, **kwargs):
            if isinstance(cmd, list) and cmd[:1] == ["./unixnu"]:
                locales[cmd[1]] = kwargs["env"].get("LC_ALL")
                if cmd[1] == "kernel":
                    self.assertFalse(localized_zh.exists())
                    self.assertFalse(localized_gb.exists())
                    self.assertTrue(posix.exists())
            return original(cmd, *args, **kwargs)

        with patch.dict(os.environ, {"LC_ALL": "zh_CN.UTF-8"}), patch.object(self, "fake_run", spy):
            self.build()
        self.assertEqual(locales, {"defconfig": "C", "kernel": "C", "payload": "C"})


@unittest.skipUnless(shutil.which("git"), "git missing")
class OtaSourcePatchTests(unittest.TestCase):
    """A source OTA applies board/opd2515/unixnu-patches and adrenometal-patches of the source it builds, and the real
    `prepare_runtime_inputs.py ota-gpu` accepts the result. Temporary git repositories stand in for UniXNU and its
    drivers/AdrenoMetal submodule; the next pin has the patches committed upstream."""

    GIT_ENV = {"GIT_CONFIG_COUNT": "1", "GIT_CONFIG_KEY_0": "protocol.file.allow", "GIT_CONFIG_VALUE_0": "always",
               "GIT_AUTHOR_NAME": "t", "GIT_AUTHOR_EMAIL": "t@example.invalid",
               "GIT_COMMITTER_NAME": "t", "GIT_COMMITTER_EMAIL": "t@example.invalid"}

    def git(self, repo: Path, *args: str) -> str:
        return REAL_RUN(["git", "-C", str(repo), *args], check=True, capture_output=True, text=True,
                        env=dict(os.environ, **self.GIT_ENV)).stdout.strip()

    def setUp(self) -> None:
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.adreno_src, self.unixnu_src = self.root / "AdrenoMetal", self.root / "UniXNU"
        for repo in (self.adreno_src, self.unixnu_src):
            repo.mkdir()
            self.git(repo, "init", "-q", "-b", "main")

        (self.adreno_src / "Frontend.mm").write_text("one\ntwo\nthree\n")
        (self.adreno_src / "Other.h").write_text("other\n")
        self.git(self.adreno_src, "add", "-A")
        self.git(self.adreno_src, "commit", "-q", "-m", "bare")
        self.adreno_bare = self.git(self.adreno_src, "rev-parse", "HEAD")
        (self.adreno_src / "Frontend.mm").write_text("one\nTWO\nthree\n")
        (self.adreno_src / "Reflection.h").write_text("new\n")
        self.git(self.adreno_src, "add", "-A")
        self.git(self.adreno_src, "commit", "-q", "-m", "patched upstream")
        self.adreno_upstream = self.git(self.adreno_src, "rev-parse", "HEAD")
        self.adreno_patch = self.git(self.adreno_src, "diff", self.adreno_bare, self.adreno_upstream) + "\n"
        self.patched_digest = adrenometal_patches.source_digest(self.adreno_src)

        (self.unixnu_src / "Main.c").write_text("a\nb\n")
        (self.unixnu_src / ".gitignore").write_text("/out/\n/unixnu.local.toml\n")
        self.git(self.unixnu_src, "submodule", "add", "-q", str(self.adreno_src), "drivers/AdrenoMetal")
        self.git(self.unixnu_src / "drivers/AdrenoMetal", "checkout", "-q", self.adreno_bare)
        self.git(self.unixnu_src, "add", "-A")
        self.git(self.unixnu_src, "commit", "-q", "-m", "pin")
        self.pin = self.git(self.unixnu_src, "rev-parse", "HEAD")
        (self.unixnu_src / "Main.c").write_text("a\nB\n")
        self.git(self.unixnu_src / "drivers/AdrenoMetal", "checkout", "-q", self.adreno_upstream)
        self.git(self.unixnu_src, "add", "-A")
        self.git(self.unixnu_src, "commit", "-q", "-m", "next pin")
        self.next_pin = self.git(self.unixnu_src, "rev-parse", "HEAD")
        self.unixnu_patch = self.git(self.unixnu_src, "diff", self.pin, self.next_pin, "--", "Main.c") + "\n"

        self.workspace = self.root / "workspace"
        self.unixnu = self.workspace / "work/UniXNU"
        self.unixnu.parent.mkdir(parents=True)
        self.git(self.root, "clone", "-q", str(self.unixnu_src), str(self.unixnu))
        self.git(self.unixnu, "checkout", "-q", self.pin)
        self.git(self.unixnu, "submodule", "update", "-q", "--init", "--recursive")
        self.adreno = self.unixnu / "drivers/AdrenoMetal"
        self.config = self.unixnu / olb.RUNTIME_REL.parent / ".config"
        self.gpu_stage: Path | None = None
        self.gpu_stderr = ""

    def write_source(self, tarball: Path, with_patches: bool) -> None:
        entries = {
            "board/opd2515/board.toml": "[board]\nname = \"opd2515\"\n",
            "board/opd2515/configs/opd2515_macos_defconfig": "CONFIG_TEST=y\n",
        }
        if with_patches:
            entries["board/opd2515/unixnu-patches/0001-main.patch"] = self.unixnu_patch
            entries["board/opd2515/adrenometal-patches/0001-frontend.patch"] = self.adreno_patch
        with tarfile.open(tarball, "w:gz") as tf:
            for name, text in entries.items():
                data = text.encode()
                item = tarfile.TarInfo(name)
                item.size = len(data)
                tf.addfile(item, io.BytesIO(data))

    def write_runtime(self, component: str) -> None:
        """The imported GPU addon and trust cache, recording the plugin of `component` with the patched sources."""
        runtime = self.unixnu / olb.RUNTIME_REL
        runtime.mkdir(parents=True, exist_ok=True)
        name = b"GPUBundles/NativeAdrenoMetal.bundle/Contents/Resources/gpu-build.json\0"
        data = ('{"component": "%s", "metal_source_sha256": "%s", "target": "macos27"}'
                % (component, self.patched_digest)).encode()
        packed = zlib.compress(data, 9)
        pad = lambda b: b + bytes(-len(b) % 8)
        body = struct.pack("<IIQQ", len(name), 0o644, len(data), len(packed)) + pad(name) + pad(packed)
        (runtime / "opd2515-gpu-addon.bin").write_bytes(b"NGPUADD2" + struct.pack("<IIQ", 1, 0, 24 + len(body)) + body)
        module = struct.pack("<I16sI", 2, uuid.uuid5(uuid.NAMESPACE_URL, "opd2515-test").bytes, 1) + bytes([1] * 20) + bytes([2, 0, 0, 0])
        (runtime / "opd2515-owner-trust-gpu.bundle").write_bytes(struct.pack("<II", 1, 8) + module)

    def fake_run(self, cmd, *args, **kwargs):
        if isinstance(cmd, list) and cmd[:1] == ["./unixnu"]:
            if cmd[1] == "defconfig":
                self.config.parent.mkdir(parents=True, exist_ok=True)
                self.config.write_text("CONFIG_MOCK=y\n", encoding="utf-8")
            elif cmd[1] == "payload":
                assert self.gpu_stage is not None
                self.assertTrue((self.gpu_stage / "gpu.bin").is_file())
                self.assertTrue((self.gpu_stage / "trust.bundle").is_file())
                image = self.unixnu / olb.PAYLOAD_IMG_REL
                image.parent.mkdir(parents=True, exist_ok=True)
                image.write_bytes(b"synthetic")
            return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")
        if isinstance(cmd, list) and "ota-gpu" in cmd:
            # The real helper, in its own process: it checks the AdrenoMetal working tree against the source's patches.
            self.gpu_stage = Path(cmd[cmd.index("--stage") + 1])
            env = {k: v for k, v in kwargs["env"].items() if k != "OPD_OS_BUILD"}
            result = REAL_RUN(cmd, env=env, capture_output=True, text=True, check=False)
            self.gpu_stderr = result.stderr
            if result.returncode:
                raise subprocess.CalledProcessError(result.returncode, cmd, result.stdout, result.stderr)
            return result
        if isinstance(cmd, list) and cmd[0] == "git":
            env = dict(kwargs.pop("env", None) or os.environ, **self.GIT_ENV)
            return REAL_RUN(cmd, *args, env=env, **kwargs)
        self.fail(f"Unexpected host command: {cmd}")

    def build(self, pin: str, with_patches: bool) -> None:
        tarball = self.root / ("patched.tar.gz" if with_patches else "plain.tar.gz")
        self.write_source(tarball, with_patches)
        with (patch.object(olb.os, "environ", dict(os.environ, OPD_OTA_BUILDER_MOCK_CMD="")),
              patch.object(olb.os, "symlink"),
              patch.object(olb, "discover_llvm_bin", return_value=self.root / "llvm/bin"),
              patch.object(olb, "discover_dtc", return_value=self.root / "dtc"),
              patch.object(olb, "ensure_kernelcache_link", return_value=self.root / "kc"),
              patch.object(olb, "extract_payloads_from_fat32", return_value=("args", [])),
              patch.object(olb.subprocess, "run", side_effect=self.fake_run)):
            result = olb.build_from_source_tarball(source_tarball=tarball, workspace=self.workspace,
                                                   out_dir=self.root / "out", unixnu_commit=pin)
        self.assertTrue(result["ok"])

    def status(self, repo: Path) -> str:
        return self.git(repo, "status", "--porcelain", "--untracked-files=all", "--ignore-submodules=all")

    def test_ota_gpu_accepts_the_patched_checkout_and_the_next_pin_moves_cleanly(self) -> None:
        self.write_runtime(self.adreno_bare)
        self.build(self.pin, with_patches=True)
        self.assertEqual((self.unixnu / "Main.c").read_text(), "a\nB\n")
        self.assertEqual((self.adreno / "Reflection.h").read_text(), "new\n")
        self.assertEqual(self.git(self.adreno, "rev-parse", "HEAD"), self.adreno_bare)
        patched = (self.status(self.unixnu), self.status(self.adreno))
        self.assertEqual(patched, ("M Main.c", "M Frontend.mm\n?? Reflection.h"))

        # Building the same source again leaves the patched trees as they are.
        self.build(self.pin, with_patches=True)
        self.assertEqual((self.status(self.unixnu), self.status(self.adreno)), patched)

        # Upstream committed both patches and the source no longer carries them: Reflection.h is tracked at the next
        # pin, so submodule update only succeeds once the patch that created it is out.
        self.write_runtime(self.adreno_upstream)
        self.build(self.next_pin, with_patches=False)
        self.assertEqual(self.git(self.unixnu, "rev-parse", "HEAD"), self.next_pin)
        self.assertEqual(self.git(self.adreno, "rev-parse", "HEAD"), self.adreno_upstream)
        self.assertEqual(self.status(self.unixnu), "")
        self.assertEqual(self.status(self.adreno), "")
        self.assertFalse(any((self.workspace / olb.APPLIED_PATCHES_REL).glob("*/*.patch")))

    def test_patches_setup_build_applied_come_out_when_the_pin_moves(self) -> None:
        """init_builder runs setup_build.sh and records what it applied, so the first OTA can take those patches out."""
        board = self.root / "repo/board/opd2515"
        for name, text in (("unixnu-patches", self.unixnu_patch), ("adrenometal-patches", self.adreno_patch)):
            (board / name).mkdir(parents=True)
            (board / name / "0001.patch").write_text(text)
        with patch.object(olb.subprocess, "run", side_effect=self.fake_run):
            adrenometal_patches.apply_patches(self.unixnu, adrenometal_patches.patches(board / "unixnu-patches"), "UniXNU")
            adrenometal_patches.apply_patches(self.adreno, adrenometal_patches.patches(board / "adrenometal-patches"),
                                              "AdrenoMetal")
            olb.record_applied_patches(self.unixnu, board, self.workspace)
        self.write_runtime(self.adreno_upstream)
        self.build(self.next_pin, with_patches=False)
        self.assertEqual(self.git(self.adreno, "rev-parse", "HEAD"), self.adreno_upstream)
        self.assertEqual((self.status(self.unixnu), self.status(self.adreno)), ("", ""))

    def test_ota_gpu_refuses_an_unpatched_checkout_with_a_clear_error(self) -> None:
        self.write_runtime(self.adreno_bare)
        with patch.object(olb, "apply_source_patches"), self.assertRaises(subprocess.CalledProcessError):
            self.build(self.pin, with_patches=True)
        self.assertIn("ERROR: AdrenoMetal checkout does not match", self.gpu_stderr)
        self.assertIn("0001-frontend.patch is not applied", self.gpu_stderr)
        self.assertNotIn("Traceback", self.gpu_stderr)


class InstalledCameraRecordTests(unittest.TestCase):
    """init_builder imports the trust bundle from the ESP; the OPDCameras installed on the tablet go into the camera
    record next to it, so the builds made from it keep trusting them."""

    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.workspace = self.root / "builder"
        self.runtime_src = self.root / "runtime-src"
        self.runtime_src.mkdir()
        module = struct.pack("<I16sI", 2, uuid.uuid4().bytes, 1) + b"\x88" * 20 + bytes([2, 0, 0, 0])
        (self.runtime_src / "opd2515-owner-trust-gpu.bundle").write_bytes(struct.pack("<II", 1, 8) + module)
        self.users = self.root / "Users"
        self.camera = self.users / "macos/Library/OPDCamera/OPDCamera.systemextension"
        (self.camera / "Contents/MacOS").mkdir(parents=True)
        (self.camera / "Contents/MacOS/OPDCamera").write_bytes(b"\xcf\xfa\xed\xfe")
        self.rt = self.workspace / "work/UniXNU" / olb.RUNTIME_REL

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def init(self, cdhash: str | None) -> dict:
        def codesign(cmd, **kwargs):
            if cmd[0] != "codesign":
                return REAL_RUN(cmd, **kwargs)
            if cdhash is None:
                raise subprocess.CalledProcessError(1, cmd, "", "code object is not signed at all")
            return subprocess.CompletedProcess(cmd, 0, "", f"Identifier=org.unixnu.opd-camera\nCDHash={cdhash}\n")

        installed = olb.installed_cameras(self.users)
        with patch.object(subprocess, "run", side_effect=codesign), \
                patch.object(olb, "installed_cameras", return_value=installed), \
                patch.object(olb, "ensure_workspace_root_policies", return_value=None), \
                patch.object(olb, "discover_llvm_bin", return_value=None), \
                patch.object(olb, "check_builder", return_value={}), \
                patch("sys.stderr", new_callable=io.StringIO) as err:
            status = olb.init_builder(workspace=self.workspace, repo_dir=None, fw_dir=None, esp_dir=None,
                                      runtime_dir=self.runtime_src, ipsw_url="", kc_pin="", skip_clone=True,
                                      skip_kernelcache=True)
        status["stderr"] = err.getvalue()
        return status

    def record(self) -> list[str]:
        return (self.rt / "opd2515-owner-trust-gpu.camera").read_text().split()

    def test_installed_cameras_lists_each_users_extension(self) -> None:
        self.assertEqual(olb.installed_cameras(self.users), [self.camera])
        self.assertEqual(olb.installed_cameras(self.root / "nobody"), [])

    def test_the_installed_camera_is_recorded_with_the_imported_trust_bundle(self) -> None:
        (self.runtime_src / "opd2515-owner-trust-gpu.camera").write_text("aa" * 20 + "\n")
        status = self.init("88" * 20)
        self.assertEqual(self.record(), ["88" * 20, "aa" * 20])
        self.assertEqual(status["camera_warnings"], [])

        # Another OPDCamera installed later: recorded, and the log says the imported bundle does not trust it.
        status = self.init("e7" * 20)
        self.assertEqual(self.record(), ["88" * 20, "aa" * 20, "e7" * 20])
        self.assertIn("e7" * 20 + " is not in the imported trust bundle", status["stderr"])

    def test_an_unreadable_camera_is_a_warning_in_the_log(self) -> None:
        status = self.init(None)
        self.assertFalse((self.rt / "opd2515-owner-trust-gpu.camera").exists())
        self.assertIn("WARNING: cannot read the CDHash of", status["stderr"])
        self.assertIn("WARNING: no installed OPDCamera found", status["stderr"])
        shutil.rmtree(self.users)
        status = self.init("88" * 20)
        self.assertIn("none in /Users/*/Library/OPDCamera", status["stderr"])


class KernelcacheSelectionTests(unittest.TestCase):
    """Synthetic UniversalMac IPSW with the device order reported in issue #78."""

    def fetch(self, include_target: bool, *, pin_mode: str = "default",
              target_entry: str = "kernelcache.release.mac17j") -> None:
        import hashlib
        import plistlib
        import zipfile

        def der(tag: int, data: bytes) -> bytes:
            return bytes((tag, len(data))) + data

        def im4p(payload: bytes) -> bytes:
            return der(0x30, der(0x16, b"IM4P") + der(0x16, b"krnl")
                       + der(0x16, b"fixture") + der(4, payload))

        def identity(path, device, behavior, chip, board):
            return {
                "Info": {"DeviceClass": device, "RestoreBehavior": behavior},
                "ApChipID": chip, "ApBoardID": board,
                "Manifest": {"KernelCache": {"Info": {"Path": path}}},
            }

        identities = [
            identity("kernelcache.release.mac14j", "j414ap", "Erase", "0x6020", "0x04"),
            identity("kernelcache.release.decoy-update", "k114cap", "Update", "0x6050", "0x04"),
            identity("kernelcache.release.decoy-chip", "k114cap", "Erase", "0x6051", "0x04"),
            identity("kernelcache.release.decoy-board", "k114cap", "Erase", "0x6050", 5),
        ]
        if include_target:
            identities.append(identity(target_entry, "k114cap", "Erase", "0x6050", 4))
        manifest = plistlib.dumps({"BuildIdentities": identities})
        archive = io.BytesIO()
        with zipfile.ZipFile(archive, "w", compression=zipfile.ZIP_DEFLATED) as tf:
            tf.writestr("BuildManifest.plist", manifest)
            for item in identities:
                name = item["Manifest"]["KernelCache"]["Info"]["Path"]
                tf.writestr(name, im4p(name.encode("ascii")))
        ipsw = archive.getvalue()
        target = target_entry if include_target or pin_mode == "default" else "kernelcache.release.mac14j"
        decoded = b"\xcf\xfa\xed\xfe" + target.encode("ascii")
        actual_digest = hashlib.sha256(decoded).hexdigest()
        default_pin = actual_digest if pin_mode == "default" else olb.DEFAULT_KERNELCACHE_PIN
        expected_pin = "" if pin_mode == "none" else actual_digest
        decompressed_entries = []

        def read_range(url, start, end, **kwargs):
            return ipsw[start:end + 1]

        def decompress(args, *, check):
            payload = Path(args[args.index("-i") + 1]).read_bytes()
            decompressed_entries.append(payload.decode("ascii"))
            Path(args[args.index("-o") + 1]).write_bytes(b"\xcf\xfa\xed\xfe" + payload)

        with tempfile.TemporaryDirectory() as td:
            out = Path(td) / "kernelcache.decompressed"
            with (patch.object(olb, "DEFAULT_KERNELCACHE_PIN", default_pin),
                  patch.object(olb, "_http_content_length", return_value=len(ipsw)),
                  patch.object(olb, "_http_range", side_effect=read_range),
                  patch.object(olb.subprocess, "run", side_effect=decompress)):
                if not include_target and pin_mode == "default":
                    with self.assertRaisesRegex(RuntimeError, "k114cap"):
                        olb.fetch_apple_kernelcache(
                            out_path=out, ipsw_url="https://example.invalid/fixture.ipsw",
                            expected_sha256=expected_pin,
                        )
                    self.assertFalse(out.exists())
                    self.assertEqual(decompressed_entries, [])
                else:
                    result = olb.fetch_apple_kernelcache(
                        out_path=out, ipsw_url="https://example.invalid/fixture.ipsw",
                        expected_sha256=expected_pin,
                    )
                    self.assertEqual(out.read_bytes(), decoded)
                    self.assertEqual(result["sha256"], actual_digest)
                    self.assertEqual(decompressed_entries, [target])

    def test_default_pin_uses_mac17j_even_when_mac14j_is_first(self) -> None:
        self.fetch(include_target=True)

    def test_default_pin_requires_the_opd2515_kernelcache_entry(self) -> None:
        self.fetch(include_target=False)

    def test_custom_pin_falls_back_when_target_identity_is_absent(self) -> None:
        self.fetch(include_target=False, pin_mode="custom")

    def test_target_metadata_selects_manifest_path_with_custom_or_no_pin(self) -> None:
        for pin_mode in ("custom", "none", "default"):
            with self.subTest(pin_mode=pin_mode):
                self.fetch(include_target=True, pin_mode=pin_mode,
                           target_entry="Firmware/kernelcache.release.mac17j")


if __name__ == "__main__":
    unittest.main()
