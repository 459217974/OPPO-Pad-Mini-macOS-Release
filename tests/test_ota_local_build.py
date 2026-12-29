#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host-side regression tests for on-device OTA defconfig, source patches and kernelcache download."""
from __future__ import annotations

import contextlib
import hashlib
import io
import json
import os
import plistlib
import shlex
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


class BuiltOSTests(unittest.TestCase):
    def test_root_and_trust_must_both_match_the_selected_build(self) -> None:
        helper = olb._load_runtime_helper([ROOT / "scripts"])
        self.assertEqual(helper.OS_BUILD, olb.OS_BUILD)
        policies = [helper.vroot_content_prefix_for_window(w).ljust(helper.VROOT_SIGNED_HEADER_BYTES, b"\0")
                    for w in helper.PINNED_ROOT_WINDOWS]
        first = 32 + 16 * len(policies)
        total = first + sum(map(len, policies))
        table = b"".join(struct.pack("<QQ", first + i * len(policy), len(policy)) for i, policy in enumerate(policies))
        root = struct.pack("<8sQQQ", b"VROOTB01", 1, len(policies), total) + table + b"".join(policies)
        modules = [struct.pack("<I16sI20sI", 2, bytes([i]) * 16, 1, bytes([i]) * 20, 2) for i in range(4)]
        pins = [(f"apple-{i}", hashlib.sha256(module).hexdigest()) for i, module in enumerate(modules[:3])]

        def encode(parts):
            offsets = [4 + 4 * len(parts) + 48 * i for i in range(len(parts))]
            return struct.pack(f"<{len(parts)+1}I", len(parts), *offsets) + b"".join(parts)

        with (tempfile.TemporaryDirectory() as td,
              patch.object(olb, "_load_runtime_helper", return_value=helper),
              patch.object(helper, "PINNED_IPSW_TRUSTCACHES", pins)):
            vroot = Path(td) / "kernel.macho.vroot"
            trust = Path(td) / "kernel.macho.trustcache"
            vroot.write_bytes(root)
            trust.write_bytes(encode(modules))
            olb.verify_built_os(Path(td))
            altered = bytearray(root)
            altered[first + 88] ^= 1
            vroot.write_bytes(altered)
            with self.assertRaisesRegex(ValueError, "root windows"):
                olb.verify_built_os(Path(td))
            vroot.write_bytes(root)
            trust.write_bytes(encode(modules[:3]))
            with self.assertRaisesRegex(ValueError, "missing"):
                olb.verify_built_os(Path(td))
            trust.write_bytes(encode([modules[1], modules[0], *modules[2:]]))
            with self.assertRaisesRegex(ValueError, "apple-0"):
                olb.verify_built_os(Path(td))


class KernelcacheRangeTests(unittest.TestCase):

    def test_local_ipsw_uses_only_the_selected_build(self) -> None:
        def der(tag: int, content: bytes) -> bytes:
            return bytes((tag, len(content))) + content

        def decode(args, *, check: bool) -> None:
            self.assertEqual(Path(args[args.index("-i") + 1]).read_bytes(), b"cache")
            Path(args[args.index("-o") + 1]).write_bytes(decoded)

        decoded = b"\xcf\xfa\xed\xfe" + b"fixture"
        digest = hashlib.sha256(decoded).hexdigest()
        kc = "kernelcache.release.mac17j"
        im4p = der(0x30, der(0x16, b"IM4P") + der(0x16, b"krnl") + der(0x16, b"test") + der(4, b"cache"))
        expected = {"Info": {"DeviceClass": "k114cap", "RestoreBehavior": "Erase"},
                    "ApChipID": "0x6050", "ApBoardID": "0x04",
                    "Manifest": {"KernelCache": {"Info": {"Path": kc}}}}
        for build in olb.OS_PROFILES:
            with self.subTest(build=build), tempfile.TemporaryDirectory() as td:
                archive = Path(td) / "test.ipsw"
                out = Path(td) / "cache" / "kc"
                with zipfile.ZipFile(archive, "w", compression=zipfile.ZIP_DEFLATED) as zf:
                    zf.writestr("BuildManifest.plist", plistlib.dumps({"ProductBuildVersion": build, "BuildIdentities": [expected]}))
                    zf.writestr(kc, im4p)
                with (patch.object(olb.urllib.request, "urlopen", side_effect=AssertionError("unexpected HTTP")),
                      patch.object(olb.subprocess, "run", side_effect=decode) as decompress):
                    params = dict(out_path=out, ipsw_url=str(archive), expected_sha256=digest)
                    if build == olb.OS_BUILD:
                        self.assertFalse(olb.fetch_apple_kernelcache(**params)["cached"])
                        self.assertEqual(out.read_bytes(), decoded)
                        self.assertTrue(olb.fetch_apple_kernelcache(**params)["cached"])
                        self.assertEqual(decompress.call_count, 1)
                    else:
                        with self.assertRaisesRegex(RuntimeError, "Local IPSW does not match"):
                            olb.fetch_apple_kernelcache(**params)
                        self.assertFalse(out.exists())
                        decompress.assert_not_called()

    def test_builder_rejects_mismatched_cache_before_linking(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            ws = Path(td)
            kc = ws / olb.APPLE_CACHE_REL / "kernelcache.decompressed"
            kc.parent.mkdir(parents=True)
            dst = ws / "work/UniXNU" / olb.IPSW_KC_REL
            kc.write_bytes(b"wrong kernelcache")
            with self.assertRaisesRegex(RuntimeError, olb.OS_BUILD):
                olb.ensure_kernelcache_link(ws)
            self.assertFalse(dst.exists())
            with patch.object(olb, "DEFAULT_KERNELCACHE_PIN", olb.sha256_file(kc)):
                self.assertEqual(olb.ensure_kernelcache_link(ws), dst)
                self.assertEqual(dst.resolve(), kc.resolve())
                kc.write_bytes(b"replaced")
                with self.assertRaisesRegex(RuntimeError, olb.OS_BUILD):
                    olb.ensure_kernelcache_link(ws)
                self.assertEqual(dst.read_bytes(), b"replaced")

    def test_profile_and_cache_paths_match_the_board(self) -> None:
        self.assertIn(olb.OS_BUILD, str(olb.RUNTIME_REL))
        self.assertIn(olb.OS_BUILD, str(olb.PAYLOAD_IMG_REL))
        self.assertIn(olb.OS_BUILD, str(olb.ROOT_POLICY_REL))
        self.assertIn(olb.OS_BUILD, str(olb.IPSW_KC_REL))
        if olb.OS_BUILD == "26C91":
            profile = ROOT / "board/opd2515/os-profiles" / olb.OS_PROFILE / "unixnu.patch"
            self.assertIn(f'"kernelcache_sha256" = "{olb.DEFAULT_KERNELCACHE_PIN}"', profile.read_text())
            self.assertEqual(olb.APPLE_CACHE_REL, Path("apple-cache/26C91"))
        else:
            self.assertEqual(olb.APPLE_CACHE_REL, Path("apple-cache"))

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
            self.assertEqual(cmd[cmd.index("--os") + 1], olb.OS_PROFILE)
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
              # The checkout is a bare directory and git answers come from fake_run; OtaSourcePatchTests covers the
              # comparison of the working trees with the source's patches.
              patch.object(olb.adrenometal_patches, "unexpected_paths", return_value=set()),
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
            {
                "26C5035r": "01a067531ff2fc3c200718373aabdefb1c64642859e50afa8cb9661c74a3dfd1",
                "26C91": "dce81348735bc8441e9186f40dbc51211809a622ae489acdf997935f58158d95",
            }[olb.OS_BUILD],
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
        steps = {}
        original = self.fake_run

        def spy(cmd, *args, **kwargs):
            if isinstance(cmd, list) and cmd[:1] == ["./unixnu"]:
                steps[cmd[1]] = kwargs["env"]
                locales[cmd[1]] = kwargs["env"].get("LC_ALL")
                if cmd[1] in ("kernel", "payload"):
                    self.assertEqual(kwargs["env"].get("OPD2515_REQUIRE_GPU_FW"), "1")
                if cmd[1] == "kernel":
                    self.assertFalse(localized_zh.exists())
                    self.assertFalse(localized_gb.exists())
                    self.assertTrue(posix.exists())
            return original(cmd, *args, **kwargs)

        with patch.dict(os.environ, {"LC_ALL": "zh_CN.UTF-8", "SDKROOT": "unused"}), patch.object(self, "fake_run", spy):
            self.build()
        payload_locale = "en_US.UTF-8" if sys.platform == "darwin" else "C"
        self.assertEqual(locales, {"defconfig": "C", "kernel": "C", "payload": payload_locale})
        self.assertIsNot(steps["kernel"], steps["payload"])
        self.assertEqual(steps["kernel"]["LC_ALL"], "C")
        self.assertNotIn("SDKROOT", steps["payload"])


@unittest.skipUnless(shutil.which("git") and shutil.which("bash"), "git or bash missing")
class OtaSourcePatchTests(unittest.TestCase):
    """A source OTA applies board/opd2515/unixnu-patches and adrenometal-patches of the source it builds, and the real
    `prepare_runtime_inputs.py ota-gpu` accepts the result. Temporary git repositories stand in for UniXNU and its
    drivers/AdrenoMetal submodule: the next pin has both patches committed upstream, the third pin adds an unrelated
    file on top, and an AdrenoMetal side branch changes a line the patch does not touch."""

    GIT_ENV = {"GIT_CONFIG_COUNT": "1", "GIT_CONFIG_KEY_0": "protocol.file.allow", "GIT_CONFIG_VALUE_0": "always",
               "GIT_AUTHOR_NAME": "t", "GIT_AUTHOR_EMAIL": "t@example.invalid",
               "GIT_COMMITTER_NAME": "t", "GIT_COMMITTER_EMAIL": "t@example.invalid"}
    EXTRA_PATCH = ("diff --git a/Extra.c b/Extra.c\nnew file mode 100644\n--- /dev/null\n+++ b/Extra.c\n"
                   "@@ -0,0 +1 @@\n+extra\n")
    FRONTEND = "".join(f"l{n}\n" for n in range(1, 11))
    PATCHED_STATUS = ("M Main.c", "M Frontend.mm\n?? Reflection.h")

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

        (self.adreno_src / "Frontend.mm").write_text(self.FRONTEND)
        (self.adreno_src / "Other.h").write_text("other\n")
        self.git(self.adreno_src, "add", "-A")
        self.git(self.adreno_src, "commit", "-q", "-m", "bare")
        self.adreno_bare = self.git(self.adreno_src, "rev-parse", "HEAD")
        self.git(self.adreno_src, "checkout", "-q", "-b", "side")
        (self.adreno_src / "Frontend.mm").write_text(self.FRONTEND.replace("l9\n", "L9\n"))
        self.git(self.adreno_src, "commit", "-q", "-am", "side")
        self.adreno_side = self.git(self.adreno_src, "rev-parse", "HEAD")
        self.git(self.adreno_src, "checkout", "-q", "main")
        (self.adreno_src / "Frontend.mm").write_text(self.FRONTEND.replace("l2\n", "L2\n"))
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
        (self.unixnu_src / "Other.c").write_text("other\n")
        self.git(self.unixnu_src, "add", "-A")
        self.git(self.unixnu_src, "commit", "-q", "-m", "third pin")
        self.third_pin = self.git(self.unixnu_src, "rev-parse", "HEAD")

        self.workspace = self.root / "workspace"
        self.unixnu = self.workspace / "work/UniXNU"
        self.unixnu.parent.mkdir(parents=True)
        self.git(self.root, "clone", "-q", str(self.unixnu_src), str(self.unixnu))
        self.git(self.unixnu, "checkout", "-q", self.pin)
        self.git(self.unixnu, "submodule", "update", "-q", "--init", "--recursive")
        self.adreno = self.unixnu / "drivers/AdrenoMetal"
        self.config = self.unixnu / olb.RUNTIME_REL.parent / ".config"
        self.record = self.workspace / olb.APPLIED_PATCHES_REL
        self.gpu_stage: Path | None = None
        self.gpu_stderr = ""
        self.tarballs = 0

    def source_patches(self) -> dict[str, str]:
        return {"unixnu-patches/0001-main.patch": self.unixnu_patch,
                "adrenometal-patches/0001-frontend.patch": self.adreno_patch}

    def write_source(self, tarball: Path, patches: dict[str, str]) -> None:
        entries = {
            "board/opd2515/board.toml": "[board]\nname = \"opd2515\"\n",
            "board/opd2515/configs/opd2515_macos_defconfig": "CONFIG_TEST=y\n",
        }
        entries.update({f"board/opd2515/{name}": text for name, text in patches.items()})
        with tarfile.open(tarball, "w:gz") as tf:
            for name, text in entries.items():
                data = text.encode()
                item = tarfile.TarInfo(name)
                item.size = len(data)
                tf.addfile(item, io.BytesIO(data))

    def write_repo(self) -> Path:
        """A source checkout with the real scripts/setup_build.sh and the source's patches."""
        repo = self.root / "repo"
        (repo / "scripts").mkdir(parents=True)
        shutil.copyfile(ROOT / "scripts/setup_build.sh", repo / "scripts/setup_build.sh")
        board = repo / "board/opd2515"
        (board / "configs").mkdir(parents=True)
        (board / "configs/unixnu.local.toml.example").write_text('clang_bin = "/opt/homebrew/opt/llvm/bin"\n')
        (board / "configs/NativeAdrenoMetal.primelist").write_text("")
        for name, text in self.source_patches().items():
            (board / name).parent.mkdir(parents=True, exist_ok=True)
            (board / name).write_text(text)
        return repo

    def run_setup_build(self, cmd, **kwargs) -> subprocess.CompletedProcess:
        env = {k: v for k, v in os.environ.items() if k != "OPD_OS_BUILD"}
        result = REAL_RUN(cmd, env=dict(env, **self.GIT_ENV), capture_output=True, text=True, check=False)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return result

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
            self.assertEqual(cmd[cmd.index("--os") + 1], olb.OS_PROFILE)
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
            env = kwargs["env"]
            self.assertEqual(env.get("OPD_OS_BUILD") or "26C5035r", olb.OS_BUILD)
            result = REAL_RUN(cmd, env=env, capture_output=True, text=True, check=False)
            self.gpu_stderr = result.stderr
            if result.returncode:
                raise subprocess.CalledProcessError(result.returncode, cmd, result.stdout, result.stderr)
            return result
        if isinstance(cmd, list) and cmd[:1] == ["bash"] and cmd[1].endswith("setup_build.sh"):
            return self.run_setup_build(cmd)
        if isinstance(cmd, list) and cmd[0] == "git":
            env = dict(kwargs.pop("env", None) or os.environ, **self.GIT_ENV)
            return REAL_RUN(cmd, *args, env=env, **kwargs)
        self.fail(f"Unexpected host command: {cmd}")

    def harness(self) -> contextlib.ExitStack:
        stack = contextlib.ExitStack()
        for target in (patch.object(olb.os, "environ", dict(os.environ, OPD_OTA_BUILDER_MOCK_CMD="")),
                       patch.object(olb.os, "symlink"),
                       patch.object(olb, "discover_llvm_bin", return_value=self.root / "llvm/bin"),
                       patch.object(olb, "discover_dtc", return_value=self.root / "dtc"),
                       patch.object(olb, "ensure_kernelcache_link", return_value=self.root / "kc"),
                       patch.object(olb, "extract_payloads_from_fat32", return_value=("args", [])),
                       patch.object(olb.subprocess, "run", side_effect=self.fake_run)):
            stack.enter_context(target)
        return stack

    def tarball(self, patches: dict[str, str] | None) -> Path:
        self.tarballs += 1
        tarball = self.root / f"source-{self.tarballs}.tar.gz"
        self.write_source(tarball, self.source_patches() if patches is None else patches)
        return tarball

    def build(self, pin: str, patches: dict[str, str] | None = None) -> None:
        """Build `pin` from a source carrying `patches` (the source's own patches when None)."""
        tarball = self.tarball(patches)
        with self.harness():
            result = olb.build_from_source_tarball(source_tarball=tarball, workspace=self.workspace,
                                                   out_dir=self.root / "out", unixnu_commit=pin)
        self.assertTrue(result["ok"])

    def build_command(self, pin: str, patches: dict[str, str] | None = None) -> tuple[int, str]:
        """`ota_local_build.py build` as the updater runs it: exit status and stderr."""
        argv = ["ota_local_build.py", "build", "--source-tarball", str(self.tarball(patches)),
                "--workspace", str(self.workspace), "--out-dir", str(self.root / "out"), "--unixnu-commit", pin]
        stderr = io.StringIO()
        with self.harness(), patch.object(sys, "argv", argv), contextlib.redirect_stderr(stderr), \
                contextlib.redirect_stdout(io.StringIO()):
            status = olb.main()
        return status, stderr.getvalue()

    def recover(self, stderr: str) -> None:
        """Run the commands the error lists after "To recover"."""
        commands = stderr.split(olb.RECOVERY_HEADER + "\n", 1)[1]
        for line in commands.splitlines():
            if line.startswith("  "):
                REAL_RUN(["bash", "-c", line.strip()], check=True)

    def status(self, repo: Path) -> str:
        return self.git(repo, "status", "--porcelain", "--untracked-files=all", "--ignore-submodules=all")

    def recorded(self) -> list[str]:
        return sorted(str(p.relative_to(self.record)) for p in self.record.glob("*/*"))

    def assert_at_head(self, pin: str, adreno: str) -> None:
        self.assertEqual(self.git(self.unixnu, "rev-parse", "HEAD"), pin)
        self.assertEqual(self.git(self.adreno, "rev-parse", "HEAD"), adreno)
        self.assertEqual((self.status(self.unixnu), self.status(self.adreno)), ("", ""))

    def test_ota_gpu_accepts_the_patched_checkout_and_the_next_pin_moves_cleanly(self) -> None:
        self.write_runtime(self.adreno_bare)
        self.build(self.pin)
        self.assertEqual((self.unixnu / "Main.c").read_text(), "a\nB\n")
        self.assertEqual((self.adreno / "Reflection.h").read_text(), "new\n")
        self.assertEqual(self.git(self.adreno, "rev-parse", "HEAD"), self.adreno_bare)
        patched = (self.status(self.unixnu), self.status(self.adreno))
        self.assertEqual(patched, self.PATCHED_STATUS)
        self.assertEqual(self.recorded(), ["adrenometal-patches/0001-frontend.patch", "unixnu-patches/0001-main.patch"])

        # Building the same source again leaves the patched trees as they are.
        self.build(self.pin)
        self.assertEqual((self.status(self.unixnu), self.status(self.adreno)), patched)

        # Upstream committed both patches and the source no longer carries them: Reflection.h is tracked at the next
        # pin, so submodule update only succeeds once the patch that created it is out.
        self.write_runtime(self.adreno_upstream)
        self.build(self.next_pin, patches={})
        self.assert_at_head(self.next_pin, self.adreno_upstream)
        self.assertEqual(self.recorded(), [])

    def test_patches_upstream_committed_are_neither_recorded_nor_taken_out(self) -> None:
        """P1 patched; P2 contains both patches while the source still lists them (ota-gpu accepts the committed
        AdrenoMetal patch, and the plugin identity matches); P3 drops them from the source. The trees stay at HEAD."""
        self.write_runtime(self.adreno_bare)
        self.build(self.pin)
        self.write_runtime(self.adreno_upstream)
        self.build(self.next_pin)
        self.assert_at_head(self.next_pin, self.adreno_upstream)
        self.assertEqual(self.recorded(), [])
        self.build(self.third_pin, patches={})
        self.assert_at_head(self.third_pin, self.adreno_upstream)
        self.assertEqual((self.unixnu / "Main.c").read_text(), self.git(self.unixnu, "show", "HEAD:Main.c") + "\n")

    def test_patches_setup_build_applied_come_out_when_the_pin_moves(self) -> None:
        """init_builder runs the real setup_build.sh, which applies the patches, and records them, so the first OTA can
        take those patches out."""
        repo = self.write_repo()
        (self.unixnu / "unixnu").unlink(missing_ok=True)
        with (patch.object(olb.subprocess, "run", side_effect=self.fake_run),
              patch.object(olb, "ensure_kernelcache_link"),
              patch.object(olb, "discover_llvm_bin", return_value=None),
              patch.object(olb, "ensure_workspace_root_policies", return_value=None),
              patch.object(olb, "check_builder", return_value={"ready": True})):
            olb.init_builder(workspace=self.workspace, repo_dir=repo, fw_dir=None, esp_dir=None, runtime_dir=None,
                             ipsw_url="", kc_pin="", skip_clone=False, skip_kernelcache=True)
        self.assertEqual((self.status(self.unixnu), self.status(self.adreno)), self.PATCHED_STATUS)
        self.assertEqual(self.recorded(), ["adrenometal-patches/0001-frontend.patch", "unixnu-patches/0001-main.patch"])
        self.write_runtime(self.adreno_upstream)
        self.build(self.next_pin, patches={})
        self.assert_at_head(self.next_pin, self.adreno_upstream)

    def legacy_builder(self) -> None:
        """setup_build.sh applied the patches and nothing recorded them."""
        repo = self.write_repo()
        self.run_setup_build(["bash", str(repo / "scripts/setup_build.sh"), "--work-dir", str(self.workspace / "work")])
        self.assertEqual((self.status(self.unixnu), self.status(self.adreno)), self.PATCHED_STATUS)
        self.assertFalse(self.record.exists())

    def assert_stopped_before_checkout(self, status: int, stderr: str) -> None:
        self.assertEqual(status, 1)
        self.assertIn(f"ERROR: {self.unixnu} cannot move to {self.next_pin[:12]}", stderr)
        self.assertIn(f"{self.adreno} cannot move to {self.adreno_upstream[:12]}", stderr)
        self.assertIn("To recover, run these commands", stderr)
        self.assertNotIn("Traceback", stderr)
        self.assertNotIn("would be overwritten", stderr)
        self.assertIsNone(self.gpu_stage)
        self.assertEqual(self.git(self.unixnu, "rev-parse", "HEAD"), self.pin)
        self.assertEqual(self.git(self.adreno, "rev-parse", "HEAD"), self.adreno_bare)

    def test_a_builder_without_records_stops_with_recovery_when_the_source_dropped_its_patches(self) -> None:
        self.legacy_builder()
        self.write_runtime(self.adreno_upstream)
        status, stderr = self.build_command(self.next_pin, patches={})
        self.assert_stopped_before_checkout(status, stderr)
        self.recover(stderr)
        self.build(self.next_pin, patches={})
        self.assert_at_head(self.next_pin, self.adreno_upstream)

    def test_a_builder_without_records_stops_with_recovery_when_the_source_changed_its_patches(self) -> None:
        self.legacy_builder()
        changed = {"unixnu-patches/0001-main.patch": self.unixnu_patch.replace("+B", "+C"),
                   "adrenometal-patches/0001-frontend.patch": self.adreno_patch.replace("+L2", "+X2")}
        status, stderr = self.build_command(self.next_pin, patches=changed)
        self.assert_stopped_before_checkout(status, stderr)

    def test_a_patch_that_cannot_be_taken_out_stops_with_recovery_and_a_true_record(self) -> None:
        patches = dict(self.source_patches(), **{"unixnu-patches/0002-extra.patch": self.EXTRA_PATCH})
        self.write_runtime(self.adreno_bare)
        self.build(self.pin, patches=patches)
        self.assertEqual((self.unixnu / "Extra.c").read_text(), "extra\n")
        (self.unixnu / "Main.c").write_text("a\nZ\n")
        self.write_runtime(self.adreno_upstream)
        for _attempt in range(2):
            status, stderr = self.build_command(self.next_pin, patches={})
            self.assertEqual(status, 1)
            self.assertIn("ERROR: UniXNU patch 0001-main.patch cannot be taken out", stderr)
            self.assertIn("To recover, run these commands", stderr)
            self.assertNotIn("Traceback", stderr)
            # 0002 came out and left the record; 0001 is still in the tree and still recorded.
            self.assertFalse((self.unixnu / "Extra.c").exists())
            self.assertIn("unixnu-patches/0001-main.patch", self.recorded())
            self.assertNotIn("unixnu-patches/0002-extra.patch", self.recorded())
            self.assertEqual(self.git(self.unixnu, "rev-parse", "HEAD"), self.pin)
        self.recover(stderr)
        self.build(self.next_pin, patches={})
        self.assert_at_head(self.next_pin, self.adreno_upstream)

    def test_a_patch_applied_by_an_interrupted_build_comes_out(self) -> None:
        real_apply = adrenometal_patches.apply_patch

        def interrupted(checkout, patch_file, label, log=print):
            real_apply(checkout, patch_file, label, log)
            raise KeyboardInterrupt

        self.write_runtime(self.adreno_bare)
        with patch.object(olb.adrenometal_patches, "apply_patch", side_effect=interrupted), \
                self.assertRaises(KeyboardInterrupt):
            self.build(self.pin)
        self.assertEqual(self.recorded(), ["unixnu-patches/0001-main.patch.pending"])
        self.assertEqual(self.status(self.unixnu), "M Main.c")
        self.write_runtime(self.adreno_upstream)
        self.build(self.next_pin, patches={})
        self.assert_at_head(self.next_pin, self.adreno_upstream)
        self.assertEqual(self.recorded(), [])

    def assert_stopped_at_the_same_pin(self, status: int, stderr: str, message: str) -> None:
        self.assertEqual(status, 1)
        self.assertIn(message, stderr)
        self.assertIn(olb.RECOVERY_HEADER, stderr)
        self.assertIn(f"git -C {self.unixnu} checkout HEAD -- Main.c", stderr)
        self.assertNotIn("Traceback", stderr)
        self.assertIsNone(self.gpu_stage)

    def assert_patched_at_pin(self) -> None:
        self.assertEqual(self.git(self.unixnu, "rev-parse", "HEAD"), self.pin)
        self.assertEqual((self.status(self.unixnu), self.status(self.adreno)), self.PATCHED_STATUS)
        self.assertEqual((self.unixnu / "Main.c").read_text(), "a\nB\n")
        self.assertEqual((self.adreno / "Frontend.mm").read_text(), self.FRONTEND.replace("l2\n", "L2\n"))
        self.assertEqual(self.recorded(), ["adrenometal-patches/0001-frontend.patch", "unixnu-patches/0001-main.patch"])

    def test_a_patch_that_does_not_apply_at_the_same_pin_stops_with_recovery(self) -> None:
        """A recorded tree whose patched file was edited, and a builder without records whose tree carries another
        version of the source's patch: the same pin cannot apply the patch, and the error says how to recover."""
        for case in ("edited", "older version"):
            with self.subTest(case):
                self.setUp()
                self.write_runtime(self.adreno_bare)
                if case == "edited":
                    self.build(self.pin)
                    (self.unixnu / "Main.c").write_text("a\nZ\n")
                else:
                    older = dict(self.source_patches(),
                                 **{"unixnu-patches/0001-main.patch": self.unixnu_patch.replace("+B", "+C")})
                    with patch.object(self, "source_patches", return_value=older):
                        self.legacy_builder()
                self.gpu_stage = None
                status, stderr = self.build_command(self.pin)
                self.assert_stopped_at_the_same_pin(status, stderr, "ERROR: UniXNU patch 0001-main.patch does not apply")
                self.recover(stderr)
                self.build(self.pin)
                self.assert_patched_at_pin()

    def test_a_builder_without_records_stops_when_the_source_dropped_a_patch_at_the_same_pin(self) -> None:
        """The dropped UniXNU patch is still in the tree; building the same pin must not compile it in."""
        self.legacy_builder()
        self.write_runtime(self.adreno_bare)
        adreno_only = {"adrenometal-patches/0001-frontend.patch": self.adreno_patch}
        status, stderr = self.build_command(self.pin, adreno_only)
        self.assert_stopped_at_the_same_pin(
            status, stderr, f"ERROR: {self.unixnu} has changes that unixnu-patches of the source does not make: Main.c.")
        self.recover(stderr)
        self.build(self.pin, adreno_only)
        self.assertEqual((self.status(self.unixnu), self.status(self.adreno)), ("", self.PATCHED_STATUS[1]))
        self.assertEqual(self.recorded(), ["adrenometal-patches/0001-frontend.patch"])

    def test_a_patch_an_interrupted_build_applied_in_part_is_applied_whole(self) -> None:
        """The pending AdrenoMetal patch reached Frontend.mm but not Reflection.h: that part comes out and the patch
        goes in whole."""
        self.write_runtime(self.adreno_bare)
        (self.record / "adrenometal-patches").mkdir(parents=True)
        (self.record / "adrenometal-patches/0001-frontend.patch.pending").write_text(self.adreno_patch)
        (self.adreno / "Frontend.mm").write_text(self.FRONTEND.replace("l2\n", "L2\n"))
        self.build(self.pin)
        self.assert_patched_at_pin()
        self.assertIsNotNone(self.gpu_stage)

    def test_an_interrupted_take_out_is_finished_by_the_next_build(self) -> None:
        """Two recorded patches change Main.c. The build that takes them out stops before or after 0002 leaves the
        tree; either way the next build finishes the job."""
        second = "diff --git a/Main.c b/Main.c\n--- a/Main.c\n+++ b/Main.c\n@@ -1,2 +1,3 @@\n a\n B\n+c\n"
        patches = dict(self.source_patches(), **{"unixnu-patches/0002-c.patch": second})
        real_revert = adrenometal_patches.revert_patch

        def after(*args, **kwargs):
            real_revert(*args, **kwargs)
            raise KeyboardInterrupt

        def before(*args, **kwargs):
            raise KeyboardInterrupt

        for case, stop in (("after", after), ("before", before)):
            with self.subTest(case):
                self.setUp()
                self.write_runtime(self.adreno_bare)
                self.build(self.pin, patches)
                self.assertEqual((self.unixnu / "Main.c").read_text(), "a\nB\nc\n")
                self.write_runtime(self.adreno_upstream)
                with patch.object(olb.adrenometal_patches, "revert_patch", side_effect=stop), \
                        self.assertRaises(KeyboardInterrupt):
                    self.build(self.next_pin, patches={})
                self.assertIn("unixnu-patches/0002-c.patch.reverting", self.recorded())
                self.build(self.next_pin, patches={})
                self.assert_at_head(self.next_pin, self.adreno_upstream)
                self.assertEqual(self.recorded(), [])

    def test_a_submodule_off_its_gitlink_loses_its_patches_before_submodule_update(self) -> None:
        """Same pin, but AdrenoMetal is checked out at another commit with the patch in its tree: submodule update can
        only move it back once the recorded patch is out."""
        self.write_runtime(self.adreno_bare)
        self.build(self.pin)
        recorded = self.record / "adrenometal-patches/0001-frontend.patch"
        self.git(self.adreno, "apply", "--reverse", str(recorded))
        self.git(self.adreno, "checkout", "-q", self.adreno_side)
        self.git(self.adreno, "apply", str(recorded))
        self.build(self.pin)
        self.assertEqual(self.git(self.adreno, "rev-parse", "HEAD"), self.adreno_bare)
        self.assertEqual(self.status(self.adreno), "M Frontend.mm\n?? Reflection.h")
        self.assertEqual((self.adreno / "Frontend.mm").read_text(), self.FRONTEND.replace("l2\n", "L2\n"))

    def test_ota_gpu_refuses_an_unpatched_checkout_with_a_clear_error(self) -> None:
        self.write_runtime(self.adreno_bare)
        with patch.object(olb, "apply_source_patches"), self.assertRaises(subprocess.CalledProcessError):
            self.build(self.pin)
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

    def init(self, cdhash: str | None, fw_dir: Path | None = None) -> dict:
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
            status = olb.init_builder(workspace=self.workspace, repo_dir=None, fw_dir=fw_dir, esp_dir=None,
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

        # The --runtime-dir record gained a camera: merged into the existing record, nothing dropped.
        (self.runtime_src / "opd2515-owner-trust-gpu.camera").write_text("aa" * 20 + "\n" + "bb" * 20 + "\n")
        self.init("88" * 20)
        self.assertEqual(self.record(), ["88" * 20, "aa" * 20, "bb" * 20, "e7" * 20])

    def test_recording_cameras_keeps_the_imported_firmware_in_the_status(self) -> None:
        """The camera records and the firmware files init imports are reported apart: the status lists the firmware
        file names and stays JSON, with or without a camera record in --runtime-dir."""
        fw = self.root / "fw"
        fw.mkdir()
        (fw / "regdb.bin").write_bytes(b"regdb")
        (self.runtime_src / "opd2515-owner-trust-gpu.camera").write_text("aa" * 20 + "\n")
        status = self.init("88" * 20, fw)
        self.assertEqual(status["imported_firmware"], ["regdb.bin"])
        json.dumps({k: v for k, v in status.items() if k != "stderr"})

        (self.workspace / "inputs/wifi-bdf/regdb.bin").unlink()
        (self.runtime_src / "opd2515-owner-trust-gpu.camera").unlink()
        status = self.init("88" * 20, fw)
        self.assertEqual(status["imported_firmware"], ["regdb.bin"])

    def test_a_malformed_record_is_a_warning_in_the_log(self) -> None:
        self.rt.mkdir(parents=True)
        (self.rt / "opd2515-owner-trust-gpu.camera").write_text("not a hash\n")
        (self.runtime_src / "opd2515-owner-trust-gpu.camera").write_text("aa" * 20 + "\nalso not a hash\n")
        status = self.init("88" * 20)
        self.assertIn("WARNING: ", status["stderr"])
        self.assertIn(":1: not a 40-hex CDHash: 'not a hash'", status["stderr"])
        self.assertNotIn("Traceback", status["stderr"])
        self.assertEqual((self.rt / "opd2515-owner-trust-gpu.camera").read_text(), "not a hash\n")

        (self.rt / "opd2515-owner-trust-gpu.camera").unlink()
        status = self.init("88" * 20)
        self.assertIn(":2: not a 40-hex CDHash: 'also not a hash'", status["stderr"])
        self.assertIn("its cameras are not merged", status["stderr"])
        self.assertEqual(self.record(), ["88" * 20])

    def test_an_unreadable_camera_is_a_warning_in_the_log(self) -> None:
        status = self.init(None)
        self.assertFalse((self.rt / "opd2515-owner-trust-gpu.camera").exists())
        self.assertIn("WARNING: cannot read the CDHash of", status["stderr"])
        self.assertIn("WARNING: no installed OPDCamera found", status["stderr"])
        shutil.rmtree(self.users)
        status = self.init("88" * 20)
        self.assertIn("none in any user's Library/OPDCamera", status["stderr"])


class BuilderImportTests(unittest.TestCase):
    def init(self, ws: Path, source: Path, kind: str) -> dict:
        with patch.object(olb, "ensure_workspace_root_policies", return_value=None), \
             patch.object(olb, "discover_llvm_bin", return_value=None), \
             patch.dict(os.environ, OPD_OTA_BUILDER_MOCK_CMD=""):
            return olb.init_builder(workspace=ws, repo_dir=None, fw_dir=source / "fw",
                                    esp_dir=source if kind == "esp" else None,
                                    runtime_dir=source if kind == "runtime" else None,
                                    ipsw_url="", kc_pin="", skip_clone=True, skip_kernelcache=True)

    def fixtures(self, root: Path) -> tuple[Path, Path]:
        ws, source = root / "builder", root / "source"
        # Supply every input locally so init never needs the host firmware directory.
        (source / "fw").mkdir(parents=True)
        for name in ("gen80900_gmu.bin", "gen80900_sqe.fw", "gen80900_zap.mbn", "bdwlan.elf", "regdb.bin"):
            (source / "fw" / name).write_bytes(b"fixture")
        return ws, source

    def test_interrupted_copy_is_retried_without_reusing_partial_input(self) -> None:
        runtime = Path("work/UniXNU") / olb.RUNTIME_REL
        for kind, src_rel, dst_rel in (
            ("firmware", "fw/gen80900_gmu.bin", Path("inputs/gpu-firmware/gen80900_gmu.bin")),
            ("runtime", "data-128g.dbr", runtime / "data-128g.dbr"),
            ("esp", "EFI/UniXNU/Payloads/scratch-data.img", runtime / "data-306g.dbr"),
        ):
            with self.subTest(kind=kind), tempfile.TemporaryDirectory() as td:
                ws, source = self.fixtures(Path(td))
                src, dst = source / src_rel, ws / dst_rel
                src.parent.mkdir(parents=True, exist_ok=True)
                src.write_bytes(b"complete fixture")
                copy = olb.shutil.copy2

                def interrupt(path, target):
                    if path != src:
                        return copy(path, target)
                    Path(target).write_bytes(b"partial")
                    raise OSError("interrupted copy")

                with patch.object(olb.shutil, "copy2", side_effect=interrupt):
                    with self.assertRaisesRegex(OSError, "interrupted copy"):
                        self.init(ws, source, kind)
                self.assertEqual(list(dst.parent.iterdir()), [])
                key = "imported_firmware" if kind == "firmware" else "imported_runtime"
                self.assertIn(dst.name, self.init(ws, source, kind)[key])
                self.assertEqual(dst.read_bytes(), b"complete fixture")
                src.write_bytes(b"different")
                self.assertNotIn(dst.name, self.init(ws, source, kind)[key])
                self.assertEqual(dst.read_bytes(), b"complete fixture")

    def test_publication_does_not_replace_a_concurrent_import(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            ws, source = self.fixtures(Path(td))
            src = source / "data-96g.dbr"
            dst = ws / "work/UniXNU" / olb.RUNTIME_REL / src.name
            src.write_bytes(b"this import")
            copy = olb.shutil.copy2

            def competing_copy(path, target):
                result = copy(path, target)
                if path == src:
                    dst.write_bytes(b"other import")
                return result

            with patch.object(olb.shutil, "copy2", side_effect=competing_copy):
                with self.assertRaises(FileExistsError):
                    self.init(ws, source, "runtime")
            self.assertEqual(list(dst.parent.iterdir()), [dst])
            self.assertEqual(dst.read_bytes(), b"other import")


class RuntimeDataSeedTests(unittest.TestCase):
    def init(self, ws: Path, source: Path | None) -> dict:
        # Keep init from copying any firmware from the host's default directory.
        for group, files in (("gpu-firmware", ("gen80900_gmu.bin", "gen80900_sqe.fw", "gen80900_zap.mbn")),
                             ("wifi-bdf", ("bdwlan.elf", "regdb.bin"))):
            folder = ws / "inputs" / group
            folder.mkdir(parents=True, exist_ok=True)
            for name in files:
                (folder / name).touch()
        with patch.object(olb, "ensure_workspace_root_policies", return_value=None), \
             patch.object(olb, "discover_llvm_bin", return_value=ws / "llvm"), \
             patch.dict(os.environ, OPD_OTA_BUILDER_MOCK_CMD=""):
            return olb.init_builder(workspace=ws, repo_dir=None, fw_dir=None, esp_dir=None,
                                    runtime_dir=source, ipsw_url="", kc_pin="",
                                    skip_clone=True, skip_kernelcache=True)

    def test_missing_runtime_explains_init_sources(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            ws = Path(td) / "Owner's builder"
            status = self.init(ws, None)
            self.assertFalse(status["ready"])
            self.assertIn("runtime:gpu_addon", status["missing"])
            self.assertIn("runtime:owner_trust_cache", status["missing"])
            self.assertIn("runtime:data_ramdisk", status["missing"])
            hint = next(part for part in status["remediation"].split("`") if part.startswith("sudo "))
            command = shlex.split(hint)
            self.assertEqual(command[:3], ["sudo", "opd-updater", "init-builder"])
            self.assertIn("--workspace", command)
            self.assertEqual(command[command.index("--workspace") + 1], str(ws))
            for flag in ("--runtime-dir", "--esp-dir"):
                self.assertIn(flag, status["remediation"])

    def test_init_preserves_final_data_seed_and_reuses_it(self) -> None:
        # BUILD_FROM_SOURCE.md step 4. build-data-seed also leaves a 2 GiB base.
        for size in (96, 128, 306):
            for with_base in (False, True):
                with self.subTest(size=size, with_base=with_base), tempfile.TemporaryDirectory() as td:
                    root = Path(td)
                    ws = root / "builder"
                    name = f"data-{size}g.dbr"
                    (root / name).write_bytes(b"final")
                    if with_base:
                        (root / "data-ram2g.dbr").write_bytes(b"base")
                    status = self.init(ws, root)
                    self.assertNotIn("runtime:data_ramdisk", status["missing"])
                    self.assertIn(name, status["imported_runtime"])
                    unixnu = ws / "work" / "UniXNU"
                    dest = unixnu / olb.RUNTIME_REL / name
                    self.assertEqual(dest.read_bytes(), b"final")
                    self.assertEqual(olb.find_runtime_payloads(ws)["data_ramdisk"], dest)
                    self.assertIn(f'data_ramdisk = "{olb.RUNTIME_REL / name}"',
                                  (unixnu / "unixnu.local.toml").read_text())
                    (root / name).write_bytes(b"changed")
                    self.assertNotIn(name, self.init(ws, root)["imported_runtime"])
                    self.assertEqual(dest.read_bytes(), b"final")

    def test_ambiguous_final_seeds_do_not_fall_back_to_the_base(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            for name in ("data-96g.dbr", "data-128g.dbr", "data-ram2g.dbr"):
                (root / name).write_bytes(b"seed")
            with self.assertRaisesRegex(ValueError, "Multiple Data seeds"):
                self.init(root / "builder", root)
            self.assertFalse((root / "builder/work/UniXNU/unixnu.local.toml").exists())
            rt = root / "builder/work/UniXNU" / olb.RUNTIME_REL
            for size in (96, 128):
                (rt / f"data-{size}g.dbr").touch()
            with patch.dict(os.environ, OPD_OTA_BUILDER_MOCK_CMD=""):
                status = olb.check_builder(root / "builder", None)
            self.assertFalse(status["ready"])
            self.assertIn("Multiple Data seeds", str(status["missing"]))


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



class SleepDuringLongStepsTests(unittest.TestCase):
    """A build, a builder setup and the kernelcache download hold off idle system sleep until the process ends, and so does
    opd-updater while it stages, sets up the builder or installs companions; a readiness check does not."""

    def test_long_steps_hold_off_idle_sleep(self) -> None:
        for cmd, held in ((["check"], False), (["fetch-kernelcache", "--out", "/nonexistent/kc"], True),
                          (["init"], True), (["build", "--source-tarball", "x", "--out-dir", "y"], True)):
            with (patch.object(sys, "argv", ["ota_local_build.py", *cmd]),
                  patch.object(olb.subprocess, "Popen") as popen,
                  patch.object(olb, "check_builder", return_value={"ready": True, "workspace": "w", "detail": ""}),
                  patch.object(olb, "fetch_apple_kernelcache", return_value={}),
                  patch.object(olb, "init_builder", return_value={"ready": True}),
                  patch.object(olb, "build_from_source_tarball", return_value={}),
                  contextlib.redirect_stdout(io.StringIO())):
                olb.main()
            calls = [c.args[0] for c in popen.call_args_list]
            self.assertEqual(calls, [["/usr/bin/caffeinate", "-i", "-t", "7200", "-w", str(os.getpid())]] if held else [], cmd[0])

    def test_updater_holds_an_assertion_for_its_long_steps(self) -> None:
        source = (Path(__file__).resolve().parents[1] / "tools/tablet/OPDUpdater/OPDUpdaterSystem.swift").read_text()
        self.assertIn('assertionType = "PreventUserIdleSystemSleep"', source)
        # A hung child process does not keep the system awake for good.
        self.assertIn("timeoutSeconds: CFTimeInterval = 2 * 60 * 60", source)
        self.assertIn("timeoutSeconds, timeoutAction as CFString, &id)", source)
        for start in ("public static func stageNext(", "public static func installCompanions(",
                      "public static func initBuilder("):
            body = source[source.index(start):]
            body = body[:body.index("\n    }\n")]
            self.assertRegex(body, r"let awake = OPDSleepGuard\.hold\(\"[^\"]+\"\)\n\s+defer \{ OPDSleepGuard\.release\(awake\) \}",
                             start)


if __name__ == "__main__":
    unittest.main()
