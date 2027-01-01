#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""End-to-end Mac host closed-loop unit test for OPD2515 OTA pipeline:
  - Builds a synthetic Android boot.img v0 (real FAT32 payload ramdisk)
  - Runs scripts/build_ota_manifest.py with an ephemeral Ed25519 keypair + --pack-opdpkg
  - Compiles & runs real tools/tablet/OPDUpdater (`opd-updater`) against a REAL
    FAT32 mock unixnu_esp.img (mounted via hdiutil + verified by fsck_msdos -n!)
  - Exercises:
      1. Ed25519 signature rejection on tampered manifest.json
      2. Breaking-change gate rejection (ramdisk boot, missing firmware, vroot mismatch)
      3. Differential stage-next -> IDENTITY.BIN / scratch-data.img / kernel-stable* 100% intact
      4. Boot Guard auto-rollback -> commit-pending keeps old companion app & records rollback
      5. Healthy canary boot -> commit-pending atomically swaps companion app
      6. promote-stable -> copies next -> stable, sets default="macos-stable", fsck_msdos -n OK
      7. rollback -> restores default="macos-stable"
"""
from __future__ import annotations

import errno
import hashlib
import json
import os
import plistlib
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import threading
import unittest
import tomllib
from pathlib import Path
from unittest import mock

RELEASE_ROOT = Path(__file__).resolve().parents[1]
UPDATER_DIR = RELEASE_ROOT / "tools" / "tablet" / "OPDUpdater"
BUILD_MANIFEST_PY = RELEASE_ROOT / "scripts" / "build_ota_manifest.py"
TMPL_TOML = RELEASE_ROOT / "board" / "opd2515" / "configs" / "unixnu.toml.template"
sys.path.insert(0, str(RELEASE_ROOT / "scripts"))
import build_ota_manifest as bom  # noqa: E402

POWER_LOSS_RC = 86  # OPDPowerLossTest in OPDUpdaterSystem.swift


CAMERA_JOB = "org.unixnu.opd-camera.plist"
CAMERA_BINARY = "Library/OPDCamera/OPDCamera.systemextension/Contents/MacOS/OPDCamera"


def camera_job(version: str) -> bytes:
    return plistlib.dumps({
        "Label": "org.unixnu.opd-camera",
        "ProgramArguments": [str(Path("/") / "Users/macos" / CAMERA_BINARY)],
        "MachServices": {"org.unixnu.opd-camera": True},
        "TestVersion": version,
    })


def make_kits(folder: Path, version: str) -> list[tuple[str, str, str, Path]]:
    """All companion kits with every member that the release needs, unsigned and marked with `version`."""
    specs = []
    for cid, (archive, bundle_id, target) in bom.COMPANION_KITS.items():
        root = folder / cid
        for member in bom.KIT_MEMBERS[cid]:
            path = root / member
            if path.suffix in (".app", ".bundle", ".systemextension"):
                path = path / "Contents/version.txt"
            path.parent.mkdir(parents=True, exist_ok=True)
            if path.name == "org.unixnu.opd-camera.user.plist":
                path.write_bytes(camera_job(version))
            else:
                path.write_text(version, encoding="utf-8")
        raw = subprocess.check_output(["tar", "-C", str(root), "-cf", "-", *sorted(p.name for p in root.iterdir())])
        (folder / archive).write_bytes(subprocess.check_output(["zstd", "-c"], input=raw))
        specs.append((cid, bundle_id, target, folder / archive))
    return specs


def boot_config_with(text: str, entry_id: str, args: str) -> str:
    """The boot configuration with `entry_id` as the default and with `args`."""
    out, current, boot = [], "", False
    for line in text.splitlines():
        key = line.split("=")[0].strip()
        if line.strip().startswith("["):
            boot, current = line.strip() == "[boot]", ""
        elif key == "id":
            current = line.split('"')[1]
        elif key == "default" and boot:
            line = f'default = "{entry_id}"'
        elif key == "args" and current == entry_id:
            line = f'args = "{args}"'
        out.append(line)
    return "\n".join(out) + "\n"


def run_manifest_builder(args: list[str], kits: Path | None = None) -> str:
    """Run build_ota_manifest.py in this process, without the check of the kit signatures. With `kits`, the committed kits
    are replaced by the ones in that folder. Returns the public key."""
    import contextlib
    import io

    read_commit_file = bom._read_commit_file

    def read(repo: Path, commit: str, rel: str) -> bytes | None:
        if kits is not None and rel.startswith("releases/companion/"):
            return (kits / Path(rel).name).read_bytes()
        return read_commit_file(repo, commit, rel)

    out = io.StringIO()
    with (
        mock.patch.object(bom, "verify_companion_kit"),
        mock.patch.object(bom, "_read_commit_file", read),
        mock.patch.object(sys, "argv", [str(BUILD_MANIFEST_PY), *args]),
        contextlib.redirect_stdout(out),
    ):
        assert bom.main() == 0
    return next(line.split("->")[-1].strip() for line in out.getvalue().splitlines() if "Public Key" in line)


def sha256_bytes(b: bytes) -> str:
    return hashlib.sha256(b).hexdigest()


def _hdiutil_attach(img_path: Path, extra_args: list[str]) -> str:
    raw = subprocess.check_output(
        [
            "/usr/bin/hdiutil",
            "attach",
            "-noverify",
            "-imagekey",
            "diskimage-class=CRawDiskImage",
            "-plist",
            *extra_args,
            str(img_path),
        ]
    )
    info = plistlib.loads(raw)
    for ent in info.get("system-entities", []):
        dev = ent.get("dev-entry", "")
        if dev.startswith("/dev/disk"):
            return dev
    raise RuntimeError(f"hdiutil attach returned no /dev/disk entry for {img_path}")


def _hdiutil_detach(dev: str) -> None:
    r = subprocess.run(["/usr/bin/hdiutil", "detach", "-quiet", dev], check=False)
    if r.returncode != 0:
        subprocess.run(["/usr/bin/hdiutil", "detach", "-force", "-quiet", dev], check=False)


def make_fat32_image(img_path: Path, size_mib: int, files: dict[str, bytes]) -> None:
    """Create a real FAT32 disk image populated with `files` (using mtools if present, else native hdiutil+newfs_msdos)."""
    has_mtools = bool(shutil.which("mformat") and shutil.which("mmd") and shutil.which("mcopy"))
    # macOS newfs_msdos -F 32 enforces the FAT32 minimum cluster count (>= 65,525 clusters, ~33 MiB).
    effective_mib = size_mib if has_mtools else max(size_mib, 36)
    img_path.write_bytes(b"\x00" * (effective_mib * 1024 * 1024))
    if has_mtools:
        subprocess.run(["mformat", "-i", str(img_path), "-F", "-v", "UNIXNU_ESP", "::"], check=True)
        created_dirs: set[str] = set()
        for rel, data in files.items():
            parts = rel.strip("/").split("/")
            cur = ""
            for d in parts[:-1]:
                cur = f"{cur}/{d}" if cur else d
                if cur not in created_dirs:
                    subprocess.run(["mmd", "-i", str(img_path), f"::/{cur}"], check=True)
                    created_dirs.add(cur)
            with tempfile.NamedTemporaryFile(delete=False) as tf:
                tf.write(data)
                tmp_name = tf.name
            try:
                subprocess.run(["mcopy", "-o", "-i", str(img_path), tmp_name, f"::/{rel}"], check=True)
            finally:
                os.unlink(tmp_name)
        return

    # macOS native fallback via CRawDiskImage + newfs_msdos + FSKit-compatible hdiutil -mountpoint
    attach = _hdiutil_attach(img_path, ["-nomount"])
    try:
        raw = attach.replace("/dev/disk", "/dev/rdisk")
        subprocess.run(["/sbin/newfs_msdos", "-F", "32", "-v", "UNIXNU_ESP", raw], check=True)
    finally:
        _hdiutil_detach(attach)

    with tempfile.TemporaryDirectory(prefix="opd-fat32-mk-") as mnt:
        mnt_dev = _hdiutil_attach(img_path, ["-nobrowse", "-mountpoint", mnt])
        try:
            for rel, data in files.items():
                dst = Path(mnt) / rel
                dst.parent.mkdir(parents=True, exist_ok=True)
                dst.write_bytes(data)
            os.sync()
        finally:
            _hdiutil_detach(mnt_dev)


def make_synthetic_boot_img(out_path: Path, payloads: dict[str, bytes], kernel_args: str) -> None:
    """Create a valid Android Boot Image Header v0 wrapping a real FAT32 payload ramdisk."""
    page = 4096
    kernel_stub = b"UEFI_STUB" * 128
    toml_text = (
        'version = 1\n\n[boot]\ndefault = "macos"\n\n[[entry]]\n'
        'id = "macos"\ntype = "xnu"\npath = "Payloads/kernel.macho"\n'
        f'args = "{kernel_args}"\n'
    ).encode("utf-8")
    fat_files = {
        "EFI/UniXNU/unixnu.toml": toml_text,
        "EFI/UniXNU/Drivers/DarwinBoot.efi": b"DARWINBOOT_NEW_V2" * 64,
    }
    for name, data in payloads.items():
        fat_files[f"EFI/UniXNU/Payloads/{name}"] = data

    with tempfile.TemporaryDirectory() as td:
        rd_img = Path(td) / "ramdisk.fat32.img"
        make_fat32_image(rd_img, 36, fat_files)
        rd_bytes = rd_img.read_bytes()

    hdr = bytearray(page)
    hdr[0:8] = b"ANDROID!"
    struct.pack_into("<9I", hdr, 8, len(kernel_stub), 0x10008000, len(rd_bytes), 0x11000000, 0, 0, 0x10000100, page, 0)
    k_pad = ((len(kernel_stub) + page - 1) // page) * page
    with out_path.open("wb") as f:
        f.write(hdr)
        f.write(kernel_stub + b"\x00" * (k_pad - len(kernel_stub)))
        f.write(rd_bytes)


def read_fat32_file(img_path: Path, rel: str) -> bytes:
    if shutil.which("mtype"):
        return subprocess.check_output(["mtype", "-i", str(img_path), f"::/{rel}"])
    with tempfile.TemporaryDirectory(prefix="opd-fat32-rd-") as mnt:
        mnt_dev = _hdiutil_attach(img_path, ["-readonly", "-nobrowse", "-mountpoint", mnt])
        try:
            return (Path(mnt) / rel).read_bytes()
        finally:
            _hdiutil_detach(mnt_dev)


class OtaPipelineClosedLoopTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls._td = tempfile.TemporaryDirectory(prefix="opd-ota-e2e-")
        cls.td = Path(cls._td.name)
        cls.bin_path = cls.td / "opd-updater"
        sdk = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()
        cmd = [
            "swiftc", "-parse-as-library", "-O", "-sdk", sdk,
            str(UPDATER_DIR.parent / "OPDTouchControl" / "OPDL10n.swift"),
            str(UPDATER_DIR / "OPDUpdaterCore.swift"),
            str(UPDATER_DIR / "OPDUpdaterSystem.swift"),
            str(UPDATER_DIR / "main.swift"),
            "-framework", "Foundation", "-framework", "CryptoKit",
            "-framework", "IOKit", "-framework", "Security",
            "-o", str(cls.bin_path),
        ]
        subprocess.run(cmd, check=True)

    @classmethod
    def tearDownClass(cls) -> None:
        cls._td.cleanup()

    def _run_updater(self, args: list[str], env_extra: dict[str, str]) -> tuple[int, dict]:
        env = dict(os.environ)
        env.update(env_extra)
        r = subprocess.run([str(self.bin_path), *args], env=env, capture_output=True, text=True)
        try:
            payload = json.loads(r.stdout)
        except ValueError:
            payload = {"raw_stdout": r.stdout, "raw_stderr": r.stderr}
        return r.returncode, payload

    def test_startup_does_not_read_esp_payloads(self) -> None:
        root = self.td / "startup"
        esp = root / "esp"
        payload = esp / "EFI/UniXNU/Payloads/kernel-next.macho"
        payload.parent.mkdir(parents=True)
        os.mkfifo(payload)
        env = {
            "PATH": "/usr/bin:/bin",
            "OPD_OTA_SUPPORT_DIR": str(root / "state"),
            "OPD_OTA_MOCK_ESP_DIR": str(esp),
            "OPD_OTA_MOCK_BUILD_INFO": "boot=esp esp_found=1",
            "OPD_OTA_MOCK_BOOT_GUARD": "slot=next confirmed=1",
            "OPD_OTA_MOCK_EFI_VERSION": "fixture",
            "OPD_OTA_MOCK_BOOT_SESSION": "fixture",
        }

        def observe(*args: str) -> tuple[subprocess.CompletedProcess, bool]:
            # A read opens the FIFO. Closing its writer lets the real file hasher reach EOF.
            accessed, stop = threading.Event(), threading.Event()

            def writer() -> None:
                while not stop.is_set():
                    try:
                        fd = os.open(payload, os.O_WRONLY | os.O_NONBLOCK)
                    except OSError as exc:
                        if exc.errno != errno.ENXIO:
                            raise
                    else:
                        accessed.set()
                        os.close(fd)
                    stop.wait(0.005)

            thread = threading.Thread(target=writer)
            thread.start()
            try:
                proc = subprocess.run([self.bin_path, *args], cwd=root, env=env, text=True, capture_output=True)
            finally:
                stop.set()
                thread.join()
            return proc, accessed.is_set()

        # The missing parent makes bind fail after startup and before the accept loop.
        daemon, read = observe("daemon", "--socket", "absent/test.sock")
        self.assertNotEqual(daemon.returncode, 0)
        self.assertIn("startup commit-pending -> no_pending", daemon.stderr)
        self.assertIn("bind", daemon.stderr)
        self.assertFalse(read, "startup must not hash the ESP before opening its socket")
        for cmd in ("status", "commit-pending"):
            result, read = observe(cmd, "--json")
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertTrue(read, cmd)
            self.assertTrue(json.loads(result.stdout)["ok"])

    def test_full_dual_slot_fat32_lifecycle_and_gates(self) -> None:
        work = self.td / "lifecycle"
        work.mkdir()

        # 1. Generate ephemeral Ed25519 test keypair
        seed = os.urandom(32)
        key_file = work / "test.ed25519.key"
        key_file.write_text(seed.hex() + "\n", encoding="utf-8")

        # 2. Prepare shared & changed payloads + fake companion bundle
        shared_vroot = b"SHARED_VROOT_UNCHANGED_" * 2048
        shared_gpu = b"SHARED_GPUADDON_UNCHANGED_" * 1024
        shared_tc = b"SHARED_TRUSTCACHE_" * 512
        old_kernel = b"OLD_KERNEL_V032_" * 1024
        old_adt = b"OLD_ADT_V032_" * 256
        new_kernel = b"NEW_KERNEL_V033_" * 1024
        new_adt = b"NEW_ADT_V033_" * 256
        identity_bin = b"UNIQUE_DEVICE_IDENTITY_BIN_NEVER_TOUCH" * 4
        scratch_img = b"CUSTOM_256GB_SCRATCH_DATA_HEADER" * 64

        apps_dir = work / "Apps"
        old_app = apps_dir / "OPDTouchControl.app"
        (old_app / "Contents").mkdir(parents=True)
        (old_app / "Contents/version.txt").write_text("v0.3.2-old", encoding="utf-8")

        new_app_src = work / "NewAppBuild" / "OPDTouchControl.app"
        (new_app_src / "Contents").mkdir(parents=True)
        (new_app_src / "Contents/version.txt").write_text("v0.3.3-new", encoding="utf-8")

        fw_file = work / "vpu40_1v.mbn"
        fw_file.write_bytes(b"MOCK_IRIS4_FIRMWARE_BLOB")
        fw_sha = sha256_bytes(fw_file.read_bytes())

        vroot_policy_sha = "1" * 64

        # 3. Build synthetic boot.img + signed OTA release + .opdpkg via scripts/build_ota_manifest.py
        boot_img = work / "opd2515-v0.3.3-boot.img"
        make_synthetic_boot_img(
            boot_img,
            {
                "kernel.macho": new_kernel,
                "kernel.macho.adt": new_adt,
                "kernel.macho.vroot": shared_vroot,
                "kernel.macho.trustcache": shared_tc,
                "kernel.macho.gpuaddon": shared_gpu,
            },
            "cpus=8 smp=1 opd-new-arg=1",
        )

        ota_out = work / "ota-release"
        build_res = subprocess.run(
            [
                sys.executable, str(BUILD_MANIFEST_PY),
                "--boot-img", str(boot_img),
                "--release", "v0.3.3",
                "--channel", "stable",
                "--git-sha", "cafe1234",
                "--min-efi-version", "0x3d,0x3e-74ed59f",
                "--required-vroot-sha256", vroot_policy_sha,
                "--required-firmware", f"{fw_file}:{fw_sha}:Iris 4 VPU",
                "--companion", f"OPDTouchControl:org.unixnu.OPDTouchControl:{old_app}:{new_app_src}",
                "--key", str(key_file),
                "--out", str(ota_out),
                "--pack-opdpkg",
            ],
            capture_output=True,
            text=True,
            check=True,
        )
        pub_hex = [ln.split("->")[-1].strip() for ln in build_res.stdout.splitlines() if "Ed25519 Public Key" in ln][0]
        opdpkg = ota_out / "opd2515-v0.3.3.opdpkg"
        self.assertTrue(opdpkg.is_file())
        manifest_obj = json.loads((ota_out / "manifest.json").read_text(encoding="utf-8"))
        comp_ids = {c["id"] for c in manifest_obj.get("components", [])}
        self.assertIn("DarwinBoot.efi", comp_ids)

        # 4. Create REAL 40 MiB FAT32 mock p17 unixnu_esp.img (>= 65,525 clusters for macOS msdosfs)
        esp_img = work / "unixnu_esp.img"
        initial_toml = TMPL_TOML.read_text(encoding="utf-8").replace("@KERNEL_ARGS@", "cpus=8 smp=1 old-stable=1").encode("utf-8")
        make_fat32_image(
            esp_img,
            40,
            {
                "EFI/UniXNU/IDENTITY.BIN": identity_bin,
                "EFI/UniXNU/unixnu.toml": initial_toml,
                "EFI/UniXNU/Drivers/DarwinBoot.efi": b"OLD_DARWINBOOT",
                "EFI/UniXNU/Payloads/scratch-data.img": scratch_img,
                "EFI/UniXNU/Payloads/kernel-stable.macho": old_kernel,
                "EFI/UniXNU/Payloads/kernel-stable.macho.adt": old_adt,
                "EFI/UniXNU/Payloads/kernel-stable.macho.vroot": shared_vroot,
                "EFI/UniXNU/Payloads/kernel-stable.macho.trustcache": shared_tc,
                "EFI/UniXNU/Payloads/kernel-stable.macho.gpuaddon": shared_gpu,
                "EFI/UniXNU/Payloads/kernel-next.macho": old_kernel,
                "EFI/UniXNU/Payloads/kernel-next.macho.adt": old_adt,
                "EFI/UniXNU/Payloads/kernel-next.macho.vroot": shared_vroot,
                "EFI/UniXNU/Payloads/kernel-next.macho.trustcache": shared_tc,
                "EFI/UniXNU/Payloads/kernel-next.macho.gpuaddon": shared_gpu,
            },
        )

        support_dir = work / "Support"
        base_env = {
            "OPD_OTA_SUPPORT_DIR": str(support_dir),
            "OPD_OTA_PUBKEY_HEX": pub_hex,
            "OPD_OTA_MOCK_ESP_IMG": str(esp_img),
            "OPD_OTA_MOCK_EFI_VERSION": "0x3d,0x3e-74ed59f",
            "OPD_OTA_ALLOW_ADHOC_TEST": "1",
            "OPD_OTA_MOCK_BUILD_INFO": f"release=v0.3.2 git=0000aaaa sha=0000aaaa abi=v1 boot=esp vroot={vroot_policy_sha} esp_found=1 esp_rw=0",
            "OPD_OTA_MOCK_BOOT_GUARD": "sdam=1 sz=0x04 wr=1 state=valid slot=stable pending=0 fails=0 tripped=0 wdog=0 timeout=120 ws_pid=100 confirmed=0 raw=0x0",
        }

        # 5. Tampered signature MUST be rejected
        tamper_dir = work / "tampered"
        shutil.copytree(ota_out, tamper_dir)
        m_p = tamper_dir / "manifest.json"
        m_p.write_text(m_p.read_text(encoding="utf-8").replace("v0.3.3", "v9.9.9"), encoding="utf-8")
        rc, res = self._run_updater(["check", "--local", str(tamper_dir), "--json"], base_env)
        self.assertNotEqual(rc, 0)
        self.assertFalse(res.get("ok", True))
        self.assertIn("signature", (res.get("detail") or "").lower())

        # 6. Ramdisk boot MUST block installation
        ram_env = dict(base_env)
        ram_env["OPD_OTA_MOCK_BUILD_INFO"] = f"release=v0.3.2 git=0000aaaa abi=v1 boot=ramdisk vroot={vroot_policy_sha} esp_found=1 esp_rw=0"
        rc, res = self._run_updater(["check", "--local", str(opdpkg), "--json"], ram_env)
        self.assertEqual(rc, 0)
        self.assertFalse(res["data"]["canInstall"])
        self.assertTrue(any(b["code"] == "ramdisk_boot" for b in res["data"]["blockers"]))

        # 7. Clean check verifies differential skip of unchanged .vroot / .gpuaddon / .trustcache
        rc, res = self._run_updater(["check", "--local", str(opdpkg), "--json"], base_env)
        self.assertEqual(rc, 0, res)
        self.assertTrue(res["data"]["canInstall"])
        self.assertTrue(res["data"]["signatureVerified"])
        diff_actions = {it["id"]: it["action"] for it in res["data"]["diffPlan"]["items"]}
        self.assertEqual(diff_actions["kernel.macho"], "download")
        self.assertEqual(diff_actions["kernel.macho.vroot"], "reuse_local")
        self.assertEqual(diff_actions["kernel.macho.gpuaddon"], "reuse_local")
        self.assertEqual(diff_actions["kernel.macho.trustcache"], "reuse_local")

        # 8. stage-next against REAL FAT32 image (mount_msdos + write + SHA-256 verify + umount + fsck_msdos -n)
        rc, res = self._run_updater(["stage-next", "--local", str(opdpkg), "--json"], base_env)
        self.assertEqual(rc, 0, res)
        self.assertEqual(res["data"]["defaultEntry"], "macos-next")
        self.assertEqual(res["data"]["fallbackEntry"], "macos-stable")
        self.assertEqual(res["data"]["maxFailures"], 2)
        self.assertIsNotNone(res["data"]["pendingCommit"])

        # Verify untouched invariants on FAT32 image
        self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/IDENTITY.BIN"), identity_bin)
        self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/scratch-data.img"), scratch_img)
        self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/kernel-stable.macho"), old_kernel)
        self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/kernel-next.macho"), new_kernel)
        self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/kernel-next.macho.vroot"), shared_vroot)
        # Companion app MUST NOT be replaced yet before reboot!
        self.assertEqual((old_app / "Contents/version.txt").read_text(), "v0.3.2-old")

        # The updater daemon runs commit-pending whenever it starts; before the reboot it MUST keep the staged companions
        rc, res = self._run_updater(["commit-pending", "--json"], base_env)
        self.assertEqual(rc, 0, res)
        self.assertEqual(res["data"]["action"], "deferred")
        self.assertIsNone(res["data"]["status"].get("lastRollback"))
        self.assertTrue(Path(res["data"]["status"]["pendingCommit"]["pendingDir"]).is_dir())

        # 9. Simulate Boot Guard auto-rollback (tripped=1 on old v0.3.2 stable) -> commit-pending keeps old app & records rollback
        trip_env = dict(base_env)
        trip_env["OPD_OTA_MOCK_BOOT_SESSION"] = "after-reboot"
        trip_env["OPD_OTA_MOCK_BOOT_GUARD"] = "sdam=1 sz=0x04 wr=1 state=valid slot=stable pending=0 fails=2 tripped=1 wdog=0 timeout=120 ws_pid=100 confirmed=0 raw=0x0"
        rc, res = self._run_updater(["commit-pending", "--json"], trip_env)
        self.assertEqual(rc, 0, res)
        self.assertEqual(res["data"]["action"], "rolled_back_kept_old")
        self.assertEqual((old_app / "Contents/version.txt").read_text(), "v0.3.2-old")
        self.assertIsNotNone(res["data"]["status"]["lastRollback"])
        self.assertEqual(res["data"]["status"]["lastRollback"]["failedRelease"], "v0.3.3")

        # 10. Re-stage, simulate healthy canary boot into v0.3.3 next (confirmed=1) -> commit-pending swaps app!
        rc, _ = self._run_updater(["stage-next", "--local", str(opdpkg), "--json"], base_env)
        self.assertEqual(rc, 0)
        canary_env = dict(base_env)
        canary_env["OPD_OTA_MOCK_BOOT_SESSION"] = "after-reboot"
        canary_env["OPD_OTA_MOCK_BUILD_INFO"] = f"release=v0.3.3 git=cafe1234 sha=cafe1234 abi=v1 boot=esp vroot={vroot_policy_sha} esp_found=1 esp_rw=0"
        canary_env["OPD_OTA_MOCK_BOOT_GUARD"] = "sdam=1 sz=0x04 wr=1 state=valid slot=next pending=0 fails=0 tripped=0 wdog=0 timeout=120 ws_pid=100 confirmed=1 raw=0x0"
        rc, res = self._run_updater(["commit-pending", "--json"], canary_env)
        self.assertEqual(rc, 0, res)
        self.assertEqual(res["data"]["action"], "committed")
        self.assertEqual((old_app / "Contents/version.txt").read_text(), "v0.3.3-new")

        # 11. promote-stable -> copies next -> stable & sets default="macos-stable"
        rc, res = self._run_updater(["promote-stable", "--json"], canary_env)
        self.assertEqual(rc, 0, res)
        self.assertEqual(res["data"]["defaultEntry"], "macos-stable")
        self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/kernel-stable.macho"), new_kernel)
        self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/IDENTITY.BIN"), identity_bin)
        self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/scratch-data.img"), scratch_img)

        # 12. rollback -> cleanly keeps default="macos-stable"
        rc, res = self._run_updater(["rollback", "--json"], base_env)
        self.assertEqual(rc, 0, res)
        self.assertEqual(res["data"]["defaultEntry"], "macos-stable")

    def _start_mock_github_server(self, tag: str, assets_dir: Path, damage: dict[str, str] | None = None):
        """Start a local HTTP server emulating GitHub Releases API + asset downloads.

        `damage` names assets that are cut off in the middle ("cut") or arrive with a wrong byte ("flip")."""
        import http.server
        import socketserver
        import threading

        files = {p.name: p for p in assets_dir.iterdir() if p.is_file()}

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, format, *args):
                pass

            def do_GET(self):
                if self.path == "/releases":
                    port = self.server.server_address[1]
                    rel_json = json.dumps([
                        {
                            "tag_name": tag,
                            "draft": False,
                            "prerelease": False,
                            "assets": [
                                {
                                    "name": name,
                                    "size": files[name].stat().st_size,
                                    "browser_download_url": f"http://127.0.0.1:{port}/assets/{name}",
                                }
                                for name in sorted(files)
                            ],
                        }
                    ]).encode("utf-8")
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(rel_json)))
                    self.end_headers()
                    self.wfile.write(rel_json)
                    return
                if self.path.startswith("/assets/"):
                    name = self.path[len("/assets/"):]
                    self.server.asset_requests.append(name)
                    if self.server.on_asset:
                        self.server.on_asset(name)
                    fp = files.get(name)
                    if fp and fp.is_file():
                        data = fp.read_bytes()
                        self.send_response(200)
                        self.send_header("Content-Length", str(len(data)))
                        self.end_headers()
                        kind = (damage or {}).get(name)
                        if kind == "cut":
                            data = data[:len(data) // 2]
                        elif kind == "flip":
                            data = bytes([data[0] ^ 1]) + data[1:]
                        self.wfile.write(data)
                        return
                self.send_response(404)
                self.end_headers()

        srv = socketserver.TCPServer(("127.0.0.1", 0), Handler)
        srv.asset_requests = []
        srv.on_asset = None
        t = threading.Thread(target=srv.serve_forever, daemon=True)
        t.start()
        port = srv.server_address[1]
        return srv, f"http://127.0.0.1:{port}/releases"

    def test_oss_only_compliant_ota_e2e(self) -> None:
        """Compliant oss-only GitHub Release OTA: updates open-source EFI + companion without touching kernels."""
        work = Path(self._td.name) / "oss-only-e2e"
        work.mkdir(parents=True)
        key_seed = hashlib.sha256(b"opd2515-oss-only-test-seed").digest()
        key_file = work / "test.key"
        key_file.write_text(key_seed.hex() + "\n", encoding="utf-8")

        uni_efi_new = work / "UniXNU.efi"
        uni_efi_new.write_bytes(b"UNIXNU_EFI_OSS_V2" * 128)
        db_efi_new = work / "DarwinBoot.efi"
        db_efi_new.write_bytes(b"DARWINBOOT_OSS_V2" * 128)

        apps_dir = work / "Applications"
        old_app = apps_dir / "OPDTouchControl.app"
        (old_app / "Contents").mkdir(parents=True)
        (old_app / "Contents/version.txt").write_text("v0.4.0", encoding="utf-8")

        new_app_stage = work / "new_app" / "OPDTouchControl.app"
        (new_app_stage / "Contents").mkdir(parents=True)
        (new_app_stage / "Contents/version.txt").write_text("v0.4.1-oss", encoding="utf-8")

        ota_out = work / "ota-oss"
        out = subprocess.check_output(
            [
                sys.executable,
                str(BUILD_MANIFEST_PY),
                "--mode", "oss-only",
                "--release", "v0.4.1",
                "--git-sha", "beef0401",
                "--unixnu-efi", str(uni_efi_new),
                "--darwinboot-efi", str(db_efi_new),
                "--companion", f"OPDTouchControl:org.unixnu.OPDTouchControl:{old_app}:{new_app_stage}",
                "--key", str(key_file),
                "--out", str(ota_out),
            ],
            text=True,
        )
        pub_hex = next(l.split("->")[-1].strip() for l in out.splitlines() if "Public Key" in l)

        # Compliance audit on generated assets: ZERO kernel/boot/opdpkg/firmware files, notices present!
        names = {p.name for p in ota_out.iterdir()}
        self.assertTrue({"LICENSE", "NOTICE", "THIRD_PARTY_NOTICES.md", "EFI-LICENSE.txt", "manifest.json", "manifest.json.sig"}.issubset(names))
        for n in names:
            self.assertNotIn("kernel.macho", n)
            self.assertFalse(n.endswith((".opdpkg", ".img", ".img.zst", ".dbr", ".dbr.zst")))

        esp_img = work / "mock_esp_oss.img"
        stable_k = b"KERNEL_STABLE_UNCHANGED" * 2048
        next_k = b"KERNEL_NEXT_UNCHANGED" * 2048
        identity_bin = b"IDENTITY_64_BYTES_UNTOUCHED" + b"\x44" * 37
        scratch_img = b"SCRATCH_DATA_SEED" * 512
        make_fat32_image(
            esp_img,
            36,
            {
                "EFI/BOOT/BOOTAA64.EFI": b"OLD_UNIXNU_EFI" * 64,
                "EFI/UniXNU/UniXNU.efi": b"OLD_UNIXNU_EFI" * 64,
                "EFI/UniXNU/Drivers/DarwinBoot.efi": b"OLD_DARWINBOOT" * 64,
                "EFI/UniXNU/IDENTITY.BIN": identity_bin,
                "EFI/UniXNU/unixnu.toml": TMPL_TOML.read_bytes(),
                "EFI/UniXNU/Payloads/scratch-data.img": scratch_img,
                "EFI/UniXNU/Payloads/kernel-stable.macho": stable_k,
                "EFI/UniXNU/Payloads/kernel-next.macho": next_k,
            },
        )

        srv, api_url = self._start_mock_github_server("v0.4.1", ota_out)
        try:
            env = {
                "OPD_OTA_GITHUB_API": api_url,
                "OPD_OTA_SUPPORT_DIR": str(work / "support"),
                "OPD_OTA_PUBKEY_HEX": pub_hex,
                "OPD_OTA_MOCK_ESP_IMG": str(esp_img),
                "OPD_OTA_MOCK_EFI_VERSION": "0x3d,0x3e-74ed59f",
                "OPD_OTA_ALLOW_ADHOC_TEST": "1",
                "OPD_OTA_MOCK_BUILD_INFO": "release=v0.4.0 git=0000aaaa abi=v1 boot=esp vroot=any esp_found=1 esp_rw=0",
                "OPD_OTA_MOCK_BOOT_GUARD": "sdam=1 sz=0x04 wr=1 state=valid slot=stable pending=0 fails=0 tripped=0 wdog=0 timeout=120 ws_pid=100 confirmed=0 raw=0x0",
            }
            rc, res = self._run_updater(["check", "--json"], env)
            self.assertEqual(rc, 0, res)
            self.assertTrue(res["data"]["canInstall"])
            self.assertEqual(res["data"]["manifest"]["ota_mode"], "oss_only")

            rc, res = self._run_updater(["stage-next", "--release", "v0.4.1", "--json"], env)
            self.assertEqual(rc, 0, res)
            # EFI & BOOTAA64 updated, companion immediately swapped, kernels & default slot untouched!
            self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/UniXNU.efi"), uni_efi_new.read_bytes())
            self.assertEqual(read_fat32_file(esp_img, "EFI/BOOT/BOOTAA64.EFI"), uni_efi_new.read_bytes())
            self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Drivers/DarwinBoot.efi"), db_efi_new.read_bytes())
            self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/kernel-stable.macho"), stable_k)
            self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/kernel-next.macho"), next_k)
            self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/IDENTITY.BIN"), identity_bin)
            self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/scratch-data.img"), scratch_img)
            self.assertEqual(res["data"]["defaultEntry"], "macos-stable")
            self.assertEqual((old_app / "Contents/version.txt").read_text(), "v0.4.1-oss")

            # A tagless checkout at the release SHA must not re-offer the same EFI and companion.
            env["OPD_OTA_MOCK_BUILD_INFO"] = "release=unknown git=beef0401 abi=v1 boot=esp vroot=any esp_found=1"
            rc, res = self._run_updater(["check", "--json"], env)
            self.assertEqual(rc, 0, res)
            self.assertEqual(res["data"]["diffPlan"]["downloadBytes"], 0)
            self.assertFalse(res["data"]["updateAvailable"])
        finally:
            srv.shutdown()
            srv.server_close()

    def test_source_build_on_device_dual_slot_ota_e2e(self) -> None:
        """Compliant zero-PC source_build dual-slot OTA: download open-source tarball -> local build -> p17 next -> promote."""
        work = Path(self._td.name) / "src-build-e2e"
        work.mkdir(parents=True)
        key_seed = hashlib.sha256(b"opd2515-source-build-test-seed").digest()
        key_file = work / "test.key"
        key_file.write_text(key_seed.hex() + "\n", encoding="utf-8")

        # Prepare a real VROOTB01 bundle signed with a local installation owner key (different from official vroot!)
        import ota_local_build as olb
        import prepare_runtime_inputs as pri

        def _make_vroot_bundle(key_fill: int, sig_fill: int, mutate_offset: int | None = None) -> bytes:
            hdrs = []
            for idx, w in enumerate(pri.PINNED_ROOT_WINDOWS):
                prefix = bytearray(pri.vroot_content_prefix_for_window(w))
                if mutate_offset is not None and idx == 0:
                    prefix[mutate_offset] ^= 0x01
                hdr = bytes(prefix) + bytes([key_fill]) * 32 + struct.pack("<Q", 1) + bytes([sig_fill]) * 384
                hdrs.append(hdr)
            cursor = 32 + 16 * len(hdrs)
            tbl = bytearray()
            for h in hdrs:
                tbl += struct.pack("<QQ", cursor, len(h))
                cursor += len(h)
            return struct.pack("<8sQQQ", b"VROOTB01", 1, len(hdrs), cursor) + bytes(tbl) + b"".join(hdrs)

        official_vroot_bytes = _make_vroot_bundle(0x11, 0xAA)
        local_vroot_bytes = _make_vroot_bundle(0x77, 0x55)
        mutated_vroot_bytes = _make_vroot_bundle(0x77, 0x55, mutate_offset=60)
        official_vroot_sha = sha256_bytes(official_vroot_bytes)
        local_vroot_sha = sha256_bytes(local_vroot_bytes)
        mutated_vroot_sha = sha256_bytes(mutated_vroot_bytes)
        self.assertNotEqual(official_vroot_sha, local_vroot_sha)

        ota_out = work / "ota-src"
        make_kits(work / "kits", "new")
        pub_hex = run_manifest_builder(
            [
                "--mode", "source-build", "--allow-stale-companions",
                "--release", "v0.4.2",
                "--git-sha", "d00d0402",
                "--required-vroot-sha256", official_vroot_sha,
                "--kernel-args", "rootdev=md0 armcpu-edge=1 gpuprobe=215",
                "--key", str(key_file),
                "--out", str(ota_out),
            ],
            kits=work / "kits",
        )
        src_manifest_obj = json.loads((ota_out / "manifest.json").read_text(encoding="utf-8"))
        self.assertEqual(src_manifest_obj["required_root_vroot_sha256"], official_vroot_sha)
        self.assertEqual(src_manifest_obj["required_root_content_sha256"], pri.PINNED_ROOT_CONTENT_SHA256)

        self.assertEqual({item["id"] for item in src_manifest_obj["companions"]},
                         {"OPDTouchControl", "OPDUnlock", "OPDPenBridge", "OPDCamera", "opd-hw-check"})

        # Run the real installer in an isolated directory. A bad last archive must
        # leave the first app and existing unlock credentials intact.
        sandbox = work / "kit-esp"
        installed = sandbox / "installed"
        for path in ("Applications/OPDTouchControl.app", "Applications/OPDPenBridge.app",
                     "Library/Security/SecurityAgentPlugins/OPDUnlockPlugin.bundle",
                     "Library/LaunchDaemons", "Library/Application Support/org.unixnu.OPDUnlock",
                     "usr/local/bin", "Users/macos/Library/LaunchAgents",
                     "Users/macos/Library/OPDCamera/OPDCamera.systemextension", "Users/macos/bin"):
            (installed / path).mkdir(parents=True)
        (installed / "Library/Application Support/org.unixnu.OPDUnlock/opd-unlockd").write_bytes(b"old")
        vault = installed / "Library/Application Support/org.unixnu.OPDUnlock/vault.json"
        vault.write_bytes(b"keep")
        cli = installed / "Users/macos/bin/opd-hw-check"
        cli.write_bytes(b"old")
        marker = installed / "Applications/OPDTouchControl.app/old"
        marker.touch()
        kit_env = {
            "OPD_OTA_SUPPORT_DIR": str(work / "kit-state"),
            "OPD_OTA_MOCK_ESP_DIR": str(sandbox),
            "OPD_OTA_PUBKEY_HEX": pub_hex,
            "OPD_OTA_ALLOW_ADHOC_TEST": "1",
        }
        install = ["update-companions", "--from", str(ota_out), "--json"]
        last = ota_out / src_manifest_obj["companions"][-1]["asset_name"]
        archive = last.read_bytes()
        last.write_bytes(b"damaged")
        rc, _ = self._run_updater(install, kit_env)
        self.assertNotEqual(rc, 0)
        self.assertTrue(marker.exists())
        last.write_bytes(archive)
        # Fail during the batch swap after replacing earlier apps, then retry.
        (installed / "usr/local/bin").rmdir()
        rc, _ = self._run_updater(install, kit_env)
        self.assertNotEqual(rc, 0)
        self.assertTrue(marker.exists())
        self.assertEqual(cli.read_bytes(), b"old")
        (installed / "usr/local/bin").mkdir()
        rc, response = self._run_updater(install, kit_env)
        self.assertEqual(rc, 0, response)
        self.assertEqual(len(response["data"]), 5)
        self.assertFalse(marker.exists())
        self.assertEqual(vault.read_bytes(), b"keep")
        self.assertNotEqual(cli.read_bytes(), b"old")
        self.assertTrue((installed / "usr/local/bin/opd-unlock-ctl").is_file())
        self.assertTrue((installed / "Users/macos/Library/LaunchAgents/org.unixnu.opd-camera.plist").is_file())

        # Verify source tarball is 100% clean (contains LICENSE/NOTICE/THIRD_PARTY_NOTICES.md, zero proprietary blobs)
        src_tar = ota_out / "opd2515-v0.4.2-src.tar.gz"
        self.assertTrue(src_tar.is_file())
        with tarfile.open(src_tar, "r:gz") as tf:
            members = tf.getnames()
            self.assertIn("LICENSE", members)
            self.assertIn("NOTICE", members)
            self.assertIn("THIRD_PARTY_NOTICES.md", members)
            for m in members:
                self.assertFalse(m.startswith(("inputs/", "work/", "out/", "capture/")))
                self.assertFalse(m.endswith((".macho", ".mbn", ".fw", ".elf", ".img", ".dbr", ".opdpkg")))

        # Verify tar-slip protection in ota_local_build.safe_extract_tarball
        bad_tar = work / "evil.tar.gz"
        with tarfile.open(bad_tar, "w:gz") as tf:
            info = tarfile.TarInfo(name="../escape.txt")
            data = b"pwn"
            info.size = len(data)
            tf.addfile(info, __import__("io").BytesIO(data))
        with self.assertRaises(ValueError):
            olb.safe_extract_tarball(bad_tar, work / "evil-out")

        # Prepare mock local build script that builds a synthetic boot.img with new locally compiled kernel
        new_kernel = b"LOCALLY_BUILT_KERNEL_V042" * 2048
        new_adt = b"LOCALLY_BUILT_ADT_V042" * 64
        new_vroot = local_vroot_bytes
        new_tc = b"TC_V042" * 128
        new_gpu = b"GPUADDON_V042" * 256
        mock_boot_src = work / "mock-built-v042.img"
        make_synthetic_boot_img(
            mock_boot_src,
            {
                "kernel.macho": new_kernel,
                "kernel.macho.adt": new_adt,
                "kernel.macho.vroot": new_vroot,
                "kernel.macho.trustcache": new_tc,
                "kernel.macho.gpuaddon": new_gpu,
            },
            kernel_args="rootdev=md0 armcpu-edge=1 gpuprobe=215",
        )

        esp_img = work / "mock_esp_src.img"
        old_kernel = b"OLD_STABLE_KERNEL_V040" * 2048
        identity_bin = b"IDENTITY_SRC_E2E_64B" + b"\x55" * 44
        scratch_img = b"SCRATCH_SRC_E2E" * 512
        make_fat32_image(
            esp_img,
            36,
            {
                "EFI/UniXNU/UniXNU.efi": b"UNIXNU_EFI" * 64,
                "EFI/UniXNU/Drivers/DarwinBoot.efi": b"DARWINBOOT" * 64,
                "EFI/UniXNU/IDENTITY.BIN": identity_bin,
                "EFI/UniXNU/unixnu.toml": TMPL_TOML.read_bytes(),
                "EFI/UniXNU/Payloads/scratch-data.img": scratch_img,
                "EFI/UniXNU/Payloads/kernel-stable.macho": old_kernel,
                "EFI/UniXNU/Payloads/kernel-stable.macho.vroot": local_vroot_bytes,
                "EFI/UniXNU/Payloads/kernel-next.macho": old_kernel,
                "EFI/UniXNU/Payloads/kernel-next.macho.vroot": local_vroot_bytes,
            },
        )

        builder_ws = work / "builder-ws"
        builder_ws.mkdir()
        srv, api_url = self._start_mock_github_server("v0.4.2", ota_out)
        try:
            env = {
                "OPD_OTA_GITHUB_API": api_url,
                "OPD_OTA_SUPPORT_DIR": str(work / "support"),
                "OPD_OTA_PUBKEY_HEX": pub_hex,
                "OPD_OTA_MOCK_ESP_IMG": str(esp_img),
                "OPD_OTA_MOCK_EFI_VERSION": "0x3d,0x3e-74ed59f",
                "OPD_OTA_ALLOW_ADHOC_TEST": "1",
                "OPD_OTA_BUILDER_ROOT": str(builder_ws),
                "OPD_OTA_BUILDER_SCRIPT": str(RELEASE_ROOT / "scripts" / "ota_local_build.py"),
                "OPD_OTA_BUILDER_MOCK_CMD": f'cp "{mock_boot_src}" "$OPD_OTA_OUT_IMG"',
                # Local owner-key device with DIFFERENT vroot != official_vroot_sha, but matching vroot_content!
                "OPD_OTA_MOCK_BUILD_INFO": (
                    f"release=v0.4.0 git=0000aaaa abi=v1 boot=esp "
                    f"vroot={local_vroot_sha} vroot_content={pri.PINNED_ROOT_CONTENT_SHA256} esp_found=1 esp_rw=0"
                ),
                "OPD_OTA_MOCK_BOOT_GUARD": "sdam=1 sz=0x04 wr=1 state=valid slot=stable pending=0 fails=0 tripped=0 wdog=0 timeout=120 ws_pid=100 confirmed=0 raw=0x0",
            }
            # 1. Before builder workspace is initialized -> MUST block with builder_not_ready (and NOT root_vroot_mismatch!)
            rc, res = self._run_updater(["check", "--json"], env)
            self.assertEqual(rc, 0, res)
            self.assertFalse(res["data"]["canInstall"])
            blocker_codes = [b["code"] for b in res["data"]["blockers"]]
            self.assertIn("builder_not_ready", blocker_codes)
            self.assertNotIn("root_vroot_mismatch", blocker_codes)

            # 2. Mark builder ready -> check passes with local owner key & stage-next writes next slot!
            (builder_ws / ".mock-builder-ready").write_text("ready\n", encoding="utf-8")
            rc, res = self._run_updater(["check", "--json"], env)
            self.assertEqual(rc, 0, res)
            self.assertTrue(res["data"]["canInstall"])
            self.assertEqual(res["data"]["manifest"]["ota_mode"], "source_build")

            # 2b. Older v0.5.1 self-built kernel (NO vroot_content= in build_info) passes via SHA256-bound ESP .vroot fallback!
            old_kernel_env = dict(env)
            old_kernel_env["OPD_OTA_MOCK_BUILD_INFO"] = (
                f"release=v0.5.1 git=0000aaaa abi=v1 boot=esp vroot={local_vroot_sha} esp_found=1 esp_rw=0"
            )
            rc, res = self._run_updater(["check", "--json"], old_kernel_env)
            self.assertEqual(rc, 0, res)
            self.assertTrue(res["data"]["canInstall"], res)

            # 2c. Older kernel whose buildInfo.vroot does NOT match ESP .vroot MUST be blocked (anti-spoof!)
            spoof_env = dict(env)
            spoof_env["OPD_OTA_MOCK_BUILD_INFO"] = (
                f"release=v0.5.1 git=0000aaaa abi=v1 boot=esp vroot={mutated_vroot_sha} esp_found=1 esp_rw=0"
            )
            rc, res = self._run_updater(["check", "--json"], spoof_env)
            self.assertEqual(rc, 0, res)
            self.assertFalse(res["data"]["canInstall"])
            self.assertTrue(any(b["code"] == "root_vroot_mismatch" for b in res["data"]["blockers"]))

            # 2d. New kernel reporting a 1-bit mutated vroot_content MUST be blocked!
            bad_content_env = dict(env)
            bad_content_sha = pri.compute_root_content_sha256_from_bundle(mutated_vroot_bytes)
            self.assertNotEqual(bad_content_sha, pri.PINNED_ROOT_CONTENT_SHA256)
            bad_content_env["OPD_OTA_MOCK_BUILD_INFO"] = (
                f"release=v0.5.1 git=0000aaaa abi=v1 boot=esp "
                f"vroot={mutated_vroot_sha} vroot_content={bad_content_sha} esp_found=1 esp_rw=0"
            )
            rc, res = self._run_updater(["check", "--json"], bad_content_env)
            self.assertEqual(rc, 0, res)
            self.assertFalse(res["data"]["canInstall"])
            self.assertTrue(any(b["code"] == "root_vroot_mismatch" for b in res["data"]["blockers"]))

            rc, res = self._run_updater(["stage-next", "--release", "v0.4.2", "--json"], env)
            self.assertEqual(rc, 0, res)
            self.assertEqual(res["data"]["defaultEntry"], "macos-next")
            self.assertEqual(res["data"]["fallbackEntry"], "macos-stable")
            self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/kernel-next.macho"), new_kernel)
            self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/kernel-next.macho.adt"), new_adt)
            self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/kernel-stable.macho"), old_kernel)
            self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/IDENTITY.BIN"), identity_bin)
            self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/scratch-data.img"), scratch_img)
        finally:
            srv.shutdown()
            srv.server_close()

    # -- Updates that are interrupted ---------------------------------------------------------------------------------

    PAYLOADS = ("kernel.macho", "kernel.macho.adt", "kernel.macho.vroot", "kernel.macho.trustcache", "kernel.macho.gpuaddon")
    UNLOCK = "Library/Application Support/org.unixnu.OPDUnlock"
    PLUGIN = "Library/Security/SecurityAgentPlugins/OPDUnlockPlugin.bundle/Contents/version.txt"
    KIT_FILES = (
        "Applications/OPDTouchControl.app/Contents/version.txt",
        "Applications/OPDPenBridge.app/Contents/version.txt",
        "Users/macos/Library/LaunchAgents/org.unixnu.opd-pen-bridge.plist",
        "Users/macos/Library/OPDCamera/OPDCamera.systemextension/Contents/version.txt",
        "Users/macos/Library/LaunchAgents/org.unixnu.opd-camera.plist",
        "Users/macos/bin/opd-hw-check",
        f"{UNLOCK}/opd-unlockd",
        f"{UNLOCK}/restore_authdb.sh",
        f"{UNLOCK}/plugin/OPDUnlockPlugin.bundle/Contents/version.txt",
        "usr/local/bin/opd-unlock-ctl",
        "Library/LaunchDaemons/org.unixnu.opd-unlockd.plist",
    )
    EXIT_FILES = (f"{UNLOCK}/opd-exit", "Library/LaunchDaemons/org.unixnu.opd-exit.plist")

    VERSIONS = {"new": ("v0.6.0", "cafe0600"), "newer": ("v0.6.1", "cafe0601")}

    def _signed_release(self, work: Path, name: str = "new") -> tuple[Path, str]:
        """A release with a complete kernel set and all kits, whose files are marked with `name`."""
        version, sha = self.VERSIONS[name]
        key = work / "key"
        key.write_text(hashlib.sha256(b"interrupted update test").hexdigest(), encoding="utf-8")
        image = work / f"{name}.img"
        make_synthetic_boot_img(image, {n: f"{name} {n}".encode() for n in self.PAYLOADS}, f"cpus=8 set={name}")
        out = work / f"release-{name}"
        args = ["--boot-img", str(image), "--release", version, "--git-sha", sha, "--min-efi-version", "",
                "--key", str(key), "--out", str(out)]
        for _, _, _, archive in make_kits(work / f"kits-{name}", name):
            args += ["--companion", str(archive)]
        return out, run_manifest_builder(args)

    def _old_tablet(self, root: Path, pub_hex: str) -> dict[str, str]:
        """A tablet that runs v0.5.2 from the next slot, with another complete set in the stable slot."""
        toml = TMPL_TOML.read_text(encoding="utf-8").replace("@KERNEL_ARGS@", "cpus=8 set=stable")
        toml = boot_config_with(toml, "macos-next", "cpus=8 set=next")
        files = {"EFI/UniXNU/unixnu.toml": toml, "EFI/UniXNU/IDENTITY.BIN": "identity",
                 "EFI/UniXNU/Payloads/scratch-data.img": "user data", "EFI/UniXNU/Drivers/DarwinBoot.efi": "old"}
        for slot in ("stable", "next"):
            for name in self.PAYLOADS:
                files[f"EFI/UniXNU/Payloads/{name.replace('kernel', f'kernel-{slot}', 1)}"] = f"{slot} {name}"
        for name in self.KIT_FILES:
            if "/plugin/" not in name:  # kits before the optional lock screen had no packaged plugin
                files[f"installed/{name}"] = "old"
        files[f"installed/{self.UNLOCK}/vault.json"] = "secret"
        for name, text in files.items():
            path = root / "esp" / name
            path.parent.mkdir(parents=True, exist_ok=True)
            if path.name == CAMERA_JOB:
                path.write_bytes(camera_job(text))
            else:
                path.write_text(text, encoding="utf-8")
        return {
            "OPD_OTA_SUPPORT_DIR": str(root / "state"),
            "OPD_OTA_MOCK_ESP_DIR": str(root / "esp"),
            "OPD_OTA_PUBKEY_HEX": pub_hex,
            "OPD_OTA_ALLOW_ADHOC_TEST": "1",
            "OPD_OTA_MOCK_EFI_VERSION": "0x3d,0x3e-74ed59f",
            **self._boot("next", "one"),
        }

    @classmethod
    def _boot(cls, slot: str, session: str, name: str = "old", tripped: int = 0) -> dict[str, str]:
        version = "release={} git={}".format(*cls.VERSIONS.get(name, ("v0.5.2", "0000aaaa")))
        return {
            "OPD_OTA_MOCK_BOOT_SESSION": session,
            "OPD_OTA_MOCK_BUILD_INFO": f"{version} abi=v1 boot=esp vroot=any esp_found=1 esp_rw=0",
            "OPD_OTA_MOCK_BOOT_GUARD": f"sdam=1 sz=0x04 wr=1 state=valid slot={slot} pending=0 fails=0 tripped={tripped} wdog=0 "
                                       "timeout=120 ws_pid=100 confirmed=1 raw=0x0",
        }

    def _boot_set(self, root: Path) -> str:
        """The set that the next boot starts. Fails unless all of its files and its arguments belong together."""
        esp = root / "esp/EFI/UniXNU"
        config = tomllib.loads((esp / "unixnu.toml").read_text(encoding="utf-8"))
        entry = next(e for e in config["entry"] if e["id"] == config["boot"]["default"])
        sets = {(esp / (entry["path"] + n[len("kernel.macho"):])).read_text(encoding="utf-8").split()[0] for n in self.PAYLOADS}
        sets.add(entry["args"].split("set=")[1].split()[0])
        self.assertEqual(len(sets), 1, f"{config['boot']['default']} mixes {sets}")
        return sets.pop()

    def _kit_versions(self, root: Path, names: tuple[str, ...] | None = None) -> set[str]:
        base = root / "esp/installed"

        def version(path: Path) -> str:
            if path.name == CAMERA_JOB:
                return plistlib.loads(path.read_bytes())["TestVersion"]
            return path.read_text(encoding="utf-8")

        return {version(base / n) for n in names or self.KIT_FILES if (base / n).exists()}

    def _assert_untouched(self, root: Path) -> None:
        for name, text in (("EFI/UniXNU/IDENTITY.BIN", "identity"), ("EFI/UniXNU/Payloads/scratch-data.img", "user data"),
                           (f"installed/{self.UNLOCK}/vault.json", "secret")):
            self.assertEqual((root / "esp" / name).read_text(encoding="utf-8"), text)

    def test_companions_follow_the_primary_home(self) -> None:
        work = self.td / "renamed"
        work.mkdir()
        release, pub_hex = self._signed_release(work)
        env = self._old_tablet(work, pub_hex)
        installed = work / "esp/installed"
        default = installed / "Users/macos"
        home = default.with_name("other & local")
        default.rename(home)
        shutil.copytree(home, default)
        env["OPD_OTA_MOCK_HOME_NAME"] = home.name
        install = ["update-companions", "--from", str(release), "--json"]
        rc, res = self._run_updater(install, env)
        self.assertEqual(rc, 0, res)
        self.assertEqual(set(res["data"]), set(bom.COMPANION_KITS))
        self.assertEqual((home / "bin/opd-hw-check").read_text(), "new")
        self.assertEqual((home / "Library/OPDCamera/OPDCamera.systemextension/Contents/version.txt").read_text(), "new")
        agents = home / "Library/LaunchAgents"
        self.assertEqual((agents / "org.unixnu.opd-pen-bridge.plist").read_text(), "new")
        job = plistlib.loads((agents / CAMERA_JOB).read_bytes())
        expected = plistlib.loads(camera_job("new"))
        expected["ProgramArguments"] = [str(Path("/") / home.relative_to(installed) / CAMERA_BINARY)]
        self.assertEqual(job, expected)
        self.assertEqual(self._kit_versions(work, tuple(n for n in self.KIT_FILES if n.startswith("Users/"))), {"old"})
        self._assert_untouched(work)

    def test_home_kit_selection_and_rollback(self) -> None:
        work = self.td / "kit-selection"
        work.mkdir()
        release, pub_hex = self._signed_release(work)
        env = self._old_tablet(work, pub_hex)
        installed = work / "esp/installed"
        default = installed / "Users/macos"
        home = default.with_name("primary")
        default.rename(home)
        env["OPD_OTA_MOCK_HOME_NAME"] = home.name
        install = ["update-companions", "--from", str(release), "--json"]
        agents = home / "Library/LaunchAgents"
        saved = agents.rename(home / "saved")
        rc, _ = self._run_updater(install, env)
        self.assertNotEqual(rc, 0)
        self.assertEqual(self._kit_versions(work), {"old"})
        self.assertEqual((home / "bin/opd-hw-check").read_text(), "old")
        self.assertFalse(default.exists())

        saved.rename(agents)
        (home / "bin/opd-hw-check").unlink()
        camera = home / "Library/OPDCamera/OPDCamera.systemextension"
        camera.rename(home / "disabled")
        rc, res = self._run_updater(install, env)
        self.assertEqual(rc, 0, res)
        self.assertEqual(set(res["data"]), set(bom.COMPANION_KITS) - {"OPDCamera", "opd-hw-check"})
        self.assertFalse(camera.exists())
        self.assertFalse((home / "bin/opd-hw-check").exists())
        self.assertEqual((agents / CAMERA_JOB).read_bytes(), camera_job("old"))
        self.assertEqual((agents / "org.unixnu.opd-pen-bridge.plist").read_text(), "new")
        self.assertFalse(default.exists())
        self._assert_untouched(work)

    def _repair_fixture(self, name: str):
        work = self.td / name
        work.mkdir()
        release, pub_hex = self._signed_release(work)
        manifest = json.loads((release / "manifest.json").read_bytes())
        env = self._old_tablet(work, pub_hex)
        env.update(self._boot("stable", "two", name="new"))
        boot = work / "esp/EFI/UniXNU/unixnu.toml"
        boot.write_text(boot_config_with(boot.read_text(), "macos-stable", "cpus=8 set=stable"))
        state = work / "state/state.json"
        state.parent.mkdir()
        state.write_text(json.dumps({
            "lastCommittedRelease": manifest["release"],
            "lastCommittedGitSha": "cafe0600",
            "installedCompanionSha256": {a["id"]: a["sha256"] for a in manifest["companions"]},
            "managedBootArgKeys": ["cpus"],
        }))
        damage: dict[str, str] = {}
        server, env["OPD_OTA_GITHUB_API"] = self._start_mock_github_server(manifest["release"], release, damage)
        self.addCleanup(server.server_close)
        self.addCleanup(server.shutdown)
        return work, env, state, manifest, damage, server

    def test_repair_reinstalls_signed_kits_without_staging(self) -> None:
        work, env, state, manifest, _, server = self._repair_fixture("stable-repair")
        installed = work / "esp/installed"
        (installed / self.KIT_FILES[0]).unlink()
        camera = installed / "Users/macos/Library/LaunchAgents" / CAMERA_JOB
        camera.unlink()
        disabled = installed / "Users/macos/bin/opd-hw-check"
        disabled.unlink()
        config = work / "esp/EFI"

        def snapshot():
            return {p: (p.stat().st_ino, p.stat().st_mtime_ns, p.read_bytes()) for p in config.rglob("*") if p.is_file()}

        before = snapshot()
        receipt = json.loads(state.read_bytes())
        rc, res = self._run_updater(["check", "--json"], env)
        self.assertEqual(rc, 0, res)
        self.assertFalse(res["data"]["updateAvailable"])
        self.assertFalse(camera.exists())
        expected = {app["asset_name"] for app in manifest["companions"] if app["id"] != "opd-hw-check"}
        self.assertEqual(set(res["data"].get("repairCompanionIDs", [])), set(bom.COMPANION_KITS) - {"opd-hw-check"})
        server.asset_requests.clear()
        rc, res = self._run_updater(["repair-companions", "--release", manifest["release"], "--json"], env)
        self.assertEqual(rc, 0, res)
        self.assertEqual(res["data"]["currentSlot"], "stable")
        self.assertEqual(set(server.asset_requests), expected | {"manifest.json", "manifest.json.sig"})
        self.assertEqual(before, snapshot())
        self.assertEqual(json.loads(state.read_bytes()), receipt)
        self.assertFalse((work / "state/pending").exists())
        self.assertFalse(disabled.exists())
        self.assertTrue((installed / self.KIT_FILES[0]).is_file())
        self.assertEqual(plistlib.loads(camera.read_bytes())["TestVersion"], "new")
        self.assertEqual(self._kit_versions(work), {"new"})
        self._assert_untouched(work)

    def test_repair_requires_matching_stable_boot_and_receipts(self) -> None:
        work, env, state, manifest, damage, server = self._repair_fixture("refused-repair")
        install = ["repair-companions", "--release", manifest["release"], "--json"]

        def snapshot():
            return {p: p.read_bytes() for p in (work / "esp").rglob("*") if p.is_file()}

        def refused(cmd=install, extra=None):
            before = snapshot()
            record = state.read_bytes() if state.exists() else None
            server.asset_requests.clear()
            rc, res = self._run_updater(cmd, {**env, **(extra or {})})
            self.assertNotEqual(rc, 0, res)
            self.assertEqual(before, snapshot())
            self.assertEqual(state.read_bytes() if state.exists() else None, record)
            if not damage:
                self.assertLessEqual(set(server.asset_requests), {"manifest.json", "manifest.json.sig"})

        refused(install + ["--local", str(work)])
        refused(install + ["--channel", "prerelease"])
        refused(extra=self._boot("next", "two", "new"))
        refused(extra=self._boot("stable", "two", "old"))
        refused(extra=self._boot("stable", "two", "new", tripped=1))
        guard = env["OPD_OTA_MOCK_BOOT_GUARD"]
        for raw in (guard.replace("pending=0", "pending=1"), guard.split(" pending=")[0],
                    guard.replace("confirmed=1", "confirmed=0"), guard.replace("sdam=1", "sdam=0")):
            refused(extra={"OPD_OTA_MOCK_BOOT_GUARD": raw})
        build = env["OPD_OTA_MOCK_BUILD_INFO"]
        refused(extra={"OPD_OTA_MOCK_BUILD_INFO": build.replace("cafe0600", "dead0600")})
        refused(extra={"OPD_OTA_MOCK_BUILD_INFO": build + " slot=next"})
        receipt = state.read_bytes()
        state.unlink()
        refused()
        for raw in (b"{", receipt.replace(b"cafe0600", b"dead0600")):
            state.write_bytes(raw)
            refused()
        obj = json.loads(receipt)
        obj["installedCompanionSha256"]["OPDTouchControl"] = "0" * 64
        state.write_text(json.dumps(obj))
        refused()
        state.write_bytes(receipt)
        for name in ("manifest.json.sig", manifest["companions"][0]["asset_name"]):
            damage.clear()
            damage[name] = "flip"
            refused()
        self._assert_untouched(work)

    def test_repair_rechecks_the_receipt_and_rolls_back(self) -> None:
        import fcntl

        work, env, state, manifest, _, server = self._repair_fixture("repair-race")
        install = ["repair-companions", "--release", manifest["release"], "--json"]
        receipt = state.read_bytes()
        pending = json.loads(receipt)
        pending["pendingCommit"] = {
            "release": "v0.7.0", "gitSha": "dead1234", "stagedAt": "now",
            "pendingDir": str(work / "state/pending"), "companions": [],
        }

        def unchanged():
            before = {p: p.read_bytes() for p in (work / "esp").rglob("*") if p.is_file()}
            rc, res = self._run_updater(install, env)
            self.assertNotEqual(rc, 0, res)
            self.assertEqual(before, {p: p.read_bytes() for p in (work / "esp").rglob("*") if p.is_file()})

        with (work / "state/mutation.lock").open("a") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            unchanged()
            self.assertFalse(server.asset_requests)
        first = manifest["companions"][0]["asset_name"]
        server.on_asset = lambda name: state.write_text(json.dumps(pending)) if name == first else None
        unchanged()
        self.assertIn(first, server.asset_requests)
        self.assertEqual(json.loads(state.read_bytes()), pending)
        server.on_asset = None
        state.write_bytes(receipt)
        (work / "esp/installed/usr/local/bin").rename(work / "unavailable")
        unchanged()
        self.assertEqual(state.read_bytes(), receipt)
        self._assert_untouched(work)

    def test_power_loss_at_every_step_of_an_update(self) -> None:
        work = self.td / "power-loss"
        work.mkdir()
        release, pub_hex = self._signed_release(work)
        stage = ["stage-next", "--local", str(release), "--json"]

        def lose_power(prepare, cmd: list[str], check) -> int:
            """Run `cmd` with a power loss after every replaced file in turn, until it gets through."""
            for step in range(1, 60):
                root = work / f"{cmd[0]}-{step}"
                env = self._old_tablet(root, pub_hex)
                env.update(prepare(root, env))
                rc, res = self._run_updater(cmd, {**env, "OPD_OTA_TEST_POWER_LOSS_AFTER": str(step)})
                with self.subTest(cmd=cmd[0], step=step):
                    if rc != POWER_LOSS_RC:
                        self.assertEqual(rc, 0, res)
                        return step - 1
                    self._assert_untouched(root)
                    check(root, env)
            self.fail(f"{cmd[0]} never finished")

        def staged(root: Path, env: dict[str, str]) -> dict[str, str]:
            rc, res = self._run_updater(stage, env)
            self.assertEqual(rc, 0, res)
            return self._boot("next", "two", name="new")

        def committed(root: Path, env: dict[str, str]) -> dict[str, str]:
            env = {**env, **staged(root, env)}
            rc, res = self._run_updater(["commit-pending", "--json"], env)
            self.assertEqual((rc, res["data"]["action"]), (0, "committed"), res)
            return env

        def after_stage(root: Path, env: dict[str, str]) -> None:
            booted = self._boot_set(root)
            self.assertIn(booted, ("stable", "new"))
            env = {**env, **self._boot("next" if booted == "new" else "stable", "two", booted)}
            rc, res = self._run_updater(["commit-pending", "--json"], env)
            self.assertEqual(rc, 0, res)
            # Without a record the power went before anything of the update was in place.
            self.assertIn(res["data"]["action"], ("committed",) if booted == "new" else ("rolled_back_kept_old", "no_pending"))
            self.assertEqual(self._kit_versions(root), {"new" if booted == "new" else "old"})
            rc, res = self._run_updater(stage, env)
            self.assertEqual(rc, 0, res)
            self.assertEqual(self._boot_set(root), "new")
            self.assertLessEqual(len(list((root / "state/pending").iterdir())), 1)

        def after_commit(root: Path, env: dict[str, str]) -> None:
            rc, res = self._run_updater(["commit-pending", "--json"], env)
            self.assertEqual(rc, 0, res)
            self.assertIn(res["data"]["action"], ("committed", "no_pending"))
            self.assertTrue(res["data"]["status"]["canPromoteStable"])
            self.assertEqual(self._kit_versions(root), {"new"})

        newer, _ = self._signed_release(work, "newer")
        stage_newer = ["stage-next", "--local", str(newer), "--json"]

        def staged_only(root: Path, env: dict[str, str]) -> dict[str, str]:
            staged(root, env)
            return {}

        def after_second_stage(root: Path, env: dict[str, str]) -> None:
            booted = self._boot_set(root)
            self.assertIn(booted, ("stable", "new", "newer"))
            env = {**env, **self._boot("stable" if booted == "stable" else "next", "two", booted)}
            rc, res = self._run_updater(["commit-pending", "--json"], env)
            self.assertEqual(rc, 0, res)
            self.assertEqual(self._kit_versions(root), {"old" if booted == "stable" else booted})

        def rolled_back(root: Path, env: dict[str, str]) -> dict[str, str]:
            env = committed(root, env)
            rc, res = self._run_updater(["rollback", "--json"], env)
            self.assertEqual((rc, res["data"]["defaultEntry"]), (0, "macos-stable"), res)
            return env

        def after_promote_of_rolled_back(root: Path, env: dict[str, str]) -> None:
            self.assertIn(self._boot_set(root), ("stable", "new"))

        def after_promote(root: Path, env: dict[str, str]) -> None:
            self.assertEqual(self._boot_set(root), "new")
            rc, res = self._run_updater(["promote-stable", "--json"], env)
            self.assertEqual((rc, res["data"]["defaultEntry"]), (0, "macos-stable"), res)
            self.assertEqual(self._boot_set(root), "new")

        self.assertGreaterEqual(lose_power(lambda *_: {}, stage, after_stage), 7)
        self.assertGreaterEqual(lose_power(staged, ["commit-pending", "--json"], after_commit), len(self.KIT_FILES))
        self.assertGreaterEqual(lose_power(committed, ["promote-stable", "--json"], after_promote), 6)
        for done in work.glob("*-[0-9]*"):
            shutil.rmtree(done, ignore_errors=True)
        self.assertGreaterEqual(lose_power(staged_only, stage_newer, after_second_stage), 7)
        self.assertGreaterEqual(lose_power(rolled_back, ["promote-stable", "--json"], after_promote_of_rolled_back), 7)

    def test_update_after_failed_starts_can_start(self) -> None:
        work = self.td / "tripped"
        work.mkdir()
        release, pub_hex = self._signed_release(work)
        env = self._old_tablet(work, pub_hex)
        env.update(self._boot("stable", "one", "old", tripped=1))
        # A copy that a power loss left unfinished.
        leftover = work / "esp/EFI/UniXNU/Payloads/.kernel-stable.macho.gpuaddon.ota-tmp"
        leftover.write_text("half", encoding="utf-8")
        rc, res = self._run_updater(["stage-next", "--local", str(release), "--json"], env)
        self.assertEqual(rc, 0, res)
        self.assertEqual(self._boot_set(work), "new")
        self.assertFalse(leftover.exists())
        self.assertEqual((work / "esp/sysctl.log").read_text(encoding="utf-8"), "kern.opd2515.boot_guard_confirm=2\n")

    def test_update_from_the_previous_release(self) -> None:
        work = self.td / "upgrade"
        work.mkdir()
        release, pub_hex = self._signed_release(work)
        env = self._old_tablet(work, pub_hex)
        installed = work / "esp/installed"
        rc, res = self._run_updater(["status", "--json"], env)
        self.assertTrue(res["data"]["canPromoteStable"])
        rc, res = self._run_updater(["stage-next", "--local", str(release), "--json"], env)
        self.assertEqual(rc, 0, res)
        self.assertEqual(self._boot_set(work), "new")
        self.assertEqual(self._kit_versions(work), {"old"})
        # The new files have not started yet, so they must not become the stable slot.
        self.assertFalse(res["data"]["canPromoteStable"])

        env.update(self._boot("next", "two", name="new"))
        rc, res = self._run_updater(["commit-pending", "--json"], env)
        self.assertEqual((rc, res["data"]["action"]), (0, "committed"), res)
        self.assertEqual(self._kit_versions(work), {"new"})
        self.assertTrue(all((installed / n).exists() for n in self.KIT_FILES))
        # What was not chosen at installation stays away.
        self.assertFalse(any((installed / n).exists() for n in (self.PLUGIN, *self.EXIT_FILES)))
        self.assertTrue(res["data"]["status"]["canPromoteStable"])
        self._assert_untouched(work)

        # What was chosen is updated.
        for name in (self.PLUGIN, *self.EXIT_FILES):
            (installed / name).parent.mkdir(parents=True, exist_ok=True)
            (installed / name).write_text("old", encoding="utf-8")
        rc, res = self._run_updater(["update-companions", "--from", str(release), "--json"], env)
        self.assertEqual(rc, 0, res)
        self.assertEqual(self._kit_versions(work, (*self.KIT_FILES, self.PLUGIN, *self.EXIT_FILES)), {"new"})

    def test_bad_downloads_and_signatures_change_nothing(self) -> None:
        work = self.td / "bad-download"
        work.mkdir()
        release, pub_hex = self._signed_release(work)
        env = self._old_tablet(work, pub_hex)
        damage: dict[str, str] = {}
        srv, env["OPD_OTA_GITHUB_API"] = self._start_mock_github_server("v0.6.0", release, damage)
        stage = ["stage-next", "--release", "v0.6.0", "--json"]

        def refused(expected: str) -> None:
            before = {p: p.read_bytes() for p in (work / "esp").rglob("*") if p.is_file()}
            rc, res = self._run_updater(stage, env)
            self.assertNotEqual(rc, 0, res)
            self.assertIn(expected, res["detail"])
            self.assertEqual(before, {p: p.read_bytes() for p in (work / "esp").rglob("*") if p.is_file()})
            self.assertFalse((work / "state/pending").exists())

        manifest, signature = release / "manifest.json", release / "manifest.json.sig"
        good = manifest.read_bytes(), signature.read_bytes()
        try:
            for name in ("opd2515-v0.6.0-kernel.macho.gpuaddon", "opd-hw-check-v0.6.0.tar.gz"):
                for kind, expected in (("cut", "request failed"), ("flip", "SHA-256 mismatch")):
                    with self.subTest(asset=name, damage=kind):
                        damage.clear()
                        damage[name] = kind
                        refused(expected)
            damage.clear()

            with self.subTest("manifest changed after signing"):
                manifest.write_bytes(good[0].replace(b"cafe0600", b"cafe0601"))
                refused("Ed25519")
            with self.subTest("signed with another key"):
                import base64
                manifest.write_bytes(good[0])
                signature.write_bytes(base64.b64encode(bom.ed25519_sign_and_pubkey(good[0], b"x" * 32)[0]))
                refused("Ed25519")
            manifest.write_bytes(good[0])
            signature.write_bytes(good[1])

            rc, res = self._run_updater(stage, env)
            self.assertEqual(rc, 0, res)
            self.assertEqual(self._boot_set(work), "new")
        finally:
            srv.shutdown()
            srv.server_close()

    def test_kits_of_another_team_are_refused(self) -> None:
        work = self.td / "other-team"
        work.mkdir()
        release, pub_hex = self._signed_release(work)
        env = self._old_tablet(work, pub_hex)
        install = ["update-companions", "--from", str(release), "--json"]
        # The kits of this test carry no signature.
        rc, res = self._run_updater(install, {**env, "OPD_OTA_ALLOW_ADHOC_TEST": ""})
        self.assertNotEqual(rc, 0)
        self.assertIn("code-signature check failed", res["detail"])
        manifest = json.loads((release / "manifest.json").read_text(encoding="utf-8"))
        manifest["companions"][-1]["team_id"] = "NCZGHKR266"
        data = json.dumps(manifest).encode()
        (release / "manifest.json").write_bytes(data)
        import base64
        seed = bom.load_ed25519_seed(work / "key")
        (release / "manifest.json.sig").write_bytes(base64.b64encode(bom.ed25519_sign_and_pubkey(data, seed)[0]))
        rc, res = self._run_updater(install, env)
        self.assertNotEqual(rc, 0)
        self.assertIn("NCZGHKR266", res["detail"])
        self.assertEqual(self._kit_versions(work), {"old"})


if __name__ == "__main__":
    unittest.main(verbosity=2)
