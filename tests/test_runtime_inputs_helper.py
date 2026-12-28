#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host unit tests for scripts/prepare_runtime_inputs.py (zero external deps, zero device I/O)."""
from __future__ import annotations

import errno
import hashlib
import importlib.util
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
import zlib
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

REPO_ROOT = Path(__file__).resolve().parent.parent
SCRIPT = REPO_ROOT / "scripts/prepare_runtime_inputs.py"


def load_mod(script: Path = SCRIPT):
    spec = importlib.util.spec_from_file_location(script.stem, script)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def make_synthetic_addon(path: Path, entries: list[tuple[str, int, bytes]]) -> None:
    def pad(b: bytes) -> bytes:
        return b + bytes(-len(b) % 8)

    body = b""
    for name, mode, data in entries:
        raw = name.encode("utf-8") + b"\0"
        packed = zlib.compress(data, 9)
        body += struct.pack("<IIQQ", len(raw), mode, len(data), len(packed)) + pad(raw) + pad(packed)
    path.write_bytes(b"NGPUADD2" + struct.pack("<IIQ", len(entries), 0, 24 + len(body)) + body)


def make_synthetic_trust_bundle(path: Path, modules_hashes: list[list[bytes]]) -> None:
    mods: list[bytes] = []
    for idx, hashes in enumerate(modules_hashes):
        ident = uuid.uuid5(uuid.NAMESPACE_URL, f"opd2515-test-{idx}").bytes
        mod = struct.pack("<I16sI", 2, ident, len(hashes))
        for h in sorted(hashes):
            mod += h + bytes([2, 0, 0, 0])
        mods.append(mod)
    cursor = 4 + 4 * len(mods)
    offsets: list[int] = []
    for m in mods:
        offsets.append(cursor)
        cursor += len(m)
    path.write_bytes(struct.pack(f"<{1 + len(mods)}I", len(mods), *offsets) + b"".join(mods))


def make_synthetic_dbr(path: Path, logical_gib: int, vol_uuid: str) -> None:
    page = bytearray(4096)
    page[32:36] = b"APSB"
    page[240:256] = uuid.UUID(vol_uuid).bytes
    logical = logical_gib * (1024**3)
    hdr = struct.pack("<8sIIQQ", b"DBRDISK1", 1, 4096, logical, 1)
    ext = struct.pack("<QQ", 0, 4096)
    path.write_bytes(hdr + ext + bytes(page))


class TestPrepareRuntimeInputs(unittest.TestCase):
    def setUp(self) -> None:
        self.mod = load_mod()

    def test_validate_gpu_addon_and_reject_corrupt(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "gpu.bin"
            make_synthetic_addon(
                p,
                [
                    ("GPUBundles/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal", 0o755, b"METAL"),
                    ("sbin/BlueTool", 0o755, b"BT"),
                ],
            )
            meta = self.mod.validate_gpu_addon(p)
            self.assertEqual(meta["entry_count"], 2)
            self.assertTrue(meta["has_native_adreno_metal"])
            self.assertTrue(meta["has_bluetool"])

            bad = Path(td) / "bad.bin"
            bad.write_bytes(b"NOTADDON1234567890123456")
            with self.assertRaises(ValueError):
                self.mod.validate_gpu_addon(bad)

    # The lines of UniXNU scripts/make-macos-autologin-addon.py that the AutoLogin changes touch, in their order
    AUTOLOGIN_SH = (
        b"base='/Library/Application Support/UniXNU/AutoLogin'\n"
        b'user=$(/bin/cat "$base/user")\n'
        b'/usr/bin/id "$user" >/dev/null\n'
        b"/usr/bin/pmset -a displaysleep 0 sleep 0 || /usr/bin/logger -t UniXNUAutoLogin 'pmset failed'\n"
        b'/usr/bin/sudo -H -u "$user" /usr/bin/defaults -currentHost write com.apple.screensaver idleTime -int 0 || '
        b"/usr/bin/logger -t UniXNUAutoLogin 'Screensaver preference failed'\n"
        b"changed=0\n"
        b'if ! /usr/bin/cmp -s "$base/kcpassword" /private/etc/kcpassword; then\n'
        b'    /usr/bin/install -o root -g wheel -m 600 "$base/kcpassword" /private/etc/kcpassword\n'
        b"    changed=1\n"
        b"fi\n"
    )
    DESKTOP_AWAKE = plistlib.dumps({"Label": "org.unixnu.desktop-awake", "RunAtLoad": True, "KeepAlive": True,
                                    "ProgramArguments": ["/usr/bin/caffeinate", "-d", "-i", "-s"]})

    def test_autologin_addon_keeps_the_password_and_the_sleep_times(self) -> None:
        base = "Library/Application Support/UniXNU/AutoLogin/"
        awake = "Library/LaunchDaemons/org.unixnu.desktop-awake.plist"
        others = [("sbin/BlueTool", 0o755, b"BT"), (base + "user", 0o600, b"anna\n"),
                  (base + "kcpassword", 0o600, b"build-time")]
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            addon = root / "UniXNU" / self.mod.RUNTIME_REL / "opd2515-gpu-addon.bin"
            addon.parent.mkdir(parents=True)
            make_synthetic_addon(addon, [*others[:2], (base + "install.sh", 0o700, self.AUTOLOGIN_SH), others[2],
                                         (awake, 0o644, self.DESKTOP_AWAKE)])
            addon.chmod(0o600)
            cmd = [sys.executable, str(SCRIPT), "--unixnu", str(root / "UniXNU"), "patch-autologin"]
            run = subprocess.run(cmd, check=True, capture_output=True, text=True)
            self.assertNotIn("WARNING", run.stderr)
            patched = addon.read_bytes()
            lines = self.AUTOLOGIN_SH.splitlines(keepends=True)
            script = b"".join([lines[0], self.mod.SLEEP_DEFAULTS_ONCE, *lines[1:3], lines[5], self.mod.KCPASSWORD_FILL_IN,
                               *lines[7:]])
            job = plistlib.loads(self.DESKTOP_AWAKE) | {"Disabled": True}
            make_synthetic_addon(root / "want.bin", [*others[:2], (base + "install.sh", 0o700, script), others[2],
                                                     (awake, 0o644, plistlib.dumps(job))])
            self.assertEqual(patched, (root / "want.bin").read_bytes())
            self.assertEqual(addon.stat().st_mode & 0o777, 0o600)
            self.assertEqual(sorted(addon.parent.iterdir()), [addon])
            self.mod.validate_gpu_addon(addon)
            subprocess.run(cmd, check=True, capture_output=True)
            self.assertEqual(addon.read_bytes(), patched)

            # Run the script the way it runs at boot, on files in a temporary directory, for the account it was built
            # for and for an account name that does not exist: there the script stops at the account check.
            (root / "kcpassword").write_bytes(b"build-time")
            etc = root / "etc-kcpassword"
            pmset = root / "pmset"
            pmset.write_text('#!/bin/sh\nif [ "$1" = -g ]; then cat "$tbase/custom"; exit; fi\n'
                             '[ ! -e "$tbase/fail" ] || exit 1\necho "$*" >> "$tbase/set"\n')
            pmset.chmod(0o755)
            sh = (script.replace(b"/private/etc/kcpassword", b'"$etc"').replace(b"-o root -g wheel ", b"")
                  .replace(b"/usr/bin/pmset", str(pmset).encode()).replace(b"/usr/bin/logger", b":")
                  .replace(b"'/Library/Application Support/UniXNU/AutoLogin'", b'"$tbase"')).decode()
            env = {"tbase": str(root), "etc": str(etc), "PATH": "/usr/bin:/bin"}
            never = " displaysleep         0\n sleep                0\n"
            chosen = " displaysleep         5\n sleep                1\n"
            defaults = ["-b displaysleep 2 sleep 1", "-c displaysleep 10 sleep 1"]
            me = subprocess.run(["/usr/bin/id", "-un"], check=True, capture_output=True, text=True).stdout
            for user, before, custom, sets in ((me, None, f"Battery Power:\n{never}AC Power:\n{never}", 2),
                                               (me, b"changed by the user", f"Battery Power:\n{never}AC Power:\n{never}", 2),
                                               (me, None, f"Battery Power:\n{chosen}AC Power:\n{never}", 0),
                                               ("no-such-account-opd\n", None, f"Battery Power:\n{never}AC Power:\n{never}", 2)):
                for name in ("set", "sleep-defaults", "etc-kcpassword", "fail"):
                    (root / name).unlink(missing_ok=True)
                (root / "user").write_text(user)
                if before is not None:
                    etc.write_bytes(before)
                (root / "custom").write_text(custom)
                for _ in range(2):  # the second boot changes nothing
                    boot = subprocess.run(["/bin/sh", "-eu", "-c", sh], env=env, capture_output=True)
                    self.assertEqual(boot.returncode != 0, user != me)
                self.assertEqual(etc.read_bytes() if etc.exists() else None,
                                 before or (b"build-time" if user == me else None))
                written = (root / "set").read_text().splitlines() if (root / "set").exists() else []
                self.assertEqual(written, defaults[:sets])
                self.assertTrue((root / "sleep-defaults").exists())

            # pmset fails: no marker, and the next boot sets the defaults.
            for name in ("set", "sleep-defaults"):
                (root / name).unlink(missing_ok=True)
            (root / "user").write_text(me)
            (root / "custom").write_text(f"Battery Power:\n{never}AC Power:\n{never}")
            (root / "fail").touch()
            subprocess.run(["/bin/sh", "-eu", "-c", sh], env=env, check=True, capture_output=True)
            self.assertFalse((root / "sleep-defaults").exists() or (root / "set").exists())
            (root / "custom").write_text("")  # pmset reads nothing: nothing is set, nothing is marked
            (root / "fail").unlink()
            subprocess.run(["/bin/sh", "-eu", "-c", sh], env=env, check=True, capture_output=True)
            self.assertFalse((root / "sleep-defaults").exists() or (root / "set").exists())
            (root / "custom").write_text(f"Battery Power:\n{never}AC Power:\n{never}")
            subprocess.run(["/bin/sh", "-eu", "-c", sh], env=env, check=True, capture_output=True)
            self.assertEqual((root / "set").read_text().splitlines(), defaults)
            self.assertTrue((root / "sleep-defaults").exists())

            make_synthetic_addon(addon, others)
            self.assertEqual(self.mod.patch_autologin(addon), (False, []))
            out = root / "out.bin"
            make_synthetic_addon(addon, [(awake, 0o644, self.DESKTOP_AWAKE)])
            original = addon.read_bytes()
            self.assertEqual(self.mod.patch_autologin(addon, out), (True, []))
            self.assertEqual(addon.read_bytes(), original)
            self.assertEqual(self.mod.patch_autologin(out, root / "again.bin"), (False, []))
            self.assertFalse((root / "again.bin").exists())

            # An install.sh of an unknown form stays as it is, and desktop-awake is still disabled.
            make_synthetic_addon(addon, [(base + "install.sh", 0o700, b"#!/bin/sh\n"), (awake, 0o644, self.DESKTOP_AWAKE)])
            changed, problems = self.mod.patch_autologin(addon, out)
            self.assertTrue(changed)
            self.assertEqual(len(problems), 2)
            self.assertRegex(problems[0], "kcpassword in an unknown way")
            self.assertRegex(problems[1], "sleep times in an unknown way")
            make_synthetic_addon(root / "want.bin", [(base + "install.sh", 0o700, b"#!/bin/sh\n"),
                                                     (awake, 0o644, plistlib.dumps(job))])
            self.assertEqual(out.read_bytes(), (root / "want.bin").read_bytes())
            run = subprocess.run(cmd, check=True, capture_output=True, text=True)
            self.assertEqual(run.stderr.count("WARNING"), 2)
            make_synthetic_addon(addon, [(awake, 0o644, b"not a plist")])
            changed, problems = self.mod.patch_autologin(addon)
            self.assertFalse(changed)
            self.assertRegex(problems[0], "not a property list")

            # A screen saver line of another form is reported; the other changes are made.
            other_saver = self.AUTOLOGIN_SH.replace(b"idleTime -int 0", b"idleTime 0")
            make_synthetic_addon(addon, [(base + "install.sh", 0o700, other_saver)])
            changed, problems = self.mod.patch_autologin(addon, out)
            self.assertTrue(changed)
            self.assertEqual(len(problems), 1)
            self.assertRegex(problems[0], "screen saver in an unknown way")

            # An addon patched at b29e035f: its block after the account check moves before it, and the screen saver
            # line goes.
            b29 = self.AUTOLOGIN_SH.replace(lines[3], self.mod.SLEEP_DEFAULTS_AFTER_ACCOUNT).replace(
                lines[6], self.mod.KCPASSWORD_FILL_IN)
            make_synthetic_addon(addon, [(base + "install.sh", 0o700, b29)])
            self.assertEqual(self.mod.patch_autologin(addon, out), (True, []))
            make_synthetic_addon(root / "want.bin", [(base + "install.sh", 0o700, script)])
            self.assertEqual(out.read_bytes(), (root / "want.bin").read_bytes())

    def test_gpu_build_names_the_tools_that_the_build_account_lacks(self) -> None:
        with tempfile.TemporaryDirectory() as tmp, patch.object(shutil, "which", return_value=None):
            with self.assertRaisesRegex(RuntimeError, "rustup.*rust-src"):
                self.mod.gpu_build_environment({"PATH": tmp, "HOME": tmp})

    def test_ota_trust_cache_covers_every_program_of_the_addon(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            unixnu, out = Path(tmp) / "unixnu", Path(tmp) / "out"
            runtime = unixnu / self.mod.RUNTIME_REL
            runtime.mkdir(parents=True)
            out.mkdir()
            macho = b"\xcf\xfa\xed\xfe" + b"shim"
            make_synthetic_addon(runtime / "opd2515-gpu-addon.bin", [
                (self.mod.GPU_METADATA, 0o644, b'{"component":"rev","metal_source_sha256":"patched"}'),
                ("bootshim/apfs_boot_util", 0o755, macho)])
            make_synthetic_trust_bundle(runtime / "opd2515-owner-trust-gpu.bundle", [[bytes([1] * 20)]])
            appended = []

            def run(cmd, **_):
                appended.extend(cmd[4:])
                shutil.copyfile(cmd[2], cmd[3])

            with (patch.object(self.mod, "adrenometal_identity", return_value={"component": "rev", "metal_source_sha256": "patched"}),
                  patch.object(self.mod, "_codesign_cdhash", return_value="ab" * 20),
                  patch.object(self.mod.subprocess, "run", side_effect=run)):
                self.mod.prepare_ota_gpu(unixnu, Path(tmp), out)
            self.assertEqual(appended, ["ab" * 20])

    def test_ota_gpu_rebuilds_an_addon_of_the_unpatched_sources(self) -> None:
        """The component stays the gitlink with board/opd2515/adrenometal-patches applied: only the source digest tells an
        addon or a plugin build of the bare commit apart, and neither is reused."""
        with tempfile.TemporaryDirectory() as tmp:
            unixnu = Path(tmp) / "unixnu"
            runtime = unixnu / self.mod.RUNTIME_REL
            runtime.mkdir(parents=True)
            make_synthetic_addon(runtime / "opd2515-gpu-addon.bin", [
                (self.mod.GPU_METADATA, 0o644, b'{"component":"rev","metal_source_sha256":"bare"}')])
            make_synthetic_trust_bundle(runtime / "opd2515-owner-trust-gpu.bundle", [[bytes([1] * 20)]])
            plugin = unixnu / "build/adreno-metal-plugin-macos27"
            metadata = plugin / self.mod.GPU_METADATA.split("/", 1)[1]
            metadata.parent.mkdir(parents=True)
            metadata.write_text('{"component":"rev","metal_source_sha256":"bare","target":"macos27"}')
            (plugin / "Shader Cache.app/Contents/MacOS").mkdir(parents=True)
            (plugin / "Shader Cache.app/Contents/MacOS/ShaderCacheRegister").write_bytes(b"x")
            with (patch.object(self.mod, "adrenometal_identity", return_value={"component": "rev", "metal_source_sha256": "patched"}),
                  patch.object(self.mod, "gpu_build_environment", side_effect=RuntimeError("rebuild")) as rebuild):
                with self.assertRaisesRegex(RuntimeError, "rebuild"):
                    self.mod.prepare_ota_gpu(unixnu, Path(tmp), Path(tmp))
            rebuild.assert_called_once()

    def test_adrenometal_identity_names_the_patched_sources(self) -> None:
        unixnu = Path("/nonexistent/UniXNU")
        checked = []
        with (patch.object(self.mod.subprocess, "check_output", return_value="c8365c7\n"),
              patch.object(self.mod.adrenometal_patches, "check_tree", side_effect=lambda *a: checked.append(a)),
              patch.object(self.mod.adrenometal_patches, "source_digest", return_value="digest")):
            self.assertEqual(self.mod.adrenometal_identity(unixnu), {"component": "c8365c7", "metal_source_sha256": "digest"})
            self.assertEqual(checked, [(unixnu / "drivers/AdrenoMetal", self.mod.adrenometal_patches.PATCH_DIR)])
            with patch.object(self.mod.adrenometal_patches, "patches", return_value=[]):
                self.assertEqual(self.mod.adrenometal_identity(unixnu), {"component": "c8365c7"})
        self.assertTrue(self.mod.matches_identity({"component": "a", "metal_source_sha256": "d", "target": "macos27"},
                                                  {"component": "a", "metal_source_sha256": "d"}))
        self.assertFalse(self.mod.matches_identity({"component": "a"}, {"component": "a", "metal_source_sha256": "d"}))

    def test_ota_gpu_refresh_preserves_non_graphics_records(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            original, rebuilt, result = (root / x for x in ("old", "built", "new"))
            metadata = "GPUBundles/NativeAdrenoMetal.bundle/Contents/Resources/gpu-build.json"
            local = [("sbin/BlueTool", 0o755, b"local"), ("Library/AutoLogin/user", 0o600, b"owner")]
            make_synthetic_addon(original, [(metadata, 0o644, b'{"component":"old"}'), *local,
                                            ("Applications/Shader Cache.app/obsolete", 0o755, b"stale")])
            make_synthetic_addon(rebuilt, [(metadata, 0o644, b'{"component":"new"}')])
            self.mod.merge_gpu_addon(original, rebuilt, result)
            self.assertEqual(self.mod.gpu_component(result), "new")
            self.assertEqual(self.mod.validate_gpu_addon(result)["entries"],
                             ["sbin/BlueTool", "Library/AutoLogin/user", metadata])
            expected = root / "expected"
            make_synthetic_addon(expected, local + [(metadata, 0o644, b'{"component":"new"}')])
            self.assertEqual(result.read_bytes(), expected.read_bytes())
            make_synthetic_addon(rebuilt, [("sbin/BlueTool", 0o755, b"unexpected")])
            with self.assertRaises(ValueError):
                self.mod.merge_gpu_addon(original, rebuilt, result)

    def test_validate_trust_bundle_and_reject_unsorted(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "trust.bundle"
            h1 = bytes([0x01] * 20)
            h2 = bytes([0x02] * 20)
            h3 = bytes([0xAA] * 20)
            make_synthetic_trust_bundle(p, [[h1, h2], [h3]])
            meta = self.mod.validate_trust_bundle(p)
            self.assertEqual(meta["module_count"], 2)
            self.assertEqual(meta["total_entries"], 3)

            # Corrupt order: swap h2 before h1
            raw = bytearray(p.read_bytes())
            off0 = struct.unpack_from("<I", raw, 4)[0]
            e0 = bytes(raw[off0 + 24 : off0 + 48])
            e1 = bytes(raw[off0 + 48 : off0 + 72])
            raw[off0 + 24 : off0 + 48] = e1
            raw[off0 + 48 : off0 + 72] = e0
            bad = Path(td) / "unsorted.bundle"
            bad.write_bytes(raw)
            with self.assertRaises(ValueError):
                self.mod.validate_trust_bundle(bad)

    def test_sparse_data_seed_scan_must_not_drop_later_pages(self) -> None:
        grow = load_mod(SCRIPT.with_name("grow_data_seed.py"))
        with tempfile.TemporaryDirectory() as td:
            raw = Path(td) / "seed.raw"
            out = Path(td) / "data.dbr"
            # The first page passes the volume UUID check even if the last page is lost.
            first = bytearray(4096)
            first[32:36] = b"APSB"
            first[240:256] = uuid.UUID(grow.DEFAULT_VOLUME_UUID).bytes
            offset = 4 * 1024**2
            last = b"Z" * 4096
            logical = 3 * 1024**3
            with raw.open("wb") as f:
                f.write(first)
                f.seek(offset)
                f.write(last)
                f.truncate(logical)

            # Per Apple's lseek(2), only ENXIO ends a SEEK_DATA scan.
            # Script the extent map independently of the host filesystem.
            for code in (errno.EIO, errno.EINVAL, errno.EOVERFLOW):
                failed = Path(td) / f"error-{code}.dbr"
                with self.subTest(code=code), patch.object(
                    grow.os, "lseek", side_effect=[0, 4096, OSError(code, "seek failed")]
                ):
                    with self.assertRaises(OSError) as caught:
                        grow.dbr_pack(raw, failed)
                    self.assertEqual(caught.exception.errno, code)
                    self.assertFalse(failed.exists())

            seeks = [0, 4096, offset, offset + 4096, OSError(errno.ENXIO, "trailing hole")]
            with patch.object(grow.os, "lseek", side_effect=seeks):
                grow.dbr_pack(raw, out)
            expected = struct.pack("<8sIIQQQQQQ", b"DBRDISK1", 1, 4096, logical, 2, 0, 4096, offset, 4096)
            self.assertEqual(out.read_bytes(), expected + first + last)

            def shrink(_fd, _pos, _whence):
                with raw.open("r+b") as f:
                    f.truncate(4096)
                raise OSError(errno.ENXIO, "past new EOF")

            short = Path(td) / "truncated.dbr"
            with patch.object(grow.os, "lseek", side_effect=shrink):
                with self.assertRaisesRegex(ValueError, "Raw input changed"):
                    grow.dbr_pack(raw, short)
            self.assertFalse(short.exists())

    def test_validate_dbr_seed_and_uuid_guard(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "data-128g.dbr"
            make_synthetic_dbr(p, 128, self.mod.DEFAULT_VOLUME_UUID)
            meta = self.mod.validate_dbr_seed(p)
            self.assertEqual(meta["logical_gib"], 128)
            self.assertIn(self.mod.DEFAULT_VOLUME_UUID, meta["volume_uuids"])

            wrong = Path(td) / "wrong.dbr"
            make_synthetic_dbr(wrong, 128, "11111111-2222-3333-4444-555555555555")
            with self.assertRaises(ValueError):
                self.mod.validate_dbr_seed(wrong)

    def test_import_from_esp_dir_updates_toml_for_256gb_seed(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            fake_unixnu = td_p / "UniXNU"
            fake_unixnu.mkdir()
            local_toml = fake_unixnu / "unixnu.local.toml"
            local_toml.write_text(
                '[build]\n'
                'device = "../../board/opd2515"\n'
                'owner_trust_cache = "out/opd2515/macos-27.3-26C5035r/opd2515_macos/runtime/opd2515-owner-trust-gpu.bundle"\n'
                'gpu_addon = "out/opd2515/macos-27.3-26C5035r/opd2515_macos/runtime/opd2515-gpu-addon.bin"\n'
                'data_ramdisk = "out/opd2515/macos-27.3-26C5035r/opd2515_macos/runtime/data-306g.dbr"\n',
                encoding="utf-8",
            )

            esp_payloads = td_p / "esp/EFI/UniXNU/Payloads"
            esp_payloads.mkdir(parents=True)
            make_synthetic_addon(
                esp_payloads / "kernel-stable.macho.gpuaddon",
                [
                    ("GPUBundles/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal", 0o755, b"METAL"),
                    ("sbin/BlueTool", 0o755, b"BT"),
                ],
            )
            make_synthetic_trust_bundle(
                esp_payloads / "kernel-stable.macho.trustcache",
                [[bytes([0x10] * 20)], [bytes([0x20] * 20)]],
            )
            make_synthetic_dbr(
                esp_payloads / "scratch-data.img",
                128,
                self.mod.DEFAULT_VOLUME_UUID,
            )

            r = subprocess.run(
                [
                    sys.executable, str(SCRIPT),
                    "--unixnu", str(fake_unixnu),
                    "import-from-esp", "--esp-dir", str(td_p / "esp"),
                ],
                capture_output=True, text=True,
            )
            self.assertEqual(r.returncode, 0, msg=r.stdout + r.stderr)
            rt_dir = fake_unixnu / self.mod.RUNTIME_REL
            self.assertTrue((rt_dir / "opd2515-gpu-addon.bin").is_file())
            self.assertTrue((rt_dir / "opd2515-owner-trust-gpu.bundle").is_file())
            self.assertTrue((rt_dir / "data-128g.dbr").is_file())
            self.assertTrue((fake_unixnu / self.mod.ROOT_POLICY_REL / "OS/manifest.header.bin").is_file())
            updated = local_toml.read_text(encoding="utf-8")
            self.assertIn("data-128g.dbr", updated)
            self.assertNotIn("data-306g.dbr", updated)

    def test_failed_import_preparation_preserves_previous_runtime_and_config(self) -> None:
        for failure in ("root policy", "configuration"):
            with self.subTest(failure=failure), tempfile.TemporaryDirectory() as td:
                root = Path(td)
                unixnu = root / "UniXNU"
                runtime = unixnu / self.mod.RUNTIME_REL
                runtime.mkdir(parents=True)
                toml = unixnu / "unixnu.local.toml"
                previous = {
                    runtime / "opd2515-gpu-addon.bin": b"previous GPU addon",
                    runtime / "opd2515-owner-trust-gpu.bundle": b"previous trust bundle",
                    runtime / "data-128g.dbr": b"previous Data seed",
                    toml: b'[build]\ndata_ramdisk = "previous.dbr"\n',
                }
                for path, data in previous.items():
                    path.write_bytes(data)
                payload = root / "esp" / "EFI/UniXNU/Payloads"
                payload.mkdir(parents=True)
                make_synthetic_addon(payload / "kernel-stable.macho.gpuaddon", [
                    ("GPUBundles/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal", 0o755, b"METAL"),
                ])
                make_synthetic_trust_bundle(payload / "kernel-stable.macho.trustcache", [[b"x" * 20]])
                make_synthetic_dbr(payload / "scratch-data.img", 128, self.mod.DEFAULT_VOLUME_UUID)

                args = SimpleNamespace(esp_dir=root / "esp", esp_img=None, boot_img=None,
                                       unixnu=unixnu, slot="stable")
                operation = "ensure_root_policies" if failure == "root policy" else "update_local_toml_key"
                with patch.object(self.mod, operation, side_effect=OSError("injected preparation failure")):
                    with self.assertRaisesRegex(OSError, "injected preparation failure"):
                        self.mod.cmd_import_from_esp(args)
                for path, data in previous.items():
                    self.assertEqual(path.read_bytes(), data, str(path))
                self.assertEqual(set(runtime.iterdir()), set(previous) - {toml})

    def test_switch_os_puts_the_owner_module_after_the_apple_ones(self) -> None:
        mod = load_mod()
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            make_synthetic_trust_bundle(tmp / "a.bundle", [[b"\x01" * 20], [b"\x02" * 20], [b"\x03" * 20], [b"\x04" * 20]])
            modules = mod._trust_modules(tmp / "a.bundle")
            self.assertEqual(len(modules), 4)
            for value, module in enumerate(modules, 1):
                self.assertIn(bytes([value]) * 20, module)

    def test_trust_bundle_cdhashes_reads_every_module(self) -> None:
        mod = load_mod()
        with tempfile.TemporaryDirectory() as td:
            bundle = Path(td) / "trust.bundle"
            make_synthetic_trust_bundle(bundle, [[b"\x01" * 20, b"\x02" * 20], [b"\xaa" * 20]])
            self.assertEqual(mod.trust_bundle_cdhashes(bundle), {"01" * 20, "02" * 20, "aa" * 20})

    def test_camera_cdhashes_keep_the_cameras_earlier_builds_trusted(self) -> None:
        """A rebuilt owner module trusts the kit's OPDCamera and every OPDCamera an earlier build trusted: the tablet runs
        whichever build was installed there, and AMFI refuses to start one whose CDHash is missing (OS_REASON_EXEC)."""
        mod = self.mod
        installed, kit, given = "88" * 20, "e7" * 20, "Ab" * 20
        with tempfile.TemporaryDirectory() as td:
            record = Path(td) / mod.CAMERA_TRUST_RECORD
            self.assertEqual(mod.read_camera_record(record), [])
            self.assertEqual(mod.camera_cdhashes(record, installed, []), {installed})
            mod.write_camera_record(record, {installed})
            self.assertEqual(mod.camera_cdhashes(record, kit, []), {installed, kit})
            self.assertEqual(mod.camera_cdhashes(record, None, [given]), {installed, given.lower()})
            mod.write_camera_record(record, {installed, kit})
            self.assertEqual(mod.read_camera_record(record), sorted([installed, kit]))
            record.write_text(f"# kept by build-gpu-and-trust\n\n{installed.upper()}\n")
            self.assertEqual(mod.read_camera_record(record), [installed])
            with self.assertRaises(ValueError):
                mod.camera_cdhashes(record, None, ["xyz"])
            # --forget-camera-cdhash: a forgotten camera is neither trusted nor recorded, except the kit's own.
            mod.write_camera_record(record, {installed, kit, given.lower()})
            self.assertEqual(mod.camera_cdhashes(record, None, [], [given]), {installed, kit})
            self.assertEqual(mod.camera_cdhashes(record, kit, [], [kit.upper(), installed]), {kit, given.lower()})
            with self.assertRaises(ValueError):
                mod.camera_cdhashes(record, None, [], ["xyz"])
            record.write_text(installed + "\nnot a hash\n")
            with self.assertRaisesRegex(mod.CameraRecordError, r":2: not a 40-hex CDHash: 'not a hash' \(fix or delete"):
                mod.read_camera_record(record)

    def tablet_listing(self, *cameras: tuple[str, str | None]) -> str:
        """Output of the remote listing _tablet_camera_cdhashes runs: per camera its path, then codesign's output."""
        out = ""
        for path, cdhash in cameras:
            out += f"@@camera {path}\n"
            out += (f"Identifier=org.unixnu.opd-camera\nCDHash={cdhash}\n" if cdhash
                    else f"{path}: code object is not signed at all\n@@unreadable\n")
        return out or "@@none\n"

    def test_check_camera_reports_a_camera_missing_from_the_trust_bundle(self) -> None:
        mod = self.mod
        own = "/var/tablet/macos/" + mod.CAMERA_IN_HOME
        other = "/var/tablet/guest/" + mod.CAMERA_IN_HOME
        with tempfile.TemporaryDirectory() as td:
            bundle = Path(td) / "trust.bundle"
            make_synthetic_trust_bundle(bundle, [[b"\x01" * 20], [b"\x88" * 20]])
            args = SimpleNamespace(unixnu=Path(td), trust=bundle, cdhash="88" * 20, binary=None, pad=None)
            with patch("sys.stdout", new_callable=io.StringIO):
                self.assertEqual(mod.cmd_check_camera(args), 0)
            args.cdhash = "E7" * 20
            with patch("sys.stderr", new_callable=io.StringIO) as err:
                self.assertEqual(mod.cmd_check_camera(args), 1)
            self.assertIn("e7" * 20, err.getvalue())
            self.assertIn("--camera-cdhash", err.getvalue())

            calls: list[tuple[list[str], dict]] = []
            listing = self.tablet_listing((own, "01" * 20))

            def tablet(cmd, **kwargs):
                calls.append((cmd, kwargs))
                return subprocess.CompletedProcess(cmd, 0, listing, "")

            args.cdhash, args.pad = None, "root@pad"
            with patch.object(mod.subprocess, "run", side_effect=tablet), patch("sys.stdout", new_callable=io.StringIO) as out:
                self.assertEqual(mod.cmd_check_camera(args), 0)
            self.assertIn("PASS", out.getvalue())
            cmd, kwargs = calls[0]
            self.assertEqual(cmd[0], "ssh")
            self.assertIn("root@pad", cmd)
            self.assertIn("ServerAliveInterval=5", cmd)
            self.assertIn("ServerAliveCountMax=3", cmd)
            self.assertEqual(kwargs["timeout"], mod.SSH_TIMEOUT_S)
            self.assertTrue(cmd[-1].startswith("/bin/sh -c "))
            self.assertIn(f"{mod.TABLET_USERS}/*/{mod.CAMERA_IN_HOME}", cmd[-1])

            # Every user's camera is checked: one of two missing from the trust bundle is a FAIL naming that one.
            listing = self.tablet_listing((own, "01" * 20), (other, "e7" * 20))
            with patch.object(mod.subprocess, "run", side_effect=tablet), \
                    patch("sys.stdout", new_callable=io.StringIO) as out, patch("sys.stderr", new_callable=io.StringIO) as err:
                self.assertEqual(mod.cmd_check_camera(args), 1)
            self.assertIn(own, out.getvalue())
            self.assertIn(f"FAIL: OPDCamera {'e7' * 20} (root@pad:{other})", err.getvalue())

            # A readable camera that is trusted and another that cannot be read: status 3, one ERROR line for it.
            listing = self.tablet_listing((own, "01" * 20), (other, None))
            with patch.object(mod.subprocess, "run", side_effect=tablet), \
                    patch("sys.stdout", new_callable=io.StringIO), patch("sys.stderr", new_callable=io.StringIO) as err:
                self.assertEqual(mod.cmd_check_camera(args), mod.CHECK_CAMERA_UNREADABLE)
            self.assertEqual(err.getvalue().strip().splitlines(),
                             [f"ERROR: check-camera: codesign on root@pad cannot read {other}: "
                              f"{other}: code object is not signed at all"])

    def test_check_camera_internal_errors_have_their_own_status(self) -> None:
        """A missing or invalid trust bundle or a malformed --cdhash is CHECK_CAMERA_ERROR (4), not a FAIL (1): the camera
        was never compared."""
        mod = self.mod
        with tempfile.TemporaryDirectory() as td:
            bad = Path(td) / "bad.bundle"
            bad.write_bytes(b"\x00" * 4)
            for trust, cdhash in ((Path(td) / "missing.bundle", "88" * 20), (bad, "88" * 20), (bad, "xyz")):
                args = SimpleNamespace(unixnu=Path(td), trust=trust, cdhash=cdhash, binary=None, pad=None)
                with patch("sys.stderr", new_callable=io.StringIO) as err:
                    self.assertEqual(mod.cmd_check_camera(args), mod.CHECK_CAMERA_ERROR)
                self.assertTrue(err.getvalue().startswith("ERROR: check-camera: "), err.getvalue())
                self.assertEqual(len(err.getvalue().strip().splitlines()), 1, err.getvalue())

    def test_check_camera_binary_uses_the_bundle_it_is_given(self) -> None:
        """--binary <dir>/OPDCamera.systemextension reads that bundle, not another OPDCamera elsewhere under <dir>."""
        mod = self.mod
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            for bundle in (root / "A-older/OPDCamera.systemextension", root / "OPDCamera.systemextension"):
                (bundle / "Contents/MacOS").mkdir(parents=True)
                (bundle / "Contents/MacOS/OPDCamera").write_bytes(b"\xcf\xfa\xed\xfe")
            given = root / "OPDCamera.systemextension"
            trust = root / "trust.bundle"
            make_synthetic_trust_bundle(trust, [[b"\x01" * 20], [b"\x88" * 20]])
            read: list[Path] = []

            def cdhash(path: Path) -> str:
                read.append(path)
                return "88" * 20 if path.parent.parent.parent == given else "e7" * 20

            args = SimpleNamespace(unixnu=root, trust=trust, cdhash=None, binary=given, pad=None)
            with patch.object(mod, "_codesign_cdhash", side_effect=cdhash), patch("sys.stdout", new_callable=io.StringIO):
                self.assertEqual(mod.cmd_check_camera(args), 0)
            self.assertEqual(read, [given / "Contents/MacOS/OPDCamera"])
            self.assertEqual(mod.opd_camera_executable(given / "Contents/MacOS/OPDCamera"), given / "Contents/MacOS/OPDCamera")
            self.assertEqual(mod.opd_camera_executable(root), root / "A-older/OPDCamera.systemextension/Contents/MacOS/OPDCamera")
            self.assertIsNone(mod.opd_camera_executable(root / "missing.systemextension"))

    def test_check_camera_reports_an_unreadable_camera_in_one_line(self) -> None:
        """ssh that cannot reach the tablet or hangs, no OPDCamera installed, or a codesign failure: one ERROR line and
        exit status 3 (CHECK_CAMERA_UNREADABLE), no traceback."""
        mod = self.mod
        with tempfile.TemporaryDirectory() as td:
            trust = Path(td) / "trust.bundle"
            make_synthetic_trust_bundle(trust, [[b"\x01" * 20]])
            args = SimpleNamespace(unixnu=Path(td), trust=trust, cdhash=None, binary=None, pad="pad")
            camera = "/var/tablet/macos/" + mod.CAMERA_IN_HOME
            for returncode, stdout, stderr, expected in (
                (255, "", "ssh: connect to host pad port 22: Operation timed out\n", "cannot reach pad over ssh: ssh: connect"),
                (0, self.tablet_listing(), "", "no OPDCamera installed on pad"),
                (0, self.tablet_listing((camera, None)), "", f"codesign on pad cannot read {camera}"),
                (1, "", "sh: syntax error\n", "listing the OPDCameras on pad failed: sh: syntax error"),
            ):
                result = subprocess.CompletedProcess(["ssh"], returncode, stdout, stderr)
                with patch.object(mod.subprocess, "run", return_value=result), \
                        patch("sys.stderr", new_callable=io.StringIO) as err:
                    self.assertEqual(mod.cmd_check_camera(args), mod.CHECK_CAMERA_UNREADABLE)
                self.assertEqual(len(err.getvalue().strip().splitlines()), 1, err.getvalue())
                self.assertIn(expected, err.getvalue())
                self.assertTrue(err.getvalue().startswith("ERROR: check-camera: "))
            for failure, expected in ((FileNotFoundError("ssh"), "cannot run ssh"),
                                      (subprocess.TimeoutExpired(["ssh"], mod.SSH_TIMEOUT_S), "did not finish within 60 s")):
                with patch.object(mod.subprocess, "run", side_effect=failure), \
                        patch("sys.stderr", new_callable=io.StringIO) as err:
                    self.assertEqual(mod.cmd_check_camera(args), mod.CHECK_CAMERA_UNREADABLE)
                self.assertIn(expected, err.getvalue())

            binary = Path(td) / "OPDCamera"
            binary.write_bytes(b"unsigned")
            args.pad, args.binary = None, binary
            failure = subprocess.CalledProcessError(1, ["codesign"], "", f"{binary}: code object is not signed at all\n")
            with patch.object(mod.subprocess, "run", side_effect=failure), \
                    patch("sys.stderr", new_callable=io.StringIO) as err:
                self.assertEqual(mod.cmd_check_camera(args), mod.CHECK_CAMERA_UNREADABLE)
            self.assertIn("not signed at all", err.getvalue())
            self.assertNotIn("Traceback", err.getvalue())

    def test_build_gpu_and_trust_trusts_and_records_the_cameras(self) -> None:
        """build-gpu-and-trust puts the kit's OPDCamera, the recorded ones and --camera-cdhash into the owner module, leaves
        out --forget-camera-cdhash, and writes the same set back to the record. Every tool it runs is faked."""
        mod = self.mod
        recorded, forgotten, given, kit, bluetool = "88" * 20, "aa" * 20, "Cd" * 20, "e7" * 20, "b1" * 20
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            unixnu = root / "UniXNU"
            runtime = unixnu / mod.RUNTIME_REL
            runtime.mkdir(parents=True)
            plugin = unixnu / "build/adreno-metal-plugin-macos27"
            (plugin / "NativeAdrenoMetal.bundle/Contents/MacOS").mkdir(parents=True)
            (plugin / "NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal").write_bytes(b"\xcf\xfa\xed\xfe")
            (plugin / "trust.json").write_text('{"cdhash": "%s", "turnip_cdhash": "%s"}' % ("c1" * 20, "c2" * 20))
            kit_tar = root / "repo/releases/companion/OPDCamera-kit.tar.zst"
            kit_tar.parent.mkdir(parents=True)
            kit_tar.write_bytes(b"kit")
            mod.write_camera_record(runtime / mod.CAMERA_TRUST_RECORD, {recorded, forgotten})
            appended: list[str] = []

            def run(cmd, **_kwargs):
                tool = Path(str(cmd[1])).name if len(cmd) > 1 else ""
                if cmd[0] == "tar":
                    camera = Path(cmd[-1]) / "OPDCamera.systemextension/Contents/MacOS/OPDCamera"
                    camera.parent.mkdir(parents=True)
                    camera.write_bytes(b"\xcf\xfa\xed\xfe")
                elif tool == "make-gpu-addon.py":
                    Path(cmd[-1]).write_bytes(b"addon")
                elif tool in ("addon-add-dir.py", "make-macos-autologin-addon.py"):
                    Path(cmd[3]).write_bytes(b"addon")
                elif tool == "bundle-ipsw-trust.py":
                    make_synthetic_trust_bundle(Path(cmd[2]), [[b"\x01" * 20]])
                elif tool == "trust-append-module.py":
                    appended.extend(cmd[4:])
                    make_synthetic_trust_bundle(Path(cmd[3]), [[b"\x01" * 20], [bytes.fromhex(h) for h in cmd[4:]]])
                return subprocess.CompletedProcess(cmd, 0)

            class Zstd:
                stdout = None

                def __enter__(self):
                    return self

                def __exit__(self, *_exc):
                    return False

                def wait(self):
                    return 0

            args = SimpleNamespace(unixnu=unixnu, build_plugin=False, force=False, user="macos:macos", ipsw="unused.ipsw",
                                   extra_cdhash=[], camera_cdhash=[given], forget_camera_cdhash=[forgotten])
            with patch.object(mod, "ROOT", root / "repo"), \
                    patch.object(mod, "adrenometal_identity", return_value={"component": "x"}), \
                    patch.object(mod, "matches_identity", return_value=True), \
                    patch.object(mod, "patch_autologin", return_value=(False, [])), \
                    patch.object(mod.subprocess, "run", side_effect=run), \
                    patch.object(mod.subprocess, "check_output", return_value="/sdk\n"), \
                    patch.object(mod.subprocess, "Popen", return_value=Zstd()), \
                    patch.object(mod.shutil, "which", return_value="/fake/zstd"), \
                    patch.object(mod, "_codesign_cdhash", side_effect=lambda p: kit if p.name == "OPDCamera" else bluetool), \
                    patch.object(mod, "_fetch_ipsw_trustcaches", return_value=[]), \
                    patch.object(mod, "_extract_addon_macho_cdhashes", return_value={}), \
                    patch.object(mod, "validate_gpu_addon", return_value={"bytes": 5, "entry_count": 1}), \
                    patch.object(mod, "ensure_root_policies", return_value={"trusted_key_sha256": "0" * 64}), \
                    patch("sys.stdout", new_callable=io.StringIO) as out:
                self.assertEqual(mod.cmd_build_gpu_and_trust(args), 0)
            cameras = {recorded, given.lower(), kit}
            self.assertEqual(mod.read_camera_record(runtime / mod.CAMERA_TRUST_RECORD), sorted(cameras))
            trusted = mod.trust_bundle_cdhashes(runtime / "opd2515-owner-trust-gpu.bundle")
            self.assertLessEqual(cameras | {bluetool}, trusted)
            self.assertNotIn(forgotten, trusted)
            self.assertEqual(appended, sorted(set(appended)))
            self.assertIn(f"OPDCamera {recorded} kept from", out.getvalue())
            self.assertIn(f"OPDCamera {forgotten} forgotten", out.getvalue())

    def test_switch_os_carries_the_camera_record_with_the_owner_modules(self) -> None:
        mod = self.mod
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            unixnu = root / "UniXNU"
            runtime = unixnu / mod.RUNTIME_REL
            source = root / "other-runtime"
            source.mkdir()
            apple = [[bytes([value]) * 20] for value in (1, 2, 3)]
            make_synthetic_trust_bundle(source / "opd2515-owner-trust-gpu.bundle", [[b"\x09" * 20]] * 3 + [[b"\x88" * 20]])
            make_synthetic_addon(source / "opd2515-gpu-addon.bin", [("sbin/BlueTool", 0o755, b"BT")])
            make_synthetic_dbr(source / "data-306g.dbr", 306, mod.DEFAULT_VOLUME_UUID)
            (source / mod.CAMERA_TRUST_RECORD).write_text("88" * 20 + "\n")
            make_synthetic_trust_bundle(root / "apple.bundle", apple)
            pins = tuple((name, hashlib.sha256(module).hexdigest())
                         for (name, _), module in zip(mod.PINNED_IPSW_TRUSTCACHES, mod._trust_modules(root / "apple.bundle")))

            def bundle_ipsw(cmd, **_kwargs):
                shutil.copyfile(root / "apple.bundle", cmd[2])
                return subprocess.CompletedProcess(cmd, 0)

            args = SimpleNamespace(unixnu=unixnu, from_runtime=source, ipsw="unused.ipsw")
            with patch.object(mod, "PINNED_IPSW_TRUSTCACHES", pins), \
                    patch.object(mod, "_fetch_ipsw_trustcaches", return_value=[]), \
                    patch.object(mod.subprocess, "run", side_effect=bundle_ipsw), \
                    patch.object(mod, "ensure_root_policies"), patch.object(mod, "update_local_toml_key"), \
                    patch("sys.stdout", new_callable=io.StringIO):
                self.assertEqual(mod.cmd_switch_os(args), 0)
            self.assertEqual(mod.read_camera_record(runtime / mod.CAMERA_TRUST_RECORD), ["88" * 20])
            self.assertIn("88" * 20, mod.trust_bundle_cdhashes(runtime / "opd2515-owner-trust-gpu.bundle"))

    def test_switch_os_refuses_an_ipsw_with_another_number_of_trust_caches(self) -> None:
        """The IPSW's trust caches are compared one by one with the pinned ones; a missing or extra one stops the switch."""
        mod = self.mod
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            unixnu = root / "UniXNU"
            source = root / "other-runtime"
            source.mkdir()
            make_synthetic_trust_bundle(source / "opd2515-owner-trust-gpu.bundle", [[b"\x09" * 20]] * 3 + [[b"\x88" * 20]])
            make_synthetic_trust_bundle(root / "apple.bundle", [[bytes([value]) * 20] for value in (1, 2)])
            pins = tuple((name, "00" * 32) for name, _ in mod.PINNED_IPSW_TRUSTCACHES[:3])
            if len(pins) < 3:
                pins = pins + tuple((f"extra{n}", "00" * 32) for n in range(3 - len(pins)))

            def bundle_ipsw(cmd, **_kwargs):
                shutil.copyfile(root / "apple.bundle", cmd[2])
                return subprocess.CompletedProcess(cmd, 0)

            args = SimpleNamespace(unixnu=unixnu, from_runtime=source, ipsw="unused.ipsw")
            with patch.object(mod, "PINNED_IPSW_TRUSTCACHES", pins), \
                    patch.object(mod, "_fetch_ipsw_trustcaches", return_value=[]), \
                    patch.object(mod.subprocess, "run", side_effect=bundle_ipsw), \
                    patch.object(mod, "ensure_root_policies"), patch.object(mod, "update_local_toml_key"), \
                    patch("sys.stdout", new_callable=io.StringIO):
                with self.assertRaisesRegex(SystemExit, "has 2 trust caches"):
                    mod.cmd_switch_os(args)

    def test_ota_gpu_trusts_the_recorded_cameras(self) -> None:
        mod = self.mod
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            runtime = root / "UniXNU" / mod.RUNTIME_REL
            runtime.mkdir(parents=True)
            make_synthetic_trust_bundle(runtime / "opd2515-owner-trust-gpu.bundle", [[b"\x01" * 20]])
            make_synthetic_addon(runtime / "opd2515-gpu-addon.bin", [("sbin/BlueTool", 0o755, b"BT")])
            (runtime / mod.CAMERA_TRUST_RECORD).write_text("88" * 20 + "\n")
            appended: list[list[str]] = []

            def append(cmd, **_kwargs):
                appended.append(cmd[4:])
                shutil.copyfile(cmd[2], cmd[3])
                return subprocess.CompletedProcess(cmd, 0)

            with patch.object(mod, "adrenometal_identity", return_value={"component": "x"}), \
                    patch.object(mod, "matches_identity", return_value=True), \
                    patch.object(mod, "gpu_build_info", return_value={}), \
                    patch.object(mod, "_extract_addon_macho_cdhashes", return_value={}), \
                    patch.object(mod, "_codesign_cdhash", return_value="e7" * 20), \
                    patch.object(mod.subprocess, "run", side_effect=append):
                mod.prepare_ota_gpu(root / "UniXNU", root / "board", root, root / "OPDCamera")
            self.assertEqual(appended, [sorted(["88" * 20, "e7" * 20])])

            # A malformed record stops ota-gpu with one ERROR line naming the record, not a traceback.
            (runtime / mod.CAMERA_TRUST_RECORD).write_text("88" * 20 + "\nnot a hash\n")
            argv = ["prepare_runtime_inputs.py", "--unixnu", str(root / "UniXNU"), "ota-gpu",
                    "--stage", str(root / "stage"), "--board", str(root / "board")]
            with patch.object(sys, "argv", argv), \
                    patch.object(mod, "adrenometal_identity", return_value={"component": "x"}), \
                    patch("sys.stderr", new_callable=io.StringIO) as err:
                self.assertEqual(mod.main(), 1)
            self.assertRegex(err.getvalue(), r"^ERROR: ota-gpu: cannot read the trusted OPDCameras: \S+"
                                             + mod.CAMERA_TRUST_RECORD + r":2: not a 40-hex CDHash")
            self.assertEqual(len(err.getvalue().strip().splitlines()), 1, err.getvalue())

    def test_deploy_stops_when_the_tablet_camera_is_not_in_the_trust_cache(self) -> None:
        """deploy_esp_kernel.sh runs check-camera on the trust cache it deploys before it writes: FAIL stops it, an
        unreadable camera or no tablet to ask only warns."""
        deploy = REPO_ROOT / "scripts/deploy_esp_kernel.sh"
        if not shutil.which("shasum"):
            self.skipTest("needs shasum")
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            (root / "scripts").mkdir()
            shutil.copy2(deploy, root / "scripts/deploy_esp_kernel.sh")
            (root / "scripts/prepare_runtime_inputs.py").write_text(
                "import os, sys\n"
                "open(os.environ['CHECK_LOG'], 'a').write(' '.join(sys.argv[1:]) + '\\n')\n"
                "sys.exit(int(os.environ['CHECK_RC']))\n")
            out = root / "work/UniXNU/out/opd2515/macos-27.3-26C5035r/opd2515_macos"
            for rel in ("payload/payload.img", "package/Build/Out/AARCH64-DEBUG/UniXNU.efi",
                        "tree/build/DarwinBoot/DEBUG_CLANGPDB/AARCH64/DarwinBoot.efi"):
                (out / rel).parent.mkdir(parents=True, exist_ok=True)
                (out / rel).write_bytes(b"x")
            (out / "payload/payload.json").write_text('{"kernel_args": "-v"}')
            (root / "board/opd2515/configs").mkdir(parents=True)
            (root / "board/opd2515/configs/unixnu.toml.template").write_text("args = \"@KERNEL_ARGS@\"\n")
            bin_dir = root / "bin"
            bin_dir.mkdir()
            (bin_dir / "mcopy").write_text('#!/bin/sh\nprintf "%s" "$3" > "$4"\n')
            (bin_dir / "mcopy").chmod(0o755)
            log = root / "check.log"

            def run(rc: int, *extra: str) -> subprocess.CompletedProcess:
                esp = root / f"esp-{rc}-{len(extra)}"
                env = {k: v for k, v in os.environ.items() if k not in ("OPD_OS_BUILD", "OPD_PAD_HOST")}
                env.update(PATH=f"{bin_dir}:{env['PATH']}", CHECK_LOG=str(log), CHECK_RC=str(rc))
                log.write_text("")
                res = subprocess.run(["bash", str(root / "scripts/deploy_esp_kernel.sh"), "--target", str(esp),
                                      "--apply", *extra], capture_output=True, text=True, env=env)
                res.esp = esp  # type: ignore[attr-defined]
                return res

            res = run(1, "--pad", "pad")
            self.assertEqual(res.returncode, 1, res.stderr)
            self.assertIn("--camera-cdhash", res.stderr)
            self.assertFalse(res.esp.exists())  # type: ignore[attr-defined]
            self.assertRegex(log.read_text(), r"check-camera --trust \S+/kernel\.macho\.trustcache --pad pad")

            res = run(0, "--pad", "pad")
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertTrue((res.esp / "EFI/UniXNU/Payloads/kernel-next.macho.trustcache").is_file())  # type: ignore[attr-defined]

            res = run(3, "--pad", "pad")
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertIn("WARNING: the OPDCamera (--pad pad) was not checked", res.stderr)
            self.assertTrue((res.esp / "EFI/UniXNU/Payloads/kernel-next.macho").is_file())  # type: ignore[attr-defined]

            res = run(4, "--pad", "pad")
            self.assertEqual(res.returncode, 1, res.stderr)
            self.assertIn("check-camera could not check the OPDCamera (--pad pad) against this trust cache (exit status 4",
                          res.stderr)
            self.assertNotIn("would have no camera", res.stderr)
            self.assertFalse(res.esp.exists())  # type: ignore[attr-defined]

            on_tablet = subprocess.run(["sysctl", "-n", "kern.opd2515.esp_rw_lease"], capture_output=True).returncode == 0
            if not on_tablet:
                res = run(1)
                self.assertEqual(res.returncode, 0, res.stderr)
                self.assertIn("WARNING: no tablet OPDCamera to check", res.stderr)
                self.assertEqual(log.read_text(), "")

    def test_find_opd_camera_binary_matches_kit_layout(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            cam_dir = Path(td)
            self.assertIsNone(self.mod._find_opd_camera_binary(cam_dir))

            # Loose file outside a bundle / Contents/MacOS must be ignored
            (cam_dir / "OPDCamera").write_bytes(b"not-a-bundle")
            self.assertIsNone(self.mod._find_opd_camera_binary(cam_dir))
            (cam_dir / "OPDCamera").unlink()

            # Standard OPDCamera-kit layout matching build_and_install.sh
            sysex = cam_dir / "OPDCamera.systemextension"
            macos_dir = sysex / "Contents/MacOS"
            macos_dir.mkdir(parents=True)
            info = {"CFBundleExecutable": "OPDCamera", "CFBundleIdentifier": "org.unixnu.opd-camera"}
            (sysex / "Contents/Info.plist").write_bytes(plistlib.dumps(info, fmt=plistlib.FMT_XML))
            exe = macos_dir / "OPDCamera"
            exe.write_bytes(b"\xcf\xfa\xed\xfe" + b"\x00" * 60)
            self.assertEqual(self.mod._find_opd_camera_binary(cam_dir), exe)

            # Custom CFBundleExecutable in Info.plist is honored
            custom_exe = macos_dir / "OPDCameraCustom"
            custom_exe.write_bytes(b"\xcf\xfa\xed\xfe" + b"\x00" * 60)
            info["CFBundleExecutable"] = "OPDCameraCustom"
            (sysex / "Contents/Info.plist").write_bytes(plistlib.dumps(info, fmt=plistlib.FMT_XML))
            self.assertEqual(self.mod._find_opd_camera_binary(cam_dir), custom_exe)

            # Path-traversal CFBundleExecutable is rejected and falls back safely
            info["CFBundleExecutable"] = "../Info.plist"
            (sysex / "Contents/Info.plist").write_bytes(plistlib.dumps(info, fmt=plistlib.FMT_XML))
            self.assertEqual(self.mod._find_opd_camera_binary(cam_dir), exe)

            # Corrupt Info.plist falls back safely to Contents/MacOS/OPDCamera
            (sysex / "Contents/Info.plist").write_bytes(b"<<<not-a-plist>>>")
            self.assertEqual(self.mod._find_opd_camera_binary(cam_dir), exe)

            # Legacy executable name fallback still works
            exe.unlink()
            custom_exe.unlink()
            legacy_exe = macos_dir / "OPDCameraExtension"
            legacy_exe.write_bytes(b"\xcf\xfa\xed\xfe" + b"\x00" * 60)
            self.assertEqual(self.mod._find_opd_camera_binary(cam_dir), legacy_exe)

    def test_find_opd_camera_binary_on_shipped_kit(self) -> None:
        cam_tar = REPO_ROOT / "releases/companion/OPDCamera-kit.tar.zst"
        self.assertTrue(cam_tar.is_file(), f"missing companion kit: {cam_tar}")

        with tempfile.TemporaryDirectory() as td:
            cam_dir = Path(td)
            extracted = False
            if shutil.which("zstd"):
                with subprocess.Popen(["zstd", "-dc", str(cam_tar)], stdout=subprocess.PIPE) as p1:
                    try:
                        subprocess.run(["tar", "-xf", "-", "-C", str(cam_dir)], stdin=p1.stdout, check=True)
                    finally:
                        if p1.stdout:
                            p1.stdout.close()
                    self.assertEqual(p1.wait(), 0)
                extracted = True
            else:
                try:
                    from compression import zstd as stdlib_zstd  # type: ignore[import-not-found]
                except ImportError:
                    stdlib_zstd = None
                if stdlib_zstd is not None:
                    raw = stdlib_zstd.decompress(cam_tar.read_bytes())
                    with tarfile.open(fileobj=io.BytesIO(raw)) as tf:
                        if sys.version_info >= (3, 12):
                            tf.extractall(cam_dir, filter="data")
                        else:
                            tf.extractall(cam_dir)
                    extracted = True

            if not extracted:
                self.skipTest("neither `zstd` CLI nor Python 3.14 compression.zstd is available")

            found = self.mod._find_opd_camera_binary(cam_dir)
            self.assertIsNotNone(found, "failed to locate OPDCamera executable in OPDCamera-kit.tar.zst")
            assert found is not None
            self.assertEqual(
                found.relative_to(cam_dir).as_posix(),
                "OPDCamera.systemextension/Contents/MacOS/OPDCamera",
            )
            self.assertIn(found.read_bytes()[:4], (b"\xcf\xfa\xed\xfe", b"\xca\xfe\xba\xbe"))

    def test_ensure_root_policies_generates_valid_vroot01_headers_and_rejects_tamper(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            fake_unixnu = Path(td) / "UniXNU"
            fake_unixnu.mkdir()
            meta = self.mod.ensure_root_policies(fake_unixnu)
            self.assertEqual(set(meta["windows"].keys()), {"OS", "SystemOS", "App"})
            policy_dir = fake_unixnu / self.mod.ROOT_POLICY_REL
            meta2 = self.mod.ensure_root_policies(fake_unixnu)
            self.assertEqual(meta["trusted_key_sha256"], meta2["trusted_key_sha256"])

            # Cross-check against UniXNU's own root_policies.validate() when available
            rp_py = REPO_ROOT / "work/UniXNU/scripts/unixnu/root_policies.py"
            if rp_py.is_file():
                sys.path.insert(0, str(REPO_ROOT / "work/UniXNU/scripts"))
                from unixnu import root_policies as upstream_rp
                for w in self.mod.PINNED_ROOT_WINDOWS:
                    out = upstream_rp.validate(policy_dir / w["name"], w["image_sha256"], w["volume_uuid"], full=False)
                    self.assertEqual(len(out["manifest.header.bin"]), 544)
                    self.assertEqual(len(out["trusted-key.bin"]), 395)

            # Corrupt 1 byte in OS/manifest.header.bin and verify rejection
            hdr_p = policy_dir / "OS/manifest.header.bin"
            bad = bytearray(hdr_p.read_bytes())
            bad[60] ^= 0xFF
            hdr_p.write_bytes(bad)
            with self.assertRaises(ValueError):
                self.mod.validate_root_policies(policy_dir)

    def test_cached_root_policy_rejects_invalid_rsa_signatures_and_repairs(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            fake_unixnu = Path(td) / "UniXNU"
            fake_unixnu.mkdir()
            original = self.mod.ensure_root_policies(fake_unixnu)
            policy_dir = fake_unixnu / self.mod.ROOT_POLICY_REL
            hdr_path = policy_dir / "OS/manifest.header.bin"
            header = hdr_path.read_bytes()
            signature_offset = self.mod.VROOT_HEADER_BYTES
            signature = header[signature_offset:]
            changed = bytearray(signature)
            changed[-1] ^= 1

            # The independently OpenSSL-signed header and verification.json
            # still agree on all pinned fields. Only the signature is invalid.
            wrong_window = (policy_dir / "SystemOS/manifest.header.bin").read_bytes()[signature_offset:]
            modulus = (policy_dir / "OS/trusted-key.bin").read_bytes()[8:-3]
            invalid_signatures = {
                "one-bit corruption": bytes(changed),
                "all zero": bytes(len(signature)),
                "signature of another window": wrong_window,
                "out-of-range representative": modulus,
            }
            for label, invalid in invalid_signatures.items():
                with self.subTest(signature=label):
                    hdr_path.write_bytes(header[:signature_offset] + invalid)
                    with self.assertRaisesRegex(ValueError, "signature"):
                        self.mod.validate_root_policies(policy_dir)

            hdr_path.write_bytes(header)
            self.assertEqual(self.mod.validate_root_policies(policy_dir), original)
            self.assertEqual(self.mod.ensure_root_policies(fake_unixnu), original)

            hdr_path.write_bytes(header[:signature_offset] + bytes(changed))
            repaired = self.mod.ensure_root_policies(fake_unixnu)
            self.assertNotEqual(repaired["trusted_key_sha256"], original["trusted_key_sha256"])
            self.assertEqual(repaired["root_content_sha256"], original["root_content_sha256"])
            self.assertEqual(self.mod.validate_root_policies(policy_dir), repaired)

    def test_vroot_content_digest_is_key_and_order_independent_and_mutation_sensitive(self) -> None:
        import hashlib

        expected_hex = "01a067531ff2fc3c200718373aabdefb1c64642859e50afa8cb9661c74a3dfd1"
        self.assertEqual(self.mod.PINNED_ROOT_CONTENT_SHA256, expected_hex)

        def pack_bundle(headers: list[bytes]) -> bytes:
            cursor = 32 + 16 * len(headers)
            table = bytearray()
            for h in headers:
                table += struct.pack("<QQ", cursor, len(h))
                cursor += len(h)
            return struct.pack("<8sQQQ", b"VROOTB01", 1, len(headers), cursor) + bytes(table) + b"".join(headers)

        with tempfile.TemporaryDirectory() as td:
            u1 = Path(td) / "u1"
            u2 = Path(td) / "u2"
            u1.mkdir()
            u2.mkdir()
            m1 = self.mod.ensure_root_policies(u1)
            m2 = self.mod.ensure_root_policies(u2)
            # Two independent installations MUST have different RSA-3072 keys but identical VROOTC01 digest
            self.assertNotEqual(m1["trusted_key_sha256"], m2["trusted_key_sha256"])
            self.assertEqual(m1["root_content_sha256"], expected_hex)
            self.assertEqual(m2["root_content_sha256"], expected_hex)

            p1 = u1 / self.mod.ROOT_POLICY_REL
            p2 = u2 / self.mod.ROOT_POLICY_REL
            hdrs1 = [(p1 / name / "manifest.header.bin").read_bytes() for name in ("OS", "SystemOS", "App")]
            hdrs2 = [(p2 / name / "manifest.header.bin").read_bytes() for name in ("App", "OS", "SystemOS")]
            b1 = pack_bundle(hdrs1)
            b2 = pack_bundle(hdrs2)
            self.assertNotEqual(hashlib.sha256(b1).hexdigest(), hashlib.sha256(b2).hexdigest())
            self.assertEqual(self.mod.compute_root_content_sha256_from_bundle(b1), expected_hex)
            self.assertEqual(self.mod.compute_root_content_sha256_from_bundle(b2), expected_hex)

            # Flip 1 bit in volume_uuid / image_sha256 / table_sha256 -> digest MUST change
            for off in (40, 56, 88):
                mut = [bytearray(h) for h in hdrs1]
                mut[0][off] ^= 0x01
                mb = pack_bundle([bytes(h) for h in mut])
                self.assertNotEqual(self.mod.compute_root_content_sha256_from_bundle(mb), expected_hex)

    def test_extract_addon_macho_cdhashes_covers_reused_boot_shims(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            addon = td_p / "gpu-addon.bin"
            make_synthetic_addon(
                addon,
                [
                    ("bootshim/apfs_boot_util", 0o755, b"\xcf\xfa\xed\xfe" + b"APFS"),
                    ("bin/unixnu-absentd", 0o755, b"\xcf\xfa\xed\xfe" + b"ABSD"),
                    ("bin/unixnu-session-restorer", 0o755, b"\xca\xfe\xba\xbe" + b"SESS"),
                    ("Library/LaunchDaemons/org.unixnu.autologin.plist", 0o644, b"<plist/>"),
                    ("Library/Application Support/UniXNU/AutoLogin/install.sh", 0o755, b"#!/bin/sh\n"),
                ],
            )
            fake_map = {
                b"\xcf\xfa\xed\xfeAPFS": "14fbc14990b434e9bcccd0d3040849fa80e9b592",
                b"\xcf\xfa\xed\xfeABSD": "f3bdc369ceab5851eca9a317296661e2fc4d2d7d",
                b"\xca\xfe\xba\xbeSESS": "2f352da1869794e2efdf81ebc9ae0473a807ef77",
            }
            with patch.object(self.mod, "_codesign_cdhash", side_effect=lambda p: fake_map[p.read_bytes()]):
                got = self.mod._extract_addon_macho_cdhashes(addon, td_p)
            self.assertEqual(
                got,
                {
                    "bootshim/apfs_boot_util": "14fbc14990b434e9bcccd0d3040849fa80e9b592",
                    "bin/unixnu-absentd": "f3bdc369ceab5851eca9a317296661e2fc4d2d7d",
                    "bin/unixnu-session-restorer": "2f352da1869794e2efdf81ebc9ae0473a807ef77",
                },
            )


if __name__ == "__main__":
    unittest.main()
